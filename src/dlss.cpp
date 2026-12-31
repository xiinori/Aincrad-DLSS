#include "dlss.hpp"
#include "framegen.hpp"
#include "status.hpp"
#include "diag.hpp"
#include <shader_prep.h>   // generated from shaders/prep.hlsl by build_prep_shader.bat
#include "shader_finalize.h"
#include "shader_copy_velocity.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>
#include <algorithm>
#include <cstring>

namespace adlss
{
	static const char k_project_id[] = "e0935199-9b82-400b-8baf-2ef676037471";

	static const char *ngx_result_str(NVSDK_NGX_Result r)
	{
		static thread_local char buf[256];
		const wchar_t *w = GetNGXResultAsString(r);
		if (w == nullptr)
		{
			snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(r));
			return buf;
		}
		char tmp[200] = {};
		WideCharToMultiByte(CP_UTF8, 0, w, -1, tmp, sizeof(tmp) - 1, nullptr, nullptr);
		snprintf(buf, sizeof(buf), "0x%08X %s", static_cast<unsigned>(r), tmp);
		return buf;
	}

	static void NVSDK_CONV ngx_log_callback(const char *message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
	{
		std::string m(message ? message : "");
		while (!m.empty() && (m.back() == '\n' || m.back() == '\r'))
			m.pop_back();
		// NGX at its normal level prints ~200 lines of start-up chatter, plus "errors" that are expected
		// (no nvngx.dll next to the game, other NGX features not in the model cache). Keep only real
		// problems unless the verbose log is on.
		if (!config_get().debug_log)
		{
			const bool error = m.find("error") != std::string::npos || m.find("fail") != std::string::npos;
			const bool benign = m.find("failed to load NGXCore") != std::string::npos || m.find("from cache") != std::string::npos ||
				m.find("override module") != std::string::npos;
			if (!error || benign)
				return;
		}
		logf("NGX %s", m.c_str());
	}

	template <typename T> static void safe_release(T *&p) { if (p) { p->Release(); p = nullptr; } }

	// ==========================================================================================
	void dlss_engine::retry_backends()
	{
		_ngx_runtime_failures.clear();
		_ngx_runtime_problem.clear();
		_fsr.retry();
		invalidate_history();
	}

	bool dlss_engine::ensure_ready(device *dev, const config &cfg)
	{
		if (!_request_known || cfg.upscaler != _last_request.upscaler || cfg.render_scale != _last_request.render_scale ||
			cfg.render_preset != _last_request.render_preset || cfg.auto_exposure != _last_request.auto_exposure)
		{
			if (_request_known)
				retry_backends();
			_last_request = cfg;
			_request_known = true;
		}
		if (_ready)
		{
			const backend b = choose_backend(cfg);
			if (b != _backend)
			{
				// Switched in the menu: free what the other one holds once the GPU is done with it
				if (_backend == backend::dlss && _feature != nullptr)
				{
					_retired.push_back({ _feature, _frame });
					_feature = nullptr;
				}
				if (_backend == backend::fsr)
					_fsr.release_context();
				_backend = b;
				_reset_next = true;
				logf("upscaler: %s%s%s", b == backend::dlss ? "DLSS" : b == backend::fsr ? "FSR" : "none", _note.empty() ? "" : ", ", _note.c_str());
			}
			// Keep the engine available for a deliberate retry; only setup failures
			// (missing device, our shaders/heap) are fatal for this session.
			return b != backend::none;
		}
		if (_failed)
			return false;

		_device = dev;
		_d3d = reinterpret_cast<ID3D12Device *>(dev->get_native());
		if (_d3d == nullptr)
		{
			logf("init: no D3D12 device");
			_failed = true;
			return false;
		}

		// ---- our descriptor heap and pipelines -----------------------------------------------
		D3D12_DESCRIPTOR_HEAP_DESC hd = {};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		hd.NumDescriptors = 1024;   // ring; each frame uses ~10, so a slot is reused ~100 frames later
		hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (FAILED(_d3d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap))))
		{
			logf("init: CreateDescriptorHeap failed");
			_failed = true;
			return false;
		}
		_heap_size = hd.NumDescriptors;
		_descriptor_size = _d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

		if (!create_pipelines() || !create_counts())
		{
			_failed = true;
			return false;
		}

		_timer.create(_d3d);
		_ready = true;
		logf("init: ready");
		return ensure_ready(dev, cfg);   // now pick the upscaler
	}

	// One value from NGX's capability list: "1", or "? (0xBAD...)" when it can't be read
	static std::string read_capability(NVSDK_NGX_Parameter *caps, const char *name, int &value, bool &ok)
	{
		const NVSDK_NGX_Result r = NVSDK_NGX_Parameter_GetI(caps, name, &value);
		ok = NVSDK_NGX_SUCCEED(r);
		return ok ? std::to_string(value) : std::string("? (") + ngx_result_str(r) + ")";
	}

	// Asks NGX what DLSS needs. Only used after DLSS was refused, to say why.
	static void check_requirements(ID3D12Device *d3d, const NVSDK_NGX_FeatureCommonInfo &info, dlss_refusal &why)
	{
		IDXGIFactory4 *factory = nullptr;
		IDXGIAdapter1 *adapter = nullptr;
		if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid(d3d->GetAdapterLuid(), IID_PPV_ARGS(&adapter))))
		{
			NVSDK_NGX_FeatureDiscoveryInfo di = {};
			di.SDKVersion = NVSDK_NGX_Version_API;
			di.FeatureID = NVSDK_NGX_Feature_SuperSampling;
			di.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
			di.Identifier.v.ProjectDesc.ProjectId = k_project_id;
			di.Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_UNREAL;
			di.Identifier.v.ProjectDesc.EngineVersion = "5.3";
			di.ApplicationDataPath = module_dir().c_str();
			di.FeatureInfo = &info;
			NVSDK_NGX_FeatureRequirement need = {};
			const NVSDK_NGX_Result r = NVSDK_NGX_D3D12_GetFeatureRequirements(adapter, &di, &need);
			need.MinOSVersion[sizeof(need.MinOSVersion) - 1] = 0;
			const unsigned bits = static_cast<unsigned>(need.FeatureSupported);
			// 1 = check not present, 2 = driver, 4 = card, 8 = Windows, 16 = not implemented
			logf("DLSS requirements: %s, unsupported because 0x%X%s%s%s, needs card architecture 0x%X and Windows %s", ngx_result_str(r), bits,
				(bits & NVSDK_NGX_FeatureSupportResult_DriverVersionUnsupported) ? " driver" : "", (bits & NVSDK_NGX_FeatureSupportResult_AdapterUnsupported) ? " card" : "",
				(bits & NVSDK_NGX_FeatureSupportResult_OSVersionBelowMinimumSupported) ? " Windows" : "", need.MinHWArchitecture, need.MinOSVersion);
			if (NVSDK_NGX_SUCCEED(r))
			{
				why.needs_driver |= (bits & NVSDK_NGX_FeatureSupportResult_DriverVersionUnsupported) != 0;
				why.card_unsupported = (bits & NVSDK_NGX_FeatureSupportResult_AdapterUnsupported) != 0;
				why.windows_unsupported = (bits & NVSDK_NGX_FeatureSupportResult_OSVersionBelowMinimumSupported) != 0;
			}
		}
		safe_release(adapter);
		safe_release(factory);
	}

	// Starts NVIDIA NGX and checks that DLSS runs on this graphics card. Tried once.
	bool dlss_engine::start_ngx()
	{
		if (_ngx_tried)
			return _ngx_ready;
		_ngx_tried = true;

		dlss_refusal why;
		why.gpu = gpu_describe(_d3d);
		if (why.gpu.vendor != 0 && why.gpu.vendor != k_vendor_nvidia)
		{
			_ngx_problem = "DLSS needs an NVIDIA RTX card";
			return false;
		}

		// ---- NGX ------------------------------------------------------------------------------
		const std::wstring &dir = module_dir();
		// nvngx_dlss.dll belongs next to the exe. When it's only in the streamline folder, where players also put
		// nvngx_dlssg.dll, let NGX look there too. (With DLSS frame generation on, framegen.cpp already did.)
		static const std::wstring streamline = dir + L"streamline\\";
		const wchar_t *paths[] = { dir.c_str(), streamline.c_str() };
		NVSDK_NGX_FeatureCommonInfo info = {};
		info.PathListInfo.Path = paths;
		info.PathListInfo.Length = check_dlss_dll(dir).in_streamline ? 2 : 1;
		info.LoggingInfo.LoggingCallback = ngx_log_callback;
		info.LoggingInfo.MinimumLoggingLevel = config_get().debug_log ? NVSDK_NGX_LOGGING_LEVEL_VERBOSE : NVSDK_NGX_LOGGING_LEVEL_ON;
		info.LoggingInfo.DisableOtherLoggingSinks = true;

		const auto refused = [&](NVSDK_NGX_Result code, bool have_code) {
			if (have_code && NVSDK_NGX_FAILED(code))
			{
				why.code = ngx_result_str(code);
				why.out_of_date = code == NVSDK_NGX_Result_FAIL_OutOfDate;
				why.not_found = code == NVSDK_NGX_Result_FAIL_FeatureNotFound;
			}
			check_requirements(_d3d, info, why);
			why.dll = check_dlss_dll(dir);
			_ngx_problem = explain_dlss_refusal(why, _ngx_can_fix);
			logf("DLSS can't start: %s", _ngx_problem.c_str());
			return false;
		};

		NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID(k_project_id, NVSDK_NGX_ENGINE_TYPE_UNREAL, "5.3", dir.c_str(), _d3d, &info, NVSDK_NGX_Version_API);
		logf("NGX init: %s", ngx_result_str(r));
		if (NVSDK_NGX_FAILED(r))
			return refused(r, true);
		_ngx_initialized = true;

		NVSDK_NGX_Parameter *caps = nullptr;
		r = NVSDK_NGX_D3D12_GetCapabilityParameters(&caps);
		if (NVSDK_NGX_FAILED(r) || caps == nullptr)
		{
			logf("NGX GetCapabilityParameters: %s", ngx_result_str(r));
			return refused(r, true);
		}
		int available = 0, needs_driver = 0, init_result = 0, major = 0, minor = 0;
		bool have_available, have_needs, have_init, have_major, have_minor;
		const std::string available_text = read_capability(caps, NVSDK_NGX_Parameter_SuperSampling_Available, available, have_available);
		const std::string needs_text = read_capability(caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, needs_driver, have_needs);
		std::string init_text = read_capability(caps, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, init_result, have_init);
		read_capability(caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, major, have_major);
		read_capability(caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, minor, have_minor);
		NVSDK_NGX_D3D12_DestroyParameters(caps);
		const NVSDK_NGX_Result init_code = static_cast<NVSDK_NGX_Result>(init_result);
		if (have_init)
			init_text = ngx_result_str(init_code);
		if (have_major && have_minor && major > 0)
		{
			char buf[32];
			snprintf(buf, sizeof(buf), "%d.%02d", major, minor);
			why.min_driver = buf;
		}
		logf("DLSS available=%s needs_updated_driver=%s init_result=%s min_driver=%s", available_text.c_str(), needs_text.c_str(), init_text.c_str(),
			why.min_driver.empty() ? "?" : why.min_driver.c_str());
		if (!have_available || !available)
		{
			why.needs_driver = have_needs && needs_driver != 0;
			return refused(init_code, have_init);
		}

		r = NVSDK_NGX_D3D12_AllocateParameters(&_params);
		if (NVSDK_NGX_FAILED(r) || _params == nullptr)
		{
			logf("NGX AllocateParameters: %s", ngx_result_str(r));
			_ngx_problem = std::string("NVIDIA NGX did not start: ") + ngx_result_str(r);
			_ngx_can_fix = true;
			return false;
		}

		_ngx_ready = true;
		return true;
	}

	backend dlss_engine::choose_backend(const config &cfg)
	{
		_note.clear();
		const auto dlss_available = [&] { return !_ngx_runtime_failures.blocked() && start_ngx(); };
		const auto dlss_problem = [&]() -> const std::string & {
			return _ngx_runtime_failures.blocked() ? _ngx_runtime_problem : _ngx_problem;
		};
		if (cfg.upscaler == upscaler_choice::automatic || cfg.upscaler == upscaler_choice::dlss)
		{
			if (dlss_available())
				return backend::dlss;
			// On Automatic, FSR is the normal choice for cards without DLSS: only mention what can be fixed
			if (cfg.upscaler == upscaler_choice::dlss || _ngx_can_fix || _ngx_runtime_failures.blocked())
				_note = dlss_problem();
			if (_fsr.ensure_loaded(_d3d, module_dir()) && !_fsr.gave_up())
				return backend::fsr;
			_note = dlss_problem() + ". FSR: " + _fsr.problem();
			return backend::none;
		}
		if (_fsr.ensure_loaded(_d3d, module_dir()) && !_fsr.gave_up())
			return backend::fsr;
		_note = "FSR: " + _fsr.problem();
		if (dlss_available())
			return backend::dlss;
		_note += ". " + dlss_problem();
		return backend::none;
	}

	bool dlss_engine::create_pipelines()
	{
		struct { const BYTE *code; size_t size; ID3D12RootSignature **rs; ID3D12PipelineState **pso; const char *name; } list[] = {
			{ g_shader_prep, sizeof(g_shader_prep), &_prep_rs, &_prep_pso, "prep" },
			{ g_shader_finalize, sizeof(g_shader_finalize), &_final_rs, &_final_pso, "finalize" },
			{ g_shader_copy_velocity, sizeof(g_shader_copy_velocity), &_copy_rs, &_copy_pso, "copy velocity" },
		};
		for (auto &e : list)
		{
			// The root signature is embedded in the shader ([RootSignature] attribute)
			HRESULT hr = _d3d->CreateRootSignature(0, e.code, e.size, IID_PPV_ARGS(e.rs));
			if (FAILED(hr))
			{
				logf("init: CreateRootSignature(%s) failed 0x%08X", e.name, static_cast<unsigned>(hr));
				return false;
			}
			D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
			pd.pRootSignature = *e.rs;
			pd.CS = { e.code, e.size };
			hr = _d3d->CreateComputePipelineState(&pd, IID_PPV_ARGS(e.pso));
			if (FAILED(hr))
			{
				logf("init: CreateComputePipelineState(%s) failed 0x%08X", e.name, static_cast<unsigned>(hr));
				return false;
			}
		}
		return true;
	}

	void dlss_engine::shutdown()
	{
		if (_feature != nullptr)
			NVSDK_NGX_D3D12_ReleaseFeature(_feature);
		_feature = nullptr;
		for (auto &f : _retired)
			NVSDK_NGX_D3D12_ReleaseFeature(f.first);
		_retired.clear();
		if (_params != nullptr)
			NVSDK_NGX_D3D12_DestroyParameters(_params);
		_params = nullptr;
		if (_ngx_initialized)
			NVSDK_NGX_D3D12_Shutdown1(_d3d);
		_ngx_initialized = false;
		_fsr.shutdown();

		for (auto &p : _parked)
			p.first->Release();
		_parked.clear();
		release_texture(_color);
		for (int i = 0; i < k_ring; ++i)
		{
			release_texture(_motion_ring[i]);
			release_texture(_depth_ring[i]);
		}
		release_texture(_output);
		release_texture(_reactive);
		release_texture(_raw_velocity);
		release_texture(_raw_motion);
		_raw_frame = 0;
		safe_release(_counts);
		safe_release(_counts_readback);
		_counts_data = nullptr;
		memset(_count_last, 0, sizeof(_count_last));
		_count_slot = _count_frames = 0;
		safe_release(_copy_pso);
		safe_release(_copy_rs);
		safe_release(_prep_pso);
		safe_release(_final_pso);
		safe_release(_prep_rs);
		safe_release(_final_rs);
		safe_release(_heap);
		_timer.release();
		_ready = false;
	}

	void dlss_engine::on_present(ID3D12CommandQueue *queue)
	{
		_timer.set_queue(queue);
		++_frame;
		_fsr.on_present();
		for (size_t i = 0; i < _parked.size();)
		{
			if (_frame - _parked[i].second > 8)
			{
				_parked[i].first->Release();
				_parked.erase(_parked.begin() + i);
			}
			else
				++i;
		}
		// Features replaced on a resolution change are released once the GPU can no longer be using them
		for (size_t i = 0; i < _retired.size();)
		{
			if (_frame - _retired[i].second > 8)
			{
				NVSDK_NGX_D3D12_ReleaseFeature(_retired[i].first);
				_retired.erase(_retired.begin() + i);
			}
			else
				++i;
		}
	}

	// ==========================================================================================
	bool dlss_engine::ensure_texture(texture &t, uint2 size, DXGI_FORMAT format, const wchar_t *name)
	{
		if (t.res != nullptr && t.size == size && t.format == format)
			return true;
		if (t.res != nullptr)
		{
			// Command lists already recorded may still use the old texture; D3D12 doesn't refcount on
			// the GPU timeline, so park it and release it a few frames later.
			_parked.push_back({ t.res, _frame });
			t.res = nullptr;
		}

		D3D12_HEAP_PROPERTIES hp = {};
		hp.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC rd = {};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rd.Width = size.x;
		rd.Height = size.y;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.Format = format;
		rd.SampleDesc.Count = 1;
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		const HRESULT hr = _d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&t.res));
		if (FAILED(hr))
		{
			logf("texture %ls %ux%u: CreateCommittedResource failed 0x%08X", name, size.x, size.y, static_cast<unsigned>(hr));
			t.res = nullptr;
			return false;
		}
		t.res->SetName(name);
		t.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		t.size = size;
		t.format = format;
		logf("texture %ls created: %ux%u format %d", name, size.x, size.y, static_cast<int>(format));
		return true;
	}

	void dlss_engine::release_texture(texture &t)
	{
		safe_release(t.res);
		t = texture();
	}

	void dlss_engine::transition(ID3D12GraphicsCommandList *cl, std::initializer_list<texture *> list, D3D12_RESOURCE_STATES to)
	{
		D3D12_RESOURCE_BARRIER b[8] = {};
		UINT n = 0;
		for (texture *t : list)
		{
			if (t->res == nullptr || t->state == to || n == 8)
				continue;
			b[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b[n].Transition.pResource = t->res;
			b[n].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b[n].Transition.StateBefore = t->state;
			b[n].Transition.StateAfter = to;
			++n;
			t->state = to;
		}
		if (n != 0)
			cl->ResourceBarrier(n, b);
	}

	uint32_t dlss_engine::alloc_descriptors(uint32_t count)
	{
		if (_heap_next + count > _heap_size)
			_heap_next = 0;
		const uint32_t first = _heap_next;
		_heap_next += count;
		return first;
	}

	D3D12_CPU_DESCRIPTOR_HANDLE dlss_engine::cpu_handle(uint32_t index) const
	{
		D3D12_CPU_DESCRIPTOR_HANDLE h = _heap->GetCPUDescriptorHandleForHeapStart();
		h.ptr += SIZE_T(index) * _descriptor_size;
		return h;
	}

	D3D12_GPU_DESCRIPTOR_HANDLE dlss_engine::gpu_handle(uint32_t index) const
	{
		D3D12_GPU_DESCRIPTOR_HANDLE h = _heap->GetGPUDescriptorHandleForHeapStart();
		h.ptr += UINT64(index) * _descriptor_size;
		return h;
	}

	void dlss_engine::write_srv(uint32_t slot, resource res, const resource_view_desc &vd, DXGI_FORMAT fallback)
	{
		ID3D12Resource *const r = reinterpret_cast<ID3D12Resource *>(res.handle);
		D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
		d.Format = vd.format != format::unknown ? static_cast<DXGI_FORMAT>(vd.format) : fallback;
		d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		if (vd.type == resource_view_type::texture_2d_array)
		{
			d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
			d.Texture2DArray.MostDetailedMip = vd.texture.first_level;
			d.Texture2DArray.MipLevels = 1;
			d.Texture2DArray.FirstArraySlice = vd.texture.first_layer;
			d.Texture2DArray.ArraySize = 1;
		}
		else
		{
			d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			d.Texture2D.MostDetailedMip = vd.texture.first_level;
			d.Texture2D.MipLevels = 1;
		}
		_d3d->CreateShaderResourceView(r, &d, cpu_handle(slot));
	}

	void dlss_engine::write_srv(uint32_t slot, const texture &t)
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
		d.Format = t.format;
		d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		d.Texture2D.MipLevels = 1;
		_d3d->CreateShaderResourceView(t.res, &d, cpu_handle(slot));
	}

	void dlss_engine::write_null_srv(uint32_t slot, DXGI_FORMAT format)
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
		d.Format = format;
		d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		d.Texture2D.MipLevels = 1;
		_d3d->CreateShaderResourceView(nullptr, &d, cpu_handle(slot));
	}

	bool dlss_engine::write_uav(uint32_t slot, resource res, const resource_view_desc &vd)
	{
		ID3D12Resource *const r = reinterpret_cast<ID3D12Resource *>(res.handle);
		DXGI_FORMAT f = static_cast<DXGI_FORMAT>(vd.format);
		if (f == DXGI_FORMAT_UNKNOWN)
			f = r->GetDesc().Format;
		if (f == DXGI_FORMAT_UNKNOWN)
			return false;
		D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
		d.Format = f;
		if (vd.type == resource_view_type::texture_2d_array)
		{
			d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
			d.Texture2DArray.MipSlice = vd.texture.first_level;
			d.Texture2DArray.FirstArraySlice = vd.texture.first_layer;
			d.Texture2DArray.ArraySize = 1;
		}
		else
		{
			d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			d.Texture2D.MipSlice = vd.texture.first_level;
		}
		_d3d->CreateUnorderedAccessView(r, nullptr, &d, cpu_handle(slot));
		return true;
	}

	void dlss_engine::write_uav(uint32_t slot, const texture &t)
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
		d.Format = t.format;
		d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		_d3d->CreateUnorderedAccessView(t.res, nullptr, &d, cpu_handle(slot));
	}

	void dlss_engine::write_null_uav(uint32_t slot, DXGI_FORMAT format)
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
		d.Format = format;
		d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		_d3d->CreateUnorderedAccessView(nullptr, nullptr, &d, cpu_handle(slot));
	}

	// ==========================================================================================
	bool dlss_engine::create_counts()
	{
		D3D12_HEAP_PROPERTIES hp = {};
		D3D12_RESOURCE_DESC rd = {};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
		rd.SampleDesc.Count = 1;
		rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		rd.Width = 256;
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		hp.Type = D3D12_HEAP_TYPE_DEFAULT;
		HRESULT hr = _d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&_counts));
		rd.Width = k_count_slots * 16;
		rd.Flags = D3D12_RESOURCE_FLAG_NONE;
		hp.Type = D3D12_HEAP_TYPE_READBACK;
		void *p = nullptr;
		if (SUCCEEDED(hr))
			hr = _d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&_counts_readback));
		if (SUCCEEDED(hr))
			hr = _counts_readback->Map(0, nullptr, &p);
		if (FAILED(hr))
		{
			logf("init: buffers for the motion counts failed 0x%08X", static_cast<unsigned>(hr));
			return false;
		}
		_counts_data = static_cast<const uint32_t *>(p);
		return true;
	}

	// Copies sampled counts out, and periodically compares them with the previous ones
	void dlss_engine::read_counts(ID3D12GraphicsCommandList *cl, bool verbose)
	{
		D3D12_RESOURCE_BARRIER b = {};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { _counts, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
		cl->ResourceBarrier(1, &b);
		_count_slot = (_count_slot + 1) % k_count_slots;
		uint32_t now[4] = {};
		const bool have_old_sample = _count_frames >= k_count_slots;
		if (have_old_sample)
			memcpy(now, _counts_data + _count_slot * 4, sizeof(now));   // written k_count_slots samples ago
		cl->CopyBufferRegion(_counts_readback, UINT64(_count_slot) * 16, _counts, 0, 16);
		std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
		cl->ResourceBarrier(1, &b);

		// One report every 20 sampled frames: ~320 game frames in normal play.
		// Don't read uninitialised slots during the first rotation.
		if (++_count_frames % (verbose ? 300u : 20u) != 0 || !have_old_sample)
			return;
		uint32_t d[4];
		for (int i = 0; i < 4; ++i)
		{
			d[i] = now[i] - _count_last[i];   // wraps around correctly
			_count_last[i] = now[i];
		}
		if (d[0] == 0)
			return;
		const bool enough = d[2] > 5000;   // the camera or something big moved
		const float match = enough ? float(d[3]) / float(d[2]) : -1.0f;
		if (enough)
			status_update([&](status &s) { s.raw_match = match; });
		if (enough && log_gate("raw_match", 40, 20))
			logf("raw motion: agrees with TSR's on %.1f%% of moving pixels (%.1f%% of the image moved, the game wrote velocity for %.1f%%)",
				match * 100.0f, 100.0f * float(d[2]) / float(d[0]), 100.0f * float(d[1]) / float(d[0]));
	}

	bool dlss_engine::capture_velocity(command_list *cmd, resource velocity, const resource_view_desc &vd)
	{
		if (!_ready || velocity.handle == 0)
			return false;
		const D3D12_RESOURCE_DESC d = reinterpret_cast<ID3D12Resource *>(velocity.handle)->GetDesc();
		const uint2 size = { uint32_t(d.Width), d.Height };
		if (!ensure_texture(_raw_velocity, size, DXGI_FORMAT_R16G16_UNORM, L"AincradDLSS raw velocity"))
			return false;

		ID3D12GraphicsCommandList *const cl = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());
		transition(cl, { &_raw_velocity }, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		const uint32_t base = alloc_descriptors(2);
		write_srv(base + 0, velocity, vd, DXGI_FORMAT_R16G16B16A16_UNORM);
		write_uav(base + 1, _raw_velocity);
		const uint32_t c[2] = { size.x, size.y };
		cl->SetDescriptorHeaps(1, &_heap);
		cl->SetComputeRootSignature(_copy_rs);
		cl->SetPipelineState(_copy_pso);
		cl->SetComputeRoot32BitConstants(0, 2, c, 0);
		cl->SetComputeRootDescriptorTable(1, gpu_handle(base));
		cl->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
		transition(cl, { &_raw_velocity }, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		_raw_frame = _frame + 1;   // + 1 so 0 stays "none"
		return true;
	}

	bool dlss_engine::prepare(command_list *cmd, const tsr_inputs &in, const config &cfg)
	{
		_prepared = false;
		if (_frame - _last_success_frame > 1)
			invalidate_history();   // loading, menus, or any other gap in evaluation
		if (!_ready || in.color.handle == 0 || in.velocity.handle == 0 || in.view_size.x == 0 || in.view_size.y == 0)
			return false;

		// Motion and depth rotate through k_ring copies: frame generation reads a frame's copies when
		// that frame is presented, which can be after the next frame's prep pass has run.
		_ring = (_ring + 1) % k_ring;
		texture &_motion = _motion_ring[_ring];
		texture &_depth = _depth_ring[_ring];
		// DLSS can read a viewport anywhere inside larger textures, FSR can't: it gets textures of exactly
		// the viewport's size, starting at (0,0).
		// FSR frame generation reads the same motion and depth, so it needs that too, whatever upscales.
		const bool fsr = _backend == backend::fsr;
		const bool at_origin = fsr || framegen_is_fsr();
		const uint2 size = at_origin ? in.view_size : in.extent;
		const uint2 shift = at_origin ? in.view_min : uint2{};
		_has_reactive = fsr && cfg.fsr_reactive && cfg.composite_translucency && in.has_translucency && in.translucency.handle != 0;
		// A capture from this frame or the one before counts: recording may be ahead of present.
		_has_raw = cfg.raw_motion && in.has_clip_to_prev && in.depth.handle != 0 && _raw_velocity.res != nullptr &&
			_raw_velocity.size == in.extent && _raw_frame != 0 && _frame + 1 - _raw_frame <= 1;
		const bool sample_counts = _raw_sampling.sample(_has_raw, cfg.debug_log);
		if (!ensure_texture(_color, size, DXGI_FORMAT_R16G16B16A16_FLOAT, L"AincradDLSS color") ||
			!ensure_texture(_motion, size, DXGI_FORMAT_R16G16_FLOAT, L"AincradDLSS motion") ||
			!ensure_texture(_depth, size, DXGI_FORMAT_R32_FLOAT, L"AincradDLSS depth") ||
			(_has_raw && !ensure_texture(_raw_motion, size, DXGI_FORMAT_R16G16_FLOAT, L"AincradDLSS raw motion")) ||
			(_has_reactive && !ensure_texture(_reactive, size, DXGI_FORMAT_R8_UNORM, L"AincradDLSS reactive mask")))
			return false;

		ID3D12GraphicsCommandList *const cl = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());

		_timer.begin(cl);
		transition(cl, { &_color, &_motion, &_depth, _has_raw ? &_raw_motion : &_color, _has_reactive ? &_reactive : &_color }, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

		const uint32_t base = alloc_descriptors(10);
		write_srv(base + 0, in.color, in.color_vd, DXGI_FORMAT_R16G16B16A16_FLOAT);
		if (in.has_translucency && in.translucency.handle != 0)
			write_srv(base + 1, in.translucency, in.translucency_vd, DXGI_FORMAT_R16G16B16A16_FLOAT);
		else
			write_null_srv(base + 1, DXGI_FORMAT_R16G16B16A16_FLOAT);
		write_srv(base + 2, in.velocity, in.velocity_vd, DXGI_FORMAT_R16G16_FLOAT);
		if (in.depth.handle != 0)
			write_srv(base + 3, in.depth, in.depth_vd, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS);
		else
			write_null_srv(base + 3, DXGI_FORMAT_R32_FLOAT);
		if (_has_raw)
			write_srv(base + 4, _raw_velocity);
		else
			write_null_srv(base + 4, DXGI_FORMAT_R16G16_UNORM);
		write_uav(base + 5, _color);
		write_uav(base + 6, _motion);
		write_uav(base + 7, _depth);
		if (_has_reactive)
			write_uav(base + 8, _reactive);
		else
			write_null_uav(base + 8, DXGI_FORMAT_R8_UNORM);
		if (_has_raw)
			write_uav(base + 9, _raw_motion);
		else
			write_null_uav(base + 9, DXGI_FORMAT_R16G16_FLOAT);

		struct { uint32_t view_min[2], view_size[2]; int32_t trans_off[2]; uint32_t flags, pad0, trans_max[2], out_shift[2]; float clip_to_prev[16]; } c = {};
		memcpy(c.clip_to_prev, in.clip_to_prev, sizeof(c.clip_to_prev));
		c.view_min[0] = in.view_min.x; c.view_min[1] = in.view_min.y;
		c.view_size[0] = in.view_size.x; c.view_size[1] = in.view_size.y;
		c.trans_off[0] = in.translucency_offset.x; c.trans_off[1] = in.translucency_offset.y;
		c.trans_max[0] = in.translucency_max.x; c.trans_max[1] = in.translucency_max.y;
		c.out_shift[0] = shift.x; c.out_shift[1] = shift.y;
		c.flags = ((cfg.composite_translucency && in.has_translucency && in.translucency.handle != 0) ? 1u : 0u)
			| (cfg.mv_gamma ? 2u : 0u)
			| (in.depth.handle != 0 ? 4u : 0u)
			| (_has_reactive ? 8u : 0u)
			| (_has_raw ? 16u : 0u)
			| (sample_counts ? 32u : 0u);
		static_assert(sizeof(c) == 28 * 4, "prep constants");

		cl->SetDescriptorHeaps(1, &_heap);
		cl->SetComputeRootSignature(_prep_rs);
		cl->SetPipelineState(_prep_pso);
		cl->SetComputeRoot32BitConstants(0, 28, &c, 0);
		cl->SetComputeRootDescriptorTable(1, gpu_handle(base));
		cl->SetComputeRootUnorderedAccessView(2, _counts->GetGPUVirtualAddress());
		cl->Dispatch((in.view_size.x + 7) / 8, (in.view_size.y + 7) / 8, 1);

		if (sample_counts)
			read_counts(cl, cfg.debug_log);
		transition(cl, { &_color, &_motion, &_depth, _has_raw ? &_raw_motion : &_color, _has_reactive ? &_reactive : &_color }, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		_timer.mark(cl, gpu_timer::prep_end);

		_last = in;
		_last.extent = size;
		_last.view_min = { in.view_min.x - shift.x, in.view_min.y - shift.y };
		_prepared = true;
		return true;
	}

	static NVSDK_NGX_PerfQuality_Value quality_for_ratio(float ratio)
	{
		if (ratio >= 0.99f) return NVSDK_NGX_PerfQuality_Value_DLAA;
		if (ratio >= 0.62f) return NVSDK_NGX_PerfQuality_Value_MaxQuality;
		if (ratio >= 0.54f) return NVSDK_NGX_PerfQuality_Value_Balanced;
		if (ratio >= 0.42f) return NVSDK_NGX_PerfQuality_Value_MaxPerf;
		return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
	}

	bool dlss_engine::ensure_feature(ID3D12GraphicsCommandList *cl, uint2 render, uint2 output, const config &cfg)
	{
		int flags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
		if (cfg.auto_exposure)
			flags |= NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;

		if (_feature != nullptr && _feature_render == render && _feature_output == output && _feature_flags == flags && _feature_preset == cfg.render_preset)
			return true;

		if (_feature != nullptr)
		{
			_retired.push_back({ _feature, _frame });
			_feature = nullptr;
		}

		const unsigned preset = static_cast<unsigned>(cfg.render_preset);
		NVSDK_NGX_Parameter_SetUI(_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, preset);
		NVSDK_NGX_Parameter_SetUI(_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, preset);
		NVSDK_NGX_Parameter_SetUI(_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, preset);
		NVSDK_NGX_Parameter_SetUI(_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, preset);
		NVSDK_NGX_Parameter_SetUI(_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, preset);
		NVSDK_NGX_Parameter_SetUI(_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, preset);

		const float ratio = std::min(float(render.x) / float(output.x), float(render.y) / float(output.y));
		NVSDK_NGX_DLSS_Create_Params cp = {};
		cp.Feature.InWidth = render.x;
		cp.Feature.InHeight = render.y;
		cp.Feature.InTargetWidth = output.x;
		cp.Feature.InTargetHeight = output.y;
		cp.Feature.InPerfQualityValue = quality_for_ratio(ratio);
		cp.InFeatureCreateFlags = flags;
		cp.InEnableOutputSubrects = false;

		const NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSS_EXT(cl, 1, 1, &_feature, _params, &cp);
		if (NVSDK_NGX_SUCCEED(r) || log_gate("create_failed", 5, 600))
			logf("create DLSS: render %ux%u -> output %ux%u (ratio %.3f, quality mode %d, preset %d, flags 0x%X): %s",
			render.x, render.y, output.x, output.y, ratio, static_cast<int>(cp.Feature.InPerfQualityValue), cfg.render_preset, flags, ngx_result_str(r));
		if (NVSDK_NGX_FAILED(r))
		{
			_feature = nullptr;
			const std::string code = ngx_result_str(r);
			status_update([&](status &s) { s.problem = "DLSS is available but didn't start at this resolution. NVIDIA's code: " + code; });
			return false;
		}
		_feature_render = render;
		_feature_output = output;
		_feature_flags = flags;
		_feature_preset = cfg.render_preset;
		_feature_quality = static_cast<int>(cp.Feature.InPerfQualityValue);
		_reset_next = true;
		return true;
	}

	bool dlss_engine::evaluate_dlss(ID3D12GraphicsCommandList *cl, const tsr_outputs &out, const config &cfg)
	{
		if (!ensure_feature(cl, _last.view_size, out.out_size, cfg))
			return false;

		NVSDK_NGX_D3D12_DLSS_Eval_Params ep = {};
		ep.Feature.pInColor = _color.res;
		ep.Feature.pInOutput = _output.res;
		ep.pInDepth = _depth_ring[_ring].res;
		ep.pInMotionVectors = _has_raw ? _raw_motion.res : _motion_ring[_ring].res;
		ep.InJitterOffsetX = _last.jitter.x * cfg.jitter_sign_x;
		ep.InJitterOffsetY = _last.jitter.y * cfg.jitter_sign_y;
		ep.InRenderSubrectDimensions = { _last.view_size.x, _last.view_size.y };
		ep.InReset = (_reset_next || _last.camera_cut) ? 1 : 0;
		// UE velocity is current minus previous in screen units; DLSS wants previous minus current in pixels
		ep.InMVScaleX = -_last.velocity_to_pixels.x;
		ep.InMVScaleY = -_last.velocity_to_pixels.y;
		ep.InColorSubrectBase = { _last.view_min.x, _last.view_min.y };
		ep.InDepthSubrectBase = { _last.view_min.x, _last.view_min.y };
		ep.InMVSubrectBase = { _last.view_min.x, _last.view_min.y };
		ep.InOutputSubrectBase = { 0, 0 };
		ep.InPreExposure = _last.pre_exposure;
		ep.InExposureScale = 1.0f;

		const NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSS_EXT(cl, _feature, _params, &ep);
		const bool ok = NVSDK_NGX_SUCCEED(r);
		++_evaluations;
		if (!ok)
		{
			const std::string code = ngx_result_str(r);
			status_update([&](status &s) { s.problem = "DLSS started but failed on a frame. NVIDIA's code: " + code; });
		}
		if ((!ok && log_gate("evaluate_failed", 5, 600)) || log_gate("evaluate", 5, 1200))
			logf("evaluate #%llu: %s render %ux%u at (%u,%u) of %ux%u -> %ux%u, jitter (%+.4f, %+.4f), mv scale (%.1f, %.1f), reset %d, depth %s",
				static_cast<unsigned long long>(_evaluations), ngx_result_str(r), _last.view_size.x, _last.view_size.y, _last.view_min.x, _last.view_min.y,
				_last.extent.x, _last.extent.y, out.out_size.x, out.out_size.y, ep.InJitterOffsetX, ep.InJitterOffsetY, ep.InMVScaleX, ep.InMVScaleY,
				ep.InReset, _last.depth.handle != 0 ? "yes" : "MISSING");
		return ok;
	}

	bool dlss_engine::evaluate_fsr(ID3D12GraphicsCommandList *cl, const tsr_outputs &out, const config &cfg)
	{
		LARGE_INTEGER now, frequency;
		QueryPerformanceCounter(&now);
		QueryPerformanceFrequency(&frequency);
		const double ms = _last_upscale.QuadPart != 0 ? double(now.QuadPart - _last_upscale.QuadPart) * 1000.0 / double(frequency.QuadPart) : 16.6;
		_last_upscale = now;

		fsr_frame f;
		f.cl = cl;
		f.color = _color.res;
		f.depth = _depth_ring[_ring].res;
		f.motion = _has_raw ? _raw_motion.res : _motion_ring[_ring].res;
		f.output = _output.res;
		f.reactive = _has_reactive ? _reactive.res : nullptr;
		f.render = _last.view_size;
		f.upscaled = out.out_size;
		f.jitter = { _last.jitter.x * cfg.jitter_sign_x, _last.jitter.y * cfg.jitter_sign_y };
		// Same convention as DLSS: previous minus current, in render pixels
		f.mv_scale = { -_last.velocity_to_pixels.x, -_last.velocity_to_pixels.y };
		f.pre_exposure = _last.pre_exposure;
		f.frame_ms = float(std::clamp(ms, 1.0, 200.0));
		if (_last.near_plane > 0)
			f.near_plane = _last.near_plane;
		if (_last.fov_y > 0)
			f.fov_y = _last.fov_y;
		f.reset = _reset_next || _last.camera_cut;
		++_evaluations;
		if (_fsr.evaluate(f, cfg.upscaler == upscaler_choice::fsr3, cfg.auto_exposure, cfg.debug_log))
			return true;
		status_update([&](status &s) { s.problem = _fsr.problem().empty() ? "FSR failed (see AincradDLSS.log)" : _fsr.problem(); });
		return false;
	}

	bool dlss_engine::upscale(command_list *cmd, const tsr_outputs &out, const config &cfg)
	{
		if (!_ready || !_prepared || out.out0.handle == 0 || out.out_size.x == 0 || out.out_size.y == 0)
			return false;
		_prepared = false;

		ID3D12GraphicsCommandList *const cl = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());

		if (!ensure_texture(_output, out.out_size, DXGI_FORMAT_R16G16B16A16_FLOAT, L"AincradDLSS output"))
		{
			status_update([](status &s) { s.problem = "Could not allocate the upscaler output texture"; });
			return false;
		}
		transition(cl, { &_output }, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		_timer.mark(cl, gpu_timer::upscale_begin);
		if (!(_backend == backend::fsr ? evaluate_fsr(cl, out, cfg) : evaluate_dlss(cl, out, cfg)))
		{
			invalidate_history();
			if (_backend == backend::dlss && _ngx_runtime_failures.fail())
			{
				_ngx_runtime_problem = "DLSS failed on three consecutive frames; trying FSR (change the upscaler settings to retry DLSS)";
				logf("%s", _ngx_runtime_problem.c_str());
			}
			return false;
		}
		if (_backend == backend::dlss)
			_ngx_runtime_failures.clear();
		_reset_next = false;

		// ---- copy into the game's outputs -----------------------------------------------------
		transition(cl, { &_output }, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		_timer.mark(cl, gpu_timer::upscale_end);

		const uint32_t base = alloc_descriptors(3);
		write_srv(base + 0, _output);
		if (!write_uav(base + 1, out.out0, out.out0_vd))
		{
			status_update([](status &s) { s.problem = "Could not write TSR's output texture"; });
			return false;
		}
		const bool half = out.write_half && cfg.fill_half_res && out.out1.handle != 0 && write_uav(base + 2, out.out1, out.out1_vd);
		if (!half)
			write_null_uav(base + 2, DXGI_FORMAT_R16G16B16A16_FLOAT);

		struct { uint32_t out_min[2], out_size[2], write_half; float sharpness; uint32_t pad[2]; } c = {};
		c.out_min[0] = out.out_min.x; c.out_min[1] = out.out_min.y;
		c.out_size[0] = out.out_size.x; c.out_size[1] = out.out_size.y;
		c.write_half = half ? 1u : 0u;
		c.sharpness = float(cfg.sharpness) / 100.0f;

		// The upscaler changed descriptor heaps and root signature, so set ours again
		cl->SetDescriptorHeaps(1, &_heap);
		cl->SetComputeRootSignature(_final_rs);
		cl->SetPipelineState(_final_pso);
		cl->SetComputeRoot32BitConstants(0, 8, &c, 0);
		cl->SetComputeRootDescriptorTable(1, gpu_handle(base));
		cl->Dispatch((out.out_size.x + 15) / 16, (out.out_size.y + 15) / 16, 1);

		transition(cl, { &_output }, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		_timer.end(cl);
		_last_success_frame = _frame;

		const uint64_t evals = _evaluations;
		const bool raw = _has_raw;
		const uint2 render = _last.view_size, output = out.out_size;
		const int quality = _feature_quality, preset = _feature_preset;
		const std::string upscaler = _backend == backend::fsr ? _fsr.version() : "DLSS";
		if (_timed_render != render || _timed_output != output || _timed_backend != _backend || _timed_preset != preset)
		{
			_timed_render = render;
			_timed_output = output;
			_timed_backend = _backend;
			_timed_preset = preset;
			_timed_at = _evaluations;
		}
		// The first results still belong to the frames before the change
		if (_evaluations == _timed_at + 20)
			_timer.restart();
		const gpu_timer::result gpu = _timer.get();
		const bool timed = gpu.valid && _evaluations > _timed_at + 60;
		if (timed && (_evaluations == _timed_at + 300 || _evaluations % 6000 == 0))
			logf("GPU time: %.2f ms = inputs %.2f, %s %.2f, output %.2f (%ux%u -> %ux%u), pre-exposure %.4f", gpu.prep + gpu.upscale + gpu.output,
				gpu.prep, upscaler.c_str(), gpu.upscale, gpu.output, render.x, render.y, output.x, output.y, _last.pre_exposure);
		status_update([&](status &s) {
			s.upscaler = upscaler; s.fsr = _backend == backend::fsr; s.fsr_versions = _fsr.available(); s.note = _note;
			s.last_dlss_frame = s.frame; s.evaluations = evals; s.render = render; s.output = output;
			s.quality_mode = quality; s.preset = preset; s.problem.clear();
			s.raw_motion = raw;
			s.gpu_timed = timed; s.gpu_prep = gpu.prep; s.gpu_upscale = gpu.upscale; s.gpu_output = gpu.output;
		});
		return true;
	}
}
