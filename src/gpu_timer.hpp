// GPU time of our own passes (input preparation, the upscaler, writing the result), for the menu and the log.
#pragma once
#include "common.hpp"

namespace adlss
{
	class gpu_timer
	{
	public:
		enum point : uint32_t { prep_begin, prep_end, upscale_begin, upscale_end, output_end, k_points };
		struct result { bool valid = false; float prep = 0, upscale = 0, output = 0; };   // milliseconds, smoothed

		~gpu_timer() { release(); }

		void create(ID3D12Device *device)
		{
			release();
			D3D12_QUERY_HEAP_DESC qd = {};
			qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
			qd.Count = k_slots * k_points;
			D3D12_HEAP_PROPERTIES hp = {};
			hp.Type = D3D12_HEAP_TYPE_READBACK;
			D3D12_RESOURCE_DESC rd = {};
			rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			rd.Width = UINT64(qd.Count) * sizeof(uint64_t);
			rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
			rd.SampleDesc.Count = 1;
			rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			void *p = nullptr;
			if (FAILED(device->CreateQueryHeap(&qd, IID_PPV_ARGS(&_heap))) ||
				FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&_readback))) ||
				FAILED(_readback->Map(0, nullptr, &p)))
			{
				logf("GPU timing isn't available");
				release();
				return;
			}
			_ticks = static_cast<const uint64_t *>(p);
		}

		void release()
		{
			if (_heap) _heap->Release();
			if (_readback) _readback->Release();
			_heap = nullptr;
			_readback = nullptr;
			_ticks = nullptr;
			for (bool &w : _written)
				w = false;
			_smooth = {};
		}

		// The first point of a frame. Reads the slot last written k_slots frames ago, which the GPU has finished.
		void begin(ID3D12GraphicsCommandList *cl)
		{
			if (_ticks == nullptr)
				return;
			_slot = (_slot + 1) % k_slots;
			if (_written[_slot])
				collect(_ticks + _slot * k_points);
			_written[_slot] = false;
			mark(cl, prep_begin);
		}

		void mark(ID3D12GraphicsCommandList *cl, point p)
		{
			if (_ticks != nullptr)
				cl->EndQuery(_heap, D3D12_QUERY_TYPE_TIMESTAMP, _slot * k_points + p);
		}

		// The last point of a frame
		void end(ID3D12GraphicsCommandList *cl)
		{
			if (_ticks == nullptr)
				return;
			mark(cl, output_end);
			cl->ResolveQueryData(_heap, D3D12_QUERY_TYPE_TIMESTAMP, _slot * k_points, k_points, _readback, UINT64(_slot) * k_points * sizeof(uint64_t));
			_written[_slot] = true;
		}

		void set_queue(ID3D12CommandQueue *queue)
		{
			if (_frequency == 0 && queue != nullptr && FAILED(queue->GetTimestampFrequency(&_frequency)))
				_frequency = 0;
		}

		// Another upscaler or resolution: start averaging again
		void restart() { _smooth = {}; }

		const result &get() const { return _smooth; }

	private:
		static constexpr uint32_t k_slots = 10;

		void collect(const uint64_t *t)
		{
			if (_frequency == 0)
				return;
			for (uint32_t i = 1; i < k_points; ++i)
				if (t[i] < t[i - 1])
					return;
			const auto ms = [&](point a, point b) { return float(double(t[b] - t[a]) * 1000.0 / double(_frequency)); };
			const float v[3] = { ms(prep_begin, prep_end), ms(upscale_begin, upscale_end), ms(upscale_end, output_end) };
			if (v[0] > 100 || v[1] > 100 || v[2] > 100)
				return;
			const float k = _smooth.valid ? 0.05f : 1.0f;
			_smooth.prep += (v[0] - _smooth.prep) * k;
			_smooth.upscale += (v[1] - _smooth.upscale) * k;
			_smooth.output += (v[2] - _smooth.output) * k;
			_smooth.valid = true;
		}

		ID3D12QueryHeap *_heap = nullptr;
		ID3D12Resource *_readback = nullptr;
		const uint64_t *_ticks = nullptr;
		bool _written[k_slots] = {};
		uint32_t _slot = 0;
		UINT64 _frequency = 0;
		result _smooth;
	};
}
