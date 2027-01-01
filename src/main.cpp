// Aincrad DLSS: ReShade add-on that replaces Unreal Engine 5.3 TSR with NVIDIA DLSS or AMD FSR.
//
// How it works, in the order things happen each frame:
//  1. Every compute pipeline the game creates is checked (dxil.cpp). TSR's UpdateHistory and
//     resolve shaders are recognised by their exact set of resource bindings.
//  2. Bindings are tracked (tracking.cpp) so the textures behind each shader register and the
//     constant buffer can be found when a TSR shader is dispatched.
//  3. At UpdateHistory we read TSR's constants (viewport, jitter, velocity scale, camera cut),
//     run a small prep pass (composite translucency, decode velocity, copy depth).
//  4. Single-pass TSR: DLSS runs right there and writes TSR's outputs.
//     Two-pass TSR (history above 100%): keep native history, replace the resolve only on success.
//     DLSS and FSR want the game's own motion vectors, but UpdateHistory only has the ones TSR dilated. So
//     the game's velocity texture is copied earlier in the frame, when TSR's DilateVelocity pass reads it.
//  5. All compute state the game had bound is put back, so the engine never notices.
#include "common.hpp"
#include "config.hpp"
#include "dxil.hpp"
#include "tracking.hpp"
#include "dlss.hpp"
#include "framegen.hpp"
#include "status.hpp"
#include "diag.hpp"
#include <cstring>
#include <memory>
#include <cmath>
#include <algorithm>

using namespace adlss;

namespace adlss
{
	static std::mutex s_status_mutex;
	static status s_status;
	status status_get() { std::lock_guard<std::mutex> lock(s_status_mutex); return s_status; }
	void status_update(const std::function<void(status &)> &fn) { std::lock_guard<std::mutex> lock(s_status_mutex); fn(s_status); }
	void register_overlay();
	void unregister_overlay();
}

extern "C" __declspec(dllexport) const char *NAME = "Aincrad DLSS";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "Replaces Unreal Engine 5.3 TSR with NVIDIA DLSS or AMD FSR.";

namespace
{
	// ---- TSR constant buffer layout (UE 5.3, from the shaders' reflection) ---------------------
	namespace cb_update
	{
		constexpr size_t size = 840;
		constexpr size_t input_extent = 0;          // float2 InputInfo_Extent
		constexpr size_t input_view_min = 32;       // uint2  InputInfo_ViewportMin
		constexpr size_t input_view_max = 40;       // uint2  InputInfo_ViewportMax
		constexpr size_t history_view_min = 144;    // uint2  HistoryInfo_ViewportMin
		constexpr size_t history_view_max = 152;    // uint2  HistoryInfo_ViewportMax
		constexpr size_t input_pixel_pos_min = 224; // int2   InputPixelPosMin
		constexpr size_t input_jitter = 256;        // float2 InputJitter
		constexpr size_t camera_cut = 264;          // uint   bCameraCut
		constexpr size_t velocity_to_pixels = 272;  // float2 ScreenVelocityToInputPixelVelocity
		constexpr size_t translucency_min = 496;    // int2   TranslucencyPixelPosMin
		constexpr size_t translucency_max = 504;    // int2   TranslucencyPixelPosMax
		constexpr size_t output_mip1 = 604;         // uint   bGenerateOutputMip1
		constexpr size_t has_translucency = 612;    // uint   bHasSeparateTranslucency
	}
	namespace cb_resolve
	{
		constexpr size_t size = 344;
		constexpr size_t output_min = 320;          // uint2 OutputViewRectMin
		constexpr size_t output_max = 328;          // uint2 OutputViewRectMax
		constexpr size_t output_mip1 = 336;         // uint  bGenerateOutputMip1
	}

	template <typename T> T get(const uint8_t *cb, size_t off) { T v; memcpy(&v, cb + off, sizeof(T)); return v; }

	std::mutex g_mutex;   // guards everything below
	std::unique_ptr<dlss_engine> g_engine;
	device *g_device = nullptr;
	std::atomic<uint32_t> g_backbuffer_w{ 0 }, g_backbuffer_h{ 0 };

	struct pending_resolve
	{
		bool valid = false;
		resource history = { 0 };
		config settings;        // hold the same settings across the two passes
		bool fg_valid = false;   // fg holds this frame's frame generation inputs
		fg_inputs fg;
	} g_pending;
	uint32_t g_unconsumed = 0;

	// For finding TSR's DilateVelocity pass. Atomics, because its candidates run on several recording threads.
	std::atomic<bool> g_want_velocity{ false };
	std::atomic<uint32_t> g_input_w{ 0 }, g_input_h{ 0 };   // UpdateHistory's input texture size, last seen
	std::atomic<uint32_t> g_describe_left{ 0 };             // candidates still to describe in the log
	uint64_t g_last_capture = 0, g_updates = 0;             // both count UpdateHistory passes

	bool g_two_pass_disabled = false;
	bool g_was_enabled = true;

	// ---- helpers --------------------------------------------------------------------------------
	enum class cb_result { ok, not_bound, map_failed, wrong_contents };
	const char *cb_result_str(cb_result r)
	{
		switch (r)
		{
		case cb_result::ok: return "ok";
		case cb_result::not_bound: return "no constant buffer bound that the add-on could see";
		case cb_result::map_failed: return "constant buffer found but could not be read by the CPU";
		default: return "constant buffers found but none held TSR's settings";
		}
	}

	// UE packs constant buffers into 4 MB upload pages and only uploads the bytes the shader uses, so
	// a buffer at the very end of a page can be shorter than the full struct (seen: 768 of 840 bytes).
	// Read what is there, zero the rest; every field we use sits well below min_size.
	bool copy_buffer(device *dev, const buffer_range &br, uint8_t *dst, size_t size, size_t min_size)
	{
		if (br.buffer.handle == 0)
			return false;
		const resource_desc d = dev->get_resource_desc(br.buffer);
		if (d.type != resource_type::buffer || br.offset + min_size > d.buffer.size)
			return false;
		const size_t avail = static_cast<size_t>(std::min<uint64_t>(size, d.buffer.size - br.offset));
		void *p = nullptr;
		if (!dev->map_buffer_region(br.buffer, br.offset, avail, map_access::read_only, &p) || p == nullptr)
			return false;
		memcpy(dst, p, avail);
		if (avail < size)
			memset(dst + avail, 0, size - avail);
		dev->unmap_buffer_region(br.buffer);
		return true;
	}

	// Reads shader register b<reg>. If the root signature lookup doesn't find it (or finds something
	// that fails `valid`), every root constant buffer the game bound is tried instead.
	cb_result read_cbv(device *dev, const cmd_state &st, uint32_t reg, uint8_t *dst, size_t size, size_t min_size, const std::function<bool(const uint8_t *)> &valid)
	{
		bool any = false, mapped = false;
		buffer_range br;
		if (find_cbv(dev, st, reg, br) && br.buffer.handle != 0)
		{
			any = true;
			if (copy_buffer(dev, br, dst, size, min_size))
			{
				mapped = true;
				if (valid(dst))
					return cb_result::ok;
			}
		}
		for (size_t i = 0; i < st.roots.size(); ++i)
		{
			const root_value &rv = st.roots[i];
			if (rv.kind != root_value::cbv || rv.buffer == 0)
				continue;
			any = true;
			if (!copy_buffer(dev, buffer_range{ resource{ rv.buffer }, rv.offset, UINT64_MAX }, dst, size, min_size))
				continue;
			mapped = true;
			if (valid(dst))
			{
				if (log_gate("cb_fallback", 1, 0))
					logf("constant buffer b%u found by trying root argument %zu (the root signature lookup didn't match)", reg, i);
				return cb_result::ok;
			}
		}
		return !any ? cb_result::not_bound : !mapped ? cb_result::map_failed : cb_result::wrong_contents;
	}

	void set_problem(const std::string &p)
	{
		if (g_engine != nullptr)
			g_engine->invalidate_history();
		status_update([&](status &s) { s.problem = p; });
	}

	bool view_info(device *dev, const cmd_state &st, descriptor_type type, uint32_t reg, resource &res, resource_view_desc &vd)
	{
		resource_view view = { 0 };
		if (!find_view(dev, st, type, reg, view) || view.handle == 0)
			return false;
		res = dev->get_resource_from_view(view);
		if (res.handle == 0)
			return false;
		vd = dev->get_resource_view_desc(view);
		return true;
	}

	uint2 texture_size(device *dev, resource res)
	{
		const resource_desc d = dev->get_resource_desc(res);
		return { d.texture.width, d.texture.height };
	}

	// Puts back every bit of compute state the game had bound before our work.
	void restore_state(command_list *cmd, const cmd_state &st)
	{
		ID3D12GraphicsCommandList *const cl = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native());

		// With no tables, ReShade re-applies the game's descriptor heaps (which it tracks) and sets the root signature.
		if (st.layout.handle != 0)
			cmd->bind_descriptor_tables(shader_stage::all_compute, st.layout, 0, 0, nullptr);
		if (st.pso.handle != 0)
			cl->SetPipelineState(reinterpret_cast<ID3D12PipelineState *>(st.pso.handle));

		for (UINT i = 0; i < st.roots.size(); ++i)
		{
			const root_value &rv = st.roots[i];
			switch (rv.kind)
			{
			case root_value::table: cl->SetComputeRootDescriptorTable(i, D3D12_GPU_DESCRIPTOR_HANDLE{ rv.value }); break;
			case root_value::cbv: cl->SetComputeRootConstantBufferView(i, rv.value); break;
			case root_value::srv_va: cl->SetComputeRootShaderResourceView(i, rv.value); break;
			case root_value::uav_va: cl->SetComputeRootUnorderedAccessView(i, rv.value); break;
			case root_value::root_constants:
				if (!rv.constants.empty())
					cl->SetComputeRoot32BitConstants(i, static_cast<UINT>(rv.constants.size()), rv.constants.data(), 0);
				break;
			default: break;
			}
		}
	}

	bool engine_ready(device *dev, const config &cfg)
	{
		if (g_engine == nullptr)
			g_engine = std::make_unique<dlss_engine>();
		const bool ok = g_engine->ensure_ready(dev, cfg);
		status_update([&](status &s) { s.dlss_ready = ok; s.dlss_failed = !ok; if (!ok) s.problem = g_engine->note().empty() ? "See AincradDLSS.log next to the game's exe." : g_engine->note(); });
		return ok;
	}

	// ---- frame generation hand-off ------------------------------------------------------------
	// Reads UE's View uniform buffer (UpdateHistory b1): the camera, for frame generation and FSR.
	bool read_view(device *dev, cmd_state &st, fg_inputs &fg)
	{
		const cb_result r = read_cbv(dev, st, 1, reinterpret_cast<uint8_t *>(fg.view), view_ub::read, view_ub::needed, [](const uint8_t *c) {
			float p[16];
			std::memcpy(p, c + view_ub::view_to_clip_no_aa, sizeof(p));
			return std::abs(p[11] - 1.0f) < 1e-3f && p[0] > 0.0f && p[5] > 0.0f;   // perspective, w = view z
		});
		if (r != cb_result::ok)
		{
			if (log_gate("fg_view", 3, 5000))
				logf("could not read UE's View buffer (%s). State: %s", cb_result_str(r), describe_state(dev, st).c_str());
			return false;
		}
		return true;
	}

	// UE multiplies the scene colour by its pre-exposure, which follows eye adaptation. Without knowing it,
	// the upscaler sees its earlier frames as too bright or too dark whenever that changes.
	// 0 = not found: the values around it aren't this frame's size and a buffer size.
	float read_pre_exposure(const fg_inputs &fg, const tsr_inputs &in)
	{
		const float *const size = fg.view + view_ub::view_size_and_inv / 4, *const buffer = fg.view + view_ub::buffer_size_and_inv / 4;
		const float value = fg.view[view_ub::pre_exposure / 4], inverse = fg.view[view_ub::pre_exposure / 4 + 1];
		const auto matches = [](const float *v, uint2 s) {
			return std::abs(v[0] - float(s.x)) < 1.0f && std::abs(v[1] - float(s.y)) < 1.0f && std::abs(v[2] * v[0] - 1.0f) < 1e-3f && std::abs(v[3] * v[1] - 1.0f) < 1e-3f;
		};
		int32_t samples = 0;
		std::memcpy(&samples, fg.view + view_ub::msaa_samples / 4, sizeof(samples));
		const bool ok = samples >= 1 && samples <= 8 && matches(size, in.view_size) && matches(buffer, { uint32_t(buffer[0] + 0.5f), uint32_t(buffer[1] + 0.5f) }) && std::isfinite(value) && value > 1e-8f && value < 1e8f &&
			std::abs(value * inverse - 1.0f) < 1e-3f;
		if (log_gate(ok ? "pre_exposure" : "pre_exposure_missing", ok ? 3 : 1, ok ? 3000 : 0))
		{
			if (ok)
				logf("pre-exposure %.5f", value);
			else
			{
				std::string s;
				char b[32];
				for (size_t i = view_ub::needed / 4; i < view_ub::read / 4; ++i)
				{
					snprintf(b, sizeof(b), " %.6g", fg.view[i]);
					s += b;
				}
				logf("pre-exposure not found in UE's View buffer, using 1. Values from byte %zu:%s", view_ub::needed, s.c_str());
			}
		}
		return ok ? value : 0.0f;
	}

	bool capture_fg(const tsr_inputs &in, fg_inputs &fg)
	{
		if (in.depth.handle == 0)
			return false;   // frame generation needs the scene depth
		fg.view_min = in.view_min;
		fg.view_size = in.view_size;
		fg.jitter = in.jitter;
		fg.mv_to_pixels = { -in.velocity_to_pixels.x, -in.velocity_to_pixels.y };
		fg.reset = in.camera_cut;
		return true;
	}

	void submit_fg(command_list *cmd, fg_inputs &fg, uint2 output)
	{
		fg.depth = g_engine->depth_texture();
		fg.motion = g_engine->motion_texture();
		fg.view_min = g_engine->inputs_min();
		fg.output = output;
		framegen_submit(cmd, fg);
	}

	// ---- TSR DilateVelocity ---------------------------------------------------------------------
	// The pass that reads the game's own velocity (16-bit unorm, drawn as a render target, at the size of TSR's
	// input) and writes a two-channel 16-bit texture of the same size: the dilated velocity UpdateHistory reads.
	// Called just before it runs, so the velocity is complete and readable by compute shaders. It always runs too.
	void on_dilate_candidate(command_list *cmd, cmd_state &st, const pipeline_info &pi)
	{
		candidate_state &known = *pi.candidate;
		const bool describe = g_describe_left.load(std::memory_order_relaxed) != 0 && !known.described.load(std::memory_order_relaxed);
		if (known.misses.load(std::memory_order_relaxed) >= 8 && !describe)
			return;
		const uint2 want = { g_input_w.load(), g_input_h.load() };
		if (want.x == 0)
			return;

		device *const dev = cmd->get_device();
		std::string text;
		resource velocity = { 0 };
		resource_view_desc velocity_vd;
		bool velocity_any = false, dilated = false;   // velocity_any: whatever its size
		const auto visit = [&](descriptor_type type, uint32_t mask, const std::function<void(resource, const resource_view_desc &, const resource_desc &)> &fn) {
			for (uint32_t reg = 0; mask != 0; ++reg, mask >>= 1)
			{
				resource res = { 0 };
				resource_view_desc vd;
				if ((mask & 1) == 0 || !view_info(dev, st, type, reg, res, vd))
					continue;
				const resource_desc rd = dev->get_resource_desc(res);
				if (describe)
				{
					char b[96];
					snprintf(b, sizeof(b), " %c%u=%ux%u/%d%s", type == descriptor_type::shader_resource_view ? 't' : 'u', reg, rd.texture.width, rd.texture.height,
						static_cast<int>(vd.format), (rd.usage & resource_usage::render_target) != 0 ? "/rt" : "");
					text += b;
				}
				if (rd.type == resource_type::texture_2d)
					fn(res, vd, rd);
			}
		};
		visit(descriptor_type::shader_resource_view, pi.srvs, [&](resource res, const resource_view_desc &vd, const resource_desc &rd) {
			if ((vd.format != format::r16g16b16a16_unorm && vd.format != format::r16g16_unorm) || (rd.usage & resource_usage::render_target) == 0)
				return;
			velocity_any = true;
			if (velocity.handle == 0 && rd.texture.width == want.x && rd.texture.height == want.y)
			{
				velocity = res;
				velocity_vd = vd;
			}
		});
		if (velocity.handle != 0 || describe)
			visit(descriptor_type::unordered_access_view, pi.uavs, [&](resource, const resource_view_desc &vd, const resource_desc &rd) {
				dilated |= (vd.format == format::r16g16_unorm || vd.format == format::r16g16_float) && rd.texture.width == want.x && rd.texture.height == want.y;
			});
		if (describe && !known.described.exchange(true))
		{
			uint32_t left = g_describe_left.load();
			while (left != 0 && !g_describe_left.compare_exchange_weak(left, left - 1)) {}
			if (left != 0)
				logf("raw motion: candidate %016llx:%s", static_cast<unsigned long long>(pi.hash), text.c_str());
		}
		if (velocity.handle == 0 || !dilated)
		{
			if (!velocity_any || velocity.handle != 0)   // not just another resolution
				known.misses.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (!known.matched.exchange(true))
			logf("raw motion: found TSR DilateVelocity shader %016llx, velocity %ux%u (format %d)", static_cast<unsigned long long>(pi.hash), want.x, want.y, static_cast<int>(velocity_vd.format));

		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_engine == nullptr || g_engine->failed())
			return;
		if (g_engine->capture_velocity(cmd, velocity, velocity_vd))
		{
			g_last_capture = g_updates;
			restore_state(cmd, st);
		}
	}

	// ---- TSR UpdateHistory ---------------------------------------------------------------------
	bool on_update_history(command_list *cmd, cmd_state &st, const pipeline_info &pi, const config &cfg)
	{
		device *const dev = cmd->get_device();

		tsr_inputs in;
		resource out0 = { 0 }, out1 = { 0 };
		resource_view_desc out0_vd, out1_vd;
		const bool have_color = view_info(dev, st, descriptor_type::shader_resource_view, 0, in.color, in.color_vd);
		const bool have_velocity = view_info(dev, st, descriptor_type::shader_resource_view, 3, in.velocity, in.velocity_vd);
		const bool have_out = view_info(dev, st, descriptor_type::unordered_access_view, 0, out0, out0_vd);
		if (!have_color || !have_velocity || !have_out)
		{
			if (log_gate("uh_views", 2, 3000))
				logf("UpdateHistory %016llx: could not resolve its textures (colour %s, velocity %s, output %s), TSR runs. State: %s",
					pi.hash, have_color ? "ok" : "MISSING", have_velocity ? "ok" : "MISSING", have_out ? "ok" : "MISSING", describe_state(dev, st).c_str());
			set_problem("Could not find TSR's input/output textures");
			return false;
		}
		in.extent = texture_size(dev, in.color);
		g_input_w = in.extent.x;
		g_input_h = in.extent.y;
		g_want_velocity = cfg.raw_motion;

		uint8_t cb[cb_update::size];
		const cb_result cbr = read_cbv(dev, st, 0, cb, sizeof(cb), cb_update::has_translucency + 4, [&](const uint8_t *c) {
			const float2 e = get<float2>(c, cb_update::input_extent);
			const float2 j = get<float2>(c, cb_update::input_jitter);
			return std::abs(e.x - float(in.extent.x)) < 1.0f && std::abs(e.y - float(in.extent.y)) < 1.0f && std::abs(j.x) <= 1.0f && std::abs(j.y) <= 1.0f;
		});
		if (cbr != cb_result::ok)
		{
			if (log_gate("uh_cb", 2, 3000))
				logf("UpdateHistory %016llx: could not read its constant buffer (%s), TSR runs. State: %s", pi.hash, cb_result_str(cbr), describe_state(dev, st).c_str());
			set_problem(std::string("Could not read TSR's settings: ") + cb_result_str(cbr));
			return false;
		}

		const bool has_trans_bit = get<uint32_t>(cb, cb_update::has_translucency) != 0;
		in.has_translucency = has_trans_bit && view_info(dev, st, descriptor_type::shader_resource_view, 1, in.translucency, in.translucency_vd);
		view_info(dev, st, descriptor_type::unordered_access_view, 1, out1, out1_vd);

		in.view_min = get<uint2>(cb, cb_update::input_view_min);
		const uint2 view_max = get<uint2>(cb, cb_update::input_view_max);
		in.view_size = { view_max.x - in.view_min.x, view_max.y - in.view_min.y };
		const int2 pix_min = get<int2>(cb, cb_update::input_pixel_pos_min);
		const int2 tr_min = get<int2>(cb, cb_update::translucency_min);
		const int2 tr_max = get<int2>(cb, cb_update::translucency_max);
		in.translucency_offset = { tr_min.x - pix_min.x, tr_min.y - pix_min.y };
		if (in.has_translucency)
		{
			const uint2 ts = texture_size(dev, in.translucency);
			in.translucency_max = { uint32_t(std::max(0, std::min<int>(tr_max.x, int(ts.x) - 1))), uint32_t(std::max(0, std::min<int>(tr_max.y, int(ts.y) - 1))) };
		}
		in.jitter = get<float2>(cb, cb_update::input_jitter);
		in.velocity_to_pixels = get<float2>(cb, cb_update::velocity_to_pixels);
		in.camera_cut = get<uint32_t>(cb, cb_update::camera_cut) != 0;

		// Sanity checks: catch a different UE version / cbuffer layout before it renders garbage
		const float2 cb_extent = get<float2>(cb, cb_update::input_extent);
		const bool sane = view_max.x > in.view_min.x && view_max.y > in.view_min.y &&
			view_max.x <= in.extent.x && view_max.y <= in.extent.y &&
			std::abs(cb_extent.x - float(in.extent.x)) < 1.0f && std::abs(in.jitter.x) <= 1.0f && std::abs(in.jitter.y) <= 1.0f &&
			std::isfinite(in.velocity_to_pixels.x) && std::isfinite(in.velocity_to_pixels.y);
		if (!sane)
		{
			set_problem("TSR's settings don't look like UE 5.3 TSR");
			if (log_gate("uh_insane", 5, 3000))
				logf("UpdateHistory %016llx: constants don't look like UE 5.3 TSR (extent %ux%u vs cb %.0fx%.0f, viewport %ux%u, jitter %.3f %.3f), TSR runs",
					pi.hash, in.extent.x, in.extent.y, cb_extent.x, cb_extent.y, in.view_size.x, in.view_size.y, in.jitter.x, in.jitter.y);
			return false;
		}

		// The depth bound most in this frame; last frame's pick can be the previous frame's depth (UE
		// alternates two depth textures), which made characters judder at their edges with frame generation.
		format depth_fmt = format::unknown;
		in.depth = depth_pick_current(in.extent, depth_fmt);
		if (in.depth.handle == 0)
			in.depth = depth_pick(in.extent, depth_fmt);
		if (in.depth.handle != 0)
			in.depth_vd = resource_view_desc(depth_srv_format(depth_fmt));
		if (in.depth.handle != 0 && in.depth_vd.format == format::unknown)
			in.depth = { 0 };

		const uint2 out0_size = texture_size(dev, out0);
		const uint32_t bb_w = g_backbuffer_w.load(), bb_h = g_backbuffer_h.load();
		const bool two_pass = bb_w != 0 && (out0_size.x > bb_w || out0_size.y > bb_h);

		if (log_gate("uh_info", 3, 3000))
			logf("UpdateHistory %016llx: colour %ux%u viewport (%u,%u) %ux%u, out0 %ux%u, back buffer %ux%u -> %s TSR; translucency %s; depth %s (format %d); jitter (%+.3f %+.3f); velocity->pixels (%.1f %.1f)",
				pi.hash, in.extent.x, in.extent.y, in.view_min.x, in.view_min.y, in.view_size.x, in.view_size.y, out0_size.x, out0_size.y, bb_w, bb_h,
				two_pass ? "two-pass" : "single-pass", in.has_translucency ? "yes" : "no", in.depth.handle ? "found" : "NOT FOUND", static_cast<int>(depth_fmt),
				in.jitter.x, in.jitter.y, in.velocity_to_pixels.x, in.velocity_to_pixels.y);

		status_update([&](status &s) { s.two_pass = two_pass; s.depth_found = in.depth.handle != 0; });
		if (two_pass && g_two_pass_disabled)
		{
			set_problem("Two-pass TSR resolve not found; set tsr_history_100 on");
			return false;
		}

		if (!engine_ready(dev, cfg))
			return false;

		fg_inputs fg;
		const bool want_fg = framegen_enabled();
		const bool have_view = (want_fg || cfg.pre_exposure || cfg.raw_motion || g_engine->active() == backend::fsr) && read_view(dev, st, fg);
		float pre_exposure = 0;
		if (have_view)
		{
			const float *const proj = fg.view + view_ub::view_to_clip_no_aa / 4;
			in.near_plane = proj[14];
			in.fov_y = 2.0f * std::atan(1.0f / proj[5]);
			pre_exposure = cfg.pre_exposure ? read_pre_exposure(fg, in) : 0.0f;
			if (pre_exposure > 0)
				in.pre_exposure = pre_exposure;
			std::memcpy(in.clip_to_prev, fg.view + view_ub::clip_to_prev_clip / 4, sizeof(in.clip_to_prev));
			in.has_clip_to_prev = std::all_of(std::begin(in.clip_to_prev), std::end(in.clip_to_prev), [](float f) { return std::isfinite(f); }) &&
				std::any_of(std::begin(in.clip_to_prev), std::end(in.clip_to_prev), [](float f) { return f != 0; });
		}
		++g_updates;
		if (!cfg.raw_motion)
			g_last_capture = g_updates;
		else if (g_updates - g_last_capture == 600)
		{
			logf("raw motion: the game's velocity wasn't found for 600 frames, TSR's is used. Compute passes with several textures (register=size/format):");
			g_describe_left = 120;
		}
		status_update([&](status &s) { s.pre_exposure = pre_exposure; });

		if (!g_engine->prepare(cmd, in, cfg))
		{
			restore_state(cmd, st);
			set_problem("Could not prepare the upscaler inputs");
			return false;
		}

		const bool have_fg = want_fg && have_view && capture_fg(in, fg);

		if (two_pass)
		{
			g_pending.valid = true;
			g_pending.history = out0;
			g_pending.settings = cfg;
			g_pending.fg_valid = have_fg;
			if (have_fg)
				g_pending.fg = fg;
			restore_state(cmd, st);
			// Keep the game's history valid. If resolve discovery or upscaling fails,
			// the original resolve can still draw this frame. The default single-pass
			// path below continues to skip UpdateHistory entirely on success.
			return false;
		}

		tsr_outputs out;
		out.out0 = out0; out.out0_vd = out0_vd;
		out.out1 = out1; out.out1_vd = out1_vd;
		out.out_min = get<uint2>(cb, cb_update::history_view_min);
		const uint2 omax = get<uint2>(cb, cb_update::history_view_max);
		if (omax.x <= out.out_min.x || omax.y <= out.out_min.y || omax.x > out0_size.x || omax.y > out0_size.y)
		{
			restore_state(cmd, st);   // prep already ran
			set_problem("TSR output viewport is outside the output texture");
			return false;
		}
		out.out_size = { omax.x - out.out_min.x, omax.y - out.out_min.y };
		out.write_half = get<uint32_t>(cb, cb_update::output_mip1) != 0;

		const bool ok = g_engine->upscale(cmd, out, cfg);
		restore_state(cmd, st);
		if (ok && have_fg)
			submit_fg(cmd, fg, out.out_size);
		// If DLSS failed after we already ran the prep pass, TSR still runs this frame
		return ok;
	}

	// ---- TSR resolve (two-pass) -----------------------------------------------------------------
	void missed_resolve()
	{
		if (++g_unconsumed >= 3 && !g_two_pass_disabled)
		{
			g_two_pass_disabled = true;
			logf("two-pass TSR: resolve was missed or invalid three times; leaving TSR running. Try tsr_history_100=1.");
		}
		if (g_engine != nullptr)
			g_engine->invalidate_history();
	}

	bool on_resolve(command_list *cmd, cmd_state &st, const pipeline_info &pi)
	{
		if (!g_pending.valid || g_engine == nullptr)
			return false;
		device *const dev = cmd->get_device();

		resource history = { 0 };
		resource_view_desc history_vd;
		if (!view_info(dev, st, descriptor_type::shader_resource_view, 0, history, history_vd) || history != g_pending.history)
			return false;   // some other shader with the same binding layout

		g_pending.valid = false;

		uint8_t cb[cb_resolve::size];
		tsr_outputs out;
		if (!view_info(dev, st, descriptor_type::unordered_access_view, 0, out.out0, out.out0_vd))
		{
			if (log_gate("resolve_out", 2, 3000))
				logf("Resolve %016llx: could not find its output texture, TSR's own resolve runs. State: %s", pi.hash, describe_state(dev, st).c_str());
			missed_resolve();
			set_problem("Could not find the TSR resolve output");
			return false;
		}
		const uint2 out0_size = texture_size(dev, out.out0);
		const cb_result cbr = read_cbv(dev, st, 0, cb, sizeof(cb), sizeof(cb), [&](const uint8_t *c) {
			const uint2 mn = get<uint2>(c, cb_resolve::output_min), mx = get<uint2>(c, cb_resolve::output_max);
			return mx.x > mn.x && mx.y > mn.y && mx.x <= out0_size.x && mx.y <= out0_size.y;
		});
		if (cbr != cb_result::ok)
		{
			if (log_gate("resolve_cb", 2, 3000))
				logf("Resolve %016llx: could not read its constant buffer (%s), TSR's own resolve runs. State: %s", pi.hash, cb_result_str(cbr), describe_state(dev, st).c_str());
			missed_resolve();
			set_problem(std::string("Could not read the TSR resolve settings: ") + cb_result_str(cbr));
			return false;
		}
		g_unconsumed = 0;   // resolve was identified and validated, even if the backend later fails
		view_info(dev, st, descriptor_type::unordered_access_view, 1, out.out1, out.out1_vd);
		out.out_min = get<uint2>(cb, cb_resolve::output_min);
		const uint2 omax = get<uint2>(cb, cb_resolve::output_max);
		out.out_size = { omax.x - out.out_min.x, omax.y - out.out_min.y };
		out.write_half = get<uint32_t>(cb, cb_resolve::output_mip1) != 0;

		if (log_gate("resolve_info", 3, 3000))
			logf("Resolve %016llx: output (%u,%u) %ux%u, half-size %s", pi.hash, out.out_min.x, out.out_min.y, out.out_size.x, out.out_size.y, out.write_half ? "yes" : "no");

		const bool ok = g_engine->upscale(cmd, out, g_pending.settings);
		restore_state(cmd, st);
		if (ok && g_pending.fg_valid)
			submit_fg(cmd, g_pending.fg, out.out_size);
		g_pending.fg_valid = false;
		return ok;
	}

	// ---- events -------------------------------------------------------------------------------
	bool on_dispatch(command_list *cmd, uint32_t, uint32_t, uint32_t)
	{
		cmd_state *const st = cmd->get_private_data<cmd_state>();
		if (st == nullptr || st->pso.handle == 0)
			return false;
		pipeline_info pi;
		if (!pipeline_lookup(st->pso, pi))
			return false;   // not a TSR pipeline (the fast path for every other dispatch)
		if (pi.kind == pass_kind::dilate_candidate)
		{
			if (g_want_velocity.load(std::memory_order_relaxed))
				on_dilate_candidate(cmd, *st, pi);
			return false;
		}

		config_poll();
		const config cfg = config_get();

		std::lock_guard<std::mutex> lock(g_mutex);
		if (!cfg.enabled)
		{
			if (g_was_enabled)
				logf("disabled in AincradDLSS.ini, TSR runs");
			g_was_enabled = false;
			g_want_velocity = false;
			g_pending.valid = false;
			set_problem("Turned off (enabled = off)");
			return false;
		}
		if (!g_was_enabled)
		{
			logf("enabled again");
			g_was_enabled = true;
			if (g_engine != nullptr)
				g_engine->retry_backends();
			g_two_pass_disabled = false;
			g_unconsumed = 0;
		}
		if (g_engine != nullptr && g_engine->failed())
			return false;

		if (pi.kind == pass_kind::tsr_update_history)
		{
			if (g_pending.valid)
			{
				g_pending.valid = false;
				missed_resolve();
			}
			const bool replaced = on_update_history(cmd, *st, pi, cfg);
			if (!replaced && !g_pending.valid && g_engine != nullptr)
				g_engine->invalidate_history();
			return replaced;
		}
		if (pi.kind == pass_kind::tsr_resolve_candidate)
		{
			const bool was_pending = g_pending.valid;
			const bool replaced = on_resolve(cmd, *st, pi);
			if (was_pending && !g_pending.valid && !replaced && g_engine != nullptr)
				g_engine->invalidate_history();
			return replaced;
		}
		return false;
	}

	void on_init_pipeline(device *dev, pipeline_layout, uint32_t count, const pipeline_subobject *subobjects, pipeline p)
	{
		if (dev->get_api() != device_api::d3d12)
			return;
		for (uint32_t i = 0; i < count; ++i)
		{
			if (subobjects[i].type != pipeline_subobject_type::compute_shader || subobjects[i].data == nullptr)
				continue;
			const shader_desc &sd = *static_cast<const shader_desc *>(subobjects[i].data);
			const shader_info info = parse_dxil(sd.code, sd.code_size);
			pipeline_register(p, info);
			const pass_kind kind = classify(info);
			if (kind == pass_kind::tsr_update_history)
				status_update([](status &s) { s.tsr_found = true; });
			if (kind != pass_kind::other && kind != pass_kind::dilate_candidate)
				logf("found %s shader %016llx (%zu bytes)", pass_name(kind), static_cast<unsigned long long>(info.hash), sd.code_size);
		}
	}

	void on_destroy_pipeline(device *, pipeline p)
	{
		pipeline_unregister(p);
	}

	void on_init_swapchain(swapchain *sc, bool)
	{
		const resource bb = sc->get_current_back_buffer();
		if (bb.handle == 0)
			return;
		const resource_desc d = sc->get_device()->get_resource_desc(bb);
		g_backbuffer_w = d.texture.width;
		g_backbuffer_h = d.texture.height;
		logf("swap chain %ux%u", d.texture.width, d.texture.height);
	}

	void on_present(command_queue *queue, swapchain *, const rect *, const rect *, uint32_t, const rect *)
	{
		depth_end_frame();
		diag_on_present();
		diag_crowd_on_present();
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_engine != nullptr)
			g_engine->on_present(reinterpret_cast<ID3D12CommandQueue *>(queue->get_native()));
		status_update([](status &s) { ++s.frame; });
	}

	void on_init_device(device *dev)
	{
		if (dev->get_api() != device_api::d3d12)
			return;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_device = dev;
			logf("D3D12 device created");
		}
		diag_log_setup(reinterpret_cast<ID3D12Device *>(dev->get_native()));
	}

	void on_destroy_device(device *dev)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (dev != g_device)
			return;
		g_engine.reset();   // releases NGX before the device goes away
		g_pending = {};
		g_unconsumed = 0;
		g_two_pass_disabled = false;
		g_want_velocity = false;
		g_input_w = 0; g_input_h = 0;
		g_device = nullptr;
		logf("D3D12 device destroyed");
	}
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
	switch (reason)
	{
	case DLL_PROCESS_ATTACH:
		if (!reshade::register_addon(module))
			return FALSE;
		set_module(module);
		log_open(module_dir());
		logf("Aincrad DLSS " ADLSS_VERSION " loaded");
#ifdef ADLSS_LIVE_SWITCH
		logf("live switching test build, not for release");   // release/make_release.sh looks for this text
#endif
		config_init(module_dir());

		register_tracking_events();
		reshade::register_event<reshade::addon_event::init_device>(on_init_device);
		reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
		reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
		reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
		reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
		reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
		reshade::register_event<reshade::addon_event::present>(on_present);
		framegen_register();
		hud_register();
		register_overlay();
		break;
	case DLL_PROCESS_DETACH:
		unregister_overlay();
		hud_unregister();
		framegen_unregister();
		unregister_tracking_events();
		reshade::unregister_addon(module);
		log_close();
		break;
	}
	return TRUE;
}
