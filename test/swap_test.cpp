// Checks replacing the real swap chain while running (src/swap_proxy.cpp) without the game: a window with its
// own message thread is presented to from another thread, as in the game, while the swap chain behind it changes
// between AMD's frame generation and a normal one. Generated frames have to show what was drawn.
// Usage: swap_test.exe <folder that contains fsr\amd_fidelityfx_loader_dx12.dll>
#include "../src/fsr_framegen.hpp"
#include "../src/swap_proxy.hpp"
#include <cstdarg>
#include <cmath>
#include <thread>

namespace adlss
{
	void logf(const char *fmt, ...) { va_list a; va_start(a, fmt); printf("  "); vprintf(fmt, a); printf("\n"); va_end(a); }
	bool log_gate(const char *, uint32_t, uint32_t) { static int n = 0; return ++n < 60; }
}
using namespace adlss;

static const UINT W = 960, H = 540, RW = 640, RH = 360;
static ID3D12Resource *g_back;
static int g_generated;

static void check(HRESULT hr, const char *what) { if (FAILED(hr)) { printf("FAILED: %s 0x%08lX\n", what, static_cast<unsigned long>(hr)); exit(2); } }
static void barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
	D3D12_RESOURCE_BARRIER x = {};
	x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
	cl->ResourceBarrier(1, &x);
}

// Copies the middle row of pixels
static void on_generated(ID3D12GraphicsCommandList *cl, ID3D12Resource *image)
{
	++g_generated;
	barrier(cl, image, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
	D3D12_TEXTURE_COPY_LOCATION d = {}, s = {};
	s.pResource = image; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	d.pResource = g_back; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	d.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 256, 1, 1, 1024 };
	const D3D12_BOX box = { W / 2 - 128, H / 2, 0, W / 2 + 128, H / 2 + 1, 1 };
	cl->CopyTextureRegion(&d, 0, 0, 0, &s, &box);
	barrier(cl, image, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

int wmain(int argc, wchar_t **argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc < 2) { printf("usage: swap_test <folder with the fsr folder in it>\n"); return 1; }
	std::wstring dir = argv[1];
	if (dir.back() != L'\\') dir += L'\\';
	std::string error;
	if (!fsr_framegen::available(dir, error)) { printf("FAILED: %s\n", error.c_str()); return 3; }

	IDXGIFactory4 *factory = nullptr;
	ID3D12Device *dev = nullptr;
	ID3D12CommandQueue *queue = nullptr;
	ID3D12CommandAllocator *alloc = nullptr;
	ID3D12GraphicsCommandList *cl = nullptr;
	ID3D12Fence *fence = nullptr;
	ID3D12DescriptorHeap *heap = nullptr;
	check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
	check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
	const D3D12_COMMAND_QUEUE_DESC qd = {};
	check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
	check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "allocator");
	check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl)), "list");
	check(cl->Close(), "Close");
	check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
	D3D12_DESCRIPTOR_HEAP_DESC hd = {};
	hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
	check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "heap");
	const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

	const auto texture = [&](UINT w, UINT h, DXGI_FORMAT f, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
		D3D12_HEAP_PROPERTIES hp = {}; hp.Type = type;
		D3D12_RESOURCE_DESC d = {};
		const bool buffer = f == DXGI_FORMAT_UNKNOWN;
		d.Dimension = buffer ? D3D12_RESOURCE_DIMENSION_BUFFER : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1; d.Format = f; d.SampleDesc.Count = 1;
		d.Layout = buffer ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
		ID3D12Resource *r = nullptr;
		check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource");
		return r;
	};
	g_back = texture(1024, 1, DXGI_FORMAT_UNKNOWN, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	ID3D12Resource *const motion = texture(RW, RH, DXGI_FORMAT_R16G16_FLOAT, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	ID3D12Resource *const depth = texture(RW, RH, DXGI_FORMAT_R32_FLOAT, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

	// The window lives on its own thread, like the game's
	HWND wnd = nullptr;
	const HANDLE made = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	std::thread window([&] {
		WNDCLASSW wc = {};
		wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"AincradDLSS swap test";
		RegisterClassW(&wc);
		wnd = CreateWindowExW(WS_EX_NOACTIVATE, wc.lpszClassName, L"Swap chain test", WS_POPUP, 40, 40, W, H, nullptr, nullptr, wc.hInstance, nullptr);
		ShowWindow(wnd, SW_SHOWNOACTIVATE);
		SetEvent(made);
		MSG msg;
		while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
	});
	WaitForSingleObject(made, INFINITE);

	fsr_framegen fg;
	fg.on_generated = &on_generated;
	bool is_fsr = false, want_fsr = false, on = false;
	int switches = 0;
	const auto make_plain = [&](const swap_proxy::creation &c, IDXGISwapChain4 **out) {
		IDXGISwapChain1 *sc = nullptr;
		HRESULT hr = factory->CreateSwapChainForHwnd(queue, c.hwnd, &c.desc, nullptr, nullptr, &sc);
		if (SUCCEEDED(hr)) { hr = sc->QueryInterface(IID_PPV_ARGS(out)); sc->Release(); }
		return hr;
	};
	const auto make_fsr = [&](const swap_proxy::creation &c, IDXGISwapChain4 **out) { return fg.create_swapchain(factory, queue, c.hwnd, &c.desc, nullptr, out); };

	swap_proxy::callbacks cb;
	cb.tick = [&](swap_proxy *p) {
		if (want_fsr == is_fsr)
			return;
		std::string err;
		const ULONGLONG t0 = GetTickCount64();
		const bool ok = want_fsr ? p->replace([] {}, make_fsr, make_plain, err) : p->replace([&] { fg.release_swapchain(); }, make_plain, make_plain, err);
		if (!ok) { printf("FAILED: switching to %s: %s\n", want_fsr ? "FSR" : "normal", err.c_str()); exit(4); }
		is_fsr = want_fsr;
		++switches;
		printf("  switched to %s in %llu ms\n", is_fsr ? "FSR" : "normal", static_cast<unsigned long long>(GetTickCount64() - t0));
	};
	cb.before = [&] {
		on = false;
		if (!is_fsr)
			return;
		fsr_fg_frame f;
		f.depth = depth; f.motion = motion;
		f.render = { RW, RH }; f.output = { W, H };
		f.mv_scale = { -float(RW), -float(RH) };
		f.forward[0] = 1; f.right[1] = 1; f.up[2] = 1;
		on = fg.before_present(&f, false, false);
		if (!on) { printf("FAILED: %s\n", fg.problem().c_str()); exit(5); }
	};
	cb.let_go = [&] { fg.release_swapchain(); };

	DXGI_SWAP_CHAIN_DESC1 d = {};
	d.Width = W; d.Height = H; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
	d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	IDXGISwapChain4 *first = nullptr;
	check(make_plain({ wnd, d }, &first), "first swap chain");
	swap_proxy *const sc = swap_proxy::create(first, queue, wnd, d, cb);
	if (sc == nullptr) { printf("FAILED: the stand-in could not be made\n"); return 6; }

	UINT64 value = 0;
	int wrong = 0, compared = 0;
	for (int n = 0; n < 240; ++n)
	{
		want_fsr = (n / 30) % 2 == 1;   // changes every 30 frames
		if (n == 135)                    // and the window is resized once while FSR is in place
		{
			fg.release_context();
			check(sc->ResizeBuffers(0, W, H, DXGI_FORMAT_UNKNOWN, 0), "ResizeBuffers");
		}
		const float shade = float(40 + (n / 30) * 20) / 255.0f;   // one colour for the whole stretch
		check(alloc->Reset(), "allocator reset");
		check(cl->Reset(alloc, nullptr), "list reset");
		ID3D12Resource *bb = nullptr;
		check(sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)), "GetBuffer");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
		dev->CreateRenderTargetView(bb, nullptr, rtv);
		barrier(cl, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
		const float c[4] = { shade, shade, shade, 1 };
		cl->ClearRenderTargetView(rtv, c, 0, nullptr);
		barrier(cl, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
		bb->Release();
		check(cl->Close(), "Close");
		ID3D12CommandList *const l[] = { cl };
		queue->ExecuteCommandLists(1, l);
		const int before = g_generated;
		check(sc->Present(0, 0), "Present");
		queue->Signal(fence, ++value);
		fence->SetEventOnCompletion(value, event);
		if (WaitForSingleObject(event, 10000) != WAIT_OBJECT_0) { printf("FAILED: the GPU didn't finish\n"); return 7; }
		check(dev->GetDeviceRemovedReason(), "device removed");
		if ((g_generated != before) != on) { printf("FAILED: frame %d %s generated\n", n, on ? "wasn't" : "was"); return 8; }
		if (on && n % 30 >= 10)
		{
			const uint8_t *p = nullptr;
			g_back->Map(0, nullptr, reinterpret_cast<void **>(const_cast<uint8_t **>(&p)));
			++compared;
			for (int x = 0; x < 256; ++x)
				if (std::abs(int(p[x * 4]) - int(shade * 255.0f + 0.5f)) > 2) { ++wrong; break; }
			g_back->Unmap(0, nullptr);
		}
	}
	const ULONG left = sc->Release();
	PostMessageW(wnd, WM_QUIT, 0, 0);
	window.join();
	const bool ok = left == 0 && wrong == 0 && compared > 50 && switches == 7;
	printf("RESULT: %d switches, %d frames generated, %d compared, %d wrong, %lu references left -> %s\n", switches, g_generated, compared, wrong, left, ok ? "PASS" : "FAIL");
	return ok ? 0 : 9;
}
