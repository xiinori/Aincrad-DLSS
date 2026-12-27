// Dynamic frame generation with a calm hand: picks the multiplier (2x, 3x, ...) that reaches the wanted frame
// rate and holds on to it. Streamline's own Dynamic picks again every frame from that frame's time, so an
// uneven frame rate makes the multiplier jump, which shows as stutter.
//
// Works on averages of one second:
//  - up when the game has been too slow for the present multiplier for 3 seconds in a row;
//  - down when it could clearly keep up with the lower one for 5 seconds in a row. While the frame rate limit
//    holds the game back its frame rate doesn't show that, so the GPU time per frame counts too. If that leaves
//    it open, or isn't known, the lower one is simply tried after half a minute at the limit;
//  - if it has to go up again soon after going down, going down waits: 30 seconds, then twice as long each time;
//  - if going up doesn't put more frames on the screen, something outside (RTSS, the NVIDIA App) limits them:
//    back down, and that rate is the target from then on, until more frames get through or for four minutes;
//  - going up is a try until that first look. If the game pauses before it, the try is undone: afterwards the
//    outside limit may have changed, and the comparison would say nothing.
// No Windows or Streamline in here, so it can be tested on its own (test/steady_test.cpp).
#pragma once
#include <algorithm>
#include <cstdint>

namespace adlss
{
	class steady_multiplier
	{
	public:
		static constexpr double window_s = 1.0, settle_s = 4.0, trial_s = 20.0, longest_wait_s = 240.0;

		int multiplier() const { return _m; }
		double fps() const { return _fps; }        // the last full second: game frames per second
		double outside_limit() const { return _ceiling; }   // frames per second on screen, 0 = none noticed
		double gpu_ms() const { return _gpu_ms; }  // and GPU time per game frame, 0 = not known

		// Frames before this one don't count: menus, loading, the game in the background
		void pause()
		{
			_last = -1;
			_frames = 0;
			_elapsed = 0;
			_slow = _spare = _at_limit = 0;
			if (_screen_before > 0)
			{
				_screen_before = 0;
				_m = std::max(2, _m - 1);
			}
		}

		// Once per game frame. now: seconds; target: frames per second wanted on screen; most: highest multiplier
		// the card does; gpu_ms(): GPU time per frame, asked once a second. True if the multiplier changed.
		template <typename Gpu> bool frame(double now, double target, int most, Gpu &&gpu_ms)
		{
			most = std::max(most, 2);
			if (_m > most)
			{
				_screen_before = 0;
				_m = most;
				restart(now);
				return true;
			}
			if (_last < 0 || now - _last > 0.25)   // first frame, or a hitch that says nothing about the frame rate
			{
				_last = now;
				_frames = 0;
				_elapsed = 0;
				return false;
			}
			_elapsed += now - _last;
			_last = now;
			++_frames;
			if (_elapsed < window_s)
				return false;
			_fps = _frames / _elapsed;
			_frames = 0;
			_elapsed = 0;
			_gpu_ms = gpu_ms();
			if (target <= 0 || now < _settled)
				return false;

			const double screen = _fps * _m;
			if (_ceiling > 0 && (screen > _ceiling * 1.05 || now > _ceiling_until))
				_ceiling = 0;
			if (_screen_before > 0)   // the first look after going up
			{
				const bool useless = screen < _screen_before * 1.05;
				_screen_before = 0;
				if (useless)
				{
					_ceiling = screen;
					_ceiling_until = now + longest_wait_s;
					_went_down = -1;
					--_m;
					restart(now);
					return true;
				}
			}
			if (_ceiling > 0)
				target = std::min(target, _ceiling);

			const double needed = target / _m;   // game frames per second that fill the target
			_slow = _m < most && _fps < needed * 0.88 ? _slow + 1 : 0;
			if (_slow >= 3)
			{
				if (_went_down >= 0 && now - _went_down < trial_s)
				{
					_wait = _wait <= 0 ? 30.0 : std::min(_wait * 2, longest_wait_s);
					_no_down_until = now + _wait;
				}
				else
					_wait = 0;
				_went_down = -1;
				_screen_before = screen;
				++_m;
				restart(now);
				return true;
			}
			if (_m > 2)
			{
				const double lower = target / (_m - 1);   // what one step down needs
				const bool spare = _fps >= lower * 1.03 || (_gpu_ms > 0 && _gpu_ms < 1000.0 / lower * 0.85 && _fps >= needed * 0.95);
				_spare = spare ? _spare + 1 : 0;
				const bool hopeless = _gpu_ms > 1000.0 / lower;   // the GPU alone takes longer than one step down allows
				_at_limit = !hopeless && _fps >= needed * 0.95 ? _at_limit + 1 : 0;
				if ((_spare >= 5 || _at_limit >= 30) && now >= _no_down_until)
				{
					--_m;
					restart(now);
					_went_down = now;
					return true;
				}
			}
			return false;
		}

	private:
		// The frame rate needs a moment after a change: the game's own cap follows within 2 seconds
		void restart(double now)
		{
			_settled = now + settle_s;
			_slow = _spare = _at_limit = 0;
			_frames = 0;
			_elapsed = 0;
		}

		int _m = 2;
		double _last = -1, _elapsed = 0, _fps = 0, _gpu_ms = 0;
		uint32_t _frames = 0;
		int _slow = 0, _spare = 0, _at_limit = 0;
		double _settled = 0, _went_down = -1, _no_down_until = 0, _wait = 0;
		double _screen_before = 0, _ceiling = 0, _ceiling_until = 0;
	};
}
