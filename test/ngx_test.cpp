// Runs the add-on's real DLSS start-up (dlss_engine::start_ngx) without the game.
//   ngx_test.exe <folder standing in for Win64>
// Prints NVIDIA's answers and the reason the menu would show. Needs an NVIDIA card.
#include <algorithm>
#include <string>
#include <vector>
#include <functional>
#define private public   // start_ngx is private
#include "../src/dlss.hpp"
#undef private
#include "../src/dlss.cpp"
#include <cstdarg>

namespace adlss
{
	static std::wstring g_dir;
	const std::wstring &module_dir() { return g_dir; }
	void status_update(const std::function<void(status &)> &) {}
	bool log_gate(const char *, uint32_t, uint32_t) { return true; }
	config config_get() { return config(); }
	bool framegen_is_fsr() { return false; }
	void logf(const char *fmt, ...)
	{
		char buf[2048];
		va_list args;
		va_start(args, fmt);
		vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);
		printf("    %s\n", buf);
	}
}

int wmain(int argc, wchar_t **argv)
{
	if (argc < 2)
		return 2;
	adlss::g_dir = argv[1];
	if (adlss::g_dir.back() != L'\\')
		adlss::g_dir += L'\\';
	ID3D12Device *d = nullptr;
	if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d))))
		return 3;
	{
		adlss::dlss_engine e;
		e._d3d = d;
		const bool ok = e.start_ngx();
		printf("DLSS starts: %s\nmenu text: %s\ncan be fixed: %s\n", ok ? "yes" : "no", e._ngx_problem.c_str(), e._ngx_can_fix ? "yes" : "no");

		// DLSS can start without the DLL when NVIDIA's own copies are on the PC, so also run what follows a refusal
		const wchar_t *paths[] = { adlss::g_dir.c_str() };
		NVSDK_NGX_FeatureCommonInfo info = {};
		info.PathListInfo.Path = paths;
		info.PathListInfo.Length = 1;
		adlss::dlss_refusal why;
		why.gpu = adlss::gpu_describe(d);
		adlss::check_requirements(d, info, why);
		why.dll = adlss::check_dlss_dll(adlss::g_dir);
		bool fix = false;
		printf("if it were refused: %s\n", adlss::explain_dlss_refusal(why, fix).c_str());
	}
	d->Release();
	return 0;
}
