// GPU side: our compute passes and the upscaler (NGX DLSS, or AMD FSR through fsr.cpp).
#pragma once
#include "common.hpp"
#include "config.hpp"
#include "fsr.hpp"
#include "gpu_timer.hpp"
#include "reliability.hpp"

struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

namespace adlss
{
	// Everything we need from TSR's UpdateHistory dispatch.
	struct tsr_inputs
	{
		resource color = { 0 }, translucency = { 0 }, velocity = { 0 }, depth = { 0 };
		resource_view_desc color_vd, translucency_vd, velocity_vd, depth_vd;
		uint2 extent;          // size of the scene colour texture
		uint2 view_min;        // render viewport inside it
		uint2 view_size;
		int2 translucency_offset;
		uint2 translucency_max;
		bool has_translucency = false;
		float2 jitter;         // InputJitter, input pixels
		float2 velocity_to_pixels;  // ScreenVelocityToInputPixelVelocity
		bool camera_cut = false;
		float pre_exposure = 1.0f;   // what UE already multiplied the scene colour by
		float near_plane = 0;       // from UE's View buffer, 0 = not known (FSR uses these two)
		float fov_y = 0;            // radians
		bool has_clip_to_prev = false;
		float clip_to_prev[16] = {};   // from UE's View buffer, for raw motion where the game wrote no velocity
	};

	// Where the final image goes (TSR's SceneColorOutputMip0 / Mip1).
	struct tsr_outputs
	{
		resource out0 = { 0 }, out1 = { 0 };
		resource_view_desc out0_vd, out1_vd;
		uint2 out_min;
		uint2 out_size;
		bool write_half = false;
	};

	enum class backend { none, dlss, fsr };

	class dlss_engine
	{
	public:
		~dlss_engine() { shutdown(); }

		// Sets up our pipelines and the upscaler the settings ask for, on first use. Automatic = DLSS where
		// it runs, FSR everywhere else. If the chosen one can't run, the other one is tried. Returns false if
		// neither can.
		bool ensure_ready(device *dev, const config &cfg);
		backend active() const { return _backend; }
		// Why the upscaler that was asked for isn't the one running (empty = it is)
		const std::string &note() const { return _note; }
		bool failed() const { return _failed; }
		void shutdown();
		// Not rendering for a while or a failed frame invalidates temporal history.
		void invalidate_history() { _prepared = false; _reset_next = true; _last_upscale = {}; }
		void retry_backends();

		// Keeps a copy of the game's own velocity texture. Called while the game has it bound for a compute shader,
		// maybe on another command list and thread than this frame's prepare(), and even after it.
		bool capture_velocity(command_list *cmd, resource velocity, const resource_view_desc &vd);
		// Records the prep pass: composite + velocity decode + depth copy into our own textures.
		bool prepare(command_list *cmd, const tsr_inputs &in, const config &cfg);
		// Runs the upscaler on what prepare() produced and writes the result into the game's TSR outputs.
		bool upscale(command_list *cmd, const tsr_outputs &out, const config &cfg);

		void on_present(ID3D12CommandQueue *queue);
		uint64_t frame() const { return _frame; }
		// Our copies from the last prepare(), left in NON_PIXEL_SHADER_RESOURCE (frame generation reads them)
		ID3D12Resource *depth_texture() const { return _depth_ring[_ring].res; }
		ID3D12Resource *motion_texture() const { return _motion_ring[_ring].res; }

		// Where the render viewport starts inside them
		uint2 inputs_min() const { return _last.view_min; }

	private:
		struct texture
		{
			ID3D12Resource *res = nullptr;
			D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
			uint2 size;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		};

		bool create_pipelines();
		bool start_ngx();
		backend choose_backend(const config &cfg);
		bool evaluate_dlss(ID3D12GraphicsCommandList *cl, const tsr_outputs &out, const config &cfg);
		bool evaluate_fsr(ID3D12GraphicsCommandList *cl, const tsr_outputs &out, const config &cfg);
		bool ensure_texture(texture &t, uint2 size, DXGI_FORMAT format, const wchar_t *name);
		void release_texture(texture &t);
		void transition(ID3D12GraphicsCommandList *cl, std::initializer_list<texture *> list, D3D12_RESOURCE_STATES to);   // one barrier call
		uint32_t alloc_descriptors(uint32_t count);
		D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(uint32_t index) const;
		D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle(uint32_t index) const;
		void write_srv(uint32_t slot, resource res, const resource_view_desc &vd, DXGI_FORMAT fallback);
		void write_srv(uint32_t slot, const texture &t);
		void write_null_srv(uint32_t slot, DXGI_FORMAT format);
		bool write_uav(uint32_t slot, resource res, const resource_view_desc &vd);
		void write_uav(uint32_t slot, const texture &t);
		void write_null_uav(uint32_t slot, DXGI_FORMAT format);
		bool ensure_feature(ID3D12GraphicsCommandList *cl, uint2 render, uint2 output, const config &cfg);

		device *_device = nullptr;
		ID3D12Device *_d3d = nullptr;
		bool _ready = false;
		bool _failed = false;
		bool _ngx_tried = false, _ngx_initialized = false, _ngx_ready = false;
		std::string _ngx_problem;
		failure_streak _ngx_runtime_failures;
		std::string _ngx_runtime_problem;
		config _last_request;
		bool _request_known = false;
		uint64_t _last_success_frame = 0;
		bool _ngx_can_fix = false;   // the player can do something about it (not a card that can't run DLSS)
		backend _backend = backend::none;
		std::string _note;
		fsr_upscaler _fsr;
		gpu_timer _timer;
		uint2 _timed_render, _timed_output;   // what _timer is averaging
		backend _timed_backend = backend::none;
		int _timed_preset = -1;
		uint64_t _timed_at = 0;               // evaluation it changed at
		LARGE_INTEGER _last_upscale = {};   // FSR wants the time between frames

		ID3D12DescriptorHeap *_heap = nullptr;
		UINT _descriptor_size = 0;
		uint32_t _heap_size = 0;
		uint32_t _heap_next = 0;

		ID3D12RootSignature *_prep_rs = nullptr, *_final_rs = nullptr, *_copy_rs = nullptr;
		ID3D12PipelineState *_prep_pso = nullptr, *_final_pso = nullptr, *_copy_pso = nullptr;

		static constexpr int k_ring = 3;
		texture _color, _output, _reactive;
		// Raw motion. The game's velocity is recorded by one command list and read by another, so it's always
		// left in NON_PIXEL_SHADER_RESOURCE, whatever order the two are recorded in.
		texture _raw_velocity, _raw_motion;
		uint64_t _raw_frame = 0;       // frame of the last capture, 0 = none
		bool _has_raw = false;         // prepare() wrote _raw_motion
		ID3D12Resource *_counts = nullptr, *_counts_readback = nullptr;   // the prep shader's agreement counts
		const uint32_t *_counts_data = nullptr;
		static constexpr uint32_t k_count_slots = 10;
		uint32_t _count_slot = 0, _count_frames = 0;
		raw_diagnostic_sampling _raw_sampling;
		uint32_t _count_last[4] = {};
		bool create_counts();
		void read_counts(ID3D12GraphicsCommandList *cl, bool verbose);
		texture _motion_ring[k_ring], _depth_ring[k_ring];
		int _ring = 0;

		NVSDK_NGX_Parameter *_params = nullptr;
		NVSDK_NGX_Handle *_feature = nullptr;
		uint2 _feature_render, _feature_output;
		int _feature_flags = 0;
		int _feature_preset = -1;
		int _feature_quality = -1;
		bool _reset_next = true;
		std::vector<std::pair<NVSDK_NGX_Handle *, uint64_t>> _retired;
		std::vector<std::pair<ID3D12Resource *, uint64_t>> _parked;

		// What prepare() captured for the following upscale()
		tsr_inputs _last;
		bool _prepared = false;
		bool _has_reactive = false;

		uint64_t _frame = 0;
		uint64_t _evaluations = 0;
	};
}
