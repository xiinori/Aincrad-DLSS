// Aincrad DLSS - a ReShade add-on that replaces Unreal Engine 5.3 TSR with NVIDIA DLSS or AMD FSR.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <atomic>
#include <functional>

// ImGui must be visible wherever reshade.hpp is included: reshade::register_addon (main.cpp) is what
// fetches ReShade's ImGui function table, and only does so when IMGUI_VERSION_NUM is defined.
// (v0.2 crashed on opening the ReShade menu because main.cpp didn't see it.)
#ifndef ImTextureID
#define ImTextureID ImU64
#endif
#include <imgui.h>
#include <reshade.hpp>

// The number is also in ue4ss/AincradDLSS/Scripts/main.lua (SCRIPT_VERSION); release/make_release.sh checks that they match.
#define ADLSS_VERSION_NUMBER "0.22.4"
#define ADLSS_VERSION ADLSS_VERSION_NUMBER " test 1"   // a test build adds a suffix: ADLSS_VERSION_NUMBER " test 1"

namespace adlss
{
	using namespace reshade::api;

	// Log file next to the add-on (AincradDLSS.log) plus the ReShade log.
	void log_open(const std::wstring &dir);
	void log_close();
	void logf(const char *fmt, ...);
	// Rate limited: logs the first `first` calls with this key, then every `every`-th.
	bool log_gate(const char *key, uint32_t first = 10, uint32_t every = 600);

	// Directory the add-on DLL lives in, with trailing backslash.
	const std::wstring &module_dir();
	void set_module(HMODULE module);

	constexpr uint32_t k_vendor_nvidia = 0x10DE;   // PCI vendor id

	struct uint2 { uint32_t x = 0, y = 0; bool operator==(const uint2 &o) const { return x == o.x && y == o.y; } bool operator!=(const uint2 &o) const { return !(*this == o); } };
	struct int2 { int32_t x = 0, y = 0; };
	struct float2 { float x = 0, y = 0; };
}
