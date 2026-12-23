// A swap chain of our own that stands between the game and the real one, so the real one can be replaced
// while the game runs. Frame generation needs that: DLSS and FSR each bring their own swap chain, and a
// window can have only one at a time. The game (and ReShade) draw into our buffers, which never change;
// each Present copies the finished one into whichever swap chain is in place at that moment.
#pragma once
#include "common.hpp"
#include <dxgi1_6.h>
#include <functional>
#include <vector>

namespace adlss
{
	class swap_proxy final : public IDXGISwapChain4
	{
	public:
		// What a replacement has to be created with (the current size and format)
		struct creation
		{
			HWND hwnd = nullptr;
			DXGI_SWAP_CHAIN_DESC1 desc = {};
		};
		struct callbacks
		{
			std::function<void(swap_proxy *)> tick;    // start of every presented frame: the place to call replace()
			std::function<void()> before, after;       // around the real Present
			std::function<void()> let_go;              // the real swap chain is about to be released for good
		};

		// Takes over the caller's reference to `inner`. Null (and `inner` untouched) if it can't be used here.
		static swap_proxy *create(IDXGISwapChain4 *inner, ID3D12CommandQueue *queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 &desc, callbacks cb);

		// Replaces the real swap chain. `let_go` runs after the GPU has finished and before the old one is
		// released, `make` creates the new one, `fallback` is tried if that fails. Returns false if nothing
		// was changed or the fallback is in place; `error` says why. Only from `tick`.
		using make_fn = std::function<HRESULT(const creation &, IDXGISwapChain4 **)>;
		bool replace(const std::function<void()> &let_go, const make_fn &make, const make_fn &fallback, std::string &error);

		IDXGISwapChain4 *inner() const { return _inner; }

		// IUnknown
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override;
		ULONG STDMETHODCALLTYPE AddRef() override;
		ULONG STDMETHODCALLTYPE Release() override;
		// IDXGIObject
		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void *data) override;
		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown *object) override;
		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT *size, void *data) override;
		HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **parent) override;
		// IDXGIDeviceSubObject
		HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **device) override;
		// IDXGISwapChain
		HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override;
		HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID riid, void **surface) override;
		HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput *target) override;
		HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *fullscreen, IDXGIOutput **target) override;
		HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *desc) override;
		HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override;
		HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *params) override;
		HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **output) override;
		HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) override;
		HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *count) override;
		// IDXGISwapChain1
		HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *desc) override;
		HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *desc) override;
		HRESULT STDMETHODCALLTYPE GetHwnd(HWND *hwnd) override;
		HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void **window) override;
		HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *params) override;
		BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override;
		HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **output) override;
		HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *color) override;
		HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *color) override;
		HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override;
		HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *rotation) override;
		// IDXGISwapChain2
		HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override;
		HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *width, UINT *height) override;
		HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override;
		HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *latency) override;
		HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override;
		HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *matrix) override;
		HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *matrix) override;
		// IDXGISwapChain3
		UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override;
		HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE space, UINT *support) override;
		HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE space) override;
		HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT *nodes, IUnknown *const *queues) override;
		// IDXGISwapChain4
		HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void *data) override;

	private:
		static constexpr int k_ring = 8;

		swap_proxy() = default;
		~swap_proxy();
		bool start();
		bool make_buffers();
		void drop_buffers();
		bool copy_to_inner();
		bool wait_idle(DWORD ms);
		HRESULT present(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *params);

		std::atomic<ULONG> _refs{ 1 };
		IDXGISwapChain4 *_inner = nullptr;
		ID3D12CommandQueue *_queue = nullptr;
		ID3D12Device *_device = nullptr;
		creation _creation;
		callbacks _cb;

		std::vector<ID3D12Resource *> _buffers;   // what the game draws into
		UINT _index = 0;

		// Our copies, on the game's queue
		ID3D12CommandAllocator *_allocators[k_ring] = {};
		UINT64 _used_until[k_ring] = {};
		ID3D12GraphicsCommandList *_list = nullptr;
		ID3D12Fence *_fence = nullptr;
		HANDLE _event = nullptr;
		UINT64 _value = 0;
		int _at = 0;

		// Set by the game or ReShade, given to every replacement
		bool _has_space = false, _has_hdr = false;
		DXGI_COLOR_SPACE_TYPE _space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		DXGI_HDR_METADATA_HDR10 _hdr = {};
	};
}
