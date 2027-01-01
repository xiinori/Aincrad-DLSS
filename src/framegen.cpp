// Frame generation: NVIDIA DLSS through Streamline 2.14 (manual hooking), or AMD FSR (fsr_framegen.cpp).
// Which one is decided once, when the game creates its swap chain, because each needs its own proxy swap
// chain in place of the game's. Only in the test build (build.bat live, ADLSS_LIVE_SWITCH) and on NVIDIA cards
// the game gets our own stand-in (swap_proxy.cpp), and the proxy behind it is replaced when the type changes
// in the menu: for comparing DLSS and FSR without restarts. Not in releases: it costs a screen copy per frame.
// Hooks, inputs, HUD-less image and frame limit are shared.
//
// Method (learned from DoubleExposureDLSS / ReunionDLSS by GreatDanish1026, MIT licence, see
// THIRD_PARTY_NOTICES.txt; the matrix helpers below are adapted from there):
//  - Streamline's frame generation lives in a proxy swap chain. When the D3D12 device is created,
//    the system DXGI factory's CreateSwapChain / CreateSwapChainForHwnd vtable entries are hooked
//    (below ReShade, whose own factory calls them). When the game creates its swap chain we start
//    Streamline for that queue's device and create the swap chain through Streamline's proxy
//    factory, so ReShade ends up wrapping Streamline's proxy swap chain.
//  - The proxy's Present is hooked: that's where a frame ends (Reflex/PCL markers, frame token,
//    DLSS-G options) and the next one starts (Reflex sleep).
//  - Each frame, when DLSS upscales the screen view, our depth copy, our motion vectors and the
//    camera (from UE's View uniform buffer) are prepared. They are handed to Streamline when the
//    command list holding that work is submitted (execute_command_list), which ties them to the
//    frame the next Present shows.
//  - Streamline is only started if frame generation was on when the game launched; turning it
//    off later is live, turning it on needs a restart.
#include "framegen.hpp"
#include "diag.hpp"
#include "fsr_framegen.hpp"
#include "steady.hpp"
#include "reliability.hpp"
#include "swap_proxy.hpp"
#include "config.hpp"
#include <dxgi1_6.h>
#include <intrin.h>
#include <string>
#include <vector>
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_security.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>

namespace adlss
{
	namespace
	{
#ifdef ADLSS_LIVE_SWITCH
		constexpr bool k_live_switch = true;
#else
		constexpr bool k_live_switch = false;
#endif
		constexpr const char *k_project_id = "e0935199-9b82-400b-8baf-2ef676037471";

		struct sl_api
		{
			HMODULE mod = nullptr;
			PFun_slInit *init = nullptr;
			PFun_slShutdown *shutdown = nullptr;
			PFun_slIsFeatureSupported *is_supported = nullptr;
			PFun_slSetTagForFrame *set_tag = nullptr;
			PFun_slSetConstants *set_constants = nullptr;
			PFun_slGetFeatureFunction *get_feature_function = nullptr;
			PFun_slGetNewFrameToken *new_frame_token = nullptr;
			PFun_slSetD3DDevice *set_device = nullptr;
			PFun_slUpgradeInterface *upgrade = nullptr;
			PFun_slDLSSGSetOptions *dlssg_set_options = nullptr;
			PFun_slDLSSGGetState *dlssg_get_state = nullptr;
			PFun_slReflexSetOptions *reflex_set_options = nullptr;
			PFun_slReflexSleep *reflex_sleep = nullptr;
			PFun_slReflexGetState *reflex_get_state = nullptr;   // optional
			PFun_slPCLSetMarker *pcl_marker = nullptr;
			PFun_slFreeResources *free_resources = nullptr;   // optional
		} g_sl;

		// Recursive: Streamline calls made under it (its shutdown submits a last command list) come
		// back here through ReShade's execute_command_list event on the same thread.
		std::recursive_mutex g_mutex;

		int g_launch_mode = 0;              // frame_gen at launch (0 = Streamline never started)
		bool g_factory_hooked = false, g_init_tried = false, g_ready = false;
		std::atomic<bool> g_upgraded{ false };
		std::string g_problem;

		enum class method { none, dlss, fsr };
		method g_method = method::none;
		fg_choice g_choice = fg_choice::automatic;   // fg_method at launch
		bool g_method_decided = false;
		std::string g_method_note;
		// Never destroyed: at process exit AMD's threads are already gone, and waiting for them would hang
		fsr_framegen &g_fsr = *new fsr_framegen;
		swapchain *g_reshade_sc = nullptr;   // for its colour space

		// Our stand-in for the game's swap chain, when the type can be changed while the game runs
		swap_proxy *g_proxy = nullptr;       // not a reference
		IDXGIFactory2 *g_factory = nullptr;  // the one the game's swap chain came from
		ID3D12CommandQueue *g_game_queue = nullptr;
		bool g_dlss_failed = false;          // DLSS frame generation can't run on this PC
		int g_switch_failed = -1;            // fg_method that couldn't be switched to (not tried again until it changes)
		std::string g_switch_problem;

		sl::FrameToken *g_token = nullptr;   // the frame being presented
		uint32_t g_frame = 0;
		uint32_t g_next_id = 1;              // next frame id handed out

		// Game-thread timing: UE pumps window messages (PeekMessageW until it returns FALSE) once at the
		// start of every game-thread frame. That is where Reflex's sleep belongs (and where ReLimiter
		// paces): before the game reads input and simulates. Frames started there wait in g_sim until
		// their Present, which takes the oldest.
		bool g_game_thread_mode = false;     // fg_game_thread at launch
		DWORD g_game_thread = 0;             // the game window's thread
		std::atomic<uint64_t> g_sim_starts{ 0 };
		uint64_t g_sim_starts_at_present = 0;
		uint32_t g_quiet_presents = 0;       // presents in a row without a game-thread frame start
		struct sim_frame { uint32_t id; sl::FrameToken *token; };
		std::deque<sim_frame> g_sim;
		bool g_sim_open = false;
		sim_frame g_sim_current{};
		uint32_t g_last_tagged = UINT32_MAX;
		uint32_t g_tagged_run = 0;          // presents in a row with inputs
		std::atomic<uint64_t> g_presents{ 0 }, g_tagged{ 0 }, g_hudless_tagged{ 0 };
		bool g_hudless_last = false;
		option_retry<int> g_mode_retry;
		option_retry<uint32_t> g_limit_retry;
		std::string g_mode_problem, g_limit_problem;
		int g_applied = -1;                 // DLSS-G mode last set (-1 none, 0 off, 2 and up = the multiplier, or k_nvidia_dynamic)
		constexpr int k_nvidia_dynamic = 100;
		steady_multiplier g_steady;         // our own Dynamic: the multiplier it holds now
		uint32_t g_max_generated = 1;
		bool g_dynamic_supported = false, g_caps_known = false;
		sl::DLSSGState g_state{};

		uint32_t g_bb_w = 0, g_bb_h = 0;
		uint32_t g_refresh_hz = 0;          // the game window's monitor
		uint32_t g_limit_us = UINT32_MAX;   // Reflex frame limit last set
		float g_limit_fps = 0;              // screen frames per second it means (0 = none)
		float g_engine_fps = -1;            // game frame cap last handed to the UE4SS script (t.MaxFPS)

		// The UE4SS script reads this file and sets t.MaxFPS. UE waits for its cap before it reads the
		// clock for the frame, so the time step matches when the frame reaches the screen. (Reflex's wait
		// runs later in the frame, after the clock was read, which makes the time step uneven.)
		void write_engine_cap(float fps)
		{
			if (fps == g_engine_fps)
				return;
			const std::wstring path = config_sibling(L"AincradDLSS.runtime.txt");
			const std::wstring tmp = path + L".tmp";
			bool written = false;
			if (FILE *f = _wfopen(tmp.c_str(), L"wb"))
			{
				const bool ok = fprintf(f, "game_max_fps=%.2f\n", fps) > 0;
				written = fclose(f) == 0 && ok;
			}
			if (!written || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
			{
				DeleteFileW(tmp.c_str());
				if (log_gate("fg_cap_write_failed", 3, 600))
					logf("frame rate limit: could not write the game's cap; will retry");
				return;
			}
			g_engine_fps = fps;   // only cache the value if the script can actually read it
			if (fps > 0)
				logf("frame rate limit: game's own cap t.MaxFPS %.2f (game frames)", fps);
		}

		struct pending { sl::Constants constants{}; fg_inputs in; };
		std::map<uint64_t, pending> g_pending;   // recorded, by native command list
		std::atomic<bool> g_have_pending{ false };   // g_pending may hold something: spares every other submit the lock
		std::deque<pending> g_submitted;         // submitted to the GPU, oldest first

		// The type the settings ask for
		method wanted_method(const config &c)
		{
			if (c.fg_method == fg_choice::automatic)
				return g_dlss_failed ? method::fsr : method::dlss;
			return c.fg_method == fg_choice::fsr ? method::fsr : method::dlss;
		}

		// The menu asks for the other type than the one that's loaded. Until that's in place (switched at
		// the next Present, or after a restart without our stand-in) nothing may run, not the wrong type either.
		bool type_mismatch(const config &c)
		{
			if (g_proxy != nullptr)
				return wanted_method(c) != g_method;
			return (c.fg_method == fg_choice::fsr && g_method == method::dlss) || (c.fg_method == fg_choice::dlss && g_method == method::fsr);
		}

		// The frame generation setting that applies now (0 = off)
		int active_setting()
		{
			const config c = config_get();
			return !c.enabled || type_mismatch(c) ? 0 : c.frame_gen;
		}

		// ---- matrices: row-major, row vector * matrix (UE's convention) ----------------------------
		bool invert(const float *m, float *out)
		{
			float inv[16];
			inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
			inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
			inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
			inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
			inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
			inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
			inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
			inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
			inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
			inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
			inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
			inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
			inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
			inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
			inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
			inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
			const double det = double(m[0]) * inv[0] + double(m[1]) * inv[4] + double(m[2]) * inv[8] + double(m[3]) * inv[12];
			if (det == 0 || !std::isfinite(det))
				return false;
			for (int i = 0; i < 16; ++i)
				out[i] = float(inv[i] / det);
			return true;
		}

		void multiply(const float *a, const float *b, float *out)
		{
			for (int r = 0; r < 4; ++r)
				for (int c = 0; c < 4; ++c)
				{
					double s = 0;
					for (int k = 0; k < 4; ++k)
						s += double(a[r * 4 + k]) * b[k * 4 + c];
					out[r * 4 + c] = float(s);
				}
		}

		void to_sl(sl::float4x4 &d, const float *s)
		{
			for (uint32_t r = 0; r < 4; ++r)
				d.setRow(r, sl::float4(s[r * 4], s[r * 4 + 1], s[r * 4 + 2], s[r * 4 + 3]));
		}

		const float *mat(const fg_inputs &in, size_t offset) { return in.view + offset / 4; }

		// The View buffer must look like UE's: reversed-Z perspective projection (w = view z) whose
		// jittered and unjittered versions match apart from jitter, and orthonormal camera axes.
		bool camera_ok(const fg_inputs &in, bool log)
		{
			const float *p = mat(in, view_ub::view_to_clip_no_aa), *pj = mat(in, view_ub::view_to_clip), *axes = mat(in, view_ub::view_to_translated_world);
			const auto len = [](const float *v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
			const bool ok = p[0] > 0.1f && p[5] > 0.1f && std::fabs(p[11] - 1) < 1e-4f && std::fabs(p[15]) < 1e-4f &&
				std::fabs(p[0] - pj[0]) < 1e-4f && std::fabs(p[5] - pj[5]) < 1e-4f && p[14] > 0 &&
				std::fabs(len(axes) - 1) < 1e-3f && std::fabs(len(axes + 4) - 1) < 1e-3f && std::fabs(len(axes + 8) - 1) < 1e-3f;
			if (log)
				logf("frame generation: View buffer check %s (projection %.4f %.4f near %.3f, axes %.3f %.3f %.3f)",
					ok ? "passed" : "FAILED", p[0], p[5], p[14], len(axes), len(axes + 4), len(axes + 8));
			return ok;
		}

		bool build_constants(const fg_inputs &in, sl::Constants &c)
		{
			const float *proj = mat(in, view_ub::view_to_clip_no_aa), *c2p = mat(in, view_ub::clip_to_prev_clip);
			float inv[16], p2c[16], tmp[16], inv_tw[16];
			if (!invert(proj, inv) || !invert(c2p, p2c))
				return false;
			const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
			to_sl(c.cameraViewToClip, proj);
			to_sl(c.clipToCameraView, inv);
			to_sl(c.clipToLensClip, identity);
			to_sl(c.clipToPrevClip, c2p);
			to_sl(c.prevClipToClip, p2c);
			c.jitterOffset = sl::float2(in.jitter.x, in.jitter.y);
			// motion * mv_to_pixels = pixels; / render size = normalised [-1,1] range
			c.mvecScale = sl::float2(in.mv_to_pixels.x / float(in.view_size.x), in.mv_to_pixels.y / float(in.view_size.y));
			c.cameraPinholeOffset = sl::float2(0, 0);
			// Camera position in UE's relative world: RelativeWorldToClip = T(tile - camera) * TranslatedWorldToClip
			if (invert(mat(in, view_ub::translated_world_to_clip), inv_tw))
			{
				multiply(mat(in, view_ub::relative_world_to_clip), inv_tw, tmp);
				c.cameraPos = sl::float3(-tmp[12], -tmp[13], -tmp[14]);
			}
			else
				c.cameraPos = sl::float3(0, 0, 0);
			const float *axes = mat(in, view_ub::view_to_translated_world);   // rows: right, up, forward
			c.cameraRight = sl::float3(axes[0], axes[1], axes[2]);
			c.cameraUp = sl::float3(axes[4], axes[5], axes[6]);
			c.cameraFwd = sl::float3(axes[8], axes[9], axes[10]);
			c.cameraNear = proj[14];
			c.cameraFar = 1e6f;   // UE's reversed-Z projection has no far plane
			c.cameraFOV = 2 * std::atan(1 / proj[5]);
			c.cameraAspectRatio = proj[5] / proj[0];
			c.depthInverted = sl::Boolean::eTrue;
			c.cameraMotionIncluded = sl::Boolean::eTrue;
			c.motionVectors3D = sl::Boolean::eFalse;
			c.reset = in.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
			c.orthographicProjection = sl::Boolean::eFalse;
			c.motionVectorsDilated = sl::Boolean::eTrue;   // TSR's dilated velocity
			c.motionVectorsJittered = sl::Boolean::eFalse;
			c.minRelativeLinearDepthObjectSeparation = 40.0f;
			return true;
		}

		// ---- frames, Reflex, DLSS-G options -------------------------------------------------------
		void marker(sl::PCLMarker m)
		{
			if (g_sl.pcl_marker && g_token)
				g_sl.pcl_marker(m, *g_token);
		}

		// Dynamic: ours (steady.hpp), or Streamline's own with dynamic_steady=0 on cards that have it
		bool steady_dynamic() { return active_setting() == 5 && config_get().dynamic_steady; }
		bool nvidia_dynamic() { return active_setting() == 5 && !config_get().dynamic_steady && g_dynamic_supported; }
		int most_multiplier() { return int(g_max_generated) + 1; }

		void set_frame_generation(bool on)
		{
			if (!g_sl.dlssg_set_options)
				return;
			if (!g_caps_known && g_sl.dlssg_get_state)
			{
				sl::DLSSGState st{};
				if (g_sl.dlssg_get_state(sl::ViewportHandle(0), st, nullptr) == sl::Result::eOk)
				{
					g_caps_known = true;
					g_max_generated = st.numFramesToGenerateMax ? st.numFramesToGenerateMax : 1;
					g_dynamic_supported = st.bIsDynamicMFGSupported == sl::Boolean::eTrue;
					logf("frame generation: up to %u generated frames per rendered frame, Dynamic %s", g_max_generated, g_dynamic_supported ? "supported" : "not supported");
				}
			}
			int mode = on ? active_setting() : 0;   // 0 off, 2-4 = 2x-4x, 5 dynamic
			if (mode == 5)
				mode = steady_dynamic() ? g_steady.multiplier() : nvidia_dynamic() ? k_nvidia_dynamic : 2;
			if (mode != k_nvidia_dynamic)
				mode = std::min(mode, most_multiplier());
			if (mode == g_applied)
			{
				g_mode_retry.clear();
				g_mode_problem.clear();
				return;
			}
			if (!g_mode_retry.due(mode, g_presents))
				return;
			sl::DLSSGOptions o{};
			o.mode = mode == 0 ? sl::DLSSGMode::eOff : mode == k_nvidia_dynamic ? sl::DLSSGMode::eDynamic : sl::DLSSGMode::eOn;
			o.numFramesToGenerate = mode >= 2 && mode != k_nvidia_dynamic ? uint32_t(mode - 1) : 1;
			o.dynamicTargetFrameRate = 0;   // Dynamic: the display's refresh rate
			o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
			const sl::Result r = g_sl.dlssg_set_options(sl::ViewportHandle(0), o);
			if (r != sl::Result::eOk)
			{
				g_mode_problem = "Streamline rejected a frame generation mode (code " + std::to_string(int(r)) + "), retrying";
				if (log_gate("fg_set_options_failed", 5, 20))
					logf("frame generation: slDLSSGSetOptions(mode %d) failed: %d", mode, int(r));
				g_mode_retry.failed(mode, g_presents, mode == 0 ? 1 : 30);
				return;
			}
			g_mode_problem.clear();
			g_mode_retry.clear();
			if (mode == 0 || mode == k_nvidia_dynamic)
				logf("frame generation %s", mode == 0 ? "paused" : "Dynamic (NVIDIA's)");
			else
				logf("frame generation %dx%s", mode, steady_dynamic() ? " (Dynamic)" : "");
			g_applied = mode;
		}

		// Streamline stops generating while the game isn't the window in front, and starts again by itself.
		// A player reported that Dynamic doesn't come back after tabbing out. So Dynamic is switched off
		// while another window is in front, and switched on afresh once the game has been back for a few
		// frames, the same way as after a menu or a loading screen.
		bool g_dynamic_away = false;
		uint32_t g_frames_back = 0;         // presents in a row with the game in front
		bool dynamic_may_run()
		{
			if (!steady_dynamic() && !nvidia_dynamic())
			{
				g_dynamic_away = false;
				return true;
			}
			DWORD process = 0;
			if (const HWND front = GetForegroundWindow())
				GetWindowThreadProcessId(front, &process);
			if (process != GetCurrentProcessId())
			{
				if (!g_dynamic_away && log_gate("fg_away", 20, 0))
					logf("frame generation: another window is in front, Dynamic waits");
				g_dynamic_away = true;
				g_frames_back = 0;
				return false;
			}
			if (g_dynamic_away && ++g_frames_back < 10)
				return false;
			if (g_dynamic_away && log_gate("fg_back", 20, 0))
				logf("frame generation: the game is in front again, Dynamic starts afresh");
			g_dynamic_away = false;
			return true;
		}

		// The most frames per second that suit the screen: just under its refresh rate, NVIDIA's G-Sync cap (0 = not known)
		float refresh_cap()
		{
			return g_refresh_hz >= 50 ? float(g_refresh_hz) - float(g_refresh_hz) * float(g_refresh_hz) / 3600.0f : 0.0f;
		}

		// GPU time per game frame, from Reflex's reports on the last frames (0 = not known)
		double gpu_ms_per_frame()
		{
			static sl::ReflexState state;   // large
			state = {};
			if (g_sl.reflex_get_state == nullptr || g_sl.reflex_get_state(state) != sl::Result::eOk || !state.latencyReportAvailable)
				return 0;
			uint64_t sum = 0;
			uint32_t count = 0;
			for (const sl::ReflexReport &r : state.frameReport)
				if (r.gpuActiveRenderTimeUs != 0)
				{
					sum += r.gpuActiveRenderTimeUs;
					++count;
				}
			return count != 0 ? double(sum) / count / 1000.0 : 0;
		}

		// Once per Present: our Dynamic looks at the frame rate, unless this frame says nothing about it
		void update_steady(bool counts)
		{
			if (!steady_dynamic())
			{
				g_steady = {};   // off or a fixed multiplier: choosing Dynamic again starts at 2x
				return;
			}
			if (!counts)
			{
				g_steady.pause();
				return;
			}
			if (g_mode_retry.pending())
				return;   // the requested multiplier isn't necessarily the one being presented
			const int limit = config_get().fps_limit;
			const double target = limit > 0 ? limit : refresh_cap();
			const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
			if (g_steady.frame(now, target, most_multiplier(), gpu_ms_per_frame) && log_gate("fg_steady", 200, 10))
				logf("frame generation: Dynamic picks %dx (%.0f game frames per second, GPU %.1f ms per frame, %.0f wanted on screen, outside limit %.0f)",
					g_steady.multiplier(), g_steady.fps(), g_steady.gpu_ms(), target, g_steady.outside_limit());
		}

		// Frame limit through Reflex. Over the refresh rate, G-Sync stops working and generated frames
		// are dropped or torn, which shows as uneven motion. The cap is in screen frames; Reflex limits
		// the game's own frames, so it is divided by the frame generation multiplier.
		void update_frame_limit()
		{
			if (!g_sl.reflex_set_options)
				return;
			const int cfg = config_get().fps_limit;
			float screen_fps = 0;
			if (active_setting() == 0)
				;   // the limit is for frame generation: none while it's off
			else if (cfg > 0)
				screen_fps = float(cfg);
			else if (cfg < 0)
				screen_fps = refresh_cap();
			uint32_t multiplier = 1;
			if (g_applied >= 2 && g_applied != k_nvidia_dynamic)
				multiplier = uint32_t(g_applied);
			if (g_applied == k_nvidia_dynamic || (g_dynamic_away && nvidia_dynamic()))
				screen_fps = 0;   // Dynamic paces itself to the refresh rate
			// Reflex limits the frames on screen when frame generation runs (Streamline accounts for the
			// multiplier). The game's own cap counts game frames, so that one is divided by it.
			const int fg_cfg = active_setting();
			if (fg_cfg >= 2 && fg_cfg <= 4)
				multiplier = uint32_t(fixed_multiplier(fg_cfg, most_multiplier()));   // keep the menu cap, but clamp to hardware
			else if (steady_dynamic())
				multiplier = uint32_t(std::min(g_steady.multiplier(), most_multiplier()));
			else if (fg_cfg == 5 && !nvidia_dynamic())
				multiplier = 2;   // unsupported NVIDIA Dynamic falls back to fixed 2x
			// If Streamline rejected a setting, cap against the last confirmed mode, not the requested one.
			if (g_mode_retry.pending())
			{
				if (g_applied >= 2 && g_applied != k_nvidia_dynamic)
					multiplier = uint32_t(g_applied);
				else
					screen_fps = 0;
			}
			const bool engine = config_get().fps_limit_engine;
			write_engine_cap(engine && screen_fps > 0 ? screen_fps / float(multiplier) : 0.0f);
			if (engine)
				g_limit_fps = screen_fps;
			// With the game's own cap, Reflex still gets a slightly higher limit as a backstop: if the game
			// ever runs uncapped above half the refresh rate, frame generation can't show its generated
			// frames (it would exceed the display) and silently drops them. Normally it never engages.
			float reflex_fps = screen_fps;
			if (engine && screen_fps > 0)
			{
				reflex_fps = screen_fps * 1.02f;
				if (g_refresh_hz >= 50)
					reflex_fps = std::min(reflex_fps, float(g_refresh_hz) - 1.0f);
				reflex_fps = std::max(reflex_fps, screen_fps);
			}
			const uint32_t us = screen_fps > 0 ? uint32_t(1e6f / reflex_fps) : 0;
			if (us == g_limit_us)
			{
				g_limit_retry.clear();
				g_limit_problem.clear();
				return;
			}
			if (!g_limit_retry.due(us, g_presents))
				return;
			sl::ReflexOptions o{};
			o.mode = sl::ReflexMode::eLowLatency;
			o.frameLimitUs = us;
			const sl::Result r = g_sl.reflex_set_options(o);
			if (r != sl::Result::eOk)
			{
				g_limit_problem = "Reflex frame limit failed (code " + std::to_string(int(r)) + "), retrying";
				if (log_gate("fg_reflex_limit_failed", 5, 20))
					logf("frame generation: Reflex frame limit failed: %d", int(r));
				g_limit_retry.failed(us, g_presents, 30);
				return;
			}
			g_limit_retry.clear();
			g_limit_problem.clear();
			g_limit_us = us;
			if (!engine)
				g_limit_fps = us ? screen_fps : 0;
			if (us && engine)
				logf("Reflex backstop limit: %.1f FPS on screen (the game's own cap limits first)", reflex_fps);
			else if (us)
				logf("frame rate limit: %.1f FPS on screen (refresh %u Hz)", screen_fps, g_refresh_hz);
			else
				logf("frame rate limit: off");
		}

		// FSR has no Reflex: only the game's own cap. It shows two frames per game frame.
		void update_frame_limit_fsr()
		{
			const config c = config_get();
			float screen_fps = 0;
			const bool fg = active_setting() != 0;
			if (fg && c.fps_limit > 0)
				screen_fps = float(c.fps_limit);
			else if (fg && c.fps_limit < 0 && g_refresh_hz >= 50)
				screen_fps = float(g_refresh_hz) - float(g_refresh_hz) * float(g_refresh_hz) / 3600.0f;
			write_engine_cap(screen_fps / 2);
			g_limit_fps = screen_fps;
		}

		void give_inputs(const pending &p);

		// Pausing (menus, loading) keeps frame generation's memory, so it comes back without a stutter. Once
		// it's switched off in the settings that memory is given back, as NVIDIA's guide asks: after a second
		// or so of presents, when nothing can be using it any more.
		uint32_t g_off_presents = 0;
		bool g_holds_memory = false;
		void free_memory_when_off()
		{
			if (g_applied > 0)
				g_holds_memory = true;
			if (active_setting() != 0 || g_applied > 0)
				g_off_presents = 0;
			else if (g_holds_memory && ++g_off_presents == 120)
			{
				g_holds_memory = false;
				if (g_method == method::fsr)
					g_fsr.release_context();
				else if (g_sl.free_resources != nullptr)
				{
					const sl::Result r = g_sl.free_resources(sl::kFeatureDLSS_G, sl::ViewportHandle(0));
					if (r != sl::Result::eOk)
					{
						logf("frame generation: slFreeResources failed: %d", int(r));
						return;
					}
				}
				else
					return;
				logf("frame generation: switched off, its video memory is freed");
			}
		}

		// Game-thread frame starts are seen and recent (a loading screen may not pump messages).
		void write_entry(void **entry, void *value);

		bool game_thread_active()
		{
			return g_game_thread_mode && g_sim_starts.load() > 0 && g_quiet_presents < 4;
		}

		void game_frame_start()
		{
			sl::FrameToken *token = nullptr;
			{
				std::lock_guard<std::recursive_mutex> lock(g_mutex);
				if (!g_ready || !g_upgraded || g_method != method::dlss)
					return;
				if (g_sim_open && g_sim_current.token)
				{
					g_sl.pcl_marker(sl::PCLMarker::eSimulationEnd, *g_sim_current.token);
					g_sl.pcl_marker(sl::PCLMarker::eRenderSubmitStart, *g_sim_current.token);
				}
				const uint32_t id = g_next_id++;
				if (g_sl.new_frame_token(token, &id) != sl::Result::eOk || token == nullptr)
					return;
				g_sim_current = { id, token };
				g_sim.push_back(g_sim_current);
				while (g_sim.size() > 4)
					g_sim.pop_front();
				g_sim_open = true;
				if (++g_sim_starts == 1)
					logf("frame generation: frames are timed on the game thread (thread %lu)", GetCurrentThreadId());
			}
			// Reflex's sleep (and ReLimiter's wait inside it) runs without the lock
			if (g_sl.reflex_sleep)
				g_sl.reflex_sleep(*token);
			g_sl.pcl_marker(sl::PCLMarker::eSimulationStart, *token);
		}

		using peek_fn = BOOL(WINAPI *)(LPMSG, HWND, UINT, UINT, UINT);
		peek_fn g_peek = nullptr;
		void **g_peek_entry = nullptr;
		thread_local bool t_pumping = false;

		BOOL WINAPI hook_peek(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove)
		{
			if (!t_pumping && hwnd == nullptr && min == 0 && max == 0 && (remove & PM_REMOVE) && GetCurrentThreadId() == g_game_thread)
			{
				t_pumping = true;
				game_frame_start();
			}
			const BOOL r = g_peek(msg, hwnd, min, max, remove);
			if (!r)
				t_pumping = false;   // queue empty: this frame's pump is over
			return r;
		}

		// Points the game exe's import of user32!PeekMessageW at hook_peek.
		bool hook_peek_import(std::string &error)
		{
			const auto base = reinterpret_cast<uint8_t *>(GetModuleHandleW(nullptr));
			const auto dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
			const auto nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
			const IMAGE_DATA_DIRECTORY &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (dir.VirtualAddress == 0)
				return error = "the game has no import table", false;
			for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress); imp->Name != 0; ++imp)
			{
				if (_stricmp(reinterpret_cast<const char *>(base + imp->Name), "user32.dll") != 0 || imp->OriginalFirstThunk == 0)
					continue;
				auto names = reinterpret_cast<IMAGE_THUNK_DATA *>(base + imp->OriginalFirstThunk);
				auto funcs = reinterpret_cast<IMAGE_THUNK_DATA *>(base + imp->FirstThunk);
				for (; names->u1.AddressOfData != 0; ++names, ++funcs)
				{
					if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
						continue;
					const auto by_name = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + names->u1.AddressOfData);
					if (strcmp(reinterpret_cast<const char *>(by_name->Name), "PeekMessageW") != 0)
						continue;
					g_peek = reinterpret_cast<peek_fn>(funcs->u1.Function);
					g_peek_entry = reinterpret_cast<void **>(&funcs->u1.Function);
					write_entry(reinterpret_cast<void **>(&funcs->u1.Function), reinterpret_cast<void *>(&hook_peek));
					return true;
				}
			}
			return error = "PeekMessageW not imported by the game", false;
		}

		// FSR: everything for the frame is handed to AMD's swap chain here, just before its Present
		void before_present_fsr()
		{
			++g_presents;
			++g_frame;
			while (g_submitted.size() > 3)
				g_submitted.pop_front();
			pending p;
			bool have = false;
			if (!g_submitted.empty())
			{
				p = g_submitted.front();
				g_submitted.pop_front();
				have = true;
			}
			// Same rule as DLSS: pause at once without inputs, resume after 3 frames in a row with them
			g_tagged_run = have ? g_tagged_run + 1 : 0;
			const config c = config_get();
			const bool want = have && c.enabled && active_setting() != 0 && (g_applied > 0 || g_tagged_run >= 3);

			fsr_fg_frame f;
			if (want)
			{
				const sl::Constants &k = p.constants;
				f.depth = p.in.depth;
				f.motion = p.in.motion;
				f.hudless = hud_take_hudless();
				f.render = p.in.view_size;
				f.output = p.in.output;
				f.jitter = p.in.jitter;
				f.mv_scale = p.in.mv_to_pixels;
				f.near_plane = k.cameraNear;
				f.fov_y = k.cameraFOV;
				const auto copy = [](float *d, const sl::float3 &s) { d[0] = s.x; d[1] = s.y; d[2] = s.z; };
				copy(f.position, k.cameraPos);
				copy(f.up, k.cameraUp);
				copy(f.right, k.cameraRight);
				copy(f.forward, k.cameraFwd);
				f.reset = p.in.reset;
			}
			const color_space cs = g_reshade_sc != nullptr ? g_reshade_sc->get_color_space() : color_space::unknown;
			const bool hdr = cs == color_space::extended_srgb_linear || cs == color_space::hdr10_st2084 || cs == color_space::hdr10_hlg;
			const bool on = g_fsr.before_present(want ? &f : nullptr, hdr, c.debug_log);
			if (int(on) * 2 != g_applied)
			{
				if (on || g_applied > 0)
					logf("frame generation %s", on ? "2x (FSR)" : "paused");
				g_applied = on ? 2 : 0;
			}
			if (on)
			{
				g_hudless_last = f.hudless != nullptr;
				if (++g_tagged == 1)
					logf("frame generation: first frame handed to FSR (render %ux%u, HUD-less image %s)", f.render.x, f.render.y, f.hudless ? "yes" : "no");
			}
			update_frame_limit_fsr();
			free_memory_when_off();
		}

		void before_present()
		{
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			if (!g_ready)
				return;
			if (g_method == method::fsr)
				return before_present_fsr();
			++g_presents;
			// Which frame is this Present? With game-thread timing: the oldest started frame.
			const uint64_t starts = g_sim_starts.load();
			g_quiet_presents = starts == g_sim_starts_at_present ? g_quiet_presents + 1 : 0;
			g_sim_starts_at_present = starts;
			if (game_thread_active() && !g_sim.empty())
			{
				while (g_sim.size() > 3)
					g_sim.pop_front();
				g_token = g_sim.front().token;
				g_frame = g_sim.front().id;
				g_sim.pop_front();
			}
			// Each Present shows the oldest frame whose inputs were submitted. UE can submit the next
			// frame's work before presenting this one, so matching by order (not by "latest") keeps
			// every frame's depth, motion and camera with the image they belong to.
			while (g_submitted.size() > 3)
				g_submitted.pop_front();   // presents that never came (loading, hitches)
			if (!g_submitted.empty())
			{
				const pending p = g_submitted.front();
				g_submitted.pop_front();
				if (g_upgraded && g_token)
					give_inputs(p);
			}
			marker(sl::PCLMarker::eRenderSubmitEnd);
			// A frame without inputs (menus, loading, DLSS off, a view that doesn't fill the screen) can't
			// be generated from: pause at once, so Streamline never works from missing or stale inputs.
			// Resume only after 3 frames in a row with inputs, so a transition doesn't flicker it on and off.
			g_tagged_run = g_last_tagged == g_frame ? g_tagged_run + 1 : 0;
			const bool have_inputs = g_tagged_run > 0 && (g_applied > 0 || g_tagged_run >= 3);
			const bool may_run = dynamic_may_run();
			update_steady(config_get().enabled && have_inputs && may_run && g_applied > 0);
			set_frame_generation(config_get().enabled && have_inputs && may_run);
			update_frame_limit();
			free_memory_when_off();
			if (g_sl.dlssg_get_state && g_presents % 30 == 0)
			{
				sl::DLSSGState st{};
				if (g_sl.dlssg_get_state(sl::ViewportHandle(0), st, nullptr) == sl::Result::eOk)
				{
					if (st.status != g_state.status || st.numFramesActuallyPresented != g_state.numFramesActuallyPresented)
						logf("frame generation state: %u frame(s) presented per game frame, status 0x%x", st.numFramesActuallyPresented, unsigned(st.status));
					g_state = st;
				}
			}
			marker(sl::PCLMarker::ePresentStart);
		}

		void after_present()
		{
			sl::FrameToken *token = nullptr;
			{
				std::lock_guard<std::recursive_mutex> lock(g_mutex);
				if (!g_ready || g_method != method::dlss)
					return;
				marker(sl::PCLMarker::ePresentEnd);
				if (game_thread_active())
					return;   // the next frame starts (and sleeps) on the game thread
				const uint32_t next = g_next_id++;
				if (g_sl.new_frame_token(token, &next) != sl::Result::eOk || token == nullptr)
					return;
				g_token = token;
				g_frame = next;
			}
			// Reflex's sleep paces the next frame; it runs without the lock.
			if (g_sl.reflex_sleep)
				g_sl.reflex_sleep(*token);
			g_sl.pcl_marker(sl::PCLMarker::eSimulationStart, *token);
			g_sl.pcl_marker(sl::PCLMarker::eSimulationEnd, *token);
			g_sl.pcl_marker(sl::PCLMarker::eRenderSubmitStart, *token);
		}

		// ---- vtable hooks -------------------------------------------------------------------------
		struct patch_record { void **entry; void *hook; void *original; };
		patch_record g_patches[8];
		int g_patch_count = 0;

		void write_entry(void **entry, void *value)
		{
			DWORD old = 0;
			if (!VirtualProtect(entry, sizeof(void *), PAGE_READWRITE, &old))
				return;
			*entry = value;
			VirtualProtect(entry, sizeof(void *), old, &old);
		}

		bool patch(void *object, int slot, void *hook, void **original)
		{
			void **entry = &(*static_cast<void ***>(object))[slot];
			for (int i = 0; i < g_patch_count; ++i)
				if (g_patches[i].entry == entry && *entry == hook)
					return true;
			if (g_patch_count == 8)
				return false;
			*original = *entry;
			g_patches[g_patch_count++] = { entry, hook, *original };
			write_entry(entry, hook);
			return true;
		}

		void unpatch()
		{
			for (int i = g_patch_count - 1; i >= 0; --i)
				if (*g_patches[i].entry == g_patches[i].hook)
					write_entry(g_patches[i].entry, g_patches[i].original);
			g_patch_count = 0;
		}

		using present_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
		using present1_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
		using create_sc_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory *, IUnknown *, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
		using create_hwnd_fn = HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory2 *, IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *, IDXGISwapChain1 **);
		present_fn g_present = nullptr;
		present1_fn g_present1 = nullptr;
		create_sc_fn g_create_sc = nullptr;
		create_hwnd_fn g_create_hwnd = nullptr;

		thread_local bool t_presenting = false;   // AMD's Present1 calls its own Present

		HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *sc, UINT sync, UINT flags)
		{
			const bool frame = (flags & DXGI_PRESENT_TEST) == 0 && !t_presenting;
			if (frame) before_present();
			const HRESULT hr = g_present(sc, sync, flags);
			if (frame) after_present();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE hook_present1(IDXGISwapChain1 *sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *p)
		{
			const bool frame = (flags & DXGI_PRESENT_TEST) == 0;
			if (frame) before_present();
			t_presenting = g_method == method::fsr;
			const HRESULT hr = g_present1(sc, sync, flags, p);
			t_presenting = false;
			if (frame) after_present();
			return hr;
		}

		// Streamline creates swap chains of its own through the same factory: leave those alone.
		bool called_from_streamline(void *return_address)
		{
			HMODULE mod = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(return_address), &mod))
				return false;
			wchar_t path[MAX_PATH] = {};
			GetModuleFileNameW(mod, path, MAX_PATH);
			const wchar_t *name = wcsrchr(path, L'\\');
			name = name ? name + 1 : path;
			return _wcsnicmp(name, L"sl.", 3) == 0 || _wcsnicmp(name, L"nvngx", 5) == 0;
		}

		thread_local bool t_creating = false;

		template <typename T> bool proc(T *&fn, const char *name)
		{
			fn = reinterpret_cast<T *>(GetProcAddress(g_sl.mod, name));
			return fn != nullptr;
		}

		template <typename T> void feature_fn(sl::Feature f, T *&fn, const char *name)
		{
			void *p = nullptr;
			fn = g_sl.get_feature_function(f, name, p) == sl::Result::eOk ? reinterpret_cast<T *>(p) : nullptr;
			if (fn == nullptr)
				logf("frame generation: %s not available", name);
		}

		void on_sl_log(sl::LogType type, const char *msg)
		{
			if (type == sl::LogType::eInfo)
				return;   // Streamline's own sl.log has those
			std::string s = msg ? msg : "";
			while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
				s.pop_back();
			logf("streamline %s: %s", type == sl::LogType::eError ? "error" : "warning", s.c_str());
		}

		bool g_sl_inited = false;

		// fg_preload: a DLL next to the game's exe that has to be in place before Streamline checks the card.
		// Streamline makes that check inside slInit, right after it loads nvapi64.dll.
		void preload_before_streamline()
		{
			const std::string name = config_get().fg_preload;
			if (name.empty())
				return;
			const std::string ext = name.size() > 4 ? name.substr(name.size() - 4) : std::string();
			if (_stricmp(ext.c_str(), ".dll") != 0 || name.find_first_of("\\/:") != std::string::npos)
			{
				logf("fg_preload: \"%s\" isn't a DLL file name, ignored", name.c_str());
				return;
			}
			wchar_t exe[MAX_PATH] = {};
			GetModuleFileNameW(nullptr, exe, MAX_PATH);
			std::wstring path(exe);
			path.erase(path.find_last_of(L"\\/") + 1);
			path.append(name.begin(), name.end());

			const bool nvapi_before = GetModuleHandleW(L"nvapi64.dll") != nullptr;
			const bool loaded_before = GetModuleHandleW(path.c_str()) != nullptr;
			const HMODULE mod = LoadLibraryW(path.c_str());
			const DWORD error = mod == nullptr ? GetLastError() : 0;
			if (mod == nullptr)
				logf("fg_preload: couldn't load %s (error %lu)", name.c_str(), error);
			else
				logf("fg_preload: %s %s (nvapi64.dll was %s)", name.c_str(), loaded_before ? "was already loaded" : "loaded before Streamline",
					nvapi_before ? "already loaded" : "not loaded yet");
		}

		std::string unsupported_reason(sl::Result r, ID3D12Device *device)
		{
			const std::string driver = gpu_describe(device).driver;
			switch (r)
			{
			case sl::Result::eErrorDriverOutOfDate: return "your NVIDIA driver" + (driver.empty() ? std::string() : " (" + driver + ")") + " is too old";
			case sl::Result::eErrorOSOutOfDate: return "this version of Windows is too old";
			case sl::Result::eErrorOSDisabledHWS: return "turn on Hardware-accelerated GPU scheduling in Windows' graphics settings, then restart the PC";
			case sl::Result::eErrorNoSupportedAdapterFound:
			case sl::Result::eErrorAdapterNotSupported: return "needs an RTX 40 or 50 series card";
			default: break;
			}
			const dll_check dll = check_framegen_dll(module_dir());
			return dll.what != dll_check::state::ok ? dll.problem : "needs an RTX 40/50, a recent driver and Hardware-accelerated GPU scheduling on";
		}

		bool init_streamline(ID3D12Device *device, std::string &error)
		{
			static std::wstring dir;
			dir = module_dir() + L"\\streamline\\";
			const std::wstring interposer = dir + L"sl.interposer.dll";
			if (GetFileAttributesW(interposer.c_str()) == INVALID_FILE_ATTRIBUTES)
				return error = "streamline\\sl.interposer.dll is missing next to the game", false;
			if (!sl::security::verifyEmbeddedSignature(interposer.c_str()))
				return error = "sl.interposer.dll isn't signed by NVIDIA", false;
			preload_before_streamline();
			g_sl.mod = LoadLibraryW(interposer.c_str());
			if (!g_sl.mod || !proc(g_sl.init, "slInit") || !proc(g_sl.shutdown, "slShutdown") || !proc(g_sl.is_supported, "slIsFeatureSupported") ||
				!proc(g_sl.set_tag, "slSetTagForFrame") || !proc(g_sl.set_constants, "slSetConstants") || !proc(g_sl.get_feature_function, "slGetFeatureFunction") ||
				!proc(g_sl.new_frame_token, "slGetNewFrameToken") || !proc(g_sl.set_device, "slSetD3DDevice") || !proc(g_sl.upgrade, "slUpgradeInterface"))
				return error = "couldn't load sl.interposer.dll", false;

			sl::Preferences pref{};
			// Streamline starts NVIDIA's NGX before our upscaler does (dlss.cpp), and passes it these folders to
			// look for DLLs in. The game's folder has to be among them: NGX keeps the first list it gets, so
			// otherwise it doesn't find nvngx_dlss.dll there, and DLSS only starts on PCs where NVIDIA's driver
			// has its own copy. Streamline takes its own DLLs from the first folder that has them.
			const wchar_t *paths[] = { dir.c_str(), module_dir().c_str() };
			pref.pathsToPlugins = paths;
			pref.numPathsToPlugins = 2;
			pref.pathToLogsAndData = dir.c_str();
			pref.logLevel = sl::LogLevel::eDefault;
			pref.logMessageCallback = &on_sl_log;
			// No over-the-air updates: only the DLLs shipped with the mod are used.
			pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
			static const sl::Feature features[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
			pref.featuresToLoad = features;
			pref.numFeaturesToLoad = 3;
			pref.engine = sl::EngineType::eUnreal;
			pref.engineVersion = "5.3";
			pref.projectId = k_project_id;
			pref.renderAPI = sl::RenderAPI::eD3D12;
			sl::Result r = g_sl.init(pref, sl::kSDKVersion);
			if (r != sl::Result::eOk)
				return error = "slInit failed (" + std::to_string(int(r)) + ")", false;
			g_sl_inited = true;
			r = g_sl.set_device(device);
			if (r != sl::Result::eOk)
				return error = "slSetD3DDevice failed (" + std::to_string(int(r)) + ")", false;
			LUID luid = device->GetAdapterLuid();
			sl::AdapterInfo adapter{};
			adapter.deviceLUID = reinterpret_cast<uint8_t *>(&luid);
			adapter.deviceLUIDSizeInBytes = sizeof(luid);
			r = g_sl.is_supported(sl::kFeatureDLSS_G, adapter);
			if (r != sl::Result::eOk)
				return error = "DLSS Frame Generation not supported (" + std::to_string(int(r)) + "): " + unsupported_reason(r, device), false;

			if (!proc(g_sl.free_resources, "slFreeResources"))
				g_sl.free_resources = nullptr;
			feature_fn(sl::kFeatureDLSS_G, g_sl.dlssg_set_options, "slDLSSGSetOptions");
			feature_fn(sl::kFeatureDLSS_G, g_sl.dlssg_get_state, "slDLSSGGetState");
			feature_fn(sl::kFeatureReflex, g_sl.reflex_set_options, "slReflexSetOptions");
			feature_fn(sl::kFeatureReflex, g_sl.reflex_sleep, "slReflexSleep");
			feature_fn(sl::kFeatureReflex, g_sl.reflex_get_state, "slReflexGetState");
			feature_fn(sl::kFeaturePCL, g_sl.pcl_marker, "slPCLSetMarker");
			if (!g_sl.dlssg_set_options || !g_sl.reflex_set_options || !g_sl.pcl_marker)
				return error = "Streamline features missing (see the log)", false;
			sl::ReflexOptions reflex{};
			reflex.mode = sl::ReflexMode::eLowLatency;   // DLSS-G requires Reflex
			r = g_sl.reflex_set_options(reflex);
			if (r != sl::Result::eOk)
				logf("frame generation: slReflexSetOptions failed: %d", int(r));
			const uint32_t first = g_next_id++;
			if (g_sl.new_frame_token(g_token, &first) != sl::Result::eOk)
				return error = "slGetNewFrameToken failed", false;
			g_frame = first;
			return true;
		}

		bool ensure_streamline(IUnknown *queue_or_device)
		{
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			if (g_init_tried)
				return g_sl_inited;
			ID3D12CommandQueue *queue = nullptr;
			if (queue_or_device == nullptr || FAILED(queue_or_device->QueryInterface(IID_PPV_ARGS(&queue))))
				return false;   // not D3D12
			g_init_tried = true;
			ID3D12Device *device = nullptr;
			const HRESULT hr = queue->GetDevice(IID_PPV_ARGS(&device));
			queue->Release();
			std::string err;
			const uint32_t vendor = device != nullptr ? gpu_describe(device).vendor : 0;
			if (FAILED(hr) || device == nullptr)
				err = "couldn't get the swap chain's device";
			else if (vendor != 0 && vendor != k_vendor_nvidia)
			{
				// Don't load NVIDIA's libraries into the game on AMD and Intel cards
				err = "DLSS Frame Generation needs an NVIDIA RTX 40 or 50 series card";
				device->Release();
				device = nullptr;
			}
			else if (!init_streamline(device, err))
			{
				device->Release();
				device = nullptr;
			}
			if (device == nullptr)
			{
				if (g_sl_inited)
					g_sl.shutdown();   // FSR may take over: don't leave Streamline half started
				g_sl_inited = false;
				g_dlss_failed = true;
				g_problem = err;
				logf("frame generation: %s", err.c_str());
				return false;
			}
			device->Release();   // the game keeps it alive
			g_ready = true;
			logf("frame generation: Streamline 2.14 started for the game's swap chain");
			return true;
		}

		// Which frame generation gets the game's swap chain. Decided once, for the first D3D12 swap chain.
		method choose_method(IUnknown *queue_or_device)
		{
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			if (g_method_decided)
				return g_method;
			ID3D12CommandQueue *queue = nullptr;
			if (queue_or_device == nullptr || FAILED(queue_or_device->QueryInterface(IID_PPV_ARGS(&queue))))
				return method::none;   // not D3D12
			queue->Release();
			g_method_decided = true;
			if (g_choice != fg_choice::fsr && ensure_streamline(queue_or_device))
				return g_method = method::dlss;
			if (g_choice == fg_choice::dlss)
				return method::none;   // g_problem says why
			std::string err;
			if (!fsr_framegen::available(module_dir(), err))
			{
				g_problem = g_problem.empty() ? err : g_problem + ". FSR: " + err;
				logf("frame generation: FSR isn't available: %s", err.c_str());
				return method::none;
			}
			if (g_choice == fg_choice::automatic && !g_problem.empty())
			{
				g_method_note = g_problem;
				logf("frame generation: using FSR instead of DLSS");
			}
			g_problem.clear();
			g_ready = true;
			return g_method = method::fsr;
		}

		void *upgrade_factory(IUnknown *factory)
		{
			factory->AddRef();   // the proxy takes this reference
			void *p = factory;
			const sl::Result r = g_sl.upgrade(&p);
			if (r != sl::Result::eOk || p == nullptr || p == factory)
			{
				factory->Release();
				logf("frame generation: slUpgradeInterface(factory) failed: %d", int(r));
				return nullptr;
			}
			return p;
		}

		DXGI_SWAP_CHAIN_DESC1 desc1_of(const DXGI_SWAP_CHAIN_DESC &d)
		{
			DXGI_SWAP_CHAIN_DESC1 r = {};
			r.Width = d.BufferDesc.Width;
			r.Height = d.BufferDesc.Height;
			r.Format = d.BufferDesc.Format;
			r.SampleDesc = d.SampleDesc;
			r.BufferUsage = d.BufferUsage;
			r.BufferCount = d.BufferCount;
			r.Scaling = DXGI_SCALING_STRETCH;
			r.SwapEffect = d.SwapEffect;
			r.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
			r.Flags = d.Flags;
			return r;
		}

		void hook_proxy_present(IDXGISwapChain *sc)
		{
			const bool ok = patch(sc, 8, reinterpret_cast<void *>(&hook_present), reinterpret_cast<void **>(&g_present)) &&
				patch(sc, 22, reinterpret_cast<void *>(&hook_present1), reinterpret_cast<void **>(&g_present1));
			g_upgraded = ok;
			logf("frame generation: swap chain created through %s%s", g_method == method::fsr ? "AMD's proxy" : "Streamline", ok ? "" : " (present hook FAILED)");
		}

		// The game's swap chain as AMD's proxy. False: create the normal one.
		template <typename Create> bool create_fsr(Create create, IUnknown *dev, IDXGISwapChain4 **sc)
		{
			ID3D12CommandQueue *queue = nullptr;
			if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&queue))))
				return false;
			t_creating = true;   // AMD's code creates the real swap chain through the same (hooked) factory
			const HRESULT hr = create(queue, sc);
			t_creating = false;
			queue->Release();
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			g_submitted.clear();
			g_applied = -1;
			g_upgraded = false;
			if (SUCCEEDED(hr))
				g_ready = true;
			else
				g_problem = g_fsr.problem();
			return SUCCEEDED(hr);
		}

		// Hooks the game thread's message pump, for Reflex. Once, when DLSS frame generation is in place.
		void start_game_timing(HWND wnd)
		{
			if (!g_game_thread_mode || !g_ready || g_method != method::dlss || g_peek != nullptr)
				return;
			// The game thread is the one that owns (and pumps) the window
			g_game_thread = GetWindowThreadProcessId(wnd, nullptr);
			std::string err;
			if (g_game_thread == 0 || !hook_peek_import(err))
			{
				logf("frame generation: game-thread timing unavailable (%s), timing after Present", g_game_thread == 0 ? "no window thread" : err.c_str());
				g_game_thread_mode = false;
			}
			else
				logf("frame generation: game-thread timing hooked (window thread %lu)", g_game_thread);
		}

		// ---- changing the type while the game runs --------------------------------------------------
		HRESULT make_dlss(const swap_proxy::creation &c, IDXGISwapChain4 **out)
		{
			void *const factory = upgrade_factory(g_factory);
			if (factory == nullptr)
				return E_FAIL;
			IDXGISwapChain1 *sc = nullptr;
			t_creating = true;
			HRESULT hr = static_cast<IDXGIFactory2 *>(factory)->CreateSwapChainForHwnd(g_game_queue, c.hwnd, &c.desc, nullptr, nullptr, &sc);
			t_creating = false;
			static_cast<IUnknown *>(factory)->Release();
			if (SUCCEEDED(hr))
			{
				hr = sc->QueryInterface(IID_PPV_ARGS(out));
				sc->Release();
			}
			return hr;
		}

		HRESULT make_fsr(const swap_proxy::creation &c, IDXGISwapChain4 **out)
		{
			t_creating = true;
			const HRESULT hr = g_fsr.create_swapchain(g_factory, g_game_queue, c.hwnd, &c.desc, nullptr, out);
			t_creating = false;
			return hr;
		}

		HRESULT make_plain(const swap_proxy::creation &c, IDXGISwapChain4 **out)
		{
			IDXGISwapChain1 *sc = nullptr;
			HRESULT hr = g_create_hwnd(g_factory, g_game_queue, c.hwnd, &c.desc, nullptr, nullptr, &sc);
			if (SUCCEEDED(hr))
			{
				hr = sc->QueryInterface(IID_PPV_ARGS(out));
				sc->Release();
			}
			return hr;
		}

		// Start of every Present, on the thread that presents. The lock isn't held while swap chains go and
		// come: Windows may send the game's window a message, and its thread takes the lock too (game_frame_start).
		void switch_type_if_wanted(swap_proxy *proxy)
		{
			method from, to;
			{
				std::lock_guard<std::recursive_mutex> lock(g_mutex);
				const config c = config_get();
				if (g_switch_failed != -1 && g_switch_failed != int(c.fg_method))
				{
					g_switch_failed = -1;   // another choice in the menu: worth another try
					g_switch_problem.clear();
				}
				if (g_method == method::none || !c.enabled || c.frame_gen == 0 || !type_mismatch(c) || g_switch_failed != -1)
					return;
				from = g_method;
				to = wanted_method(c);
				std::string err;
				const std::string before = g_problem;
				const bool ok = to == method::dlss ? ensure_streamline(g_game_queue) : fsr_framegen::available(module_dir(), err);
				if (!ok)
				{
					g_switch_problem = to == method::dlss ? g_problem : err;
					if (g_switch_problem.empty())   // found out earlier in this session
						g_switch_problem = "it can't run on this PC, see AincradDLSS.log";
					g_problem = before;
					if (c.fg_method == fg_choice::automatic && from == method::fsr)
						g_method_note = g_switch_problem;   // automatic then means FSR, which is what runs
					else
						g_switch_failed = int(c.fg_method);
					logf("frame generation: can't switch to %s: %s", to == method::dlss ? "DLSS" : "FSR", g_switch_problem.c_str());
					return;
				}
				logf("frame generation: switching from %s to %s", from == method::dlss ? "DLSS" : "FSR", to == method::dlss ? "DLSS" : "FSR");
				if (from == method::dlss)
				{
					set_frame_generation(false);
					sl::ReflexOptions off{};
					off.mode = sl::ReflexMode::eOff;
					g_sl.reflex_set_options(off);
				}
				g_upgraded = false;   // nothing below may be used by the other threads until it's in place
				g_pending.clear();
				g_submitted.clear();
				g_sim.clear();
				g_sim_open = false;
			}

			const auto let_go = [from] {
				if (from == method::fsr)
					g_fsr.release_swapchain();
				else if (g_sl.free_resources != nullptr)
					g_sl.free_resources(sl::kFeatureDLSS_G, sl::ViewportHandle(0));
			};
			// If the new one fails: the old kind again, or a normal swap chain so that the game keeps its picture
			bool plain = false;
			const auto fallback = [from, &plain](const swap_proxy::creation &c, IDXGISwapChain4 **out) {
				const HRESULT hr = from == method::dlss ? make_dlss(c, out) : make_fsr(c, out);
				if (SUCCEEDED(hr))
					return hr;
				plain = true;
				return make_plain(c, out);
			};
			const ULONGLONG t0 = GetTickCount64();
			std::string err;
			const bool ok = proxy->replace(let_go, to == method::dlss ? make_dlss : make_fsr, fallback, err);

			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			if (!ok)
			{
				g_switch_failed = int(config_get().fg_method);
				g_switch_problem = err;
				logf("frame generation: switching failed: %s", err.c_str());
			}
			g_method = ok ? to : plain ? method::none : from;
			g_ready = g_method != method::none;
			g_upgraded = g_ready;
			g_problem.clear();
			g_method_note.clear();
			g_applied = -1;
			g_tagged_run = 0;
			g_last_tagged = UINT32_MAX;
			g_limit_us = UINT32_MAX;   // Reflex and its limit are set again
			g_mode_retry.clear(); g_limit_retry.clear();
			g_mode_problem.clear(); g_limit_problem.clear();
			g_quiet_presents = 0;
			if (g_method == method::dlss)
			{
				// A frame of our own to go on with, until the game thread has started one
				sl::FrameToken *token = nullptr;
				const uint32_t id = g_next_id++;
				if (g_sl.new_frame_token(token, &id) == sl::Result::eOk && token != nullptr)
				{
					g_token = token;
					g_frame = id;
				}
				sl::ReflexOptions on{};
				on.mode = sl::ReflexMode::eLowLatency;
				g_sl.reflex_set_options(on);
				HWND wnd = nullptr;
				if (SUCCEEDED(proxy->GetHwnd(&wnd)))
					start_game_timing(wnd);
			}
			if (ok)
				logf("frame generation: switched to %s in %llu ms", to == method::dlss ? "DLSS" : "FSR", static_cast<unsigned long long>(GetTickCount64() - t0));
		}

		// Puts our stand-in in front of the game's new swap chain, if both types may run here. Takes over
		// `sc` and returns what the game gets. Otherwise the proxy itself is hooked, and the type stays.
		IDXGISwapChain1 *stand_in(IDXGISwapChain1 *sc, IDXGIFactory *f, IUnknown *dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 &desc, bool windowed)
		{
			std::string err;
			ID3D12Device *device = nullptr;
			// AMD and Intel cards only have FSR: no stand-in, which costs one copy of the screen per frame
			const bool nvidia = SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&device))) || SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&device))) ?
				gpu_describe(device).vendor == k_vendor_nvidia : false;
			if (device)
				device->Release();
			const bool both = k_live_switch && nvidia && !g_dlss_failed && fsr_framegen::available(module_dir(), err);
			ID3D12CommandQueue *queue = nullptr;
			IDXGIFactory2 *factory = nullptr;
			IDXGISwapChain4 *sc4 = nullptr;
			swap_proxy *p = nullptr;
			if (both && windowed && g_proxy == nullptr && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&queue))) &&
				SUCCEEDED(f->QueryInterface(IID_PPV_ARGS(&factory))) && SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc4))))
			{
				swap_proxy::callbacks cb;
				cb.tick = &switch_type_if_wanted;
				cb.before = &before_present;
				cb.after = &after_present;
				cb.let_go = [] {
					std::lock_guard<std::recursive_mutex> lock(g_mutex);
					g_proxy = nullptr;
					g_upgraded = false;
					if (g_method == method::fsr)
						g_fsr.release_swapchain();
				};
				p = swap_proxy::create(sc4, queue, hwnd, desc, cb);
			}
			if (p == nullptr)
			{
				if (sc4) sc4->Release();
				if (queue) queue->Release();
				if (factory) factory->Release();
				hook_proxy_present(sc);
				return sc;
			}
			sc->Release();   // the stand-in holds the reference from QueryInterface
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			if (g_factory) g_factory->Release();
			if (g_game_queue) g_game_queue->Release();
			g_factory = factory;
			g_game_queue = queue;
			g_proxy = p;
			g_upgraded = true;
			logf("frame generation: swap chain created through %s, the type can be changed in the menu", g_method == method::fsr ? "AMD's proxy" : "Streamline");
			return p;
		}

		HRESULT STDMETHODCALLTYPE hook_create_sc(IDXGIFactory *f, IUnknown *dev, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **out)
		{
			void *caller = _ReturnAddress();
			const method m = t_creating || called_from_streamline(caller) ? method::none : choose_method(dev);
			if (m == method::none || desc == nullptr || out == nullptr)
				return g_create_sc(f, dev, desc, out);
			if (m == method::fsr)
			{
				IDXGISwapChain4 *sc = nullptr;
				if (!create_fsr([&](ID3D12CommandQueue *queue, IDXGISwapChain4 **p) { return g_fsr.create_swapchain(f, queue, desc, p); }, dev, &sc))
					return g_create_sc(f, dev, desc, out);
				*out = stand_in(sc, f, dev, desc->OutputWindow, desc1_of(*desc), desc->Windowed != FALSE);
				return S_OK;
			}
			void *proxy = upgrade_factory(f);
			if (proxy == nullptr)
				return g_create_sc(f, dev, desc, out);
			t_creating = true;
			const HRESULT hr = static_cast<IDXGIFactory *>(proxy)->CreateSwapChain(dev, desc, out);
			t_creating = false;
			static_cast<IUnknown *>(proxy)->Release();
			IDXGISwapChain1 *sc1 = nullptr;
			if (SUCCEEDED(hr) && *out && SUCCEEDED((*out)->QueryInterface(IID_PPV_ARGS(&sc1))))
			{
				(*out)->Release();
				*out = stand_in(sc1, f, dev, desc->OutputWindow, desc1_of(*desc), desc->Windowed != FALSE);
			}
			else if (SUCCEEDED(hr) && *out)
				hook_proxy_present(*out);
			else
				logf("frame generation: CreateSwapChain through Streamline failed: 0x%08lx", static_cast<unsigned long>(hr));
			return hr;
		}

		HRESULT STDMETHODCALLTYPE hook_create_hwnd(IDXGIFactory2 *f, IUnknown *dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs, IDXGIOutput *output, IDXGISwapChain1 **out)
		{
			void *caller = _ReturnAddress();
			const method m = t_creating || called_from_streamline(caller) ? method::none : choose_method(dev);
			if (m == method::none || desc == nullptr || out == nullptr)
				return g_create_hwnd(f, dev, hwnd, desc, fs, output, out);
			if (m == method::fsr)
			{
				IDXGISwapChain4 *sc = nullptr;
				if (!create_fsr([&](ID3D12CommandQueue *queue, IDXGISwapChain4 **p) { return g_fsr.create_swapchain(f, queue, hwnd, desc, fs, p); }, dev, &sc))
					return g_create_hwnd(f, dev, hwnd, desc, fs, output, out);
				*out = stand_in(sc, f, dev, hwnd, *desc, fs == nullptr || fs->Windowed);
				return S_OK;
			}
			void *proxy = upgrade_factory(f);
			if (proxy == nullptr)
				return g_create_hwnd(f, dev, hwnd, desc, fs, output, out);
			t_creating = true;
			const HRESULT hr = static_cast<IDXGIFactory2 *>(proxy)->CreateSwapChainForHwnd(dev, hwnd, desc, fs, output, out);
			t_creating = false;
			static_cast<IUnknown *>(proxy)->Release();
			if (SUCCEEDED(hr) && *out)
				*out = stand_in(*out, f, dev, hwnd, *desc, fs == nullptr || fs->Windowed);
			else
				logf("frame generation: CreateSwapChainForHwnd through Streamline failed: 0x%08lx", static_cast<unsigned long>(hr));
			return hr;
		}

		// Hooks the system DXGI factory's vtable (shared by every factory, ReShade's included).
		bool hook_factory(std::string &error)
		{
			wchar_t sys[MAX_PATH] = {};
			GetSystemDirectoryW(sys, MAX_PATH);
			HMODULE dxgi = LoadLibraryW((std::wstring(sys) + L"\\dxgi.dll").c_str());
			using create_factory2 = HRESULT(WINAPI *)(UINT, REFIID, void **);
			auto create = dxgi ? reinterpret_cast<create_factory2>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
			IDXGIFactory2 *factory = nullptr;
			if (!create || FAILED(create(0, IID_PPV_ARGS(&factory))))
				return error = "couldn't create a DXGI factory", false;
			const bool ok = patch(factory, 10, reinterpret_cast<void *>(&hook_create_sc), reinterpret_cast<void **>(&g_create_sc)) &&
				patch(factory, 15, reinterpret_cast<void *>(&hook_create_hwnd), reinterpret_cast<void **>(&g_create_hwnd));
			factory->Release();
			if (!ok)
				error = "couldn't hook swap chain creation";
			return ok;
		}

		// ---- inputs ----------------------------------------------------------------------------------
		void give_inputs(const pending &p)
		{
			if (g_last_tagged == g_frame)
				return;   // a second set for one frame (hitch): Streamline refuses different constants
			sl::Result r = g_sl.set_constants(p.constants, *g_token, sl::ViewportHandle(0));
			if (r != sl::Result::eOk)
			{
				if (log_gate("fg_constants", 10, 0))
					logf("frame generation: slSetConstants failed: %d", int(r));
				return;
			}
			sl::Resource depth(sl::ResourceType::eTex2d, p.in.depth, nullptr, nullptr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			sl::Resource motion(sl::ResourceType::eTex2d, p.in.motion, nullptr, nullptr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			const sl::Extent extent{ p.in.view_min.y, p.in.view_min.x, p.in.view_size.x, p.in.view_size.y };
			// The scene may fill only part of the screen (a 16:9 cutscene on an ultrawide): centred
			const uint32_t ox = std::min(p.in.output.x, g_bb_w), oy = std::min(p.in.output.y, g_bb_h);
			const sl::Extent bb_extent{ (g_bb_h - oy) / 2, (g_bb_w - ox) / 2, ox, oy };
			// The same screen without the HUD (copied just before the game's UI pass), so Streamline can
			// tell the HUD apart and keep it from being warped. Untagged (null) on frames without one.
			ID3D12Resource *const hudless_res = g_bb_w ? hud_take_hudless() : nullptr;
			sl::Resource hudless(sl::ResourceType::eTex2d, hudless_res, nullptr, nullptr,
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			const sl::ResourceTag tags[4] = {
				sl::ResourceTag(&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent),
				sl::ResourceTag(&motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent),
				sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle::eValidUntilPresent, &bb_extent),
				sl::ResourceTag(hudless_res ? &hudless : nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &bb_extent) };
			r = g_sl.set_tag(*g_token, sl::ViewportHandle(0), tags, g_bb_w ? 4 : 2, nullptr);
			if (r != sl::Result::eOk)
			{
				if (log_gate("fg_tag", 10, 0))
					logf("frame generation: slSetTagForFrame failed: %d", int(r));
				return;
			}
			g_last_tagged = g_frame;
			g_hudless_last = hudless_res != nullptr;
			if (hudless_res && ++g_hudless_tagged == 1)
				logf("frame generation: HUD-less image tagged (HUD kept out of generated frames)");
			if (++g_tagged == 1)
				logf("frame generation: first frame tagged (render %ux%u at %u,%u)", p.in.view_size.x, p.in.view_size.y, p.in.view_min.x, p.in.view_min.y);
		}

		// A command list was submitted: what it prepared belongs to the frame the next Present shows.
		void on_execute(command_queue *, command_list *cl)
		{
			if (!g_have_pending.load(std::memory_order_acquire))
				return;
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			const auto it = g_pending.find(cl->get_native());
			if (it != g_pending.end())
			{
				g_submitted.push_back(it->second);
				g_pending.erase(it);
			}
			if (g_pending.empty())
				g_have_pending.store(false, std::memory_order_release);
		}

		void on_init_device(device *dev)
		{
			if (dev->get_api() != device_api::d3d12)
				return;
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			if (g_factory_hooked || g_launch_mode == 0)
				return;
			std::string err;
			if (!hook_factory(err))
			{
				g_problem = err;
				logf("frame generation: %s", err.c_str());
				return;
			}
			g_factory_hooked = true;
			logf("frame generation: swap chain creation hooked");
		}

		void on_destroy_device(device *dev)
		{
			if (dev->get_api() != device_api::d3d12)
				return;
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			g_pending.clear();
			g_submitted.clear();
			g_ready = false;
			g_upgraded = false;
			if (g_method == method::fsr)
				g_fsr.release_swapchain();
			if (!g_sl_inited)   // also started when the type was changed from DLSS to FSR in this session
				return;
			g_sl.shutdown();
			g_sl_inited = false;
			logf("frame generation: Streamline shut down");
		}

		void on_init_swapchain(swapchain *sc, bool)
		{
			const resource bb = sc->get_current_back_buffer();
			if (bb.handle == 0)
				return;
			const resource_desc d = sc->get_device()->get_resource_desc(bb);
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			g_bb_w = d.texture.width;
			g_bb_h = d.texture.height;
			g_reshade_sc = sc;
			start_game_timing(static_cast<HWND>(sc->get_hwnd()));
			// Refresh rate of the monitor the game is on
			if (HMONITOR mon = MonitorFromWindow(static_cast<HWND>(sc->get_hwnd()), MONITOR_DEFAULTTONEAREST))
			{
				MONITORINFOEXW mi{};
				mi.cbSize = sizeof(mi);
				DEVMODEW dm{};
				dm.dmSize = sizeof(dm);
				if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1 &&
					dm.dmDisplayFrequency != g_refresh_hz)
				{
					g_refresh_hz = dm.dmDisplayFrequency;
					logf("display refresh rate %u Hz", g_refresh_hz);
				}
			}
		}

		void on_destroy_swapchain(swapchain *sc, bool resize)
		{
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			g_bb_w = g_bb_h = 0;
			if (g_reshade_sc != sc)
				return;
			g_reshade_sc = nullptr;
			if (g_method != method::fsr)
				return;
			g_submitted.clear();
			g_applied = g_applied > 0 ? 0 : g_applied;
			if (resize)
				g_fsr.release_context();
			else
			{
				g_upgraded = false;
				g_fsr.release_swapchain();
			}
		}
	}

	bool framegen_enabled()
	{
		std::lock_guard<std::recursive_mutex> lock(g_mutex);
		return g_ready && g_upgraded && active_setting() != 0;
	}

	bool framegen_is_fsr()
	{
		std::lock_guard<std::recursive_mutex> lock(g_mutex);
		return g_method == method::fsr && g_upgraded;
	}

	void framegen_submit(command_list *cmd, const fg_inputs &in)
	{
		std::lock_guard<std::recursive_mutex> lock(g_mutex);
		if (!g_ready || !g_upgraded || in.depth == nullptr || in.motion == nullptr)
			return;
		// Only the main view: it fills the screen, or the full height or width of it (pillar/letterboxed)
		if (g_bb_w == 0 || in.output.x > g_bb_w || in.output.y > g_bb_h || (in.output.x != g_bb_w && in.output.y != g_bb_h) ||
			in.output.x * 2 < g_bb_w || in.output.y * 2 < g_bb_h)
			return;
		if ((in.output.x != g_bb_w || in.output.y != g_bb_h) && log_gate("fg_boxed", 3, 10000))
			logf("frame generation: view %ux%u shown centred on the %ux%u screen", in.output.x, in.output.y, g_bb_w, g_bb_h);
		// Check UE's View buffer until it passes once (the first frames after loading can be odd)
		static bool passed = false;
		static uint32_t failures = 0;
		if (!passed)
		{
			passed = camera_ok(in, failures == 0 || failures == 300);
			if (!passed)
			{
				if (++failures == 300)
					g_problem = "UE's camera data doesn't look as expected (see AincradDLSS.log)";
				return;
			}
			g_problem.clear();
			if (failures > 0)
				camera_ok(in, true);
		}
		pending p;
		p.in = in;
		if (!build_constants(in, p.constants))
		{
			if (log_gate("fg_matrix", 3, 0))
				logf("frame generation: camera matrices not invertible, frame skipped");
			return;
		}
		g_pending[cmd->get_native()] = p;   // handed over when the list is submitted
		if (g_pending.size() > 64)
			g_pending.clear();   // lists that never got submitted
		g_have_pending.store(!g_pending.empty(), std::memory_order_release);
	}

	fg_status framegen_status()
	{
		std::lock_guard<std::recursive_mutex> lock(g_mutex);
		fg_status s;
		s.wanted = config_get().frame_gen != 0;
		s.started = g_ready && g_upgraded;
		s.restart_needed = s.wanted && (g_launch_mode == 0 || (g_proxy == nullptr && type_mismatch(config_get())));
		s.running = g_applied > 0;
		s.presented_per_frame = g_state.numFramesActuallyPresented;
		s.max_generated = g_max_generated;
		s.fsr = g_method == method::fsr;
		s.name = !s.fsr ? "DLSS" : g_fsr.version().empty() ? "FSR" : g_fsr.version();
		s.note = g_method_note;
		if (s.fsr)
		{
			s.presented_per_frame = s.running ? 2 : 1;
		}
		s.dynamic_supported = g_dynamic_supported;
		s.sl_status = uint32_t(g_state.status);
		s.frames = g_presents;
		s.frames_tagged = g_tagged;
		s.problem = g_problem;
		if (s.problem.empty() && s.fsr && g_fsr.gave_up())
			s.problem = g_fsr.problem();
		if (s.problem.empty() && !g_mode_problem.empty())
			s.problem = g_mode_problem;
		if (s.problem.empty() && !g_limit_problem.empty())
			s.problem = g_limit_problem;
		s.can_switch = g_proxy != nullptr;
		if (g_proxy != nullptr && g_switch_failed != -1)
			s.problem = g_switch_problem;
		s.limit_fps = g_limit_fps;
		s.refresh_hz = g_refresh_hz;
		s.hudless = g_hudless_last;
		if (g_launch_mode != 0 && g_ready && !g_upgraded && s.problem.empty())
			s.problem = "the game's swap chain could not be replaced";
		return s;
	}

	void framegen_register()
	{
		const config c = config_get();
		// Streamline has to be in place when the game creates its swap chain. With frame
		// generation off it's left out (loaded but unused it cost 155 vs 171 FPS on an RTX 5080, with the HUD capture in hud.cpp), unless
		// fg_keep_loaded asks for it, to switch frame generation on later without a restart.
		g_launch_mode = c.frame_gen != 0 ? c.frame_gen : (c.fg_keep_loaded ? 1 : 0);
		g_game_thread_mode = c.fg_game_thread;
		g_choice = c.fg_method;
		if (c.frame_gen != 0)
			logf("frame generation: on at launch (mode %d), starts with the game's swap chain", g_launch_mode);
		else if (g_launch_mode != 0)
			logf("frame generation: off at launch, still loaded so it can be turned on without a restart");
		reshade::register_event<reshade::addon_event::init_device>(on_init_device);
		reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
		reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
		reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
		reshade::register_event<reshade::addon_event::execute_command_list>(on_execute);
	}

	void framegen_unregister()
	{
		reshade::unregister_event<reshade::addon_event::init_device>(on_init_device);
		reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
		reshade::unregister_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
		reshade::unregister_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
		reshade::unregister_event<reshade::addon_event::execute_command_list>(on_execute);
		unpatch();   // this code is about to go away
		if (g_peek_entry && *g_peek_entry == reinterpret_cast<void *>(&hook_peek))
			write_entry(g_peek_entry, reinterpret_cast<void *>(g_peek));
	}
}
