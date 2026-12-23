// Checks FSR frame generation (src/fsr_framegen.cpp) without the game: a small window shows a test pattern that
// pans sideways, and every generated frame is compared with the true in-between image. A wrong motion vector
// sign or scale shows up as a clearly lower score.
// Usage: fsr_fg_test.exe <folder that contains fsr\amd_fidelityfx_loader_dx12.dll>
#include "../src/fsr_framegen.hpp"
#include <cmath>
#include <cstdarg>
#include <cstring>

namespace adlss
{
	void logf(const char *fmt, ...) { va_list a; va_start(a, fmt); printf("  "); vprintf(fmt, a); printf("\n"); va_end(a); }
	bool log_gate(const char *, uint32_t, uint32_t) { static int n = 0; return ++n < 60; }
}
using namespace adlss;

static const uint32_t RW = 640, RH = 360, OW = 960, OH = 540;
static const int FRAMES = 60, MEASURE_FROM = 30;
static const float PAN = 8.0f;   // output pixels per frame, to the right

static ID3D12Device *g_dev;
static ID3D12CommandQueue *g_queue;
static ID3D12CommandAllocator *g_alloc;
static ID3D12GraphicsCommandList *g_cl;
static ID3D12Fence *g_fence;
static HANDLE g_event;
static UINT64 g_value;
static ID3D12Resource *g_back;
static const UINT64 OUT_PITCH = (OW * 4 + 255) & ~255u;
static int g_generated;

static void check(HRESULT hr, const char *what) { if (FAILED(hr)) { printf("FAILED: %s 0x%08lX\n", what, static_cast<unsigned long>(hr)); exit(2); } }

static void wait_gpu()
{
	g_queue->Signal(g_fence, ++g_value);
	g_fence->SetEventOnCompletion(g_value, g_event);
	if (WaitForSingleObject(g_event, 10000) != WAIT_OBJECT_0) { printf("FAILED: the GPU didn't finish\n"); exit(2); }
	check(g_dev->GetDeviceRemovedReason(), "device removed");
}

static ID3D12Resource *make(D3D12_HEAP_TYPE heap, uint64_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_STATES state)
{
	D3D12_HEAP_PROPERTIES hp = {}; hp.Type = heap;
	D3D12_RESOURCE_DESC d = {};
	const bool buffer = f == DXGI_FORMAT_UNKNOWN;
	d.Dimension = buffer ? D3D12_RESOURCE_DIMENSION_BUFFER : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1; d.Format = f; d.SampleDesc.Count = 1;
	d.Layout = buffer ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
	d.Flags = buffer ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ID3D12Resource *r = nullptr;
	check(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource");
	return r;
}

static void barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
	D3D12_RESOURCE_BARRIER x = {};
	x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
	cl->ResourceBarrier(1, &x);
}

static uint16_t half(float f)
{
	uint32_t x; memcpy(&x, &f, 4);
	const uint32_t s = (x >> 16) & 0x8000; const int e = int((x >> 23) & 255) - 112;
	if (e <= 0) return uint16_t(s);
	return uint16_t(s | (uint32_t(e) << 10) | ((x >> 13) & 1023));
}

// Smooth but detailed, and it doesn't repeat within the distance moved per frame
static float scene(float x, float y)
{
	return 0.5f + 0.16f * std::sin(x * 0.11f + y * 0.05f) + 0.14f * std::sin(x * 0.043f - y * 0.09f) + 0.12f * std::sin(x * 0.23f) * std::sin(y * 0.17f);
}

struct upload_image
{
	ID3D12Resource *up; uint32_t w, h; UINT64 pitch; uint8_t *data; DXGI_FORMAT format;
	upload_image(uint32_t w, uint32_t h, DXGI_FORMAT f) : w(w), h(h), format(f)
	{
		pitch = (w * 4 + 255) & ~255u;   // every format used here has 4 bytes per pixel
		up = make(D3D12_HEAP_TYPE_UPLOAD, pitch * h, 1, DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_STATE_GENERIC_READ);
		up->Map(0, nullptr, reinterpret_cast<void **>(&data));
	}
	void copy(ID3D12Resource *tex, D3D12_RESOURCE_STATES state)
	{
		barrier(g_cl, tex, state, D3D12_RESOURCE_STATE_COPY_DEST);
		D3D12_TEXTURE_COPY_LOCATION d = {}, s = {};
		d.pResource = tex; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		s.pResource = up; s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		s.PlacedFootprint.Footprint = { format, w, h, 1, UINT(pitch) };
		g_cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
		barrier(g_cl, tex, D3D12_RESOURCE_STATE_COPY_DEST, state);
	}
};

static void on_generated(ID3D12GraphicsCommandList *cl, ID3D12Resource *image)
{
	++g_generated;
	barrier(cl, image, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
	D3D12_TEXTURE_COPY_LOCATION d = {}, s = {};
	s.pResource = image; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	d.pResource = g_back; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	d.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, OW, OH, 1, UINT(OUT_PITCH) };
	cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
	barrier(cl, image, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

// Score of the last generated frame against the scene shifted by `off` (dB, higher is better)
static double score(const uint8_t *p, float off)
{
	double e = 0; int n = 0;
	for (uint32_t y = 40; y < OH - 40; ++y)
		for (uint32_t x = 60; x < OW - 60; ++x, ++n)
		{
			const double d = p[y * OUT_PITCH + x * 4] / 255.0 - scene(float(x) + 0.5f - off, float(y) + 0.5f);
			e += d * d;
		}
	return -10 * std::log10(e / n + 1e-12);
}

// Average score of the generated frames; `real` gets the score of simply repeating the newest game frame
static double run(IDXGIFactory4 *factory, HWND wnd, float mv_sign, bool hudless, bool toggle, double &real)
{
	fsr_framegen fg;
	fg.on_generated = &on_generated;
	DXGI_SWAP_CHAIN_DESC1 d = {};
	d.Width = OW; d.Height = OH; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
	d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	IDXGISwapChain4 *sc = nullptr;
	if (FAILED(fg.create_swapchain(factory, g_queue, wnd, &d, nullptr, &sc))) { printf("FAILED: %s\n", fg.problem().c_str()); exit(4); }

	static upload_image color(OW, OH, DXGI_FORMAT_R8G8B8A8_UNORM), motion(RW, RH, DXGI_FORMAT_R16G16_FLOAT), depth(RW, RH, DXGI_FORMAT_R32_FLOAT);
	static ID3D12Resource *motion_tex = make(D3D12_HEAP_TYPE_DEFAULT, RW, RH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	static ID3D12Resource *depth_tex = make(D3D12_HEAP_TYPE_DEFAULT, RW, RH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	const D3D12_RESOURCE_STATES all_read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	static ID3D12Resource *hud_tex = make(D3D12_HEAP_TYPE_DEFAULT, OW, OH, DXGI_FORMAT_R8G8B8A8_UNORM, all_read);

	double sum = 0, sum_real = 0;
	int measured = 0;
	g_generated = 0;
	for (int n = 0; n < FRAMES; ++n)
	{
		MSG msg;
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
		const float off = PAN * float(n);
		for (uint32_t y = 0; y < OH; ++y)
			for (uint32_t x = 0; x < OW; ++x)
			{
				const uint32_t v = uint32_t(scene(float(x) + 0.5f - off, float(y) + 0.5f) * 255.0f + 0.5f);
				reinterpret_cast<uint32_t *>(color.data + y * color.pitch)[x] = 0xFF000000u | v << 16 | v << 8 | v;
			}
		for (uint32_t y = 0; y < RH; ++y)
			for (uint32_t x = 0; x < RW; ++x)
			{
				uint16_t *m = reinterpret_cast<uint16_t *>(motion.data + y * motion.pitch) + x * 2;
				m[0] = half(PAN / float(OW)); m[1] = 0;   // current minus previous, as Unreal stores it
				reinterpret_cast<float *>(depth.data + y * depth.pitch)[x] = 0.01f;
			}
		g_alloc->Reset();
		g_cl->Reset(g_alloc, nullptr);
		ID3D12Resource *bb = nullptr;
		check(sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)), "GetBuffer");
		color.copy(bb, D3D12_RESOURCE_STATE_PRESENT);
		color.copy(hud_tex, all_read);
		motion.copy(motion_tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		depth.copy(depth_tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		bb->Release();
		check(g_cl->Close(), "Close");
		ID3D12CommandList *l[] = { g_cl };
		g_queue->ExecuteCommandLists(1, l);

		fsr_fg_frame f;
		f.depth = depth_tex; f.motion = motion_tex; f.hudless = hudless ? hud_tex : nullptr;
		f.render = { RW, RH }; f.output = { OW, OH };
		f.mv_scale = { -float(RW) * mv_sign, -float(RH) * mv_sign };
		// Looking along +X, Unreal style (Z up). The scene is a flat wall that slides past.
		f.forward[0] = 1; f.right[1] = 1; f.up[2] = 1;
		const bool paused = toggle && n >= 10 && n < 15;   // off and on again, as in a menu
		const int before = g_generated;
		const bool on = fg.before_present(paused ? nullptr : &f, false, true);
		if (on == paused) { printf("FAILED at frame %d: %s\n", n, fg.problem().c_str()); exit(5); }
		check(sc->Present(0, 0), "Present");
		wait_gpu();
		if ((g_generated != before) != on) { printf("FAILED: frame %d %s generated\n", n, on ? "wasn't" : "was"); exit(6); }
		if (n >= MEASURE_FROM)
		{
			const uint8_t *p = nullptr;
			g_back->Map(0, nullptr, reinterpret_cast<void **>(const_cast<uint8_t **>(&p)));
			sum += score(p, off - PAN / 2);
			sum_real += score(p, off);
			++measured;
			g_back->Unmap(0, nullptr);
		}
	}
	real = sum_real / measured;
	printf("  %s: %d frames generated\n", fg.version().c_str(), g_generated);

	// Resize, as when the game's window changes, then one more frame, then the normal shutdown order
	fg.release_context();
	check(sc->ResizeBuffers(0, OW, OH, DXGI_FORMAT_UNKNOWN, 0), "ResizeBuffers");
	// AMD's swap chain makes its new buffers when they are asked for, as the game and ReShade do after a resize
	for (UINT i = 0; i < 3; ++i) { ID3D12Resource *b = nullptr; check(sc->GetBuffer(i, IID_PPV_ARGS(&b)), "GetBuffer after resize"); b->Release(); }
	fg.before_present(nullptr, false, true);
	check(sc->Present(0, 0), "Present after resize");
	wait_gpu();
	fg.release_swapchain();
	const ULONG left = sc->Release();
	if (left != 0) { printf("FAILED: the swap chain still has %lu references\n", left); exit(7); }
	return sum / measured;
}

int wmain(int argc, wchar_t **argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc < 2) { printf("usage: fsr_fg_test <folder with the fsr folder in it>\n"); return 1; }
	std::wstring dir = argv[1];
	if (dir.back() != L'\\') dir += L'\\';
	std::string error;
	if (!fsr_framegen::available(dir, error)) { printf("FAILED: %s\n", error.c_str()); return 3; }

	IDXGIFactory4 *factory = nullptr;
	check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
	check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_dev)), "D3D12CreateDevice");
	D3D12_COMMAND_QUEUE_DESC qd = {};
	check(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue)), "queue");
	check(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc)), "allocator");
	check(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, IID_PPV_ARGS(&g_cl)), "list");
	check(g_cl->Close(), "Close");
	check(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)), "fence");
	g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	g_back = make(D3D12_HEAP_TYPE_READBACK, OUT_PITCH * OH, 1, DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_STATE_COPY_DEST);

	WNDCLASSW wc = {};
	wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"AincradDLSS FSR test";
	RegisterClassW(&wc);
	const HWND wnd = CreateWindowExW(WS_EX_NOACTIVATE, wc.lpszClassName, L"FSR frame generation test", WS_POPUP, 40, 40, OW, OH, nullptr, nullptr, wc.hInstance, nullptr);
	ShowWindow(wnd, SW_SHOWNOACTIVATE);

	double real = 0, real2 = 0;
	const double plain = run(factory, wnd, 1, false, true, real);
	const double hud = run(factory, wnd, 1, true, false, real2);
	double unused = 0;
	const double flipped = run(factory, wnd, -1, false, false, unused);
	// The generated frame has to match the in-between image better than the game's frame, and flipping the
	// motion vectors must not do better
	const bool ok = plain > real + 3 && hud > real2 + 3 && plain >= flipped;
	printf("RESULT: in-between image %.1f dB (against the newest frame %.1f), with HUD-less image %.1f dB, motion flipped %.1f dB -> %s\n", plain, real, hud, flipped, ok ? "PASS" : "CHECK");
	DestroyWindow(wnd);
	return ok ? 0 : 8;
}
