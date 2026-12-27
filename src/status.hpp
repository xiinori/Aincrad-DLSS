// What the add-on is doing right now, for the ReShade overlay.
#pragma once
#include "common.hpp"

namespace adlss
{
	struct status
	{
		bool tsr_found = false;          // a TSR UpdateHistory shader was created
		bool dlss_ready = false;         // NGX initialised and DLSS available
		bool dlss_failed = false;
		uint64_t last_dlss_frame = 0;    // frame DLSS last ran on
		uint64_t frame = 0;
		uint2 render, output;
		bool two_pass = false;
		bool depth_found = false;
		std::string upscaler;            // what ran last: "DLSS", "FSR 4.1.2", ...
		bool fsr = false;                // it was FSR
		std::string fsr_versions;        // versions this card can run (once FSR has been loaded)
		std::string note;                // why it isn't the one the settings ask for
		int quality_mode = -1;
		int preset = 0;
		uint64_t evaluations = 0;
		bool gpu_timed = false;          // the three below are known
		float gpu_prep = 0, gpu_upscale = 0, gpu_output = 0;   // GPU milliseconds of our passes
		float pre_exposure = 0;          // UE's, 0 = not known
		bool raw_motion = false;         // the upscaler got the game's own motion vectors on the last frame
		float raw_match = -1;            // share of moving pixels where they agree with TSR's, -1 = not measured yet
		std::string problem;             // last reason TSR had to run instead
		std::string script_problem;      // the UE4SS script isn't running, or is another version
	};

	status status_get();
	void status_update(const std::function<void(status &)> &fn);
}
