#include "common.hpp"
#include <cstdarg>
#include <share.h>
#include <chrono>

namespace adlss
{
	static std::mutex s_log_mutex;
	static FILE *s_log_file = nullptr;
	static std::wstring s_module_dir;
	static std::mutex s_gate_mutex;
	static std::unordered_map<std::string, uint32_t> s_gate_counts;

	void set_module(HMODULE module)
	{
		wchar_t path[MAX_PATH] = {};
		GetModuleFileNameW(module, path, MAX_PATH);
		std::wstring p(path);
		const size_t slash = p.find_last_of(L"\\/");
		s_module_dir = (slash == std::wstring::npos) ? std::wstring() : p.substr(0, slash + 1);
	}

	const std::wstring &module_dir() { return s_module_dir; }

	void log_open(const std::wstring &dir)
	{
		std::lock_guard<std::mutex> lock(s_log_mutex);
		if (s_log_file != nullptr)
			return;
		const std::wstring path = dir + L"AincradDLSS.log";
		s_log_file = _wfsopen(path.c_str(), L"w", _SH_DENYWR);
	}

	void log_close()
	{
		std::lock_guard<std::mutex> lock(s_log_mutex);
		if (s_log_file != nullptr)
			fclose(s_log_file);
		s_log_file = nullptr;
	}

	void logf(const char *fmt, ...)
	{
		char buf[2048];
		va_list args;
		va_start(args, fmt);
		vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);

		reshade::log::message(reshade::log::level::info, buf);

		std::lock_guard<std::mutex> lock(s_log_mutex);
		if (s_log_file == nullptr)
			return;
		SYSTEMTIME t;
		GetLocalTime(&t);
		fprintf(s_log_file, "%02u:%02u:%02u.%03u %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, buf);
		fflush(s_log_file);
	}

	bool log_gate(const char *key, uint32_t first, uint32_t every)
	{
		std::lock_guard<std::mutex> lock(s_gate_mutex);
		const uint32_t n = s_gate_counts[key]++;
		if (n < first)
			return true;
		return every != 0 && ((n - first) % every) == 0;
	}
}
