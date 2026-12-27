#pragma once
#include "common.hpp"

namespace adlss
{
	enum class upscaler_choice { automatic, dlss, fsr, fsr3 };
	enum class fg_choice { automatic, dlss, fsr };

	struct config
	{
		bool enabled = true;
		upscaler_choice upscaler = upscaler_choice::automatic;   // automatic: DLSS where it runs, FSR elsewhere
		bool fsr_reactive = true;        // FSR 3: mark particles and glass so they ghost less
		int render_preset = 0;           // NVSDK_NGX_DLSS_Hint_Render_Preset value, 0 = SDK default
		bool auto_exposure = true;
		bool pre_exposure = true;        // hand UE's pre-exposure to the upscaler
		bool raw_motion = true;          // give the upscaler the game's own motion vectors instead of the ones TSR has dilated
		float jitter_sign_x = 1.0f;
		float jitter_sign_y = 1.0f;
		bool mv_gamma = true;            // velocity encoding: gamma (UE 5.3 TSR) or linear
		bool composite_translucency = true;
		bool fill_half_res = true;
		int sharpness = 0;               // 0-100: our sharpening after DLSS (0 = off)
		bool mip_bias_auto = true;       // read by the UE4SS script: NVIDIA's DLSS mip bias, log2(render / output) - 1
		float mip_bias = -0.3f;          // read by the UE4SS script when not auto: r.ViewTextureMipBias.Offset (Unreal's default -0.3)
		int render_scale = 0;            // read by the UE4SS script, 0 = leave the game's value
		bool tsr_history_100 = true;     // read by the UE4SS script
		bool character_full_tick = true; // read by the UE4SS script: update the player character every frame
		int motion_blur = 0;             // read by the UE4SS script: 0 = the game's, 1 = off, 2 = custom strength (motion_blur_amount)
		int motion_blur_amount = 25;     // 0-100 (Unreal's usual strength is 50)
		bool mouse_smoothing_off = true; // read by the UE4SS script: Unreal's mouse smoothing off
		bool face_motion = false;        // read by the UE4SS script: per-bone motion vectors on characters
		bool crowd_detail = false;       // read by the UE4SS script: the game's highest crowd quality, full characters further out
		int crowd_distance = 80;         // read by the UE4SS script: metres where they become simple meshes, 40 = the game's own for Ultra
		bool limb_motion = false;        // read by the UE4SS script: per-bone motion for the crowd's simpler characters, which the game turns off
		bool dynamic_steady = true;      // Dynamic: our own choice of multiplier, which changes rarely; false = NVIDIA's, every frame
		int frame_gen = 0;               // frame generation: 0 off, 2/3/4 = 2x/3x/4x, 5 = Dynamic (FSR always does 2x)
		fg_choice fg_method = fg_choice::automatic;   // read at launch. automatic: DLSS where it runs, FSR elsewhere
		std::string fg_preload;          // read at launch: a DLL next to the game's exe to load before Streamline starts, empty = none
		int fps_limit = -1;              // frame rate cap through Reflex (screen frames): -1 auto (just under the refresh rate), 0 off, else FPS
		bool fps_limit_engine = true;    // always: cap through the game's own frame limit (t.MaxFPS via UE4SS), Reflex as backstop
		bool fg_keep_loaded = false;     // start Streamline (or AMD's swap chain) at launch even with frame generation off: no restart to turn it on, but about 0.6 ms per frame
		bool fg_hudless = true;          // give frame generation the image without the HUD (HUD stays sharp; needs a restart)
		bool fg_game_thread = true;      // always (falls back by itself if the hook fails): Reflex sleep + simulation markers on the game thread (frame start) instead of after Present
		bool debug_log = false;          // log every TSR-family dispatch the add-on sees
		uint32_t revision = 0;           // bumps on every successful reload
	};

	// Loads AincradDLSS.ini from the add-on folder (writes a default one if missing).
	void config_init(const std::wstring &dir);
	// Re-reads the file if its modification time changed. Cheap to call often.
	void config_poll();
	config config_get();
	// Writes the settings back to AincradDLSS.ini, keeping its comments, and applies them.
	void config_save(const config &c);
	// Path of a file next to AincradDLSS.ini.
	std::wstring config_sibling(const wchar_t *name);
}
