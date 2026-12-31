// Small, platform-independent policies shared by the render hooks and their tests.
#pragma once
#include <algorithm>
#include <cstdint>

namespace adlss
{
	constexpr int fixed_multiplier(int requested, int supported)
	{
		return std::clamp(requested, 2, std::max(2, supported));
	}

	// A rejected API call must not be mistaken for one that succeeded. Retry the same
	// request at a modest rate, but allow a changed request (including Off) immediately.
	template <typename T> class option_retry
	{
	public:
		bool due(T value, uint64_t frame) const { return !_pending || value != _value || frame >= _next; }
		void failed(T value, uint64_t frame, uint64_t delay)
		{
			_pending = true;
			_value = value;
			_next = frame + delay;
		}
		void clear() { _pending = false; }
		bool pending() const { return _pending; }

	private:
		bool _pending = false;
		T _value{};
		uint64_t _next = 0;
	};

	class failure_streak
	{
	public:
		bool fail() { return ++_count >= 3; }
		bool blocked() const { return _count >= 3; }
		void clear() { _count = 0; }
	private:
		unsigned _count = 0;
	};

	// Only one in sixteen raw-motion frames needs the GPU statistics. Verbose mode
	// preserves the old every-frame diagnostic behaviour for troubleshooting.
	class raw_diagnostic_sampling
	{
	public:
		bool sample(bool raw, bool verbose)
		{
			if (!raw) { _frames = 0; return false; }
			return (_frames++ % 16 == 0) || verbose;
		}
	private:
		uint32_t _frames = 0;
	};
}
