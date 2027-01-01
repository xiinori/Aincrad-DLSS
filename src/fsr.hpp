// AMD FSR Upscaling through AMD's signed FSR SDK DLLs (Win64\fsr). AMD's API picks the newest version the
// graphics card supports: FSR 4 (machine learning) on Radeon RX 6000 and newer, FSR 3.1 on anything else,
// NVIDIA GTX and Intel cards included.
#pragma once
#include "common.hpp"
#include <memory>

namespace adlss
{
	// Everything FSR needs for one frame. Textures start at (0,0); inputs are in NON_PIXEL_SHADER_RESOURCE,
	// the output in UNORDERED_ACCESS.
	struct fsr_frame
	{
		ID3D12GraphicsCommandList *cl = nullptr;
		ID3D12Resource *color = nullptr, *depth = nullptr, *motion = nullptr, *output = nullptr;
		ID3D12Resource *reactive = nullptr;   // optional
		uint2 render, upscaled;
		float2 jitter;                        // render pixels
		float2 mv_scale;                      // motion * this = previous minus current, in render pixels
		float frame_ms = 16.6f;
		float pre_exposure = 1.0f;            // what UE already multiplied the colour by
		float near_plane = 10.0f;             // Unreal units (cm)
		float fov_y = 1.0f;                   // radians
		bool reset = false;
	};

	class fsr_upscaler
	{
	public:
		fsr_upscaler();
		~fsr_upscaler();

		// Loads AMD's DLLs and lists the FSR versions this graphics card can run. Tried once.
		bool ensure_loaded(ID3D12Device *device, const std::wstring &dir);
		// Records FSR into frame.cl. force_fsr3: use FSR 3.1 even if the card could run a newer version.
		bool evaluate(const fsr_frame &frame, bool force_fsr3, bool auto_exposure, bool debug);
		// Drops the current context once the GPU is done with it (switching to DLSS, say).
		void release_context();
		// It kept failing on this machine and is no longer tried
		bool gave_up() const { return _gave_up; }
		// A deliberate change to the upscaler settings is a new attempt.
		void retry() { _failures = 0; _gave_up = _newest_failed = false; }
		void on_present();
		void shutdown();

		// The running version ("FSR 4.1.2"), and every version this card can run, newest first
		const std::string &version() const { return _version; }
		const std::string &available() const { return _available; }
		const std::string &problem() const { return _problem; }

	private:
		struct context;
		bool ensure_context(const fsr_frame &frame, bool force_fsr3, uint32_t flags);
		bool fail(const std::string &why);
		void count_failure(bool fsr3);

		ID3D12Device *_device = nullptr;
		bool _tried = false, _loaded = false;
		std::string _version, _available, _problem;
		uint64_t _fsr3_id = 0;
		std::unique_ptr<context> _context;
		std::vector<std::pair<std::unique_ptr<context>, uint64_t>> _retired;
		uint64_t _frame = 0;
		uint64_t _evaluations = 0;
		uint32_t _failures = 0;   // in a row
		bool _newest_failed = false;   // use FSR 3.1 instead
		bool _gave_up = false;
		bool _reset_next = true;
	};
}
