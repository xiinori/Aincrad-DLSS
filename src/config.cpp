#include "config.hpp"
#include <cctype>
#include <cstdlib>
#include <algorithm>
#include <iterator>

namespace adlss
{
	static const char s_default_ini[] =
		"; Aincrad DLSS settings. Read at start and again whenever this file is saved, so you can edit it\n"
		"; while the game runs (alt-tab, change, save). Lines starting with ; are comments.\n"
		"\n"
		"; 1 = DLSS or FSR replaces TSR. 0 = the game's own TSR runs.\n"
		"enabled=1\n"
		"\n"
		"; Which upscaler to use:\n"
		";   auto = DLSS on NVIDIA RTX cards, FSR on everything else (recommended)\n"
		";   dlss = NVIDIA DLSS (RTX cards)\n"
		";   fsr  = the newest AMD FSR your card can run: FSR 4 on Radeon RX 6000 and newer, FSR 3.1 on others\n"
		";   fsr3 = AMD FSR 3.1 on any card\n"
		"; If your card can't run the one you pick, the mod uses the other one and says so in its menu.\n"
		"upscaler=auto\n"
		"\n"
		"; FSR 3 only. 1 = tell FSR where particles, glass and other see-through effects are, so they ghost less.\n"
		"fsr_reactive=1\n"
		"\n"
		"; How many pixels the game renders before DLSS or FSR scales them up. Applied by the UE4SS script\n"
		"; (ue4ss\\Mods\\AincradDLSS) as r.ScreenPercentage when you load into the game and when this file changes.\n"
		";   game = the game's own setting, the same as with TSR (normally automatic: about 73% of a 1080p screen,\n"
		";          61% at 1440p, 50% at 4K). A higher scale looks sharper but costs frame rate.\n"
		";   dlaa (100), quality (67), balanced (58), performance (50), ultra_performance (33), or a number 33-100\n"
		"render_scale=game\n"
		"\n"
		"; 1 = also set r.TSR.History.ScreenPercentage 100 (UE4SS script). TSR's history is never used once DLSS\n"
		"; or FSR replaces it, so this saves VRAM and keeps TSR to a single pass (recommended). 0 = leave the game's value.\n"
		"tsr_history_100=1\n"
		"\n"
		"; DLSS only. Model preset: default, J, K, L or M. K = transformer model, best quality (recommended).\n"
		"render_preset=K\n"
		"\n"
		"; 1 = the upscaler works out exposure itself (recommended, UE's scene colour is pre-exposed HDR).\n"
		"auto_exposure=1\n"
		"\n"
		"; 1 = tell the upscaler how bright Unreal has already made each frame (pre-exposure). NVIDIA and AMD ask for it:\n"
		"; earlier frames then still match when the game's exposure changes, for example going from a cave into daylight.\n"
		"pre_exposure=1\n"
		"\n"
		"; 1 = give the upscaler the game's own (raw) motion data. 0 = the version TSR has already widened around moving\n"
		"; objects, which is what the mod used up to v0.21. NVIDIA and AMD ask for the raw one. Switches live.\n"
		"raw_motion=1\n"
		"\n"
		"; Sharpening after DLSS or FSR, 0-100 (0 = off). DLSS itself no longer sharpens, so this is our own\n"
		"; contrast-adaptive sharpening (like AMD's RCAS). Around 20-40 is a gentle amount.\n"
		"sharpness=0\n"
		"\n"
		"; Texture mip bias (UE4SS script). auto = what NVIDIA and AMD recommend, log2(render / output) - 1,\n"
		"; which follows the render scale (Quality about -1.6, Performance -2). Or a number from -2 to 1: the\n"
		"; offset Unreal adds to the bias it derives from the render scale (r.ViewTextureMipBias.Offset; Unreal's\n"
		"; default is -0.3, and it never goes below -2 in total). Negative = sharper textures, can shimmer.\n"
		"mip_bias=auto\n"
		"\n"
		"; Flip one to -1 if the image shimmers in a pattern that follows the sub-pixel jitter.\n"
		"jitter_sign_x=1\n"
		"jitter_sign_y=1\n"
		"\n"
		"; How TSR's velocity texture is encoded: gamma (UE 5.3 default) or linear.\n"
		"mv_encoding=gamma\n"
		"\n"
		"; 1 = composite UE's separate translucency (particles, glass, UI-in-world) before DLSS, like TSR does.\n"
		"composite_translucency=1\n"
		"\n"
		"; 1 = also write the half-size image TSR produces, which bloom and eye adaptation read.\n"
		"fill_half_res=1\n"
		"\n"
		"; Experimental, applied by the UE4SS script: 1 = make every character mesh write per-bone motion vectors\n"
		"; (bPerBoneMotionBlur) and let deforming materials write motion (r.Velocity.EnableVertexDeformation).\n"
		"; Can reduce ghosting on animated faces and bodies. 0 = leave the game's own settings.\n"
		"face_motion=0\n"
		"; Optional and off by default, because both cost FPS in towns. Applied by the UE4SS script.\n"
		"; crowd_detail=1: townspeople far away turn into rough stand-ins (from 30-40 m on) that smear when they move.\n"
		"; This keeps the full characters visible further out. crowd_distance = how far, in metres, 40-120: further looks\n"
		"; better and costs more FPS. The game itself never goes beyond 40.\n"
		"crowd_detail=0\n"
		"crowd_distance=80\n"
		"; limb_motion=1: from about 20 m away the game no longer tells the upscaler how arms and legs move, so they\n"
		"; smear while walking. This turns that back on. May cost some FPS. Needs a recent UE4SS (UE4SS.log says so if\n"
		"; yours is too old).\n"
		"limb_motion=0\n"
		"\n"
		"; Applied by the UE4SS script. 1 = update your character every frame. The game updates it at most 60\n"
		"; times a second and applies mouse look there, so above 60 FPS the camera turn skips frames (judder).\n"
		"character_full_tick=1\n"
		"; 1 = turn off Unreal's built-in mouse smoothing (uneven with fast mice). 0 = the game's setting.\n"
		"mouse_smoothing_off=1\n"
		"\n"
		"; Motion blur, applied by the UE4SS script: game (the game's own setting), off, or custom (strength\n"
		"; motion_blur_amount, 0-100; the game uses 50). Frame generation copies the blur of each frame into the\n"
		"; frames it adds, so less blur keeps fast camera turns sharper.\n"
		"motion_blur=game\n"
		"motion_blur_amount=25\n"
		"\n"
		"; Frame generation: off, 2x, 3x, 4x or dynamic. FSR Frame Generation always does 2x. Turning it on needs a\n"
		"; game restart, unless it was on when the game started or fg_keep_loaded=1 below. Everything else switches live.\n"
		"frame_gen=off\n"
		"\n"
		"; 1 = dynamic picks the multiplier from the average frame rate and changes it rarely. 0 = NVIDIA's own dynamic\n"
		"; mode, which picks again every frame (only on cards and drivers that have it). Not in the menu. Switches live.\n"
		"dynamic_steady=1\n"
		"\n"
		"; Which frame generation: auto (DLSS on RTX 40/50 cards, FSR on everything else), dlss or fsr. DLSS needs\n"
		"; Windows' Hardware-accelerated GPU scheduling. Works with either upscaler. Takes effect after a restart.\n"
		"fg_method=auto\n"
		"\n"
		"; DLSS Frame Generation on RTX 20/30 cards (experimental): needs dlssg_for_sm86, a separate download from\n"
		"; github.com/sdli1995/dlssg_for_sm86. Put its files next to the game's exe and set this to version.dll, which is then\n"
		"; loaded before NVIDIA's frame generation library starts. Also needs frame_gen on and fg_method=auto or dlss.\n"
		"; off = not used. Not in the menu. Takes effect after a restart.\n"
		"fg_preload=off\n"
		"\n"
		"; Frame rate limit while frame generation runs: auto (just under your refresh rate, keeps G-Sync smooth),\n"
		"; off, or a number of frames per second on screen. Applied through the game's own cap (t.MaxFPS, set by the\n"
		"; UE4SS script, so movement stays even) with Reflex as a backstop. Leave off if ReLimiter caps instead.\n"
		"fps_limit=auto\n"
		"\n"
		"; 1 = load frame generation at every game start, even when it's off, so it can be turned on from the menu\n"
		"; without restarting. That costs frame rate while it's off (measured on an RTX 5080: 155 instead of 171 FPS).\n"
		"; 0 = only load it when frame_gen is on at start (recommended). Takes effect after a restart.\n"
		"fg_keep_loaded=0\n"
		"\n"
		"; 1 = give frame generation a copy of each frame taken just before the game draws its HUD, so the HUD\n"
		"; isn't warped in generated frames. Takes effect after a restart.\n"
		"fg_hudless=1\n"
		"\n"
		"; 1 = verbose log (AincradDLSS.log), for troubleshooting.\n"
		"debug_log=0\n";

	static std::mutex s_mutex;
	static config s_config;
	static std::wstring s_path;
	static FILETIME s_last_write = {};
	static std::atomic<uint32_t> s_poll_counter{ 0 };

	static int parse_frame_gen(const std::string &v)
	{
		std::string s;
		for (char ch : v) s += char(tolower(static_cast<unsigned char>(ch)));
		if (s == "2x" || s == "2" || s == "on" || s == "1") return 2;
		if (s == "3x" || s == "3") return 3;
		if (s == "4x" || s == "4") return 4;
		if (s == "dynamic" || s == "5") return 5;
		return 0;
	}

	static const char *frame_gen_name(int m)
	{
		switch (m) { case 2: return "2x"; case 3: return "3x"; case 4: return "4x"; case 5: return "dynamic"; default: return "off"; }
	}

	static const char *upscaler_name(upscaler_choice u)
	{
		switch (u) { case upscaler_choice::dlss: return "dlss"; case upscaler_choice::fsr: return "fsr"; case upscaler_choice::fsr3: return "fsr3"; default: return "auto"; }
	}

	static const char *fg_method_name(fg_choice m)
	{
		switch (m) { case fg_choice::dlss: return "dlss"; case fg_choice::fsr: return "fsr"; default: return "auto"; }
	}

	static std::string trim(const std::string &s)
	{
		size_t b = 0, e = s.size();
		while (b < e && isspace(static_cast<unsigned char>(s[b]))) ++b;
		while (e > b && isspace(static_cast<unsigned char>(s[e - 1]))) --e;
		return s.substr(b, e - b);
	}

	static std::string lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
		return s;
	}

	static upscaler_choice parse_upscaler(const std::string &v)
	{
		const std::string l = lower(v);
		if (l == "dlss") return upscaler_choice::dlss;
		if (l == "fsr" || l == "fsr4") return upscaler_choice::fsr;
		if (l == "fsr3") return upscaler_choice::fsr3;
		return upscaler_choice::automatic;
	}

	static int parse_preset(const std::string &v)
	{
		const std::string l = lower(v);
		if (l == "j") return 10;
		if (l == "k") return 11;
		if (l == "l") return 12;
		if (l == "m") return 13;
		return 0;
	}

	static int parse_scale(const std::string &v)
	{
		const std::string l = lower(v);
		if (l == "game" || l.empty()) return 0;
		if (l == "dlaa" || l == "native") return 100;
		if (l == "quality") return 67;
		if (l == "balanced") return 58;
		if (l == "performance") return 50;
		if (l == "ultra_performance") return 33;
		const int n = atoi(l.c_str());
		return n <= 0 ? 0 : std::clamp(n, 33, 100);
	}

	static bool load_locked()
	{
		FILE *f = _wfopen(s_path.c_str(), L"rb");
		if (f == nullptr)
			return false;

		config c;
		c.revision = s_config.revision + 1;
		char line[512];
		while (fgets(line, sizeof(line), f) != nullptr)
		{
			std::string s = trim(line);
			if (s.empty() || s[0] == ';' || s[0] == '#' || s[0] == '[')
				continue;
			const size_t eq = s.find('=');
			if (eq == std::string::npos)
				continue;
			const std::string key = lower(trim(s.substr(0, eq)));
			const std::string val = trim(s.substr(eq + 1));
			const int ival = atoi(val.c_str());

			if (key == "enabled") c.enabled = ival != 0;
			else if (key == "upscaler") c.upscaler = parse_upscaler(val);
			else if (key == "fsr_reactive") c.fsr_reactive = ival != 0;
			else if (key == "render_preset") c.render_preset = parse_preset(val);
			else if (key == "auto_exposure") c.auto_exposure = ival != 0;
			else if (key == "pre_exposure") c.pre_exposure = ival != 0;
			else if (key == "raw_motion") c.raw_motion = ival != 0;
			else if (key == "sharpness") c.sharpness = std::max(0, std::min(100, ival));
			else if (key == "mip_bias")
			{
				c.mip_bias_auto = lower(val) == "auto";
				if (!c.mip_bias_auto)
					c.mip_bias = std::max(-2.0f, std::min(1.0f, float(atof(val.c_str()))));
			}
			else if (key == "jitter_sign_x") c.jitter_sign_x = ival < 0 ? -1.0f : 1.0f;
			else if (key == "jitter_sign_y") c.jitter_sign_y = ival < 0 ? -1.0f : 1.0f;
			else if (key == "mv_encoding") c.mv_gamma = lower(val) != "linear";
			else if (key == "composite_translucency") c.composite_translucency = ival != 0;
			else if (key == "fill_half_res") c.fill_half_res = ival != 0;
			else if (key == "render_scale") c.render_scale = parse_scale(val);
			else if (key == "debug_log") c.debug_log = ival != 0;
			else if (key == "tsr_history_100") c.tsr_history_100 = ival != 0;
			else if (key == "face_motion") c.face_motion = ival != 0;
			else if (key == "crowd_detail") c.crowd_detail = ival != 0;
			else if (key == "crowd_distance") c.crowd_distance = std::max(40, std::min(120, ival));
			else if (key == "limb_motion") c.limb_motion = ival != 0;
			else if (key == "character_full_tick") c.character_full_tick = ival != 0;
			else if (key == "mouse_smoothing_off") c.mouse_smoothing_off = ival != 0;
			else if (key == "motion_blur") { const std::string v = lower(val); c.motion_blur = v == "off" || v == "0" ? 1 : (v == "custom" || v == "reduced") ? 2 : 0; }
			else if (key == "motion_blur_amount") c.motion_blur_amount = std::max(0, std::min(100, ival));
			else if (key == "frame_gen") c.frame_gen = parse_frame_gen(val);
			else if (key == "dynamic_steady") c.dynamic_steady = ival != 0;
			else if (key == "fg_method") { const std::string v = lower(val); c.fg_method = v == "dlss" ? fg_choice::dlss : v == "fsr" ? fg_choice::fsr : fg_choice::automatic; }
			else if (key == "fg_preload") c.fg_preload = lower(val) == "off" || val == "0" ? std::string() : val;
			else if (key == "fg_hudless") c.fg_hudless = ival != 0;
			else if (key == "fg_keep_loaded") c.fg_keep_loaded = ival != 0;
			else if (key == "fps_limit") c.fps_limit = lower(val) == "auto" ? -1 : std::max(0, std::min(1000, ival));
		}
		fclose(f);

		s_config = c;
		logf("config: enabled=%d upscaler=%s render_scale=%d render_preset=%d auto_exposure=%d jitter_sign=(%g,%g) mv=%s translucency=%d half_res=%d raw_motion=%d frame_gen=%s (%s) debug=%d",
			c.enabled, upscaler_name(c.upscaler), c.render_scale, c.render_preset, c.auto_exposure, c.jitter_sign_x, c.jitter_sign_y,
			c.mv_gamma ? "gamma" : "linear", c.composite_translucency, c.fill_half_res, c.raw_motion, frame_gen_name(c.frame_gen), fg_method_name(c.fg_method), c.debug_log);
		return true;
	}

	static bool get_write_time(FILETIME &out)
	{
		WIN32_FILE_ATTRIBUTE_DATA data;
		if (!GetFileAttributesExW(s_path.c_str(), GetFileExInfoStandard, &data))
			return false;
		out = data.ftLastWriteTime;
		return true;
	}

	std::wstring config_sibling(const wchar_t *name)
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		const size_t slash = s_path.find_last_of(L"\\/");
		return (slash == std::wstring::npos ? std::wstring() : s_path.substr(0, slash + 1)) + name;
	}

	// v0.21 replaced fg_load_always. The old default ini also explains it in two comments, which would now be wrong.
	static bool refresh_old_comments(std::vector<std::string> &lines)
	{
		bool changed = false;
		for (size_t i = 0; i < lines.size(); ++i)
		{
			if (lines[i].empty() || lines[i][0] != ';')
				continue;
			const std::string hint = "Switches live (with";
			const size_t at = lines[i].find(hint + " fg_load_always=1 below).");
			if (at != std::string::npos)   // on one line in older files
				lines[i] = lines[i].substr(0, at) + "Turning it on needs a game restart.";
			else if (i > 0 && lines[i] == "; fg_load_always=1 below)." && lines[i - 1].find(hint) != std::string::npos)
			{
				lines[i - 1].erase(lines[i - 1].find(hint));
				lines[i] = "; Turning it on needs a game restart.";
			}
			else if (lines[i].rfind("; 1 = load frame generation", 0) == 0 && lines[i].find("so it can be turned on") != std::string::npos &&
				i + 1 < lines.size() && lines[i + 1].rfind("; from the menu without restarting. 0 = only load it when", 0) == 0)
				lines.erase(lines.begin() + i, lines.begin() + i + 2), --i;
			else
				continue;
			changed = true;
		}
		return changed;
	}

	// Settings from earlier test versions that no longer do anything: taken out of the file at start
	static void remove_obsolete_keys_locked()
	{
		static const char *const obsolete[] = { "bias_mask", "bias_mask_strength", "show_mask", "camera_smoothing", "camera_lag_off",
			"fps_limit_engine", "fg_game_thread", "film_grain_off", "chromatic_aberration_off", "tsr_light", "distant_motion", "crowd_motion",
			"fg_load_always" };   // replaced by fg_keep_loaded: it was 1 in every ini by default, and costs frame rate
		std::vector<std::string> lines;
		bool removed = false;
		if (FILE *f = _wfopen(s_path.c_str(), L"rb"))
		{
			char line[512];
			while (fgets(line, sizeof(line), f) != nullptr)
			{
				std::string l(line);
				while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
				const std::string t = trim(l);
				const size_t eq = t.find('=');
				bool drop = false;
				if (!t.empty() && t[0] != ';' && t[0] != '#' && eq != std::string::npos)
				{
					const std::string key = lower(trim(t.substr(0, eq)));
					for (const char *o : obsolete)
						drop |= key == o;
				}
				if (drop)
					removed = true;
				else
					lines.push_back(l);
			}
			fclose(f);
		}
		if (refresh_old_comments(lines))
			removed = true;
		if (!removed)
			return;
		if (FILE *f = _wfopen(s_path.c_str(), L"wb"))
		{
			for (const std::string &l : lines)
				fprintf(f, "%s\r\n", l.c_str());
			fclose(f);
			logf("config: removed settings and comments that no longer apply");
		}
	}

	void config_init(const std::wstring &dir)
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		s_path = dir + L"AincradDLSS.ini";
		DeleteFileW((dir + L"AincradDLSS.runtime.txt").c_str());   // frame generation rewrites it if it runs

		if (GetFileAttributesW(s_path.c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			if (FILE *f = _wfopen(s_path.c_str(), L"wb"))
			{
				fwrite(s_default_ini, 1, sizeof(s_default_ini) - 1, f);
				fclose(f);
				logf("config: wrote default AincradDLSS.ini");
			}
		}

		remove_obsolete_keys_locked();
		get_write_time(s_last_write);
		if (!load_locked())
			logf("config: could not read AincradDLSS.ini, using defaults");
	}

	void config_poll()
	{
		// Checking the file time is a syscall, so only every 120th call (~ once per second or two).
		if ((s_poll_counter.fetch_add(1) % 120) != 0)
			return;

		std::lock_guard<std::mutex> lock(s_mutex);
		FILETIME t;
		if (!get_write_time(t) || CompareFileTime(&t, &s_last_write) == 0)
			return;
		s_last_write = t;
		load_locked();
	}

	config config_get()
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		return s_config;
	}
}

namespace adlss
{
	static std::string scale_name(int v)
	{
		switch (v)
		{
		case 0: return "game";
		case 100: return "dlaa";
		case 67: return "quality";
		case 58: return "balanced";
		case 50: return "performance";
		case 33: return "ultra_performance";
		default: return std::to_string(v);
		}
	}

	static std::string preset_name(int v)
	{
		switch (v)
		{
		case 10: return "J";
		case 11: return "K";
		case 12: return "L";
		case 13: return "M";
		default: return "default";
		}
	}

	static std::string mip_bias_str(float v)
	{
		char b[32];
		snprintf(b, sizeof(b), "%.2f", v);
		return b;
	}

	void config_save(const config &c)
	{
		const std::pair<const char *, std::string> values[] = {
			{ "enabled", c.enabled ? "1" : "0" },
			{ "upscaler", upscaler_name(c.upscaler) },
			{ "fsr_reactive", c.fsr_reactive ? "1" : "0" },
			{ "render_scale", scale_name(c.render_scale) },
			{ "tsr_history_100", c.tsr_history_100 ? "1" : "0" },
			{ "render_preset", preset_name(c.render_preset) },
			{ "auto_exposure", c.auto_exposure ? "1" : "0" },
			{ "pre_exposure", c.pre_exposure ? "1" : "0" },
			{ "raw_motion", c.raw_motion ? "1" : "0" },
			{ "sharpness", std::to_string(c.sharpness) },
			{ "mip_bias", c.mip_bias_auto ? std::string("auto") : mip_bias_str(c.mip_bias) },
			{ "jitter_sign_x", c.jitter_sign_x < 0 ? "-1" : "1" },
			{ "jitter_sign_y", c.jitter_sign_y < 0 ? "-1" : "1" },
			{ "mv_encoding", c.mv_gamma ? "gamma" : "linear" },
			{ "composite_translucency", c.composite_translucency ? "1" : "0" },
			{ "fill_half_res", c.fill_half_res ? "1" : "0" },
			{ "face_motion", c.face_motion ? "1" : "0" },
			{ "crowd_detail", c.crowd_detail ? "1" : "0" },
			{ "crowd_distance", std::to_string(c.crowd_distance) },
			{ "limb_motion", c.limb_motion ? "1" : "0" },
			{ "character_full_tick", c.character_full_tick ? "1" : "0" },
			{ "mouse_smoothing_off", c.mouse_smoothing_off ? "1" : "0" },
			{ "motion_blur", c.motion_blur == 1 ? "off" : c.motion_blur == 2 ? "custom" : "game" },
			{ "motion_blur_amount", std::to_string(c.motion_blur_amount) },
			{ "frame_gen", frame_gen_name(c.frame_gen) },
			{ "fg_method", fg_method_name(c.fg_method) },
			{ "fg_keep_loaded", c.fg_keep_loaded ? "1" : "0" },
			{ "fg_hudless", c.fg_hudless ? "1" : "0" },
			{ "fps_limit", c.fps_limit < 0 ? "auto" : c.fps_limit == 0 ? "off" : std::to_string(c.fps_limit) },
			{ "debug_log", c.debug_log ? "1" : "0" },
		};

		std::lock_guard<std::mutex> lock(s_mutex);

		// Read the current file (or the default text) and replace the value of each known key in place
		std::vector<std::string> lines;
		if (FILE *f = _wfopen(s_path.c_str(), L"rb"))
		{
			char line[512];
			while (fgets(line, sizeof(line), f) != nullptr)
			{
				std::string l(line);
				while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
				lines.push_back(l);
			}
			fclose(f);
		}
		std::vector<bool> written(std::size(values), false);
		for (std::string &l : lines)
		{
			const std::string t = trim(l);
			if (t.empty() || t[0] == ';' || t[0] == '#')
				continue;
			const size_t eq = t.find('=');
			if (eq == std::string::npos)
				continue;
			const std::string key = lower(trim(t.substr(0, eq)));
			for (size_t i = 0; i < std::size(values); ++i)
				if (key == values[i].first)
				{
					l = std::string(values[i].first) + "=" + values[i].second;
					written[i] = true;
				}
		}
		for (size_t i = 0; i < std::size(values); ++i)
			if (!written[i])
				lines.push_back(std::string(values[i].first) + "=" + values[i].second);

		if (FILE *f = _wfopen(s_path.c_str(), L"wb"))
		{
			for (const std::string &l : lines)
				fprintf(f, "%s\r\n", l.c_str());
			fclose(f);
		}

		get_write_time(s_last_write);
		config n = c;
		n.revision = s_config.revision + 1;
		s_config = n;
		logf("config: saved from the overlay");
	}
}
