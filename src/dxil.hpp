// Recognises UE 5.3 TSR compute shaders from their DXIL container.
//
// We read the PSV0 part (pipeline state validation), which every DXIL shader carries even when
// reflection is stripped. It lists each resource binding (type, space, register range) and the
// thread group size. TSR's passes have distinctive binding sets:
//
//   UpdateHistory  b0 b1 s3(space1000) t0..t9 u0..u2      numthreads(32,1,1)
//                  t0 InputSceneColorTexture   t1 InputSceneTranslucencyTexture
//                  t3 DilatedVelocityTexture   u0 SceneColorOutputMip0   u1 SceneColorOutputMip1
//   ResolveHistory b0 t0 u0 u1                           numthreads(32,1,1)
//                  t0 UpdateHistoryOutputTexture   u0 SceneColorOutputMip0   u1 SceneColorOutputMip1
//
// The resolve signature is generic, so a resolve candidate is only treated as TSR's when its t0 is
// the texture the UpdateHistory pass just wrote (checked at dispatch time).
#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>

namespace adlss
{
	enum class pass_kind : uint8_t
	{
		other = 0,
		tsr_update_history,
		tsr_resolve_candidate,
	};

	struct psv_binding
	{
		uint32_t type;   // PSVResourceType: 1 sampler, 2 cbv, 3 srv typed, 4 srv raw, 5 srv structured, 6+ uav
		uint32_t space;
		uint32_t lower;
		uint32_t upper;
	};

	struct shader_info
	{
		bool valid = false;
		uint32_t threads[3] = {};
		std::vector<psv_binding> bindings;
		uint64_t hash = 0;  // FNV-1a of the bytecode, for logs
	};

	shader_info parse_dxil(const void *code, size_t size);
	pass_kind classify(const shader_info &info);
	const char *pass_name(pass_kind k);

	inline bool is_srv(uint32_t t) { return t >= 3 && t <= 5; }
	inline bool is_uav(uint32_t t) { return t >= 6 && t <= 9; }
}
