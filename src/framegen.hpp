// Frame generation: DLSS through NVIDIA Streamline (sl.dlss_g, manual hooking), or AMD FSR (fsr_framegen.cpp).
#pragma once
#include "common.hpp"

namespace adlss
{
	// UE 5.3 View uniform buffer (TSR UpdateHistory b1), offsets from the shader reflection.
	namespace view_ub
	{
		constexpr size_t translated_world_to_clip = 0;
		constexpr size_t relative_world_to_clip = 64;
		constexpr size_t view_to_translated_world = 256;
		constexpr size_t view_to_clip = 448;
		constexpr size_t view_to_clip_no_aa = 512;
		constexpr size_t clip_to_prev_clip = 1808;
		constexpr size_t needed = clip_to_prev_clip + 64;   // bytes frame generation needs
		// Further on, only for the pre-exposure. The two sizes were seen in the game (v0.21 test 1's log), the
		// rest follows from the order of UE 5.3's View parameters, so read_pre_exposure() checks them all.
		constexpr size_t view_size_and_inv = 2000;     // float4 ViewSizeAndInvSize
		constexpr size_t buffer_size_and_inv = 2048;   // float4 BufferSizeAndInvSize
		constexpr size_t msaa_samples = 2112;          // int NumSceneColorMSAASamples
		constexpr size_t pre_exposure = 2120;          // float PreExposure, then OneOverPreExposure
		constexpr size_t read = 2240;                  // bytes we read
	}

	// One frame's inputs, captured when DLSS upscaled the screen view.
	struct fg_inputs
	{
		float view[view_ub::read / 4];   // copy of the View uniform buffer's first bytes
		ID3D12Resource *depth = nullptr;   // our R32_FLOAT copy of the scene depth (render resolution)
		ID3D12Resource *motion = nullptr;  // our decoded motion vectors
		uint2 view_min, view_size;         // render viewport inside depth/motion
		float2 jitter;                     // input pixels
		float2 mv_to_pixels;               // motion * this = previous-minus-current, in render pixels
		bool reset = false;
		uint2 output;                      // upscaled size (must be the back buffer's to be tagged)
	};

	struct fg_status
	{
		bool wanted = false;        // frame_gen != off in the ini
		bool started = false;       // loaded, and the game's swap chain is Streamline's or AMD's proxy
		bool fsr = false;           // it's FSR (2x only)
		std::string name;           // "DLSS", "FSR 3.1.6", ...
		std::string note;           // why it isn't the kind the settings ask for
		bool restart_needed = false;
		bool can_switch = false;    // the type can be changed without a restart
		bool running = false;       // generating right now
		uint32_t presented_per_frame = 0;
		uint32_t max_generated = 0;
		bool dynamic_supported = false;
		uint32_t sl_status = 0;     // sl::DLSSGStatus bits
		uint64_t frames = 0, frames_tagged = 0;
		float limit_fps = 0;        // Reflex frame limit in screen FPS (0 = none)
		uint32_t refresh_hz = 0;
		bool hudless = false;       // the last tagged frame came with an image without the HUD
		std::string problem;
	};

	void framegen_register();
	void framegen_unregister();
	// hud.cpp: copies the screen just before the game draws its HUD (Slate), for frame generation's
	// HUD-less colour input; with Verbose log, F9 also records how one frame reaches the screen.
	void hud_register();
	void hud_unregister();
	bool hud_capture_active();
	// This frame's HUD-less copy (state: all shader resource), or null if none was taken. Call before
	// the frame's Present reaches Streamline (the ReShade present event has already run by then).
	ID3D12Resource *hud_take_hudless();
	// The game's command list `cmd` holds this frame's DLSS work; inputs are handed to Streamline
	// when the list is submitted.
	void framegen_submit(command_list *cmd, const fg_inputs &in);
	bool framegen_enabled();   // worth capturing inputs
	bool framegen_is_fsr();    // FSR frame generation is in place: its inputs have to start at (0,0)
	fg_status framegen_status();
}
