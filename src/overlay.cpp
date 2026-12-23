// "Aincrad DLSS" tab in the ReShade menu: live status and every AincradDLSS.ini setting.
// Changes are written to AincradDLSS.ini straight away, so they survive a restart and the
// UE4SS script picks up the render scale within a couple of seconds.
#include <cmath>
#include "common.hpp"
#include "config.hpp"
#include "status.hpp"
#include "framegen.hpp"

namespace adlss
{
	namespace
	{
		const char *quality_name(int q)
		{
			// NVSDK_NGX_PerfQuality_Value
			switch (q)
			{
			case 0: return "Performance";
			case 1: return "Balanced";
			case 2: return "Quality";
			case 3: return "Ultra Performance";
			case 4: return "Ultra Quality";
			case 5: return "DLAA";
			default: return "?";
			}
		}

		const char *preset_letter(int p)
		{
			switch (p)
			{
			case 10: return "J";
			case 11: return "K";
			case 12: return "L";
			case 13: return "M";
			default: return "default";
			}
		}

		void help(const char *text)
		{
			ImGui::SameLine();
			ImGui::TextDisabled("(?)");
			ImGui::SetItemTooltip("%s", text);
		}

		void draw_status()
		{
			const status s = status_get();
			const bool active = s.evaluations > 0 && s.frame - s.last_dlss_frame <= 5;
			const ImVec4 green(0.35f, 0.85f, 0.35f, 1.0f), amber(1.0f, 0.75f, 0.2f, 1.0f), red(1.0f, 0.35f, 0.35f, 1.0f);

			if (active)
			{
				ImGui::TextColored(green, "%s is active", s.upscaler.c_str());
				const float percent = s.output.x ? 100.0f * float(s.render.x) / float(s.output.x) : 0.0f;
				if (s.fsr)
					ImGui::Text("%u x %u  ->  %u x %u  (%.0f%%)", s.render.x, s.render.y, s.output.x, s.output.y, percent);
				else
					ImGui::Text("%u x %u  ->  %u x %u  (%.0f%%, %s, preset %s)", s.render.x, s.render.y, s.output.x, s.output.y,
						percent, quality_name(s.quality_mode), preset_letter(s.preset));
				if (!s.note.empty())
				{
					ImGui::PushStyleColor(ImGuiCol_Text, amber);
					ImGui::TextWrapped("%s", s.note.c_str());
					ImGui::PopStyleColor();
				}
				if (s.fsr && !s.fsr_versions.empty())
					ImGui::TextDisabled("Your card can run: %s", s.fsr_versions.c_str());
				if (s.gpu_timed)
				{
					ImGui::Text("GPU time: %.2f ms", s.gpu_prep + s.gpu_upscale + s.gpu_output);
					ImGui::SameLine();
					ImGui::TextDisabled("(%s %.2f, the mod's own passes %.2f)", s.upscaler.c_str(), s.gpu_upscale, s.gpu_prep + s.gpu_output);
				}
				ImGui::TextDisabled("%s TSR replaced, depth %s", s.two_pass ? "two-pass" : "single-pass", s.depth_found ? "found" : "NOT found");
				if (s.pre_exposure > 0)
					ImGui::TextDisabled("The game's exposure: %.3f", s.pre_exposure);
				else
					ImGui::TextDisabled("The game's exposure: %s", config_get().pre_exposure ? "NOT found" : "not used (off under Advanced)");
			}
			else if (s.dlss_failed)
			{
				ImGui::TextColored(red, "No upscaler could start, the game's TSR is running");
				ImGui::TextWrapped("%s", s.problem.empty() ? "See AincradDLSS.log next to the game's exe." : s.problem.c_str());
			}
			else if (!s.tsr_found)
			{
				ImGui::TextColored(amber, "Waiting for TSR");
				ImGui::TextWrapped("The game hasn't loaded its TSR shaders yet. Load into the world, and make sure the game's anti-aliasing is set to TSR.");
			}
			else if (s.problem.empty())
			{
				// The shaders are loaded but TSR isn't running. Anti-Aliasing Level 0 turns TSR off even when it is the chosen method.
				ImGui::TextColored(amber, "The game isn't running TSR, so there is nothing to replace");
				ImGui::TextWrapped("Menus and loading screens skip TSR. If you see this while playing, set the game's Anti-Aliasing to TSR and its Anti-Aliasing Level to 1, 2 or 3 (0 turns TSR off).");
			}
			else
			{
				ImGui::TextColored(amber, "The game's TSR is running, not DLSS or FSR");
				ImGui::TextWrapped("%s", s.problem.c_str());
			}
			if (!s.script_problem.empty())
			{
				ImGui::PushStyleColor(ImGuiCol_Text, amber);
				ImGui::TextWrapped("%s", s.script_problem.c_str());
				ImGui::PopStyleColor();
			}
		}

		void draw_frame_generation(config &c, bool &changed)
		{
			ImGui::SeparatorText("Frame generation");
			const int modes[] = { 0, 2, 3, 4, 5 };
			const char *const names[] = { "Off", "2x", "3x", "4x", "Dynamic" };
			int index = 0;
			for (int i = 0; i < 5; ++i)
				if (modes[i] == c.frame_gen)
					index = i;
			if (ImGui::Combo("Frame generation", &index, names, 5))
			{
				c.frame_gen = modes[index];
				changed = true;
			}
			help("Inserts generated frames between the game's frames (2x, 3x or 4x the frame rate; Dynamic picks per frame to reach your refresh rate). FSR always does 2x and works best from 60 game frames per second up. "
				"Turning it on needs a game restart if it was off when the game started. Everything else switches live. "
				"Frame limiters (ReLimiter, Display Commander) can fight with it: if the game stutters, turn their limiting off.");

			{
				const char *const kinds[] = { "Automatic", "NVIDIA DLSS", "AMD FSR" };
				int kind = static_cast<int>(c.fg_method);
				if (ImGui::Combo("Frame generation type", &kind, kinds, 3))
				{
					c.fg_method = static_cast<fg_choice>(kind);
					changed = true;
				}
				help("Automatic uses DLSS on RTX 40 and 50 cards and FSR on everything else. DLSS needs Hardware-accelerated GPU scheduling in Windows. "
					"Works with either upscaler. After changing the type, frame generation stays off until you restart the game."
#ifdef ADLSS_LIVE_SWITCH
					" Test build: on an NVIDIA card it switches at once."
#endif
					"");
			}

			{
				int lim_index = c.fps_limit < 0 ? 0 : c.fps_limit == 0 ? 1 : 2;
				const char *const lim_names[] = { "Auto (just under refresh rate)", "Off", "Custom" };
				if (ImGui::Combo("Frame rate limit", &lim_index, lim_names, 3))
				{
					c.fps_limit = lim_index == 0 ? -1 : lim_index == 1 ? 0 : 160;
					changed = true;
				}
				help("Caps the frames on screen while frame generation runs. Above your refresh rate G-Sync and FreeSync stop working and motion looks uneven, so Auto keeps it just under. "
					"Set Off if ReLimiter (or another limiter) caps the frame rate instead; don't use two at once.");
				if (lim_index == 2)
				{
					static int custom = 160;
					if (!ImGui::IsAnyItemActive())
						custom = c.fps_limit;
					ImGui::SliderInt("Limit (FPS on screen)", &custom, 30, 360);
					if (ImGui::IsItemDeactivatedAfterEdit())
					{
						c.fps_limit = custom;
						changed = true;
					}
				}
			}

			const fg_status f = framegen_status();
			const ImVec4 green(0.35f, 0.85f, 0.35f, 1.0f), amber(1.0f, 0.75f, 0.2f, 1.0f), red(1.0f, 0.35f, 0.35f, 1.0f);
			if (f.restart_needed)
				ImGui::TextColored(amber, "Restart the game to start frame generation.");
			else if (!f.problem.empty() && f.wanted)
				ImGui::TextColored(red, "Frame generation unavailable: %s", f.problem.c_str());
			else if (f.started && f.running)
				ImGui::TextColored(green, "%s frame generation is active: %u frames shown per rendered frame", f.name.c_str(), f.presented_per_frame);
			else if (f.started && f.wanted)
				ImGui::TextColored(amber, "Frame generation is ready, paused (needs the upscaler active in the world)");
			else if (f.started)
				ImGui::TextWrapped("Frame generation is off but still loaded, which costs some frame rate. %s", c.fg_keep_loaded ?
					"Untick \"Keep frame generation loaded while it's off\" under Advanced and restart the game to get it back." : "Restart the game to get it back.");
			if (f.started && f.running && f.wanted)
			{
				if (f.hudless)
					ImGui::TextDisabled("HUD kept out of generated frames");
				else if (c.fg_hudless)
					ImGui::TextDisabled("HUD: no HUD-free image yet%s", hud_capture_active() ? "" : " (restart the game)");
			}
			if (f.started && f.limit_fps > 0)
				ImGui::TextDisabled("Limited to %.0f FPS on screen (display %u Hz)", f.limit_fps, f.refresh_hz);
			if (f.started && !f.note.empty())
				ImGui::TextDisabled("FSR is used because DLSS isn't available: %s", f.note.c_str());
			if (f.started && f.fsr)
			{
				if (c.frame_gen > 2)
					ImGui::TextDisabled("FSR frame generation only does 2x");
			}
			else if (f.started && f.max_generated > 0)
				ImGui::TextDisabled("Up to %ux on this GPU, Dynamic %s", f.max_generated + 1, f.dynamic_supported ? "supported" : "not supported");
		}

		// Render scale: the named DLSS modes plus "custom" for any other percentage
		const int k_scales[] = { 0, 100, 67, 58, 50, 33 };
		const char *const k_scale_names[] = { "Game setting (same as TSR)", "DLAA (100%)", "Quality (67%)", "Balanced (58%)", "Performance (50%)", "Ultra Performance (33%)", "Custom" };

		void draw_settings()
		{
			config c = config_get();
			bool changed = false;

			changed |= ImGui::Checkbox("Replace the game's TSR", &c.enabled);
			help("Untick to compare with the game's own upscaler. The render scale, TSR history and texture mip bias go back to the game's own too, a couple of seconds later.");

			{
				const char *const names[] = { "Automatic", "NVIDIA DLSS", "AMD FSR (newest your card supports)", "AMD FSR 3.1" };
				int index = static_cast<int>(c.upscaler);
				if (ImGui::Combo("Upscaler", &index, names, 4))
				{
					c.upscaler = static_cast<upscaler_choice>(index);
					changed = true;
				}
				help("Automatic uses DLSS on NVIDIA RTX cards and FSR on everything else. "
					"FSR 4 needs a Radeon RX 6000 or newer. Other cards, GTX included, get FSR 3.1. Switches live.");
			}

			int scale_index = 6;
			for (int i = 0; i < 6; ++i)
				if (k_scales[i] == c.render_scale)
					scale_index = i;
			if (ImGui::Combo("Render scale", &scale_index, k_scale_names, 7))
			{
				c.render_scale = scale_index < 6 ? k_scales[scale_index] : (c.render_scale == 0 ? 75 : c.render_scale);
				changed = true;
			}
			help("How much of your resolution the game renders before the upscaler enlarges it. "
				"Game setting renders as much as the game does with TSR, normally 73% at 1080p, 61% at 1440p and 50% at 4K. A higher scale looks sharper but costs frame rate. "
				"Applied through the UE4SS script a couple of seconds after you change it.");
			if (scale_index == 6)
			{
				static int custom = 75;
				if (!ImGui::IsAnyItemActive() || custom < 33)
					custom = c.render_scale;
				ImGui::SliderInt("Custom scale %", &custom, 33, 100, "%d%%");
				if (ImGui::IsItemDeactivatedAfterEdit())
				{
					c.render_scale = custom;
					changed = true;
				}
			}

			// Settings of the upscaler that is running (both sets until one is)
			const status now = status_get();
			if (now.evaluations == 0 || !now.fsr)
			{
				const int presets[] = { 0, 10, 11, 12, 13 };
				const char *const preset_names[] = { "Default", "J", "K (transformer, recommended)", "L", "M" };
				int preset_index = 0;
				for (int i = 0; i < 5; ++i)
					if (presets[i] == c.render_preset)
						preset_index = i;
				if (ImGui::Combo("DLSS preset", &preset_index, preset_names, 5))
				{
					c.render_preset = presets[preset_index];
					changed = true;
				}
				help("Which DLSS model to use. Switching recreates DLSS, so the image may flicker for a frame.");
			}
			if (now.evaluations == 0 || now.fsr)
			{
				changed |= ImGui::Checkbox("Less ghosting on particles (FSR 3)", &c.fsr_reactive);
				help("Tells FSR 3 where particles, glass and other see-through effects are, so it leans less on earlier frames there. FSR 4 doesn't need it.");
			}

			{
				static int sharp = 0;
				if (!ImGui::IsAnyItemActive())
					sharp = c.sharpness;
				ImGui::SliderInt("Sharpness", &sharp, 0, 100, sharp == 0 ? "Off" : "%d");
				if (ImGui::IsItemDeactivatedAfterEdit())
				{
					c.sharpness = sharp;
					changed = true;
				}
				help("Sharpening after DLSS or FSR. Contrast-adaptive, so edges are sharpened without halos. Around 20-40 is a gentle amount; 0 = off.");

				changed |= ImGui::Checkbox("Automatic texture mip bias", &c.mip_bias_auto);
				help("The mip bias NVIDIA and AMD recommend: log2(render width / output width) - 1, so it follows the render scale "
					"(DLAA -1, Quality about -1.6, Balanced -1.8, Performance -2, Ultra Performance -2.6). Textures stay as detailed as at native resolution. "
					"Applied by the UE4SS script within a couple of seconds.");
				if (c.mip_bias_auto)
				{
					const status s = status_get();
					if (s.render.x != 0 && s.output.x != 0)
						ImGui::TextDisabled("Mip bias now: %+.2f (render %.0f%% of output)", std::log2(float(s.render.x) / float(s.output.x)) - 1.0f,
							100.0f * float(s.render.x) / float(s.output.x));
				}
				else
				{
					static float bias = -0.3f;
					if (!ImGui::IsAnyItemActive())
						bias = c.mip_bias;
					ImGui::SliderFloat("Texture mip bias offset", &bias, -2.0f, 1.0f, "%+.2f");
					if (ImGui::IsItemDeactivatedAfterEdit())
					{
						c.mip_bias = std::round(bias * 20.0f) / 20.0f;
						changed = true;
					}
					help("Added to the mip bias Unreal already derives from the render scale (r.ViewTextureMipBias.Offset). Unreal's default is -0.3, and the total never goes below -2. "
						"Negative = sharper, more detailed textures but more shimmer; positive = softer.");
				}
			}

			draw_frame_generation(c, changed);

			ImGui::SeparatorText("Smooth motion");
			changed |= ImGui::Checkbox("Update your character every frame", &c.character_full_tick);
			help("The game updates your character at most 60 times a second, and that's where mouse look is applied. Above 60 FPS the camera turn skips frames, which shows as judder while panning. Applied by the UE4SS script within a few seconds.");
			changed |= ImGui::Checkbox("Turn off Unreal's mouse smoothing", &c.mouse_smoothing_off);
			help("Unreal's built-in mouse smoothing can make camera turns uneven with high-rate mice. Applied by the UE4SS script within a few seconds.");

			ImGui::SeparatorText("Motion blur");
			{
				const char *const blur_names[] = { "Game setting", "Off", "Custom" };
				int blur = std::max(0, std::min(2, c.motion_blur));
				if (ImGui::Combo("Motion blur", &blur, blur_names, 3))
				{
					c.motion_blur = blur;
					changed = true;
				}
				help("Unreal blurs each frame along how things moved, the camera included. Frame generation copies that blur into the frames it adds, "
					"so fast camera turns look soft. Off = sharpest; Custom = your own strength (below). Applied by the UE4SS script within a few seconds.");
				if (c.motion_blur == 2)
				{
					static int amount = 25;
					if (!ImGui::IsAnyItemActive())
						amount = c.motion_blur_amount;
					ImGui::SliderInt("Motion blur strength", &amount, 0, 100, "%d%%");
					if (ImGui::IsItemDeactivatedAfterEdit())
					{
						c.motion_blur_amount = amount;
						changed = true;
					}
					help("The game uses 50.");
				}
			}

			ImGui::SeparatorText("Ghosting (experimental)");
			changed |= ImGui::Checkbox("Motion data for animated characters", &c.face_motion);
			help("Asks the game to give every character's animation proper motion data, so the upscaler can follow faces and limbs instead of smearing them. Applied by the UE4SS script within a few seconds, and undone the same way. Won't help faces animated by swapping textures.");

			if (ImGui::CollapsingHeader("Advanced"))
			{
				changed |= ImGui::Checkbox("Keep frame generation loaded while it's off (costs FPS while FG is off)", &c.fg_keep_loaded);
				help("Lets you turn frame generation on from this menu without restarting the game. "
					"If you play with frame generation on, this setting makes no difference to your frame rate, because it's loaded anyway. "
					"If you play with it off, this lowers your frame rate for nothing: 159 instead of 175 FPS on an RTX 5080 at 3440x1440. "
					"Takes effect after restarting the game.");

				changed |= ImGui::Checkbox("Keep the HUD out of generated frames", &c.fg_hudless);
				help("Gives frame generation a copy of each frame taken just before the game draws its HUD, so menus, health bars and text "
					"aren't warped in the frames it adds. Takes effect after restarting the game.");
				changed |= ImGui::Checkbox("Auto exposure", &c.auto_exposure);
				help("Let the upscaler work out exposure itself. Recommended on: Unreal's scene colour is HDR.");
				changed |= ImGui::Checkbox("Follow the game's exposure changes", &c.pre_exposure);
				help("Tells the upscaler how bright Unreal has already made each frame, as NVIDIA and AMD ask. Earlier frames then still match while the game's exposure adapts, for example when you walk from a cave into daylight. Switches live.");
				changed |= ImGui::Checkbox("TSR history at 100%", &c.tsr_history_100);
				help("Sets r.TSR.History.ScreenPercentage 100 through UE4SS. Saves VRAM and keeps TSR to one pass. Takes effect in a couple of seconds.");
				changed |= ImGui::Checkbox("Verbose log", &c.debug_log);
				help("Writes much more detail to AincradDLSS.log. For troubleshooting only.");
			}

			if (changed)
				config_save(c);

			ImGui::Spacing();
			ImGui::TextDisabled("Saved to AincradDLSS.ini next to the game's exe.");
		}

		void on_overlay(effect_runtime *)
		{
			if (imgui_function_table_instance() == nullptr)
				return;   // ReShade didn't hand us its ImGui functions
			draw_status();
			ImGui::Separator();
			draw_settings();
		}
	}

	void register_overlay()
	{
		reshade::register_overlay("Aincrad DLSS", on_overlay);
	}

	void unregister_overlay()
	{
		reshade::unregister_overlay("Aincrad DLSS", on_overlay);
	}
}
