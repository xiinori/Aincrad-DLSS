#include "fsr.hpp"
#include "ffx_runtime.hpp"
#include <algorithm>
#include <cctype>
#include <cfloat>

#include "../third_party/ffx/upscalers/include/ffx_upscale.h"
#include "../third_party/ffx/api/include/dx12/ffx_api_dx12.h"

namespace adlss
{
	ffx_functions g_ffx;

	const char *ffx_result_name(ffxReturnCode_t r)
	{
		switch (r)
		{
		case FFX_API_RETURN_OK: return "ok";
		case FFX_API_RETURN_ERROR: return "error";
		case FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE: return "unknown descriptor type";
		case FFX_API_RETURN_ERROR_RUNTIME_ERROR: return "D3D12 runtime error";
		case FFX_API_RETURN_NO_PROVIDER: return "no FSR version for this graphics card, or a DLL is missing";
		case FFX_API_RETURN_ERROR_MEMORY: return "out of memory";
		case FFX_API_RETURN_ERROR_PARAMETER: return "invalid parameter";
		case FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE: return "descriptor type too new for this FSR version";
		default: return "unknown error";
		}
	}

	void ffx_on_message(uint32_t type, const wchar_t *message)
	{
		if (message == nullptr || !log_gate("fsr_message", 30, 600))
			return;
		char text[512] = {};
		WideCharToMultiByte(CP_UTF8, 0, message, -1, text, sizeof(text) - 1, nullptr, nullptr);
		logf("FSR %s: %s", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", text);
	}

	// AMD marks versions that come from the graphics driver with a trailing " *"; that is kept
	std::string ffx_display_name(const std::string &name)
	{
		return !name.empty() && isdigit(static_cast<unsigned char>(name[0])) ? "FSR " + name : name;
	}

	std::string ffx_context_version(ffxContext *context)
	{
		ffxQueryGetProviderVersion v = {};
		v.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
		return g_ffx.query(context, &v.header) == FFX_API_RETURN_OK && v.versionName ? v.versionName : "";
	}

	bool ffx_load(const std::wstring &dir, std::string &error)
	{
		static std::mutex mutex;
		static bool tried = false;
		static std::string problem;
		std::lock_guard<std::mutex> lock(mutex);
		if (!tried)
		{
			tried = true;
			// AMD's loader looks for its other DLLs next to the game's exe and then next to itself
			const std::wstring path = dir + L"fsr\\amd_fidelityfx_loader_dx12.dll";
			if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
				problem = "fsr\\amd_fidelityfx_loader_dx12.dll is missing next to the game's exe";
			else if (const HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))
			{
				g_ffx.create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(module, "ffxCreateContext"));
				g_ffx.destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(module, "ffxDestroyContext"));
				g_ffx.configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(module, "ffxConfigure"));
				g_ffx.query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(module, "ffxQuery"));
				g_ffx.dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(module, "ffxDispatch"));
				if (!g_ffx.create || !g_ffx.destroy || !g_ffx.configure || !g_ffx.query || !g_ffx.dispatch)
					problem = "amd_fidelityfx_loader_dx12.dll doesn't have the expected functions";
			}
			else
				problem = "could not load amd_fidelityfx_loader_dx12.dll (Windows error " + std::to_string(GetLastError()) + ")";
		}
		error = problem;
		return problem.empty();
	}

	namespace
	{
		// "4.1.2", "FSR 4.1.2 *" -> 4001002 (0 if there is no version in it)
		uint32_t version_number(const std::string &name)
		{
			const size_t at = name.find_first_of("0123456789");
			unsigned major = 0, minor = 0, patch = 0;
			if (at == std::string::npos || sscanf(name.c_str() + at, "%u.%u.%u", &major, &minor, &patch) < 1)
				return 0;
			return major * 1000000 + minor * 1000 + patch;
		}
	}

	// AMD's API may keep pointers to the creation structs, so they live as long as the context.
	struct fsr_upscaler::context
	{
		ffxContext handle = nullptr;
		ffxCreateContextDescUpscale upscale = {};
		ffxCreateContextDescUpscaleVersion api_version = {};
		ffxCreateBackendDX12Desc backend = {};
		ffxOverrideVersion version = {};
		uint2 render, upscaled;
		uint32_t flags = 0;
		bool force_fsr3 = false;
		uint32_t number = 0;

		~context()
		{
			if (handle != nullptr && g_ffx.destroy != nullptr)
				g_ffx.destroy(&handle, nullptr);
		}
	};

	fsr_upscaler::fsr_upscaler() = default;
	fsr_upscaler::~fsr_upscaler() { shutdown(); }

	// A frame without an upscaled image shows an old one, so don't keep trying for long
	void fsr_upscaler::count_failure(bool fsr3)
	{
		if (++_failures < 3)
			return;
		_failures = 0;
		release_context();
		if (!fsr3 && _fsr3_id != 0)
		{
			_newest_failed = true;
			logf("the newest FSR version failed 3 times in a row, switching to FSR 3.1");
		}
		else
		{
			_gave_up = true;
			logf("FSR failed 3 times in a row, giving up on it");
		}
	}

	bool fsr_upscaler::fail(const std::string &why)
	{
		_problem = why;
		logf("FSR: %s", why.c_str());
		return false;
	}

	bool fsr_upscaler::ensure_loaded(ID3D12Device *device, const std::wstring &dir)
	{
		if (_tried)
			return _loaded;
		_tried = true;
		_device = device;

		std::string error;
		if (!ffx_load(dir, error))
			return fail(error);

		// Versions this card can run. Ids and names are read in one call: their order can differ between calls.
		uint64_t ids[32] = {};
		const char *names[32] = {};
		uint64_t count = 0;
		ffxQueryDescGetVersions q = {};
		q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
		q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		q.device = device;
		q.outputCount = &count;
		ffxReturnCode_t r = g_ffx.query(nullptr, &q.header);
		if (r == FFX_API_RETURN_OK && count > 0)
		{
			count = std::min<uint64_t>(count, 32);
			q.versionIds = ids;
			q.versionNames = names;
			r = g_ffx.query(nullptr, &q.header);
		}
		if (r != FFX_API_RETURN_OK || count == 0)
			return fail(std::string("no usable FSR version (") + ffx_result_name(r) + "). Is fsr\\amd_fidelityfx_upscaler_dx12.dll there?");

		std::vector<std::pair<uint32_t, std::string>> list;
		uint32_t best3 = 0;
		for (uint64_t i = 0; i < std::min<uint64_t>(count, 32); ++i)
		{
			const std::string name = names[i] ? names[i] : "";
			const uint32_t number = version_number(name);
			list.push_back({ number, ffx_display_name(name) });
			if (number / 1000000 == 3 && number > best3)
			{
				best3 = number;
				_fsr3_id = ids[i];
			}
		}
		std::stable_sort(list.begin(), list.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
		for (const auto &v : list)
			_available += (_available.empty() ? "" : ", ") + v.second;
		logf("FSR loaded, versions this graphics card can run: %s", _available.c_str());
		_loaded = true;
		return true;
	}

	bool fsr_upscaler::ensure_context(const fsr_frame &f, bool force_fsr3, uint32_t flags)
	{
		if (_context != nullptr && _context->render == f.render && _context->upscaled == f.upscaled && _context->flags == flags && _context->force_fsr3 == force_fsr3)
			return true;
		release_context();

		auto c = std::make_unique<context>();
		c->render = f.render;
		c->upscaled = f.upscaled;
		c->flags = flags;
		c->force_fsr3 = force_fsr3;
		c->upscale.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		c->upscale.header.pNext = &c->api_version.header;
		c->upscale.flags = flags;
		c->upscale.maxRenderSize = { f.render.x, f.render.y };
		c->upscale.maxUpscaleSize = { f.upscaled.x, f.upscaled.y };
		c->upscale.fpMessage = &ffx_on_message;
		c->api_version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
		c->api_version.header.pNext = &c->backend.header;
		c->api_version.version = FFX_UPSCALER_VERSION;
		c->backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
		c->backend.device = _device;
		// No override = AMD's API picks the newest version for this card, a newer one in the driver included
		if (force_fsr3)
		{
			c->version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
			c->version.versionId = _fsr3_id;
			c->backend.header.pNext = &c->version.header;
		}

		const ffxReturnCode_t r = g_ffx.create(&c->handle, &c->upscale.header, nullptr);
		if (r != FFX_API_RETURN_OK || c->handle == nullptr)
		{
			c->handle = nullptr;
			return fail(std::string("could not start (") + ffx_result_name(r) + ")");
		}

		const std::string name = ffx_context_version(&c->handle);
		c->number = version_number(name);
		_version = name.empty() ? "FSR" : ffx_display_name(name);
		logf("create %s: render %ux%u -> output %ux%u, flags 0x%X", _version.c_str(), f.render.x, f.render.y, f.upscaled.x, f.upscaled.y, flags);
		_context = std::move(c);
		_reset_next = true;
		return true;
	}

	bool fsr_upscaler::evaluate(const fsr_frame &f, bool force_fsr3, bool auto_exposure, bool debug)
	{
		if (!_loaded || _gave_up)
			return false;
		force_fsr3 = (force_fsr3 || _newest_failed) && _fsr3_id != 0;

		uint32_t flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
		if (auto_exposure)
			flags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
		if (debug)
			flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
		if (!ensure_context(f, force_fsr3, flags))
		{
			count_failure(force_fsr3);
			return false;
		}

		ffxDispatchDescUpscale d = {};
		d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
		d.commandList = f.cl;
		d.color = ffxApiGetResourceDX12(f.color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		d.depth = ffxApiGetResourceDX12(f.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		d.motionVectors = ffxApiGetResourceDX12(f.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		// FSR 4 works out by itself where not to trust earlier frames; FSR 3 benefits from the mask
		if (f.reactive != nullptr && _context->number < 4000000)
			d.reactive = ffxApiGetResourceDX12(f.reactive, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		d.output = ffxApiGetResourceDX12(f.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
		d.jitterOffset = { f.jitter.x, f.jitter.y };
		d.motionVectorScale = { f.mv_scale.x, f.mv_scale.y };
		d.renderSize = { f.render.x, f.render.y };
		d.upscaleSize = { f.upscaled.x, f.upscaled.y };
		d.enableSharpening = false;   // our finalize pass sharpens, for DLSS and FSR alike
		d.frameTimeDelta = f.frame_ms;
		d.preExposure = f.pre_exposure;
		d.reset = f.reset || _reset_next;
		// Reversed, infinite depth: FSR takes the real near plane as "far", as AMD's own Unreal plugin does
		d.cameraNear = FLT_MAX;
		d.cameraFar = f.near_plane;
		d.cameraFovAngleVertical = f.fov_y;
		d.viewSpaceToMetersFactor = 0.01f;   // Unreal units are centimetres

		const ffxReturnCode_t r = g_ffx.dispatch(&_context->handle, &d.header);
		const bool ok = r == FFX_API_RETURN_OK;
		++_evaluations;
		if (!ok || log_gate("fsr_evaluate", 5, 1200))
			logf("%s #%llu: %s render %ux%u -> %ux%u, jitter (%+.4f, %+.4f), mv scale (%.1f, %.1f), %.2f ms, near %.2f, fov %.3f, reset %d, reactive %s",
				_version.c_str(), static_cast<unsigned long long>(_evaluations), ffx_result_name(r), f.render.x, f.render.y, f.upscaled.x, f.upscaled.y,
				f.jitter.x, f.jitter.y, f.mv_scale.x, f.mv_scale.y, f.frame_ms, f.near_plane, f.fov_y, d.reset ? 1 : 0, d.reactive.resource ? "yes" : "no");
		if (!ok)
		{
			_problem = std::string("FSR failed: ") + ffx_result_name(r);
			count_failure(force_fsr3);
			return false;
		}
		_failures = 0;
		_reset_next = false;
		return true;
	}

	void fsr_upscaler::release_context()
	{
		if (_context != nullptr)
			_retired.push_back({ std::move(_context), _frame });
		_context.reset();
	}

	void fsr_upscaler::on_present()
	{
		++_frame;
		// Contexts that were replaced are destroyed once the GPU can no longer be using them
		_retired.erase(std::remove_if(_retired.begin(), _retired.end(), [this](const auto &r) { return _frame - r.second > 8; }), _retired.end());
	}

	void fsr_upscaler::shutdown()
	{
		_context.reset();
		_retired.clear();
		_loaded = false;
	}
}
