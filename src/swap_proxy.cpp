#include "swap_proxy.hpp"

namespace adlss
{
	template <typename T> static void drop(T *&p) { if (p) { p->Release(); p = nullptr; } }

	swap_proxy *swap_proxy::create(IDXGISwapChain4 *inner, ID3D12CommandQueue *queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 &desc, callbacks cb)
	{
		// The game would hold on to the waitable object of one particular swap chain
		if (inner == nullptr || queue == nullptr || hwnd == nullptr || (desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0)
			return nullptr;
		swap_proxy *const p = new swap_proxy;
		p->_inner = inner;
		p->_queue = queue;
		queue->AddRef();
		p->_creation.hwnd = hwnd;
		p->_creation.desc = desc;
		if (!p->start() || !p->make_buffers())
		{
			p->_inner = nullptr;   // stays the caller's
			p->Release();
			return nullptr;
		}
		p->_cb = std::move(cb);
		return p;
	}

	swap_proxy::~swap_proxy()
	{
		wait_idle(2000);
		if (_inner != nullptr && _cb.let_go)
			_cb.let_go();
		drop(_inner);
		drop_buffers();
		drop(_list);
		for (auto &a : _allocators)
			drop(a);
		drop(_fence);
		if (_event != nullptr)
			CloseHandle(_event);
		drop(_device);
		drop(_queue);
	}

	bool swap_proxy::start()
	{
		if (FAILED(_queue->GetDevice(IID_PPV_ARGS(&_device))))
			return false;
		for (auto &a : _allocators)
			if (FAILED(_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
				return false;
		_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		return _event != nullptr && SUCCEEDED(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_fence))) &&
			SUCCEEDED(_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _allocators[0], nullptr, IID_PPV_ARGS(&_list))) &&
			SUCCEEDED(_list->Close());
	}

	bool swap_proxy::make_buffers()
	{
		DXGI_SWAP_CHAIN_DESC1 sd = {};
		ID3D12Resource *real = nullptr;
		if (FAILED(_inner->GetDesc1(&sd)) || FAILED(_inner->GetBuffer(0, IID_PPV_ARGS(&real))))
			return false;
		D3D12_RESOURCE_DESC d = real->GetDesc();
		real->Release();
		d.Alignment = 0;
		d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		D3D12_HEAP_PROPERTIES heap = {};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		const D3D12_CLEAR_VALUE clear = { d.Format, { 0, 0, 0, 1 } };
		_creation.desc.Width = sd.Width;
		_creation.desc.Height = sd.Height;
		_creation.desc.Format = sd.Format;
		for (UINT i = 0; i < _creation.desc.BufferCount; ++i)
		{
			ID3D12Resource *b = nullptr;
			if (FAILED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_PRESENT, &clear, IID_PPV_ARGS(&b))))
			{
				drop_buffers();
				return false;
			}
			b->SetName(L"AincradDLSS back buffer");
			_buffers.push_back(b);
		}
		_index = 0;
		return !_buffers.empty();
	}

	void swap_proxy::drop_buffers()
	{
		for (auto &b : _buffers)
			drop(b);
		_buffers.clear();
	}

	// Waits until everything submitted to the game's queue has run. Not forever: a lost device never signals.
	bool swap_proxy::wait_idle(DWORD ms)
	{
		if (_fence == nullptr || _event == nullptr)
			return true;
		if (FAILED(_queue->Signal(_fence, ++_value)))
			return false;
		if (_fence->GetCompletedValue() >= _value)
			return true;
		ResetEvent(_event);
		return SUCCEEDED(_fence->SetEventOnCompletion(_value, _event)) && WaitForSingleObject(_event, ms) == WAIT_OBJECT_0;
	}

	bool swap_proxy::copy_to_inner()
	{
		ID3D12Resource *to = nullptr;
		if (_buffers.empty() || FAILED(_inner->GetBuffer(_inner->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&to))))
			return false;
		ID3D12Resource *const from = _buffers[_index];
		_at = (_at + 1) % k_ring;
		bool ok = true;
		if (_fence->GetCompletedValue() < _used_until[_at])
		{
			ResetEvent(_event);
			ok = SUCCEEDED(_fence->SetEventOnCompletion(_used_until[_at], _event)) && WaitForSingleObject(_event, 2000) == WAIT_OBJECT_0;
		}
		ok = ok && SUCCEEDED(_allocators[_at]->Reset()) && SUCCEEDED(_list->Reset(_allocators[_at], nullptr));
		if (ok)
		{
			D3D12_RESOURCE_BARRIER b[2] = {};
			b[0].Transition = { from, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE };
			b[1].Transition = { to, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST };
			_list->ResourceBarrier(2, b);
			_list->CopyResource(to, from);
			std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
			std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
			_list->ResourceBarrier(2, b);
			ok = SUCCEEDED(_list->Close());
		}
		if (ok)
		{
			ID3D12CommandList *const lists[] = { _list };
			_queue->ExecuteCommandLists(1, lists);
			_used_until[_at] = ++_value;
			ok = SUCCEEDED(_queue->Signal(_fence, _value));
		}
		to->Release();
		return ok;
	}

	bool swap_proxy::replace(const std::function<void()> &let_go, const make_fn &make, const make_fn &fallback, std::string &error)
	{
		BOOL fullscreen = FALSE;
		if (_inner == nullptr || (SUCCEEDED(_inner->GetFullscreenState(&fullscreen, nullptr)) && fullscreen))
			return error = "the game runs in exclusive fullscreen", false;
		if (!wait_idle(2000))
			return error = "the GPU was still busy", false;
		let_go();
		wait_idle(2000);
		const ULONG left = _inner->Release();
		_inner = nullptr;
		if (left != 0)
			logf("frame generation: the old swap chain still has %lu references", static_cast<unsigned long>(left));

		// Windows lets go of the window's old swap chain a moment after its last reference is gone
		const auto attempt = [&](const make_fn &fn) {
			HRESULT hr = E_FAIL;
			for (int i = 0; i < 10; ++i)
			{
				IDXGISwapChain4 *sc = nullptr;
				hr = fn(_creation, &sc);
				if (SUCCEEDED(hr) && sc != nullptr)
				{
					_inner = sc;
					break;
				}
				if (hr != E_ACCESSDENIED && hr != DXGI_ERROR_INVALID_CALL)
					break;
				Sleep(20);
			}
			return hr;
		};
		const HRESULT hr = attempt(make);
		const bool ok = _inner != nullptr;
		if (!ok)
		{
			char text[64];
			snprintf(text, sizeof(text), "the new swap chain could not be created (0x%08lx)", static_cast<unsigned long>(hr));
			error = text;
			attempt(fallback);
		}
		if (_inner == nullptr)
			return error += ", and neither could the old one", false;
		if (_has_space)
			_inner->SetColorSpace1(_space);
		if (_has_hdr)
			_inner->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(_hdr), &_hdr);
		return ok;
	}

	HRESULT swap_proxy::present(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *params)
	{
		if (_inner == nullptr)
			return DXGI_ERROR_DEVICE_REMOVED;   // nothing to show frames with any more
		if ((flags & DXGI_PRESENT_TEST) != 0)
			return _inner->Present(sync, flags);
		if (_cb.tick)
			_cb.tick(this);
		if (_inner == nullptr)
			return DXGI_ERROR_DEVICE_REMOVED;
		if (!copy_to_inner() && log_gate("proxy_copy", 5, 600))
			logf("frame generation: copying the frame to the real swap chain failed");
		if (_cb.before)
			_cb.before();
		const HRESULT hr = params != nullptr ? _inner->Present1(sync, flags, params) : _inner->Present(sync, flags);
		if (_cb.after)
			_cb.after();
		// With DXGI_PRESENT_DO_NOT_WAIT the frame may not have been taken: the game presents it again
		if (hr != DXGI_ERROR_WAS_STILL_DRAWING && !_buffers.empty())
			_index = (_index + 1) % UINT(_buffers.size());
		return hr;
	}

	HRESULT swap_proxy::Present(UINT sync, UINT flags) { return present(sync, flags, nullptr); }
	HRESULT swap_proxy::Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *params) { return present(sync, flags, params); }

	HRESULT swap_proxy::ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
	{
		if (_inner == nullptr)
			return DXGI_ERROR_DEVICE_REMOVED;
		if ((flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0)
			return DXGI_ERROR_INVALID_CALL;   // DXGI doesn't allow adding it later either
		wait_idle(2000);
		drop_buffers();
		const HRESULT hr = _inner->ResizeBuffers(count, width, height, format, flags);
		if (SUCCEEDED(hr))
		{
			_creation.desc.Flags = flags;
			if (count != 0)
				_creation.desc.BufferCount = count;
		}
		if (!make_buffers())
		{
			logf("frame generation: new back buffers could not be created");
			return FAILED(hr) ? hr : E_OUTOFMEMORY;
		}
		return hr;
	}

	HRESULT swap_proxy::ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT *, IUnknown *const *)
	{
		// One GPU, one queue: the same as ResizeBuffers
		return ResizeBuffers(count, width, height, format, flags);
	}

	HRESULT swap_proxy::GetBuffer(UINT index, REFIID riid, void **surface)
	{
		if (surface == nullptr || index >= _buffers.size())
			return DXGI_ERROR_INVALID_CALL;
		return _buffers[index]->QueryInterface(riid, surface);
	}
	UINT swap_proxy::GetCurrentBackBufferIndex() { return _index; }

	HRESULT swap_proxy::SetColorSpace1(DXGI_COLOR_SPACE_TYPE space)
	{
		const HRESULT hr = _inner ? _inner->SetColorSpace1(space) : DXGI_ERROR_DEVICE_REMOVED;
		if (SUCCEEDED(hr))
		{
			_has_space = true;
			_space = space;
		}
		return hr;
	}

	HRESULT swap_proxy::SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void *data)
	{
		const HRESULT hr = _inner ? _inner->SetHDRMetaData(type, size, data) : DXGI_ERROR_DEVICE_REMOVED;
		if (SUCCEEDED(hr))
		{
			_has_hdr = type == DXGI_HDR_METADATA_TYPE_HDR10 && size == sizeof(_hdr) && data != nullptr;
			if (_has_hdr)
				_hdr = *static_cast<const DXGI_HDR_METADATA_HDR10 *>(data);
		}
		return hr;
	}

	HRESULT swap_proxy::QueryInterface(REFIID riid, void **out)
	{
		if (out == nullptr)
			return E_POINTER;
		if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) || riid == __uuidof(IDXGISwapChain) ||
			riid == __uuidof(IDXGISwapChain1) || riid == __uuidof(IDXGISwapChain2) || riid == __uuidof(IDXGISwapChain3) || riid == __uuidof(IDXGISwapChain4))
		{
			AddRef();
			*out = static_cast<IDXGISwapChain4 *>(this);
			return S_OK;
		}
		*out = nullptr;
		return E_NOINTERFACE;   // nobody may get hold of the real swap chain: it can go away
	}
	ULONG swap_proxy::AddRef() { return ++_refs; }
	ULONG swap_proxy::Release()
	{
		const ULONG left = --_refs;
		if (left == 0)
			delete this;
		return left;
	}

	// Everything else goes straight to the swap chain in place
#define FORWARD(call) return _inner != nullptr ? _inner->call : DXGI_ERROR_DEVICE_REMOVED
	HRESULT swap_proxy::SetPrivateData(REFGUID name, UINT size, const void *data) { FORWARD(SetPrivateData(name, size, data)); }
	HRESULT swap_proxy::SetPrivateDataInterface(REFGUID name, const IUnknown *object) { FORWARD(SetPrivateDataInterface(name, object)); }
	HRESULT swap_proxy::GetPrivateData(REFGUID name, UINT *size, void *data) { FORWARD(GetPrivateData(name, size, data)); }
	HRESULT swap_proxy::GetParent(REFIID riid, void **parent) { FORWARD(GetParent(riid, parent)); }
	HRESULT swap_proxy::GetDevice(REFIID riid, void **device) { return _device->QueryInterface(riid, device); }
	HRESULT swap_proxy::SetFullscreenState(BOOL fullscreen, IDXGIOutput *target) { FORWARD(SetFullscreenState(fullscreen, target)); }
	HRESULT swap_proxy::GetFullscreenState(BOOL *fullscreen, IDXGIOutput **target) { FORWARD(GetFullscreenState(fullscreen, target)); }
	HRESULT swap_proxy::GetDesc(DXGI_SWAP_CHAIN_DESC *desc) { FORWARD(GetDesc(desc)); }
	HRESULT swap_proxy::ResizeTarget(const DXGI_MODE_DESC *params) { FORWARD(ResizeTarget(params)); }
	HRESULT swap_proxy::GetContainingOutput(IDXGIOutput **output) { FORWARD(GetContainingOutput(output)); }
	HRESULT swap_proxy::GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) { FORWARD(GetFrameStatistics(stats)); }
	HRESULT swap_proxy::GetLastPresentCount(UINT *count) { FORWARD(GetLastPresentCount(count)); }
	HRESULT swap_proxy::GetDesc1(DXGI_SWAP_CHAIN_DESC1 *desc) { FORWARD(GetDesc1(desc)); }
	HRESULT swap_proxy::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *desc) { FORWARD(GetFullscreenDesc(desc)); }
	HRESULT swap_proxy::GetHwnd(HWND *hwnd) { FORWARD(GetHwnd(hwnd)); }
	HRESULT swap_proxy::GetCoreWindow(REFIID riid, void **window) { FORWARD(GetCoreWindow(riid, window)); }
	BOOL swap_proxy::IsTemporaryMonoSupported() { return _inner != nullptr && _inner->IsTemporaryMonoSupported(); }
	HRESULT swap_proxy::GetRestrictToOutput(IDXGIOutput **output) { FORWARD(GetRestrictToOutput(output)); }
	HRESULT swap_proxy::SetBackgroundColor(const DXGI_RGBA *color) { FORWARD(SetBackgroundColor(color)); }
	HRESULT swap_proxy::GetBackgroundColor(DXGI_RGBA *color) { FORWARD(GetBackgroundColor(color)); }
	HRESULT swap_proxy::SetRotation(DXGI_MODE_ROTATION rotation) { FORWARD(SetRotation(rotation)); }
	HRESULT swap_proxy::GetRotation(DXGI_MODE_ROTATION *rotation) { FORWARD(GetRotation(rotation)); }
	HRESULT swap_proxy::SetSourceSize(UINT width, UINT height) { FORWARD(SetSourceSize(width, height)); }
	HRESULT swap_proxy::GetSourceSize(UINT *width, UINT *height) { FORWARD(GetSourceSize(width, height)); }
	HRESULT swap_proxy::SetMaximumFrameLatency(UINT latency) { FORWARD(SetMaximumFrameLatency(latency)); }
	HRESULT swap_proxy::GetMaximumFrameLatency(UINT *latency) { FORWARD(GetMaximumFrameLatency(latency)); }
	HANDLE swap_proxy::GetFrameLatencyWaitableObject() { return _inner != nullptr ? _inner->GetFrameLatencyWaitableObject() : nullptr; }
	HRESULT swap_proxy::SetMatrixTransform(const DXGI_MATRIX_3X2_F *matrix) { FORWARD(SetMatrixTransform(matrix)); }
	HRESULT swap_proxy::GetMatrixTransform(DXGI_MATRIX_3X2_F *matrix) { FORWARD(GetMatrixTransform(matrix)); }
	HRESULT swap_proxy::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE space, UINT *support) { FORWARD(CheckColorSpaceSupport(space, support)); }
#undef FORWARD
}
