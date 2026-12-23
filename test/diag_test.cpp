// Offline check of the start-up diagnostics (src\diag.cpp), without the game.
//   diag_test.exe                 fake folders and refusals, compared with the expected messages
//   diag_test.exe <Win64\>        prints the setup block for a real game folder and this PC's card
//   diag_test.exe noscript        the "script is not running" warning (takes a minute)
#include "../src/diag.hpp"
#include "../src/status.hpp"
#include <cstdarg>

namespace adlss
{
	static std::wstring g_dir;
	static std::string g_log;
	static status g_status;
	const std::wstring &module_dir() { return g_dir; }
	void status_update(const std::function<void(status &)> &fn) { fn(g_status); }
	void logf(const char *fmt, ...)
	{
		char buf[2048];
		va_list args;
		va_start(args, fmt);
		vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);
		printf("    %s\n", buf);
		g_log += std::string(buf) + "\n";
	}
}
using namespace adlss;

static int g_failed = 0;
static void expect(const char *what, const std::string &got, const char *part)
{
	const bool ok = *part ? got.find(part) != std::string::npos : got.empty();
	printf("%s %s: %s\n", ok ? "ok  " : "FAIL", what, got.empty() ? "(empty)" : got.c_str());
	g_failed += ok ? 0 : 1;
}

static void write_file(const std::wstring &path, const void *data, size_t size)
{
	FILE *f = _wfopen(path.c_str(), L"wb");
	if (f == nullptr) { printf("FAIL can't write a test file\n"); ++g_failed; return; }
	fwrite(data, 1, size, f);
	fclose(f);
}

static ID3D12Device *make_device()
{
	ID3D12Device *d = nullptr;
	D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d));
	return d;
}

int wmain(int argc, wchar_t **argv)
{
	if (argc > 1 && wcscmp(argv[1], L"noscript") != 0)
	{
		g_dir = argv[1];
		if (g_dir.back() != L'\\')
			g_dir += L'\\';
		ID3D12Device *d = make_device();
		if (d == nullptr) { printf("no D3D12 device\n"); return 1; }
		diag_log_setup(d);
		diag_log_setup(d);   // must not print a second block
		d->Release();
		return 0;
	}

	wchar_t temp[MAX_PATH] = {}, sys[MAX_PATH] = {};
	GetTempPathW(MAX_PATH, temp);
	GetSystemDirectoryW(sys, MAX_PATH);
	const std::wstring root = std::wstring(temp) + L"aincrad_diag_" + std::to_wstring(GetCurrentProcessId()) + L"\\";
	g_dir = root + L"a\\b\\Win64\\";
	for (const std::wstring &d : { root, root + L"a\\", root + L"a\\b\\", g_dir, g_dir + L"streamline\\" })
		CreateDirectoryW(d.c_str(), nullptr);

	if (argc > 1)
	{
		for (int i = 0; i < 64; ++i) { diag_on_present(); Sleep(1000); }
		expect("script never reported", g_status.script_problem, "isn't running");
		return g_failed;
	}

	const std::wstring dlss = g_dir + L"nvngx_dlss.dll", real = std::wstring(sys) + L"\\d3d12.dll";
	const auto check = [&] { return check_dlss_dll(g_dir); };
	write_file(g_dir + L"nvngx_dlssg.dll", "x", 1);   // NVIDIA's other DLL must not count as a renamed copy
	expect("missing", check().problem, "is missing. Put it in Win64");
	expect("frame gen in the wrong folder", check_framegen_dll(g_dir).problem, "Move it from Win64 to Win64\\streamline");
	CopyFileW(real.c_str(), (g_dir + L"streamline\\nvngx_dlss.dll").c_str(), FALSE);
	expect("in streamline", check().problem, "");
	expect("in streamline is noticed", check().in_streamline ? "yes" : "no", "yes");
	write_file(g_dir + L"streamline\\nvngx_dlss.dll", "x", 1);
	expect("damaged in streamline", check().problem, "isn't a 64-bit DLL (1 bytes)");
	DeleteFileW((g_dir + L"streamline\\nvngx_dlss.dll").c_str());
	CopyFileW(real.c_str(), (root + L"nvngx_dlss.dll").c_str(), FALSE);
	expect("in the main folder", check().problem, "Move it from the game's main folder");
	for (const wchar_t *n : { L"nvngx_dlss (1).dll", L"nvngx_dlss.dll.dll" })
	{
		CopyFileW(real.c_str(), (g_dir + n).c_str(), FALSE);
		expect("renamed", check().problem, "has the wrong name. Rename \"nvngx_dlss");
		DeleteFileW((g_dir + n).c_str());
	}
	const char html[] = "<!DOCTYPE html><html>not a DLL</html>";
	write_file(dlss, html, sizeof(html) - 1);
	expect("web page", check().problem, "isn't a 64-bit DLL (37 bytes)");
	CopyFileW(real.c_str(), dlss.c_str(), FALSE);
	expect("good file", check().problem, "");
	expect("next to the exe comes first", check().in_streamline ? "yes" : "no", "no");
	expect("good file's version", check().version, ".");
	{
		HANDLE f = CreateFileW(dlss.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		SetFilePointer(f, 8192, nullptr, FILE_BEGIN);
		SetEndOfFile(f);
		CloseHandle(f);
	}
	expect("cut-off download", check().problem, "is damaged");

	// ---- refusals ----
	const auto explain = [](const dlss_refusal &r, bool want_fix) {
		bool fix = false;
		std::string s = explain_dlss_refusal(r, fix);
		return fix == want_fix ? s : "WRONG can_fix: " + s.substr(0, 0);
	};
	dlss_refusal r;
	r.gpu.vendor = k_vendor_nvidia; r.gpu.name = "NVIDIA GeForce RTX 4070"; r.gpu.driver = "511.79";
	r.dll.what = dll_check::state::ok; r.dll.version = "310.5.0.0";
	r.code = "0xBAD00001 FeatureNotSupported";
	expect("generic", explain(r, true), "NVIDIA's code: 0xBAD00001");
	r.not_found = true;
	expect("DLL in place but not found", explain(r, true), "didn't find nvngx_dlss.dll");
	r.not_found = false;
	r.card_unsupported = true;
	expect("RTX card is never blamed", explain(r, true), "refused to start");
	r.needs_driver = true; r.min_driver = "512.15";
	expect("old driver", explain(r, true), "Your NVIDIA driver (511.79) is too old for DLSS. Install 512.15 or newer");
	r.needs_driver = false; r.dll = dll_check(); r.dll.problem = "nvngx_dlss.dll is missing";
	expect("missing DLL", explain(r, true), "nvngx_dlss.dll is missing");
	r.gpu.name = "NVIDIA GeForce GTX 1070"; r.card_unsupported = false;
	expect("GTX card", explain(r, false), "this is NVIDIA GeForce GTX 1070");

	// ---- the script's sign of life ----
	const std::wstring script = g_dir + L"AincradDLSS.script.txt";
	write_file(script, "version=" ADLSS_VERSION_NUMBER "\n", sizeof("version=" ADLSS_VERSION_NUMBER "\n") - 1);
	HANDLE f = CreateFileW(script.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
	const FILETIME old = { 0, 30000000 };
	SetFileTime(f, nullptr, nullptr, &old);
	CloseHandle(f);
	diag_on_present();
	expect("file from an earlier launch is ignored", g_log, "");
	write_file(script, "version=0.19\r\n", 14);
	Sleep(3200);
	diag_on_present();
	expect("script runs", g_log, "UE4SS script is running (version 0.19), which doesn't match");
	expect("other version", g_status.script_problem, "is version 0.19 but the add-on is " ADLSS_VERSION_NUMBER);

	for (const std::wstring &p : { script, dlss, g_dir + L"nvngx_dlssg.dll", root + L"nvngx_dlss.dll" })
		DeleteFileW(p.c_str());
	for (const std::wstring &d : { g_dir + L"streamline\\", g_dir, root + L"a\\b\\", root + L"a\\", root })
		RemoveDirectoryW(d.c_str());
	printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
	return g_failed;
}
