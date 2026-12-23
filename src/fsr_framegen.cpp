#include "fsr_framegen.hpp"
#include "ffx_runtime.hpp"
#include <algorithm>
#include <cfloat>

#include "../third_party/ffx/framegeneration/include/ffx_framegeneration.h"
#include "../third_party/ffx/framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"

namespace adlss
{
	// AMD's API may keep pointers to the creation structs, so they live as long as the context.
	struct fsr_framegen::context
	{
		ffxContext handle = nullptr;
		ffxCreateContextDescFrameGeneration desc = {};
		ffxCreateContextDescFrameGenerationVersion api_version = {};
		ffxCreateBackendDX12Desc backend = {};
		uint2 size;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		bool hdr = false;
		fsr_framegen *owner = nullptr;
	};

	// Our own command lists for AMD's prepare pass, run on the game's queue just before Present
	struct fsr_framegen::recorder
	{
		static constexpr int k_ring = 4;
		ID3D12CommandAllocator *allocators[k_ring] = {};
		UINT64 used_until[k_ring] = {};
		ID3D12GraphicsCommandList *list = nullptr;
		ID3D12Fence *fence = nullptr;
		HANDLE event = nullptr;
		UINT64 value = 0;
		int at = 0;

		bool create(ID3D12Device *device)
		{
			for (auto &a : allocators)
				if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
					return false;
			event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			return event != nullptr && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
				SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0], nullptr, IID_PPV_ARGS(&list))) &&
				SUCCEEDED(list->Close());
		}

		// Doesn't wait forever: a lost device never signals
		bool wait(UINT64 v)
		{
			if (fence == nullptr || fence->GetCompletedValue() >= v)
				return true;
			return SUCCEEDED(fence->SetEventOnCompletion(v, event)) && WaitForSingleObject(event, 2000) == WAIT_OBJECT_0;
		}

		ID3D12GraphicsCommandList *begin()
		{
			at = (at + 1) % k_ring;
			if (!wait(used_until[at]) || FAILED(allocators[at]->Reset()) || FAILED(list->Reset(allocators[at], nullptr)))
				return nullptr;
			return list;
		}

		bool submit(ID3D12CommandQueue *queue)
		{
			if (FAILED(list->Close()))
				return false;
			ID3D12CommandList *const lists[] = { list };
			queue->ExecuteCommandLists(1, lists);
			used_until[at] = ++value;
			return SUCCEEDED(queue->Signal(fence, value));
		}

		~recorder()
		{
			wait(value);
			if (list) list->Release();
			for (auto a : allocators)
				if (a) a->Release();
			if (fence) fence->Release();
			if (event) CloseHandle(event);
		}
	};

	fsr_framegen::fsr_framegen() = default;
	fsr_framegen::~fsr_framegen() { release_swapchain(); }

	bool fsr_framegen::available(const std::wstring &dir, std::string &error)
	{
		if (GetFileAttributesW((dir + L"fsr\\amd_fidelityfx_framegeneration_dx12.dll").c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			error = "fsr\\amd_fidelityfx_framegeneration_dx12.dll is missing next to the game's exe";
			return false;
		}
		return ffx_load(dir, error);
	}

	void fsr_framegen::fail(const std::string &why)
	{
		_problem = why;
		logf("FSR frame generation: %s", why.c_str());
		if (++_failures == 3)
		{
			_gave_up = true;
			logf("FSR frame generation failed 3 times in a row, giving up on it");
		}
	}

	HRESULT fsr_framegen::created(uint32_t r, IDXGISwapChain4 *sc, ID3D12CommandQueue *queue, IDXGISwapChain4 **out)
	{
		if (r != FFX_API_RETURN_OK || sc == nullptr)
		{
			_sc_context = nullptr;
			_gave_up = true;
			_problem = std::string("AMD's swap chain could not be created (") + ffx_result_name(r) + ")";
			logf("FSR frame generation: %s", _problem.c_str());
			return E_FAIL;
		}
		_swapchain = sc;
		_queue = queue;
		_queue->AddRef();
		_enabled = false;
		_failures = 0;
		_gave_up = FAILED(queue->GetDevice(IID_PPV_ARGS(&_device)));
		logf("FSR frame generation: swap chain created through AMD's proxy (%s)", ffx_display_name(ffx_context_version(&_sc_context)).c_str());
		*out = sc;
		return S_OK;
	}

	HRESULT fsr_framegen::create_swapchain(IDXGIFactory *factory, ID3D12CommandQueue *queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc,
		const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen, IDXGISwapChain4 **out)
	{
		release_swapchain();   // one swap chain per window
		DXGI_SWAP_CHAIN_DESC1 d = *desc;
		DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs = fullscreen ? *fullscreen : DXGI_SWAP_CHAIN_FULLSCREEN_DESC{};
		IDXGISwapChain4 *sc = nullptr;
		ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version = {};
		version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
		version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
		ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 c = {};
		c.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
		c.header.pNext = &version.header;
		c.swapchain = &sc;
		c.hwnd = hwnd;
		c.desc = &d;
		c.fullscreenDesc = fullscreen ? &fs : nullptr;
		c.dxgiFactory = factory;
		c.gameQueue = queue;
		const ffxReturnCode_t r = g_ffx.create(&_sc_context, &c.header, nullptr);
		return created(r, sc, queue, out);
	}

	HRESULT fsr_framegen::create_swapchain(IDXGIFactory *factory, ID3D12CommandQueue *queue, const DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain4 **out)
	{
		release_swapchain();
		DXGI_SWAP_CHAIN_DESC d = *desc;
		IDXGISwapChain4 *sc = nullptr;
		ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version = {};
		version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
		version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
		ffxCreateContextDescFrameGenerationSwapChainNewDX12 c = {};
		c.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12;
		c.header.pNext = &version.header;
		c.swapchain = &sc;
		c.desc = &d;
		c.dxgiFactory = factory;
		c.gameQueue = queue;
		const ffxReturnCode_t r = g_ffx.create(&_sc_context, &c.header, nullptr);
		return created(r, sc, queue, out);
	}

	struct generate_user { ffxContext *handle; fsr_framegen *owner; };
	static generate_user s_user;   // one swap chain at a time

	// Called by AMD's swap chain inside Present, on the thread that presents
	static ffxReturnCode_t generate(ffxDispatchDescFrameGeneration *params, void *user)
	{
		const generate_user &u = *static_cast<generate_user *>(user);
		if (u.handle == nullptr)
			return FFX_API_RETURN_ERROR;
		const ffxReturnCode_t r = g_ffx.dispatch(u.handle, &params->header);
		if (r != FFX_API_RETURN_OK)
		{
			if (log_gate("fsr_fg_generate", 5, 600))
				logf("FSR frame generation: generating a frame failed (%s)", ffx_result_name(r));
		}
		else if (u.owner->on_generated != nullptr)
			u.owner->on_generated(static_cast<ID3D12GraphicsCommandList *>(params->commandList), static_cast<ID3D12Resource *>(params->outputs[0].resource));
		return r;
	}

	bool fsr_framegen::ensure_context(bool hdr, bool debug)
	{
		DXGI_SWAP_CHAIN_DESC1 d = {};
		if (FAILED(_swapchain->GetDesc1(&d)) || d.Width == 0 || d.Height == 0)
			return false;
		const uint2 size = { d.Width, d.Height };
		if (_context != nullptr && _context->size == size && _context->format == d.Format && _context->hdr == hdr)
			return true;
		release_context();

		if (_recorder == nullptr)
		{
			_recorder = std::make_unique<recorder>();
			if (!_recorder->create(_device))
			{
				_recorder.reset();
				fail("could not create its command lists");
				return false;
			}
		}

		auto c = std::make_unique<context>();
		c->size = size;
		c->format = d.Format;
		c->hdr = hdr;
		c->desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
		c->desc.header.pNext = &c->api_version.header;
		c->desc.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE |
			(hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0) | (debug ? FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING : 0);
		c->desc.displaySize = { size.x, size.y };
		c->desc.maxRenderSize = { size.x, size.y };   // any render scale up to 100% fits
		c->desc.backBufferFormat = ffxApiGetSurfaceFormatDX12(d.Format);
		c->api_version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
		c->api_version.header.pNext = &c->backend.header;
		c->api_version.version = FFX_FRAMEGENERATION_VERSION;
		c->backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
		c->backend.device = _device;
		const ffxReturnCode_t r = g_ffx.create(&c->handle, &c->desc.header, nullptr);
		if (r != FFX_API_RETURN_OK || c->handle == nullptr)
		{
			fail(std::string("could not start (") + ffx_result_name(r) + ")");
			return false;
		}
		const std::string name = ffx_context_version(&c->handle);
		_version = name.empty() ? "FSR" : ffx_display_name(name);
		logf("FSR frame generation: %s started, screen %ux%u format %d%s", _version.c_str(), size.x, size.y, int(d.Format), hdr ? " HDR" : "");
		_context = std::move(c);
		s_user = { &_context->handle, this };
		_enabled = false;
		return true;
	}

	// Once per presented frame while frame generation runs, and once to turn it off
	bool fsr_framegen::configure(bool enabled, const fsr_fg_frame *f)
	{
		ffxConfigureDescFrameGeneration d = {};
		d.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
		d.swapChain = _swapchain;
		d.frameGenerationCallback = &generate;
		d.frameGenerationCallbackUserContext = &s_user;
		d.frameGenerationEnabled = enabled;
		// Generated on the game's own queue: the HUD-less copy and depth/motion textures can be reused next frame
		d.allowAsyncWorkloads = false;
		if (f != nullptr)
		{
			if (f->hudless != nullptr)
				d.HUDLessColor = ffxApiGetResourceDX12(f->hudless, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
			// The scene may fill only part of the screen (a 16:9 cutscene on an ultrawide): centred
			const uint32_t w = std::min(f->output.x, _context->size.x), h = std::min(f->output.y, _context->size.y);
			d.generationRect = { int32_t((_context->size.x - w) / 2), int32_t((_context->size.y - h) / 2), int32_t(w), int32_t(h) };
		}
		d.frameID = ++_frame_id;   // has to go up by exactly 1 each time
		const ffxReturnCode_t r = g_ffx.configure(&_context->handle, &d.header);
		if (r == FFX_API_RETURN_OK)
			return true;
		fail(std::string("configuring it failed (") + ffx_result_name(r) + ")");
		return false;
	}

	bool fsr_framegen::prepare(const fsr_fg_frame &f, bool reset)
	{
		ID3D12GraphicsCommandList *const cl = _recorder->begin();
		if (cl == nullptr)
		{
			fail("its command list could not be reset");
			return false;
		}
		ffxDispatchDescFrameGenerationPrepareV2 d = {};
		d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
		d.frameID = _frame_id;
		d.commandList = cl;
		d.renderSize = { f.render.x, f.render.y };
		d.jitterOffset = { f.jitter.x, f.jitter.y };
		d.motionVectorScale = { f.mv_scale.x, f.mv_scale.y };
		d.frameTimeDelta = _frame_ms;
		d.reset = reset;
		// Reversed, infinite depth: same convention as FSR upscaling (fsr.cpp)
		d.cameraNear = FLT_MAX;
		d.cameraFar = f.near_plane;
		d.cameraFovAngleVertical = f.fov_y;
		d.viewSpaceToMetersFactor = 0.01f;
		d.depth = ffxApiGetResourceDX12(f.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		d.motionVectors = ffxApiGetResourceDX12(f.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		for (int i = 0; i < 3; ++i)
		{
			d.cameraPosition[i] = f.position[i];
			d.cameraUp[i] = f.up[i];
			d.cameraRight[i] = f.right[i];
			d.cameraForward[i] = f.forward[i];
		}
		const ffxReturnCode_t r = g_ffx.dispatch(&_context->handle, &d.header);
		const bool submitted = _recorder->submit(_queue);
		if (r == FFX_API_RETURN_OK && submitted)
			return true;
		fail(std::string("preparing a frame failed (") + (r != FFX_API_RETURN_OK ? ffx_result_name(r) : "command list") + ")");
		return false;
	}

	bool fsr_framegen::before_present(const fsr_fg_frame *f, bool hdr, bool debug)
	{
		if (_swapchain == nullptr || _device == nullptr)
			return false;
		LARGE_INTEGER now, frequency;
		QueryPerformanceCounter(&now);
		QueryPerformanceFrequency(&frequency);
		if (_last_present.QuadPart != 0)
			_frame_ms = float(std::clamp(double(now.QuadPart - _last_present.QuadPart) * 1000.0 / double(frequency.QuadPart), 1.0, 200.0));
		_last_present = now;

		if (f != nullptr && !_gave_up && f->depth != nullptr && f->motion != nullptr && ensure_context(hdr, debug))
		{
			const bool first = !_enabled;
			if (configure(true, f))
			{
				_enabled = true;
				if (prepare(*f, f->reset || first))
				{
					_failures = 0;
					return true;
				}
			}
		}
		// Turning it off waits for AMD's frames in flight, so only when it was on
		if (_enabled && _context != nullptr)
		{
			configure(false, nullptr);
			_enabled = false;
		}
		return false;
	}

	void fsr_framegen::release_context()
	{
		if (_context == nullptr)
			return;
		if (_enabled)
			configure(false, nullptr);   // waits until AMD's swap chain is done with the context
		_enabled = false;
		if (_recorder != nullptr)
			_recorder->wait(_recorder->value);
		g_ffx.destroy(&_context->handle, nullptr);
		_context.reset();
		s_user = {};
	}

	void fsr_framegen::release_swapchain()
	{
		release_context();
		_recorder.reset();
		// Only drops the context's own reference: the swap chain goes away when the game releases it
		if (_sc_context != nullptr)
			g_ffx.destroy(&_sc_context, nullptr);
		_sc_context = nullptr;
		_swapchain = nullptr;
		if (_queue != nullptr)
			_queue->Release();
		_queue = nullptr;
		if (_device != nullptr)
			_device->Release();
		_device = nullptr;
		_last_present = {};
	}
}
