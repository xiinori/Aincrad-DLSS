// AMD's FSR SDK DLLs (Win64\fsr), shared by FSR upscaling and FSR frame generation.
#pragma once
#include "common.hpp"
#include "../third_party/ffx/api/include/ffx_api.h"

namespace adlss
{
	struct ffx_functions
	{
		PfnFfxCreateContext create = nullptr;
		PfnFfxDestroyContext destroy = nullptr;
		PfnFfxConfigure configure = nullptr;
		PfnFfxQuery query = nullptr;
		PfnFfxDispatch dispatch = nullptr;
	};
	extern ffx_functions g_ffx;

	// Loads AMD's loader from <dir>\fsr\ once; it stays loaded for the life of the process.
	bool ffx_load(const std::wstring &dir, std::string &error);
	const char *ffx_result_name(ffxReturnCode_t r);
	void ffx_on_message(uint32_t type, const wchar_t *message);
	// "3.1.6" -> "FSR 3.1.6" (names that aren't a bare version are kept)
	std::string ffx_display_name(const std::string &name);
	// The version a context runs, "" if it doesn't say
	std::string ffx_context_version(ffxContext *context);
}
