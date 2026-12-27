// Start-up checks: what is installed, which driver runs, and why DLSS or the UE4SS script doesn't work.
// Everything here runs once (the script check: every few seconds until the script reports in).
#pragma once
#include "common.hpp"

namespace adlss
{
	struct gpu_info
	{
		uint32_t vendor = 0;
		std::string name;
		std::string driver;       // "566.36" on NVIDIA, the raw file version elsewhere, "" = unknown
		std::string driver_raw;   // "32.0.15.6636"
	};
	gpu_info gpu_describe(ID3D12Device *device);

	struct dll_check
	{
		enum class state { ok, missing, misplaced, misnamed, broken } what = state::missing;
		std::string version;      // file version, "" = the file doesn't say
		std::string problem;      // for the player, empty when ok
		bool in_streamline = false;   // nvngx_dlss.dll only: used from Win64\streamline, it isn't next to the exe
	};
	// win64 = the folder of the game's exe, with trailing backslash
	dll_check check_dlss_dll(const std::wstring &win64);
	dll_check check_framegen_dll(const std::wstring &win64);

	// What is known once NVIDIA has refused DLSS
	struct dlss_refusal
	{
		gpu_info gpu;
		dll_check dll;
		bool needs_driver = false;        // NVIDIA's own flag
		std::string min_driver;           // "" = not given
		bool out_of_date = false;         // init result: driver or DLL too old
		bool not_found = false;           // init result: NGX didn't find the DLL
		bool card_unsupported = false;    // from NGX's requirements check
		bool windows_unsupported = false;
		std::string code;                 // NVIDIA's error, "" = not given
	};
	// One sentence for the menu. can_fix = false when the card itself is the reason.
	std::string explain_dlss_refusal(const dlss_refusal &r, bool &can_fix);

	// The "setup" block in AincradDLSS.log. Logged once per graphics card.
	void diag_log_setup(ID3D12Device *device);
	// Watches for the UE4SS script's sign of life. Call once per presented frame.
	void diag_on_present();
	// Changes the crowd's swap distance when the UE4SS script asks (crowd_distance). Call once per presented frame.
	void diag_crowd_on_present();
}
