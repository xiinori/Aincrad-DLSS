// steady_multiplier against simulated games. Any C++17 compiler, for example:
//   cl /std:c++17 /EHsc /O2 /Isrc test\steady_test.cpp
#include "steady.hpp"
#include <cmath>
#include <cstdio>
#include <functional>
#include <random>

struct result { int changes = 0, final_m = 2, naive = 0; double late_changes = 0; };

// cost(t): ms the game needs per frame (GPU). cpu(t): ms the CPU needs. The limit holds the game to target / m.
static result run(double seconds, double target, int most, bool gpu_known, std::function<double(double)> cost, std::function<double(double)> cpu,
	std::function<double(double)> outside = [](double) { return 0.0; }, bool log = false)
{
	adlss::steady_multiplier s;
	std::mt19937 rng(1);
	std::normal_distribution<double> noise(1.0, 0.12);
	result r;
	double t = 0;
	int naive = 2;
	while (t < seconds)
	{
		const double jitter = std::max(0.6, noise(rng));
		const double gpu = cost(t) * jitter;
		const double ms = std::max({ gpu, cpu(t) * jitter, 1000.0 * s.multiplier() / target });
		t += std::max(ms, outside(t) > 0 ? 1000.0 * s.multiplier() / outside(t) : 0.0) / 1000;
		// Streamline's rule: every frame, from that frame's time
		const double x = std::max(gpu, cpu(t) * jitter) * target / 1000 - 1;
		int n = std::clamp(int(std::lround(x)) + 1, 1, most);
		if (std::fabs(x - (naive - 1)) < 0.8) n = naive;
		r.naive += n != naive;
		naive = n;
		if (s.frame(t, target, most, [&] { return gpu_known ? cost(t) : 0.0; }))
		{
			++r.changes;
			r.late_changes += t > seconds / 2;
			if (log) printf("    %.1f s: %dx (%.0f fps, gpu %.1f ms)\n", t, s.multiplier(), s.fps(), s.gpu_ms());
		}
	}
	r.final_m = s.multiplier();
	return r;
}

static int failed = 0;
static void expect(const char *what, bool ok, const result &r)
{
	printf("%s  %s: ends at %dx, %d changes (picking every frame: %d)\n", ok ? "ok  " : "FAIL", what, r.final_m, r.changes, r.naive);
	failed += !ok;
}

int main()
{
	const auto flat = [](double v) { return [v](double) { return v; }; };
	result r = run(300, 160, 4, true, flat(17), flat(5));
	expect("58 fps, 160 wanted", r.final_m == 3 && r.changes == 1, r);
	r = run(300, 160, 4, true, flat(10), flat(5));
	expect("100 fps, 160 wanted", r.final_m == 2 && r.changes == 0, r);
	r = run(300, 160, 4, true, flat(30), flat(5));
	expect("33 fps, 160 wanted", r.final_m == 4 && r.changes == 2, r);
	r = run(600, 160, 4, true, [](double t) { return 14.2 + 1.5 * std::sin(t * 0.7); }, flat(5));
	expect("hovering between 2x and 3x", r.changes <= 3, r);
	r = run(300, 160, 4, true, [](double t) { return t < 60 ? 18.0 : 9.0; }, flat(5));
	expect("heavy area, then light", r.final_m == 2 && r.changes == 2, r);
	r = run(300, 160, 4, false, [](double t) { return t < 60 ? 18.0 : 9.0; }, flat(5));
	expect("the same without GPU times (one trial fails)", r.final_m == 2 && r.changes <= 4, r);
	r = run(1200, 160, 4, true, flat(8), flat(17));
	expect("CPU limited, GPU idle: tries less and less", r.final_m >= 2 && r.changes <= 15 && r.late_changes <= 6, r);
	r = run(1200, 160, 4, false, flat(17), flat(5));
	expect("no GPU times, steady 58 fps", r.changes <= 15 && r.late_changes <= 6, r);
	r = run(300, 160, 2, true, flat(30), flat(5));
	expect("card that only does 2x", r.final_m == 2 && r.changes == 0, r);
	r = run(120, 0, 4, true, flat(30), flat(5));
	expect("refresh rate not known", r.final_m == 2 && r.changes == 0, r);

	const auto cap = [](double v) { return [v](double) { return v; }; };
	r = run(1200, 166.5, 6, true, flat(10.5), flat(5), cap(120));
	expect("outside limit of 120", r.final_m == 2 && r.changes <= 10, r);
	r = run(1200, 166.5, 6, true, flat(10.5), flat(5), cap(60));
	expect("outside limit of 60", r.final_m == 2 && r.changes <= 10, r);
	r = run(1200, 166.5, 6, false, flat(18), flat(5), cap(100));
	expect("outside limit of 100, slow game, no GPU times", r.final_m <= 3 && r.changes <= 24, r);
	r = run(300, 166.5, 6, true, flat(18), flat(5), [](double t) { return t < 100 ? 90.0 : 0.0; });
	expect("outside limit of 90, taken off", r.final_m == 3, r);
	r = run(300, 166.5, 6, true, flat(33), flat(5));
	expect("30 fps, no outside limit", r.final_m == 5 || r.final_m == 6, r);

	r = run(300, 166.5, 6, true, [](double t) { return t < 60 ? 18.0 : 10.8; }, flat(5));
	expect("heavy area, then GPU times just short of the easy way down", r.final_m == 2 && r.changes == 2, r);
	r = run(1200, 166.5, 6, true, flat(17), flat(5));
	expect("58 fps, 3x fits: no pointless tries at 2x", r.final_m == 3 && r.changes == 1, r);
	r = run(1200, 166.5, 6, true, flat(9), flat(13.8));
	expect("CPU just too slow for 2x: tries less and less", r.changes <= 15 && r.late_changes <= 6, r);

	// From a test session: RTSS holds the screen at 144, Dynamic tries 3x, the player tabs out before the try
	// is judged, and takes the limit off. The game does 82 frames per second at 2x, so 2x is right.
	{
		adlss::steady_multiplier s;
		double t = 0;
		int changes = 0;
		const auto play = [&](double seconds, double outside) {
			for (const double end = t + seconds; t < end;)
			{
				const double fps = std::min({ 82.0, 166.5 / s.multiplier(), outside > 0 ? outside / s.multiplier() : 1000.0 });
				changes += s.frame(t += 1 / fps, 166.5, 6, [] { return 10.3; });
			}
		};
		play(10, 0);
		for (int i = 0; i < 1000 && s.multiplier() == 2; ++i) play(0.1, 140);
		const bool tried = s.multiplier() == 3;
		play(2.5, 140);
		for (int i = 0; i < 100; ++i) { t += 0.02; s.pause(); }
		const bool undone = s.multiplier() == 2;
		play(120, 0);
		r = {}; r.changes = changes; r.final_m = s.multiplier();
		expect("tabbed out during a try at 3x, limit taken off", tried && undone && s.multiplier() == 2, r);
	}
	// Chosen anew in the menu
	{
		adlss::steady_multiplier s;
		double t = 0;
		for (int i = 0; i < 3000; ++i) s.frame(t += 1 / std::min(58.0, 166.5 / s.multiplier()), 166.5, 6, [] { return 17.0; });
		const bool up = s.multiplier() == 3;
		s = {};
		r = {}; r.final_m = s.multiplier();
		expect("switched off and on: starts at 2x", up && s.multiplier() == 2, r);
	}

	// The background: slow frames while paused must not count
	adlss::steady_multiplier s;
	double t = 0;
	for (int i = 0; i < 2000; ++i) s.frame(t += 0.0125, 160, 4, [] { return 9.0; });
	for (int i = 0; i < 300; ++i) { t += 0.1; s.pause(); }
	int changes = 0;
	for (int i = 0; i < 2000; ++i) changes += s.frame(t += 0.0125, 160, 4, [] { return 9.0; });
	r = {}; r.changes = changes; r.final_m = s.multiplier();
	expect("tabbed out for 30 seconds", changes == 0 && s.multiplier() == 2, r);
	printf(failed ? "%d FAILED\n" : "all passed\n", failed);
	return failed != 0;
}
