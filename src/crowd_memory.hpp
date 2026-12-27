// Finds the game's live crowd swap distances and changes one unused quality set (crowd_distance).
// No Windows types here, so the logic can be tested without the game: all memory goes through read/write
// functions that fail instead of crashing on a bad address.
// Layouts are from the game's own type tables and code (EchoesofAincrad 5.3, December 2026):
//   URODME_NPCVisualizationTrait          +0xA8 lod_params[4], +0x1C8 lod_params for characters tagged as cinematic
//   UMassEntitySubsystem                  +0x38 FMassEntityManager *
//   FMassEntityManager                    +0x190 shared fragments: { data, int32 count }, entries of 16 bytes { memory, refcount }
//   shared fragment memory                +0 its UScriptStruct *, +8 the fragment
//   RODME_VisualizationLODSharedFragment  +0 lod_params[4], +0x120 calculator, +0x2120 calculator for cinematic characters,
//                                         +0x4120 int32 quality last loaded, +0x4124 and +0x4125 limited flags (one per calculator)
//   calculator                            crowd_calculator below, +0xB0 distances in use after the character limits,
//                                         +0xC0 out of view and +0x1060 in view: int32 characters[4 levels][250 distance steps]
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace adlss
{
	struct crowd_lod_params   // FMassVisualizationLODParameters
	{
		float base[4], visible[4], hysteresis;
		int32_t max_count[4];
		float frustum, frustum_hysteresis;
		uint32_t rest[3];
	};
	static_assert(sizeof(crowd_lod_params) == 0x48, "layout");

	struct crowd_calculator   // the start of it, plain cm
	{
		uint8_t head[0x10];
		float base[4], visible[4];
		int32_t max_count[4];
		uint8_t unknown[0x10];
		float hysteresis, frustum, frustum_hysteresis;
		float base_step[4], visible_step[4], largest;
	};
	static_assert(sizeof(crowd_calculator) == 0x80, "layout");

	struct crowd_request
	{
		uint64_t trait = 0, fragment_struct = 0;   // fragment_struct 0 = unknown, go by the contents alone
		std::vector<uint64_t> subsystems;
		int slot = 2;           // the quality set to change; the game must not be using it
		int distance = 0;       // cm, 0 = put the game's own values back
		int count = 0;          // simpler characters at once
	};

	struct crowd_memory
	{
		std::function<bool(uint64_t, void *, size_t)> read;
		std::function<bool(uint64_t, const void *, size_t)> write;
	};

	struct crowd_result
	{
		int written = 0;
		std::string problem;               // empty when everything found was written
		std::vector<uint64_t> fragments;   // the ones written
		crowd_lod_params cinematic = {};   // the game's own values, for the log
		std::string cinematic_state;       // what happened to those
	};

	// Whether a set holds the game's own values, or the ones we'd have written over them
	inline bool crowd_set_is_ours(const crowd_lod_params &now, const crowd_lod_params &ultra)
	{
		crowd_lod_params a = now;
		if (!(now.visible[2] > ultra.visible[1] && now.visible[2] < ultra.visible[3]) || now.max_count[1] < 1 || now.max_count[1] > 250)
			return false;
		a.visible[2] = ultra.visible[2];
		a.max_count[1] = ultra.max_count[1];
		return memcmp(&a, &ultra, offsetof(crowd_lod_params, rest)) == 0;
	}

	// Characters tagged as cinematic (probably groups placed by hand) have their own calculator, filled once when the
	// crowd is set up. Nothing reloads it, so it's changed directly. The game may be reading it at that moment; it keeps
	// its distance steps within bounds, so the worst case is one update with some characters at the wrong level.
	inline std::string crowd_apply_cinematic(uint64_t fragment, const crowd_lod_params &own, const crowd_request &r, const crowd_memory &m)
	{
		const uint64_t at = fragment + 0x2120;
		crowd_calculator c;
		if (!m.read(at, &c, sizeof(c)))
			return "can't be read";
		const auto near_to = [](float a, float b) { return a - b < 0.01f && b - a < 0.01f; };
		if (!(own.visible[0] == 0 && own.visible[1] >= 0 && own.visible[2] > own.visible[1] && own.visible[3] > own.visible[2] && own.visible[3] <= 1000000) ||
			own.max_count[1] < 0)
			return "the game's own values look different from what this version knows";
		// Everything we never change must be the game's own, and its steps must follow the rule we'd use
		if (memcmp(c.base, own.base, sizeof(c.base)) != 0 || c.visible[0] != own.visible[0] || c.visible[1] != own.visible[1] ||
			c.max_count[0] != own.max_count[0] || c.max_count[2] != own.max_count[2] || !(c.visible[2] > c.visible[1] && c.visible[3] > c.visible[2]) ||
			!near_to(c.visible_step[1], (c.visible[2] - c.visible[1]) * 0.004f) || !near_to(c.visible_step[2], (c.visible[3] - c.visible[2]) * 0.004f))
			return "the values in use look different from what this version knows";

		float want[4] = { own.visible[0], own.visible[1], own.visible[2], own.visible[3] };
		int32_t count = own.max_count[1];
		if (float(r.distance) > want[2])
		{
			want[2] = float(r.distance);
			if (want[3] < want[2] + 1000)
				want[3] = want[2] + 1000;
			if (count < r.count)
				count = r.count;
		}
		const float step[2] = { (want[2] - want[1]) * 0.004f, (want[3] - want[2]) * 0.004f };
		const float largest = want[3] > c.base[3] ? want[3] : c.base[3];
		const bool same = c.visible[2] == want[2] && c.visible[3] == want[3] && c.max_count[1] == count;
		if (same)
			return r.distance > 0 ? "already that far or further" : "the game's own";
		if (!m.write(at + offsetof(crowd_calculator, largest), &largest, 4) || !m.write(at + offsetof(crowd_calculator, visible) + 8, &want[2], 8) ||
			!m.write(at + offsetof(crowd_calculator, visible_step) + 4, step, 8) || !m.write(at + offsetof(crowd_calculator, max_count) + 4, &count, 4))
			return "writing failed";
		return r.distance > 0 ? "changed too" : "the game's own again";
	}

	inline crowd_result crowd_apply(const crowd_request &r, const crowd_memory &m)
	{
		crowd_result out;
		crowd_lod_params own[4];
		if (r.slot < 1 || r.slot > 3 || r.trait == 0 || !m.read(r.trait + 0xA8, own, sizeof(own)))
		{
			out.problem = "the game's settings can't be read";
			return out;
		}
		// Not the layout we know (a game update): leave everything alone
		for (const crowd_lod_params &p : own)
			if (!(p.visible[0] == 0 && p.visible[1] >= 100 && p.visible[2] > p.visible[1] && p.visible[3] > p.visible[2] && p.visible[3] <= 1000000) ||
				p.max_count[1] < 1 || p.max_count[1] > 10000)
			{
				out.problem = "the game's settings look different from what this version knows";
				return out;
			}
		const bool know_cinematic = m.read(r.trait + 0x1C8, &out.cinematic, sizeof(out.cinematic));
		crowd_lod_params want = own[r.slot];
		if (r.distance > 0)
		{
			want = own[0];
			want.visible[2] = float(r.distance);
			want.max_count[1] = r.count;
			if (!crowd_set_is_ours(want, own[0]))
			{
				out.problem = "that distance doesn't fit between the game's own";
				return out;
			}
		}

		int candidates = 0;
		for (const uint64_t subsystem : r.subsystems)
		{
			uint64_t manager = 0, data = 0;
			int32_t count = 0;
			if (!m.read(subsystem + 0x38, &manager, 8) || manager == 0 || !m.read(manager + 0x190, &data, 8) ||
				!m.read(manager + 0x198, &count, 4) || data == 0 || count < 1 || count > 4096)
				continue;
			for (int32_t i = 0; i < count; ++i)
			{
				uint64_t mem = 0, type = 0;
				if (!m.read(data + uint64_t(i) * 16, &mem, 8) || mem == 0 || !m.read(mem, &type, 8) || type == 0 ||
					(r.fragment_struct != 0 && type != r.fragment_struct))
					continue;
				const uint64_t fragment = mem + 8;
				crowd_lod_params sets[4];
				int32_t loaded = -1;
				if (!m.read(fragment, sets, sizeof(sets)) || !m.read(fragment + 0x4120, &loaded, 4))
					continue;
				bool match = loaded >= 0 && loaded <= 3;
				for (int s = 0; s < 4 && match; ++s)
					match = memcmp(&sets[s], &own[s], offsetof(crowd_lod_params, rest)) == 0 || (s == r.slot && crowd_set_is_ours(sets[s], own[0]));
				if (!match)
					continue;
				// The calculator must hold the distances of the set the game says it loaded
				float live[4] = {};
				if (!m.read(fragment + 0x120 + 0x20, live, sizeof(live)) || (loaded != r.slot && memcmp(live, sets[loaded].visible, sizeof(live)) != 0))
					continue;
				++candidates;
				if (loaded == r.slot)
				{
					out.problem = "the game is still using that set";
					continue;
				}
				// Only the two values that differ in meaning are ours, but the whole set is Ultra's, so write all but the unknown tail
				if (!m.write(fragment + uint64_t(r.slot) * sizeof(crowd_lod_params), &want, offsetof(crowd_lod_params, rest)))
				{
					out.problem = "writing failed";
					continue;
				}
				++out.written;
				out.fragments.push_back(fragment);
				out.cinematic_state = know_cinematic ? crowd_apply_cinematic(fragment, out.cinematic, r, m) : "can't be read";
			}
		}
		if (candidates == 0)
			out.problem = "no crowd found that uses these settings";
		return out;
	}
}
