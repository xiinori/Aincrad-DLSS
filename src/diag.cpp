#include "diag.hpp"
#include "status.hpp"
#include "crowd_memory.hpp"
#include <algorithm>
#include <cstring>

namespace adlss
{
	namespace
	{
		template <typename T> void safe_release(T *&p) { if (p) { p->Release(); p = nullptr; } }

		std::string narrow(const std::wstring &w)
		{
			std::string s(size_t(std::max(0, WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr))), '\0');
			if (!s.empty())
				WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), &s[0], int(s.size()), nullptr, nullptr);
			return s;
		}

		bool is_file(const std::wstring &path)
		{
			const DWORD a = GetFileAttributesW(path.c_str());
			return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
		}

		// Read from the resources directly: linking version.lib would import version.dll, and in this game's
		// folder that name can belong to another mod's loader.
		std::string file_version(const std::wstring &path)
		{
			std::string text;
			const HMODULE mod = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
			if (mod == nullptr)
				return text;
			const HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16));   // VS_VERSION_INFO, RT_VERSION
			const HGLOBAL loaded = res != nullptr ? LoadResource(mod, res) : nullptr;
			const uint8_t *const p = loaded != nullptr ? static_cast<const uint8_t *>(LockResource(loaded)) : nullptr;
			const size_t size = res != nullptr ? SizeofResource(mod, res) : 0;
			for (size_t i = 0; p != nullptr && i + sizeof(VS_FIXEDFILEINFO) <= size && i < 128; i += 4)
			{
				VS_FIXEDFILEINFO info;
				std::memcpy(&info, p + i, sizeof(info));
				if (info.dwSignature != 0xFEEF04BD)
					continue;
				char buf[64];
				snprintf(buf, sizeof(buf), "%u.%u.%u.%u", unsigned(HIWORD(info.dwFileVersionMS)), unsigned(LOWORD(info.dwFileVersionMS)),
					unsigned(HIWORD(info.dwFileVersionLS)), unsigned(LOWORD(info.dwFileVersionLS)));
				text = buf;
				break;
			}
			FreeLibrary(mod);
			return text;
		}

		enum class dll_kind { good, bad, unreadable };

		// Catches web pages saved as .dll, cut-off downloads and 32-bit files
		dll_kind inspect_dll(const std::wstring &path, uint64_t &size)
		{
			size = 0;
			const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
			if (f == INVALID_HANDLE_VALUE)
				return dll_kind::unreadable;
			LARGE_INTEGER li = {};
			GetFileSizeEx(f, &li);
			size = uint64_t(li.QuadPart);
			uint8_t head[4096] = {};
			DWORD got = 0;
			const bool read = ReadFile(f, head, sizeof(head), &got, nullptr) != 0;
			CloseHandle(f);
			if (!read)
				return dll_kind::unreadable;
			IMAGE_DOS_HEADER dos;
			std::memcpy(&dos, head, sizeof(dos));
			if (got < sizeof(dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 || size_t(dos.e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > got)
				return dll_kind::bad;
			IMAGE_NT_HEADERS64 nt;
			std::memcpy(&nt, head + dos.e_lfanew, sizeof(nt));
			if (nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64)
				return dll_kind::bad;
			// Cut off: a section's data ends after the file does
			const size_t table = size_t(dos.e_lfanew) + FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
			for (size_t i = 0; i < nt.FileHeader.NumberOfSections && table + (i + 1) * sizeof(IMAGE_SECTION_HEADER) <= got; ++i)
			{
				IMAGE_SECTION_HEADER sh;
				std::memcpy(&sh, head + table + i * sizeof(sh), sizeof(sh));
				if (uint64_t(sh.PointerToRawData) + sh.SizeOfRawData > size)
					return dll_kind::bad;
			}
			return dll_kind::good;
		}

		struct place { const wchar_t *path; const char *name; };   // path relative to Win64

		// `home` is where the file belongs. Looks there first, then for a renamed copy, then in `elsewhere`.
		dll_check check_dll(const std::wstring &win64, const wchar_t *file, const place &home, const std::vector<place> &elsewhere)
		{
			dll_check c;
			const std::string name = narrow(file);
			const std::wstring dir = win64 + home.path;
			const std::wstring path = dir + file;
			if (is_file(path))
			{
				uint64_t size = 0;
				const dll_kind kind = inspect_dll(path, size);
				c.what = kind == dll_kind::good ? dll_check::state::ok : dll_check::state::broken;
				if (kind == dll_kind::good)
					c.version = file_version(path);
				else if (kind == dll_kind::unreadable)
					c.problem = name + " can't be opened: another program is using it, or Windows doesn't allow it";
				else
					c.problem = name + " is damaged or isn't a 64-bit DLL (" + std::to_string(size) + " bytes). Download it again";
				return c;
			}

			// "nvngx_dlss (1).dll", "nvngx_dlss.dll.dll"
			const std::wstring stem(file, wcslen(file) - 4);
			WIN32_FIND_DATAW fd;
			const HANDLE find = FindFirstFileW((dir + stem + L"*.dll").c_str(), &fd);
			if (find != INVALID_HANDLE_VALUE)
			{
				do
				{
					// Not NVIDIA's other DLLs, nvngx_dlssg.dll and nvngx_dlssd.dll
					const std::wstring found(fd.cFileName);
					if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 || found.size() <= stem.size() || iswalpha(found[stem.size()]))
						continue;
					c.what = dll_check::state::misnamed;
					c.problem = name + " has the wrong name. Rename \"" + narrow(found) + "\" in " + home.name + " to " + name;
					break;
				} while (FindNextFileW(find, &fd));
				FindClose(find);
				if (c.what == dll_check::state::misnamed)
					return c;
			}

			for (const place &p : elsewhere)
			{
				if (!is_file(win64 + p.path + file))
					continue;
				c.what = dll_check::state::misplaced;
				c.problem = name + " is in the wrong folder. Move it from " + p.name + " to " + home.name;
				return c;
			}
			c.problem = name + " is missing. Put it in " + home.name;
			return c;
		}

		bool contains(const std::string &s, const char *part) { return s.find(part) != std::string::npos; }

		std::string windows_version()
		{
			// GetVersionEx reports what the exe's manifest allows, this reports the real one
			using fn = LONG(WINAPI *)(OSVERSIONINFOW *);
			const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
			const fn get = ntdll != nullptr ? reinterpret_cast<fn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlGetVersion"))) : nullptr;
			OSVERSIONINFOW v = {};
			v.dwOSVersionInfoSize = sizeof(v);
			if (get == nullptr || get(&v) != 0)
				return "unknown version";
			char buf[64];
			snprintf(buf, sizeof(buf), "%s (build %lu)", v.dwMajorVersion == 10 && v.dwBuildNumber >= 22000 ? "11" : v.dwMajorVersion == 10 ? "10" : "older than 10", v.dwBuildNumber);
			return buf;
		}

		std::string version_or_unknown(const std::string &v) { return v.empty() ? "(version unknown)" : v; }

		// Where the companion script can be: UE4SS lives in Win64\ue4ss, or straight in Win64 in older set-ups
		std::string script_problem(const std::wstring &win64)
		{
			for (const wchar_t *mods : { L"ue4ss\\Mods\\", L"Mods\\" })
				if (is_file(win64 + mods + L"AincradDLSS\\Scripts\\main.lua"))
					return std::string();
			return "the mod's script is missing from ue4ss\\Mods\\AincradDLSS\\Scripts";
		}

		std::string ue4ss_version(const std::wstring &win64, bool &found)
		{
			for (const wchar_t *file : { L"ue4ss\\UE4SS.dll", L"UE4SS.dll" })
			{
				if (!is_file(win64 + file))
					continue;
				found = true;
				return file_version(win64 + file);
			}
			found = false;
			return std::string();
		}

		uint64_t process_start()
		{
			FILETIME created = {}, a, b, c;
			GetProcessTimes(GetCurrentProcess(), &created, &a, &b, &c);
			return (uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime;
		}

		// The script writes AincradDLSS.script.txt ("version=0.20") at its first check of the settings.
		// A file older than this process is from an earlier launch.
		bool script_reported(const std::wstring &win64, std::string &version)
		{
			static const uint64_t started = process_start();
			const std::wstring path = win64 + L"AincradDLSS.script.txt";
			WIN32_FILE_ATTRIBUTE_DATA d = {};
			if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d))
				return false;
			if (((uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime) < started)
				return false;
			FILE *const f = _wfopen(path.c_str(), L"r");
			if (f == nullptr)
				return false;
			char line[64] = {};
			const bool read = fgets(line, sizeof(line), f) != nullptr;
			fclose(f);
			if (!read || strncmp(line, "version=", 8) != 0)
				return false;   // caught it half written: next check
			version = line + 8;
			while (!version.empty() && (version.back() == '\n' || version.back() == '\r'))
				version.pop_back();
			return !version.empty();
		}
	}

	gpu_info gpu_describe(ID3D12Device *device)
	{
		gpu_info g;
		IDXGIFactory4 *factory = nullptr;
		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
			return g;
		IDXGIAdapter1 *adapter = nullptr;
		DXGI_ADAPTER_DESC1 desc = {};
		if (SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) && SUCCEEDED(adapter->GetDesc1(&desc)))
		{
			g.vendor = desc.VendorId;
			g.name = narrow(desc.Description);
			LARGE_INTEGER v = {};
			if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v)))
			{
				const unsigned a = HIWORD(v.HighPart), b = LOWORD(v.HighPart), c = HIWORD(v.LowPart), d = LOWORD(v.LowPart);
				char buf[64];
				snprintf(buf, sizeof(buf), "%u.%u.%u.%u", a, b, c, d);
				g.driver_raw = g.driver = buf;
				if (g.vendor == k_vendor_nvidia)
				{
					// NVIDIA's own number is the last five digits: 32.0.15.6636 -> 566.36
					const unsigned n = (c * 10000 + d) % 100000;
					snprintf(buf, sizeof(buf), "%u.%02u", n / 100, n % 100);
					g.driver = buf;
				}
			}
		}
		safe_release(adapter);
		safe_release(factory);
		return g;
	}

	dll_check check_dlss_dll(const std::wstring &win64)
	{
		// The streamline folder works too (dlss.cpp), but only without a copy next to the exe
		const wchar_t *const file = L"nvngx_dlss.dll";
		if (!is_file(win64 + file) && is_file(win64 + L"streamline\\" + file))
		{
			dll_check c = check_dll(win64, file, { L"streamline\\", "Win64\\streamline" }, {});
			c.in_streamline = true;
			return c;
		}
		return check_dll(win64, file, { L"", "Win64, next to the game's exe" }, {
			{ L"fsr\\", "the fsr folder" }, { L"ue4ss\\", "the ue4ss folder" },
			{ L"ue4ss\\Mods\\AincradDLSS\\", "ue4ss\\Mods\\AincradDLSS" }, { L"AincradDLSS_docs\\", "the AincradDLSS_docs folder" },
			{ L"lib\\Windows_x86_64\\rel\\", "lib\\Windows_x86_64\\rel" }, { L"..\\", "the Binaries folder" },
			{ L"..\\..\\", "the inner EchoesofAincrad folder" }, { L"..\\..\\..\\", "the game's main folder" } });
	}

	dll_check check_framegen_dll(const std::wstring &win64)
	{
		return check_dll(win64, L"nvngx_dlssg.dll", { L"streamline\\", "Win64\\streamline" }, {
			{ L"", "Win64" }, { L"fsr\\", "the fsr folder" }, { L"ue4ss\\", "the ue4ss folder" },
			{ L"AincradDLSS_docs\\", "the AincradDLSS_docs folder" }, { L"..\\", "the Binaries folder" },
			{ L"..\\..\\", "the inner EchoesofAincrad folder" }, { L"..\\..\\..\\", "the game's main folder" } });
	}

	std::string explain_dlss_refusal(const dlss_refusal &r, bool &can_fix)
	{
		can_fix = true;
		const std::string code = r.code.empty() ? std::string() : " (NVIDIA's code: " + r.code + ")";
		// A card called RTX is never blamed, whatever NGX says: its check can also fail for other reasons.
		if (!contains(r.gpu.name, "RTX") && (r.card_unsupported || contains(r.gpu.name, "GTX")))
		{
			can_fix = false;
			return "DLSS needs an NVIDIA RTX card, this is " + (r.gpu.name.empty() ? std::string("a different one") : r.gpu.name);
		}
		if (r.needs_driver)
			return "Your NVIDIA driver" + (r.gpu.driver.empty() ? std::string() : " (" + r.gpu.driver + ")") + " is too old for DLSS. " +
				(r.min_driver.empty() ? "Install a newer one" : "Install " + r.min_driver + " or newer");
		if (r.dll.what != dll_check::state::ok)
			return r.dll.problem;
		if (r.windows_unsupported)
			return "This version of Windows is too old for DLSS" + code;
		if (r.out_of_date)
			return "Your NVIDIA driver" + (r.gpu.driver.empty() ? std::string() : " (" + r.gpu.driver + ")") + " or nvngx_dlss.dll" +
				(r.dll.version.empty() ? std::string() : " (" + r.dll.version + ")") + " is too old. Update the driver first" + code;
		if (r.not_found)   // the DLL is in place (checked above), so a new driver or download won't help
			return "NVIDIA's software didn't find nvngx_dlss.dll, although it is in the right folder" + code + ". Restart the game; if it stays, report it with AincradDLSS.log";
		return "NVIDIA's software refused to start DLSS" + code + ". Update the graphics driver, then download nvngx_dlss.dll again";
	}

	void diag_log_setup(ID3D12Device *device)
	{
		{
			// Engines create short-lived devices while they pick a card: one block per card is enough
			static std::mutex mutex;
			static std::vector<uint64_t> seen;
			const LUID l = device->GetAdapterLuid();
			const uint64_t id = (uint64_t(uint32_t(l.HighPart)) << 32) | l.LowPart;
			std::lock_guard<std::mutex> lock(mutex);
			if (std::find(seen.begin(), seen.end(), id) != seen.end())
				return;
			seen.push_back(id);
		}

		const std::wstring &dir = module_dir();
		const gpu_info gpu = gpu_describe(device);
		wchar_t reshade_path[MAX_PATH] = {};
		GetModuleFileNameW(reshade::internal::get_reshade_module_handle(), reshade_path, MAX_PATH);

		logf("---- setup (include this when you report a problem) ----");
		logf("setup: Aincrad DLSS " ADLSS_VERSION ", ReShade %s, Windows %s", version_or_unknown(file_version(reshade_path)).c_str(), windows_version().c_str());
		logf("setup: graphics card: %s (vendor 0x%04X), driver %s%s", gpu.name.empty() ? "unknown" : gpu.name.c_str(), gpu.vendor,
			gpu.driver.empty() ? "unknown" : gpu.driver.c_str(), gpu.driver != gpu.driver_raw ? (" (" + gpu.driver_raw + ")").c_str() : "");

		const dll_check dlss = check_dlss_dll(dir), fg = check_framegen_dll(dir);
		logf("setup: DLSS: %s", dlss.what == dll_check::state::ok ? ("nvngx_dlss.dll " + version_or_unknown(dlss.version) + (dlss.in_streamline ? ", in the streamline folder" : "")).c_str() : dlss.problem.c_str());
		const std::wstring interposer = dir + L"streamline\\sl.interposer.dll";
		logf("setup: DLSS Frame Generation: %s; Streamline %s", fg.what == dll_check::state::ok ? ("nvngx_dlssg.dll " + version_or_unknown(fg.version)).c_str() : fg.problem.c_str(),
			is_file(interposer) ? version_or_unknown(file_version(interposer)).c_str() : "is missing from Win64\\streamline");
		const std::wstring fsr = dir + L"fsr\\amd_fidelityfx_upscaler_dx12.dll";
		logf("setup: FSR: %s", is_file(fsr) ? version_or_unknown(file_version(fsr)).c_str() : "not installed (normal with the DLSS-only download)");

		bool ue4ss = false;
		const std::string ue4ss_ver = ue4ss_version(dir, ue4ss);
		const std::string script = script_problem(dir);
		logf("setup: UE4SS: %s; %s", ue4ss ? version_or_unknown(ue4ss_ver).c_str() : "not found", script.empty() ? "the mod's script is installed, whether it runs is logged below" : script.c_str());
		logf("---- end of setup ----");
	}

	void diag_on_present()
	{
		static std::atomic<bool> done{ false };
		if (done.load(std::memory_order_relaxed))
			return;
		static std::mutex mutex;
		std::lock_guard<std::mutex> lock(mutex);
		static uint64_t first = 0, next = 0;
		static bool warned = false;
		const uint64_t now = GetTickCount64();
		if (first == 0)
			first = now;
		if (now < next || done)
			return;
		next = now + 3000;

		const std::wstring &dir = module_dir();
		std::string version;
		if (script_reported(dir, version))
		{
			done = true;
			std::string warning;
			if (version != ADLSS_VERSION_NUMBER)
				warning = "The mod's UE4SS script is version " + version + " but the add-on is " ADLSS_VERSION_NUMBER ". Copy the whole Game folder of the download again.";
			logf("setup: UE4SS script is running (version %s)%s", version.c_str(), warning.empty() ? "" : ", which doesn't match the add-on");
			status_update([&](status &s) { s.script_problem = warning; });
			return;
		}
		// The first launch after a game update can compile shaders for a while before scripts run
		if (warned || now - first < 60000)
			return;
		warned = true;
		std::string why = script_problem(dir);
		if (why.empty())
		{
			const HMODULE loaded = GetModuleHandleW(L"UE4SS.dll");
			why = loaded == nullptr ? "UE4SS isn't installed or didn't load" : "UE4SS is loaded, but the mod's script didn't start or is from an older version (see UE4SS.log)";
		}
		logf("setup: UE4SS script is NOT running after a minute: %s", why.c_str());
		status_update([&](status &s) { s.script_problem = "The mod's UE4SS script isn't running: " + why + ". Without it the render scale and the smooth motion settings do nothing."; });
	}

	namespace
	{
		bool crowd_read(uint64_t address, void *to, size_t size)
		{
			SIZE_T n = 0;
			return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(uintptr_t(address)), to, size, &n) && n == size;
		}
		bool crowd_write(uint64_t address, const void *from, size_t size)
		{
			SIZE_T n = 0;
			return WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void *>(uintptr_t(address)), from, size, &n) && n == size;
		}
	}

	// UE4SS scripts can't reach past the first entry of the game's fixed-size arrays, so the script asks for a longer
	// crowd swap distance through AincradDLSS.crowd.txt, and only switches to the changed quality set once
	// AincradDLSS.crowd_ok.txt says it was written. See crowd_memory.hpp.
	void diag_crowd_on_present()
	{
		static std::mutex mutex;
		static uint64_t next = 0;
		static std::string last_problem;
		std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
		if (!lock.owns_lock())
			return;
		const uint64_t now = GetTickCount64();
		if (now < next)
			return;
		next = now + 1000;

		const std::wstring path = module_dir() + L"AincradDLSS.crowd.txt";
		WIN32_FILE_ATTRIBUTE_DATA d = {};
		if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d))
			return;
		static const uint64_t started = process_start();
		if (((uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime) < started)
		{
			DeleteFileW(path.c_str());   // from an earlier launch, those addresses mean nothing now
			return;
		}
		crowd_request r;
		int id = 0;
		bool complete = false;
		if (FILE *const f = _wfopen(path.c_str(), L"r"))
		{
			char line[96];
			while (fgets(line, sizeof(line), f) != nullptr)
			{
				unsigned long long a = 0;
				if (sscanf(line, "trait=%llx", &a) == 1) r.trait = a;
				else if (sscanf(line, "struct=%llx", &a) == 1) r.fragment_struct = a;
				else if (sscanf(line, "subsystem=%llx", &a) == 1) r.subsystems.push_back(a);
				else if (sscanf(line, "id=%d", &id) == 1 || sscanf(line, "slot=%d", &r.slot) == 1 ||
					sscanf(line, "distance=%d", &r.distance) == 1 || sscanf(line, "count=%d", &r.count) == 1) {}
				complete |= strncmp(line, "end", 3) == 0;
			}
			fclose(f);
		}
		if (!complete)
			return;   // caught it half written: next check

		const crowd_result result = crowd_apply(r, { crowd_read, crowd_write });
		if (result.written == 0 || !result.problem.empty())
		{
			// The script withdraws the request if this goes on for long
			if (result.problem != last_problem)
				logf("crowd: not changed yet: %s", result.problem.c_str());
			last_problem = result.problem;
			return;
		}
		last_problem.clear();
		DeleteFileW(path.c_str());
		if (FILE *const f = _wfopen((module_dir() + L"AincradDLSS.crowd_ok.txt").c_str(), L"w"))
		{
			fprintf(f, "id=%d\n", id);
			fclose(f);
		}
		if (r.distance > 0)
			logf("crowd: quality set %d now swaps to static meshes at %d cm, up to %d simpler characters (%d crowds)", r.slot, r.distance, r.count, result.written);
		else
			logf("crowd: quality set %d has the game's own values again (%d crowds)", r.slot, result.written);
		const crowd_lod_params &p = result.cinematic;
		logf("crowd: cinematic characters: %s. The game's own: in view %.0f %.0f %.0f %.0f cm, out of view %.0f %.0f %.0f %.0f cm, most at once %d %d %d %d",
			result.cinematic_state.c_str(), p.visible[0], p.visible[1], p.visible[2], p.visible[3], p.base[0], p.base[1], p.base[2], p.base[3],
			p.max_count[0], p.max_count[1], p.max_count[2], p.max_count[3]);
	}
}
