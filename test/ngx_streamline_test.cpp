// Checks that DLSS upscaling starts after Streamline has started NVIDIA's NGX, as in the game with DLSS Frame
// Generation on. NGX keeps the DLL folders of whoever starts it first.
//   ngx_streamline_test.exe <folder standing in for Win64, with streamline\ inside> <none|old|new>
//     none = without Streamline, old = Streamline gets only its own folder (v0.21), new = the game's folder too
// DLSS can start in all cases where NVIDIA's own copies are on the PC, so it also prints which DLSS files were
// loaded and the folders NGX mentions. Needs an NVIDIA card.
#include <algorithm>
#include <string>
#include <vector>
#include <functional>
#include <cstdarg>
#define private public   // start_ngx is private
#include "../src/dlss.hpp"
#undef private
#include "../src/dlss.cpp"
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <psapi.h>

namespace adlss
{
	static std::wstring g_dir;
	const std::wstring &module_dir() { return g_dir; }
	void status_update(const std::function<void(status &)> &) {}
	bool log_gate(const char *, uint32_t, uint32_t) { return true; }
	config config_get() { config c; c.debug_log = true; return c; }
	bool framegen_is_fsr() { return false; }
	void logf(const char *fmt, ...)
	{
		char buf[4096];
		va_list args;
		va_start(args, fmt);
		vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);
		printf("    %s\n", buf);
	}
}

static void on_sl_log(sl::LogType, const char *msg)
{
	if (msg != nullptr && (strstr(msg, "dlss") || strstr(msg, "ngx") || strstr(msg, "NGX") || strstr(msg, "rror") || strstr(msg, "arn")))
		printf("    sl: %s", msg);
}

static void print_modules()
{
	HMODULE mods[1024];
	DWORD bytes = 0;
	if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &bytes))
		return;
	for (DWORD i = 0; i < std::min<DWORD>(bytes / sizeof(HMODULE), 1024); ++i)
	{
		wchar_t p[MAX_PATH] = {};
		GetModuleFileNameW(mods[i], p, MAX_PATH);
		std::wstring s(p);
		std::transform(s.begin(), s.end(), s.begin(), ::towlower);
		if (s.find(L"ngx") != std::wstring::npos || s.find(L"\\sl.") != std::wstring::npos)
			printf("loaded: %ls\n", p);
	}
}

int wmain(int argc, wchar_t **argv)
{
	if (argc < 3)
		return 2;
	setvbuf(stdout, nullptr, _IONBF, 0);
	adlss::g_dir = argv[1];
	if (adlss::g_dir.back() != L'\\')
		adlss::g_dir += L'\\';
	const std::wstring mode = argv[2];
	ID3D12Device *d = nullptr;
	if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d))))
		return 3;
	if (mode != L"none")
	{
		const std::wstring dir = adlss::g_dir + L"streamline\\";
		const HMODULE m = LoadLibraryW((dir + L"sl.interposer.dll").c_str());
		const auto init = m ? reinterpret_cast<PFun_slInit *>(GetProcAddress(m, "slInit")) : nullptr;
		const auto set_device = m ? reinterpret_cast<PFun_slSetD3DDevice *>(GetProcAddress(m, "slSetD3DDevice")) : nullptr;
		if (!init || !set_device)
			return printf("no Streamline\n"), 4;
		sl::Preferences pref{};
		const wchar_t *paths[] = { dir.c_str(), adlss::g_dir.c_str() };   // as in framegen.cpp
		pref.pathsToPlugins = paths;
		pref.numPathsToPlugins = mode == L"new" ? 2 : 1;
		pref.pathToLogsAndData = dir.c_str();
		pref.logLevel = sl::LogLevel::eVerbose;
		pref.logMessageCallback = &on_sl_log;
		pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
		static const sl::Feature features[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
		pref.featuresToLoad = features;
		pref.numFeaturesToLoad = 3;
		pref.engine = sl::EngineType::eUnreal;
		pref.engineVersion = "5.3";
		pref.projectId = adlss::k_project_id;
		pref.renderAPI = sl::RenderAPI::eD3D12;
		const int a = int(init(pref, sl::kSDKVersion)), b = int(set_device(d));
		printf("slInit %d, slSetD3DDevice %d (0 = ok)\n", a, b);
	}
	adlss::dlss_engine e;
	e._d3d = d;
	const bool ok = e.start_ngx();
	print_modules();
	printf("RESULT %ls: DLSS starts: %s %s\n", mode.c_str(), ok ? "yes" : "no", e._ngx_problem.c_str());
	fflush(stdout);
	TerminateProcess(GetCurrentProcess(), ok ? 0 : 1);   // no clean shutdown needed, and Streamline's needs a swap chain
}
