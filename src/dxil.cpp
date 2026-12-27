#include "dxil.hpp"
#include <cstring>
#include <algorithm>

namespace adlss
{
	static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

	shader_info parse_dxil(const void *code, size_t size)
	{
		shader_info info;
		const uint8_t *d = static_cast<const uint8_t *>(code);
		if (d == nullptr || size < 32 || memcmp(d, "DXBC", 4) != 0)
			return info;

		uint64_t h = 1469598103934665603ull;
		for (size_t i = 0; i < size; ++i)
			h = (h ^ d[i]) * 1099511628211ull;
		info.hash = h;

		const uint32_t part_count = rd32(d + 28);
		if (32 + size_t(part_count) * 4 > size)
			return info;

		for (uint32_t i = 0; i < part_count; ++i)
		{
			const uint32_t off = rd32(d + 32 + i * 4);
			if (size_t(off) + 8 > size)
				return info;
			const uint32_t part_size = rd32(d + off + 4);
			if (memcmp(d + off, "PSV0", 4) != 0)
				continue;
			if (size_t(off) + 8 + part_size > size)
				return info;

			const uint8_t *p = d + off + 8;
			const uint8_t *end = p + part_size;
			if (p + 4 > end) return info;
			const uint32_t runtime_info_size = rd32(p);
			const uint8_t *ri = p + 4;
			p = ri + runtime_info_size;
			if (p + 4 > end) return info;

			// PSVRuntimeInfo2 and later carry NumThreadsX/Y/Z at byte offset 36
			if (runtime_info_size >= 48)
			{
				info.threads[0] = rd32(ri + 36);
				info.threads[1] = rd32(ri + 40);
				info.threads[2] = rd32(ri + 44);
			}

			const uint32_t count = rd32(p); p += 4;
			if (count != 0)
			{
				if (p + 4 > end) return info;
				const uint32_t stride = rd32(p); p += 4;
				if (stride < 16 || p + size_t(stride) * count > end) return info;
				for (uint32_t k = 0; k < count; ++k)
				{
					const uint8_t *e = p + size_t(k) * stride;
					info.bindings.push_back({ rd32(e), rd32(e + 4), rd32(e + 8), rd32(e + 12) });
				}
			}
			info.valid = true;
			return info;
		}
		return info;
	}

	// Expands bindings into a sorted list of single registers per class, for exact matching.
	struct reg { uint32_t cls, space, index; bool operator<(const reg &o) const { return cls != o.cls ? cls < o.cls : space != o.space ? space < o.space : index < o.index; } bool operator==(const reg &o) const { return cls == o.cls && space == o.space && index == o.index; } };

	static std::vector<reg> expand(const shader_info &info)
	{
		std::vector<reg> out;
		for (const psv_binding &b : info.bindings)
		{
			const uint32_t cls = b.type == 1 ? 's' : b.type == 2 ? 'b' : is_srv(b.type) ? 't' : is_uav(b.type) ? 'u' : '?';
			if (b.upper < b.lower || b.upper - b.lower > 64)
			{
				out.push_back({ cls, b.space, 0xFFFFFFFF });
				continue;
			}
			for (uint32_t i = b.lower; i <= b.upper; ++i)
				out.push_back({ cls, b.space, i });
		}
		std::sort(out.begin(), out.end());
		return out;
	}

	static std::vector<reg> make(std::initializer_list<reg> l)
	{
		std::vector<reg> v(l);
		std::sort(v.begin(), v.end());
		return v;
	}

	pass_kind classify(const shader_info &info)
	{
		if (!info.valid || info.threads[2] != 1)
			return pass_kind::other;
		if (info.threads[0] != 32 || info.threads[1] != 1)
		{
			uint32_t srvs, uavs;
			texture_registers(info, srvs, uavs);
			const auto several = [](uint32_t m) { return (m & (m - 1)) != 0; };
			return info.threads[0] * info.threads[1] >= 16 && several(srvs) && several(uavs) ? pass_kind::dilate_candidate : pass_kind::other;
		}

		static const std::vector<reg> update_history = make({
			{ 'b', 0, 0 }, { 'b', 0, 1 }, { 's', 1000, 3 },
			{ 't', 0, 0 }, { 't', 0, 1 }, { 't', 0, 2 }, { 't', 0, 3 }, { 't', 0, 4 },
			{ 't', 0, 5 }, { 't', 0, 6 }, { 't', 0, 7 }, { 't', 0, 8 }, { 't', 0, 9 },
			{ 'u', 0, 0 }, { 'u', 0, 1 }, { 'u', 0, 2 } });
		static const std::vector<reg> resolve = make({
			{ 'b', 0, 0 }, { 't', 0, 0 }, { 'u', 0, 0 }, { 'u', 0, 1 } });

		const std::vector<reg> regs = expand(info);
		if (regs == update_history)
			return pass_kind::tsr_update_history;
		if (regs == resolve)
			return pass_kind::tsr_resolve_candidate;
		return pass_kind::other;
	}

	void texture_registers(const shader_info &info, uint32_t &srvs, uint32_t &uavs)
	{
		srvs = uavs = 0;
		for (const psv_binding &b : info.bindings)
			if (b.space == 0 && (b.type == 3 || b.type == 6))   // typed: textures, not structured or raw buffers
				for (uint32_t i = b.lower; i <= b.upper && i < 32; ++i)
					(b.type == 3 ? srvs : uavs) |= 1u << i;
	}

	const char *pass_name(pass_kind k)
	{
		switch (k)
		{
		case pass_kind::tsr_update_history: return "TSR UpdateHistory";
		case pass_kind::tsr_resolve_candidate: return "TSR Resolve (candidate)";
		case pass_kind::dilate_candidate: return "TSR DilateVelocity (candidate)";
		default: return "other";
		}
	}
}
