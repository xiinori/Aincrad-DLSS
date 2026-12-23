// Checks the FSR path (src/fsr.cpp) without the game: renders a detailed test pattern the way Unreal would
// (low resolution, sub-pixel jitter, motion vectors), upscales it with FSR and compares the result with the
// pattern at full resolution. Wrong jitter or motion vector signs show up as a clearly lower score.
// Usage: fsr_test.exe <folder that contains fsr\amd_fidelityfx_loader_dx12.dll> [warp]
#include "../src/fsr.hpp"
#include <cmath>
#include <cstdarg>
#include <cstring>

namespace adlss
{
	void logf(const char *fmt, ...) { va_list a; va_start(a, fmt); printf("  "); vprintf(fmt, a); printf("\n"); va_end(a); }
	bool log_gate(const char *, uint32_t, uint32_t) { static int n = 0; return ++n < 60; }
}
using namespace adlss;

static const uint32_t RW = 640, RH = 360, OW = 960, OH = 540;   // Quality, 1.5x
static const int FRAMES = 48;

static ID3D12Device *g_dev;
static ID3D12CommandQueue *g_queue;
static ID3D12CommandAllocator *g_alloc;
static ID3D12GraphicsCommandList *g_cl;
static ID3D12Fence *g_fence;
static HANDLE g_event;
static UINT64 g_value;

static void check(HRESULT hr, const char *what) { if (FAILED(hr)) { printf("FAILED: %s 0x%08lX\n", what, static_cast<unsigned long>(hr)); exit(2); } }

static void submit()
{
	check(g_cl->Close(), "Close");
	ID3D12CommandList *l[] = { g_cl };
	g_queue->ExecuteCommandLists(1, l);
	g_queue->Signal(g_fence, ++g_value);
	g_fence->SetEventOnCompletion(g_value, g_event);
	WaitForSingleObject(g_event, INFINITE);
	check(g_dev->GetDeviceRemovedReason(), "device removed");
	g_alloc->Reset();
	g_cl->Reset(g_alloc, nullptr);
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

static void barrier(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
	D3D12_RESOURCE_BARRIER x = {};
	x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
	g_cl->ResourceBarrier(1, &x);
}

static uint16_t half(float f)
{
	uint32_t x; memcpy(&x, &f, 4);
	const uint32_t s = (x >> 16) & 0x8000; const int e = int((x >> 23) & 255) - 112;
	if (e <= 0) return uint16_t(s);
	return uint16_t(s | (uint32_t(e) << 10) | ((x >> 13) & 1023));
}
static float unhalf(uint16_t h)
{
	const int e = (h >> 10) & 31; const float m = float(h & 1023) / 1024.0f;
	const float v = e == 0 ? std::ldexp(m, -14) : std::ldexp(1.0f + m, e - 15);
	return h & 0x8000 ? -v : v;
}

// The scene, in output pixels: lines, rings and a slow gradient
static float scene(float x, float y)
{
	const float dx = x - 480, dy = y - 270, r = std::sqrt(dx * dx + dy * dy);
	float v = 0.45f + 0.18f * std::sin(x * 0.9f + y * 0.35f) + 0.15f * std::sin(r * 0.8f) + 0.12f * std::sin(x * 0.05f) * std::sin(y * 0.07f);
	return v < 0.02f ? 0.02f : v;
}

struct upload_image
{
	ID3D12Resource *tex, *up; uint32_t pixel; UINT64 pitch; uint8_t *data;
	upload_image(DXGI_FORMAT f, uint32_t bytes) : pixel(bytes)
	{
		tex = make(D3D12_HEAP_TYPE_DEFAULT, RW, RH, f, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		pitch = (RW * bytes + 255) & ~255u;
		up = make(D3D12_HEAP_TYPE_UPLOAD, pitch * RH, 1, DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_STATE_GENERIC_READ);
		up->Map(0, nullptr, reinterpret_cast<void **>(&data));
		format = f;
	}
	DXGI_FORMAT format;
	void copy()
	{
		barrier(tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
		D3D12_TEXTURE_COPY_LOCATION d = {}, s = {};
		d.pResource = tex; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		s.pResource = up; s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		s.PlacedFootprint.Footprint = { format, RW, RH, 1, UINT(pitch) };
		g_cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
		barrier(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}
};

static float halton(int i, int b) { float f = 1, r = 0; while (i > 0) { f /= b; r += f * float(i % b); i /= b; } return r; }

// Returns PSNR against the full-resolution scene (dB, higher is better)
static double run(const std::wstring &dir, bool fsr3, float jitter_sign, float mv_sign, float pan, bool reactive, std::string *version = nullptr)
{
	fsr_upscaler fsr;
	if (!fsr.ensure_loaded(g_dev, dir)) { printf("FAILED: %s\n", fsr.problem().c_str()); exit(3); }
	static upload_image color(DXGI_FORMAT_R16G16B16A16_FLOAT, 8), motion(DXGI_FORMAT_R16G16_FLOAT, 4), depth(DXGI_FORMAT_R32_FLOAT, 4), mask(DXGI_FORMAT_R8_UNORM, 1);
	static ID3D12Resource *out = make(D3D12_HEAP_TYPE_DEFAULT, OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	const UINT64 out_pitch = (OW * 8 + 255) & ~255u;
	static ID3D12Resource *back = make(D3D12_HEAP_TYPE_READBACK, out_pitch * OH, 1, DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_STATE_COPY_DEST);
	const float scale = float(OW) / float(RW);
	for (int n = 0; n < FRAMES; ++n)
	{
		// As in Unreal and AMD's docs: jitter (jx, jy) moves the picture jx pixels right and jy down.
		// The scene pans `pan` render pixels to the right per frame.
		const float jx = halton(n % 18 + 1, 2) - 0.5f, jy = halton(n % 18 + 1, 3) - 0.5f, off = pan * float(n) * scale;
		for (uint32_t y = 0; y < RH; ++y)
			for (uint32_t x = 0; x < RW; ++x)
			{
				const float v = scene((float(x) + 0.5f - jx) * scale - off, (float(y) + 0.5f - jy) * scale);
				uint16_t *c = reinterpret_cast<uint16_t *>(color.data + y * color.pitch) + x * 4;
				c[0] = c[1] = c[2] = half(v); c[3] = half(1);
				uint16_t *m = reinterpret_cast<uint16_t *>(motion.data + y * motion.pitch) + x * 2;
				m[0] = half(pan / float(RW)); m[1] = 0;   // current minus previous, as Unreal stores it
				reinterpret_cast<float *>(depth.data + y * depth.pitch)[x] = 0.01f;
				mask.data[y * mask.pitch + x] = 0;
			}
		color.copy(); motion.copy(); depth.copy(); mask.copy();
		fsr_frame f;
		f.cl = g_cl; f.color = color.tex; f.motion = motion.tex; f.depth = depth.tex; f.output = out; f.reactive = reactive ? mask.tex : nullptr;
		f.render = { RW, RH }; f.upscaled = { OW, OH };
		f.jitter = { jx * jitter_sign, jy * jitter_sign };
		f.mv_scale = { -float(RW) * mv_sign, -float(RH) * mv_sign };
		f.reset = n == 0;
		if (!fsr.evaluate(f, fsr3, true, true)) { printf("FAILED: %s\n", fsr.problem().c_str()); exit(4); }
		if (n == FRAMES - 1)
		{
			barrier(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
			D3D12_TEXTURE_COPY_LOCATION d = {}, s = {};
			s.pResource = out; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			d.pResource = back; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			d.PlacedFootprint.Footprint = { DXGI_FORMAT_R16G16B16A16_FLOAT, OW, OH, 1, UINT(out_pitch) };
			g_cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
			barrier(out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		}
		submit();
		fsr.on_present();
	}
	if (version) *version = fsr.version();
	const uint8_t *p = nullptr;
	back->Map(0, nullptr, reinterpret_cast<void **>(const_cast<uint8_t **>(&p)));
	double e = 0; int cnt = 0;
	const float off = pan * float(FRAMES - 1) * scale;
	for (uint32_t y = 32; y < OH - 32; ++y)
		for (uint32_t x = 160; x < OW - 32; ++x, ++cnt)
		{
			const float v = unhalf(reinterpret_cast<const uint16_t *>(p + y * out_pitch)[x * 4]);
			const double d = v - scene(float(x) + 0.5f - off, float(y) + 0.5f);
			e += d * d;
		}
	back->Unmap(0, nullptr);
	return -10 * std::log10(e / cnt + 1e-12);
}

int wmain(int argc, wchar_t **argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc < 2) { printf("usage: fsr_test <folder with the fsr folder in it> [warp]\n"); return 1; }
	std::wstring dir = argv[1];
	if (dir.back() != L'\\') dir += L'\\';
	IDXGIFactory4 *factory = nullptr;
	check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
	IDXGIAdapter *adapter = nullptr;
	if (argc > 2) check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
	check(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_dev)), "D3D12CreateDevice");
	D3D12_COMMAND_QUEUE_DESC qd = {};
	check(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue)), "queue");
	check(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc)), "allocator");
	check(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, IID_PPV_ARGS(&g_cl)), "list");
	check(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)), "fence");
	g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

	bool good = true;
	for (int v = 0; v < 2; ++v)
	{
		const bool fsr3 = v == 1;
		std::string name;
		printf("== %s ==\n", fsr3 ? "FSR 3.1 forced" : "newest FSR for this card");
		const double still = run(dir, fsr3, 1, 1, 0, false, &name), still_bad = run(dir, fsr3, -1, 1, 0, false);
		const double pan = run(dir, fsr3, 1, 1, 1.25f, true), pan_bad = run(dir, fsr3, 1, -1, 1.25f, true);
		const bool ok = still > still_bad + 1 && pan > pan_bad + 1;
		good = good && ok;
		printf("RESULT %s: still %.1f dB (jitter flipped %.1f), panning %.1f dB (motion flipped %.1f) -> %s\n", name.c_str(), still, still_bad, pan, pan_bad, ok ? "PASS" : "CHECK");
	}
	printf(good ? "ALL PASS\n" : "SOMETHING TO CHECK\n");
	return good ? 0 : 5;
}
