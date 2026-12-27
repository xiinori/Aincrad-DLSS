// Tracks what the game binds so that, at a TSR dispatch, we can find the textures behind each
// shader register, read its constants, and put every bit of compute state back afterwards.
#pragma once
#include "common.hpp"
#include "dxil.hpp"
#include <memory>

namespace adlss
{
	// ---- pipelines ---------------------------------------------------------------------------
	// What earlier dispatches showed about a DilateVelocity candidate
	struct candidate_state
	{
		std::atomic<uint32_t> misses{ 0 };
		std::atomic<bool> matched{ false }, described{ false };
	};
	struct pipeline_info
	{
		pass_kind kind = pass_kind::other;
		uint64_t hash = 0;
		uint32_t srvs = 0, uavs = 0;                  // the candidate's texture registers
		std::shared_ptr<candidate_state> candidate;   // only for dilate_candidate
	};
	void pipeline_register(pipeline p, const shader_info &info);
	void pipeline_unregister(pipeline p);
	bool pipeline_lookup(pipeline p, pipeline_info &out);

	// ---- root signatures ---------------------------------------------------------------------
	struct layout_range { uint32_t table_offset, reg, space, count; descriptor_type type; };
	struct layout_param
	{
		pipeline_layout_param_type type = pipeline_layout_param_type::push_constants;
		std::vector<layout_range> ranges;   // descriptor tables
		uint32_t reg = 0, space = 0;         // root descriptor / root constants
		descriptor_type root_type = descriptor_type::constant_buffer;
		uint32_t constant_count = 0;
		bool compute_visible = true;
	};
	void layout_register(pipeline_layout layout, uint32_t count, const pipeline_layout_param *params);
	void layout_unregister(pipeline_layout layout);
	using layout_ptr = std::shared_ptr<const std::vector<layout_param>>;
	layout_ptr layout_lookup(pipeline_layout layout);

	// ---- descriptors -------------------------------------------------------------------------
	// Value stored per descriptor slot: a resource view handle, or for CBVs the buffer + offset.
	struct descriptor_value { uint64_t a = 0; uint64_t b = 0; };
	void descriptors_update(device *dev, uint32_t count, const descriptor_table_update *updates);
	void descriptors_copy(device *dev, uint32_t count, const descriptor_table_copy *copies);
	bool descriptors_read(device *dev, descriptor_table table, uint32_t offset, descriptor_value &out);

	// ---- depth textures ----------------------------------------------------------------------
	// Counts how often each depth-stencil texture is bound as a render target per frame. The scene
	// depth buffer is bound by far the most (base pass, decals, translucency, ...), which tells it
	// apart from custom depth and shadow maps.
	void depth_on_bind(device *dev, resource_view dsv);
	void depth_end_frame();
	// Most bound depth texture of the last frame with exactly this size, or {0}.
	resource depth_pick(uint2 size, format &out_format);
	resource depth_pick_current(uint2 size, format &out_format);
	// SRV format for reading the depth plane of a typeless depth texture.
	format depth_srv_format(format resource_format);

	// ---- per command list compute state -----------------------------------------------------
	struct root_value
	{
		enum kind_t : uint8_t { none, table, cbv, srv_va, uav_va, root_constants } kind = none;
		uint64_t value = 0;            // GPU descriptor handle or GPU virtual address
		uint64_t buffer = 0;           // resolved buffer for CBVs
		uint64_t offset = 0;
		std::vector<uint32_t> constants;
	};

	struct __declspec(uuid("5b8a37f0-3f6e-4c2b-9f11-2a7d6e1c9b44")) cmd_state
	{
		pipeline pso = { 0 };
		pipeline_layout layout = { 0 };
		std::vector<root_value> roots;

		layout_ptr params;   // cached description of `layout`

		void set_layout(pipeline_layout l) { if (l != layout || params == nullptr) { layout = l; params = layout_lookup(l); } }
		void clear() { pso = { 0 }; layout = { 0 }; params.reset(); roots.clear(); }
	};

	void register_tracking_events();
	void unregister_tracking_events();

	// Resolves shader register t/u/b<reg> (space 0) of the currently bound compute layout.
	bool find_view(device *dev, const cmd_state &st, descriptor_type want, uint32_t reg, resource_view &out_view);
	bool find_cbv(device *dev, const cmd_state &st, uint32_t reg, buffer_range &out);
	// Human-readable dump of the bound compute layout and root arguments, for the log.
	std::string describe_state(device *dev, const cmd_state &st);

}
