#include "reliability.hpp"
#include <cstdio>

using namespace adlss;
int main()
{
	int failures = 0;
	const auto check = [&](bool ok, const char *name) {
		printf("%s %s\n", ok ? "PASS" : "FAIL", name);
		failures += !ok;
	};
	check(fixed_multiplier(4, 2) == 2 && fixed_multiplier(3, 2) == 2 &&
		fixed_multiplier(4, 6) == 4 && fixed_multiplier(3, 3) == 3,
		"fixed FG cap respects GPU capability");
	check(160.0 / fixed_multiplier(4, 2) == 80, "160 screen FPS at 2x means 80 game FPS");
	option_retry<int> retry;
	check(retry.due(4, 1), "first SDK request is attempted");
	retry.failed(4, 1, 30);
	check(!retry.due(4, 30) && retry.due(4, 31), "failed request retries after backoff");
	check(retry.due(0, 2) && retry.due(3, 2), "changed request bypasses backoff");
	retry.clear();
	check(!retry.pending() && retry.due(4, 2), "success clears retry state");
	failure_streak failures_dlss;
	check(!failures_dlss.fail() && !failures_dlss.fail() && failures_dlss.fail() &&
		failures_dlss.blocked(), "three consecutive backend failures trigger fallback");
	failures_dlss.clear();
	check(!failures_dlss.blocked() && !failures_dlss.fail(), "manual retry or success clears consecutive failures");
	raw_diagnostic_sampling sampling;
	int normal = 0;
	for (int i = 0; i < 320; ++i) normal += sampling.sample(true, false);
	check(normal == 20, "normal diagnostics sample one in sixteen frames");
	check(!sampling.sample(false, true) && sampling.sample(true, false), "sample immediately after raw motion resumes");
	bool verbose = true;
	for (int i = 0; i < 32; ++i) verbose &= sampling.sample(true, true);
	check(verbose, "verbose diagnostics sample every frame");
	return failures != 0;
}
