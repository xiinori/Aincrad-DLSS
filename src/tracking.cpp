#include "tracking.hpp"
#include <memory>
#include <algorithm>
#include <cstring>
#include <intrin.h>

namespace adlss
{
	// ==== pipelines =============================================================================
	static std::shared_mutex s_pipe_mutex;
	static std::unordered_map<uint64_t, pipeline_info> s_pipes;

	void pipeline_register(pipeline p, const shader_info &info)
	{
		pipeline_info pi;
		pi.kind = classify(info);
		pi.hash = info.hash;
		if (pi.kind == pass_kind::other)
			return;   // only TSR pipelines are tracked
		if (pi.kind == pass_kind::dilate_candidate)
		{
			texture_registers(info, pi.srvs, pi.uavs);
			pi.candidate = std::make_shared<candidate_state>();
		}

		std::unique_lock<std::shared_mutex> lock(s_pipe_mutex);
		s_pipes[p.handle] = std::move(pi);
	}

	void pipeline_unregister(pipeline p)
	{
		std::unique_lock<std::shared_mutex> lock(s_pipe_mutex);
		s_pipes.erase(p.handle);
	}

	bool pipeline_lookup(pipeline p, pipeline_info &out)
	{
		std::shared_lock<std::shared_mutex> lock(s_pipe_mutex);
		const auto it = s_pipes.find(p.handle);
		if (it == s_pipes.end())
			return false;
		out = it->second;
		return true;
	}

	// ==== root signatures =======================================================================
	static std::shared_mutex s_layout_mutex;
	static std::unordered_map<uint64_t, layout_ptr> s_layouts;

	static bool visible_to_compute(shader_stage v)
	{
		return (static_cast<uint32_t>(v) & static_cast<uint32_t>(shader_stage::compute)) != 0;
	}

	void layout_register(pipeline_layout layout, uint32_t count, const pipeline_layout_param *params)
	{
		std::vector<layout_param> out(count);
		for (uint32_t i = 0; i < count; ++i)
		{
			const pipeline_layout_param &p = params[i];
			layout_param &o = out[i];
			o.type = p.type;
			switch (p.type)
			{
			case pipeline_layout_param_type::descriptor_table:
			case pipeline_layout_param_type::push_descriptors_with_ranges:
				for (uint32_t r = 0; r < p.descriptor_table.count; ++r)
				{
					const descriptor_range &dr = p.descriptor_table.ranges[r];
					o.ranges.push_back({ dr.binding, dr.dx_register_index, dr.dx_register_space, dr.count, dr.type });
					o.compute_visible = visible_to_compute(dr.visibility);
				}
				break;
			case pipeline_layout_param_type::descriptor_table_with_flags:
			case pipeline_layout_param_type::push_descriptors_with_ranges_and_flags:
				for (uint32_t r = 0; r < p.descriptor_table_with_flags.count; ++r)
				{
					const descriptor_range_with_flags &dr = p.descriptor_table_with_flags.ranges[r];
					o.ranges.push_back({ dr.binding, dr.dx_register_index, dr.dx_register_space, dr.count, dr.type });
					o.compute_visible = visible_to_compute(dr.visibility);
				}
				break;
			case pipeline_layout_param_type::push_descriptors:
				o.reg = p.push_descriptors.dx_register_index;
				o.space = p.push_descriptors.dx_register_space;
				o.root_type = p.push_descriptors.type;
				o.compute_visible = visible_to_compute(p.push_descriptors.visibility);
				break;
			case pipeline_layout_param_type::push_constants:
				o.reg = p.push_constants.dx_register_index;
				o.space = p.push_constants.dx_register_space;
				o.constant_count = p.push_constants.count;
				o.compute_visible = visible_to_compute(p.push_constants.visibility);
				break;
			default:
				break;
			}

			// Root signature 1.1 (what UE uses) reports root CBV/SRV/UAV parameters as
			// "push descriptors with one range and flags", not as plain push descriptors.
			// Without this, root constant buffers were never matched (v0.1 bug: DLSS never ran).
			if ((p.type == pipeline_layout_param_type::push_descriptors_with_ranges || p.type == pipeline_layout_param_type::push_descriptors_with_ranges_and_flags) &&
				o.ranges.size() == 1 && o.ranges[0].type != descriptor_type::sampler)
			{
				o.type = pipeline_layout_param_type::push_descriptors;
				o.reg = o.ranges[0].reg;
				o.space = o.ranges[0].space;
				o.root_type = o.ranges[0].type;
				o.ranges.clear();
			}
		}

		std::unique_lock<std::shared_mutex> lock(s_layout_mutex);
		s_layouts[layout.handle] = std::make_shared<const std::vector<layout_param>>(std::move(out));
	}

	void layout_unregister(pipeline_layout layout)
	{
		std::unique_lock<std::shared_mutex> lock(s_layout_mutex);
		s_layouts.erase(layout.handle);
	}

	layout_ptr layout_lookup(pipeline_layout layout)
	{
		std::shared_lock<std::shared_mutex> lock(s_layout_mutex);
		const auto it = s_layouts.find(layout.handle);
		return it == s_layouts.end() ? nullptr : it->second;
	}

	// ==== descriptors ===========================================================================
	// One flat array per CBV/SRV/UAV descriptor heap, sized to the heap when first seen, so slots never
	// move and writers on different threads only ever touch their own slots.
	struct heap_data
	{
		std::unique_ptr<descriptor_value[]> slots;
		uint32_t size = 0;
	};
	static std::shared_mutex s_heap_mutex;
	static std::unordered_map<uint64_t, std::unique_ptr<heap_data>> s_heaps;

	static heap_data *get_heap(descriptor_heap heap, bool create)
	{
		if (heap.handle == 0)
			return nullptr;
		// The game copies thousands of descriptors per frame, from several threads at once, between a few
		// heaps. Each thread remembers the last ones it used, so the shared lock is rarely needed.
		// (Entries of s_heaps are never removed, so these pointers stay valid.)
		struct recent { uint64_t handle; heap_data *data; };
		static thread_local recent t_recent[64] = {};
		recent &r = t_recent[(heap.handle * 0x9E3779B97F4A7C15ull) >> 58];
		if (r.handle == heap.handle)
			return r.data;
		{
			std::shared_lock<std::shared_mutex> lock(s_heap_mutex);
			const auto it = s_heaps.find(heap.handle);
			if (it != s_heaps.end())
			{
				r = { heap.handle, it->second.get() };
				return r.data;
			}
		}
		if (!create)
			return nullptr;

		// In D3D12 the descriptor_heap handle is the ID3D12DescriptorHeap pointer
		ID3D12DescriptorHeap *const native = reinterpret_cast<ID3D12DescriptorHeap *>(heap.handle);
		const D3D12_DESCRIPTOR_HEAP_DESC desc = native->GetDesc();
		if (desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
			return nullptr;

		auto data = std::make_unique<heap_data>();
		data->size = desc.NumDescriptors;
		data->slots.reset(new descriptor_value[desc.NumDescriptors]);

		std::unique_lock<std::shared_mutex> lock(s_heap_mutex);
		auto &slot = s_heaps[heap.handle];
		if (slot == nullptr)
			slot = std::move(data);
		return slot.get();
	}

	void descriptors_update(device *dev, uint32_t count, const descriptor_table_update *updates)
	{
		for (uint32_t i = 0; i < count; ++i)
		{
			const descriptor_table_update &u = updates[i];
			if (u.type == descriptor_type::sampler || u.type == descriptor_type::sampler_with_resource_view)
				continue;

			descriptor_heap heap = { 0 };
			uint32_t offset = 0;
			dev->get_descriptor_heap_offset(u.table, u.binding, u.array_offset, &heap, &offset);
			heap_data *const h = get_heap(heap, true);
			if (h == nullptr)
				continue;

			for (uint32_t k = 0; k < u.count && offset + k < h->size; ++k)
			{
				descriptor_value v;
				switch (u.type)
				{
				case descriptor_type::constant_buffer:
				case descriptor_type::shader_storage_buffer:
				{
					const buffer_range &br = static_cast<const buffer_range *>(u.descriptors)[k];
					v.a = br.buffer.handle;
					v.b = br.offset;
					break;
				}
				default:
					v.a = static_cast<const resource_view *>(u.descriptors)[k].handle;
					break;
				}
				h->slots[offset + k] = v;
			}
		}
	}

	void descriptors_copy(device *dev, uint32_t count, const descriptor_table_copy *copies)
	{
		for (uint32_t i = 0; i < count; ++i)
		{
			const descriptor_table_copy &c = copies[i];
			descriptor_heap src_heap = { 0 }, dst_heap = { 0 };
			uint32_t src_off = 0, dst_off = 0;
			dev->get_descriptor_heap_offset(c.source_table, c.source_binding, c.source_array_offset, &src_heap, &src_off);
			dev->get_descriptor_heap_offset(c.dest_table, c.dest_binding, c.dest_array_offset, &dst_heap, &dst_off);

			heap_data *const dst = get_heap(dst_heap, true);
			if (dst == nullptr)
				continue;
			heap_data *const src = get_heap(src_heap, true);

			if (dst_off >= dst->size)
				continue;
			const uint32_t n = std::min(c.count, dst->size - dst_off);
			const uint32_t known = src != nullptr && src_off < src->size ? std::min(n, src->size - src_off) : 0;
			descriptor_value *const to = dst->slots.get() + dst_off;
			if (known != 0)
				memmove(to, src->slots.get() + src_off, known * sizeof(descriptor_value));
			std::fill(to + known, to + n, descriptor_value());
		}
	}

	bool descriptors_read(device *dev, descriptor_table table, uint32_t offset, descriptor_value &out)
	{
		if (table.handle == 0)
			return false;
		descriptor_heap heap = { 0 };
		uint32_t base = 0;
		dev->get_descriptor_heap_offset(table, offset, 0, &heap, &base);
		heap_data *const h = get_heap(heap, false);
		if (h == nullptr || base >= h->size)
			return false;
		out = h->slots[base];
		return out.a != 0;
	}

	// ==== depth textures =========================================================================
	struct depth_candidate
	{
		std::atomic<uint64_t> res{ 0 };
		std::atomic<uint32_t> count{ 0 };
		uint32_t width = 0, height = 0;
		format fmt = format::unknown;
	};
	static constexpr size_t k_max_depth = 16;
	static depth_candidate s_depth[k_max_depth];
	static std::mutex s_depth_insert_mutex;
	static std::mutex s_depth_pick_mutex;
	struct depth_choice { uint64_t res; uint32_t w, h, count; format fmt; };
	static std::vector<depth_choice> s_depth_last_frame;

	void depth_on_bind(device *dev, resource_view dsv)
	{
		if (dsv.handle == 0)
			return;
		const resource res = dev->get_resource_from_view(dsv);
		if (res.handle == 0)
			return;

		for (depth_candidate &c : s_depth)
		{
			if (c.res.load(std::memory_order_relaxed) == res.handle)
			{
				c.count.fetch_add(1, std::memory_order_relaxed);
				return;
			}
		}

		const resource_desc rd = dev->get_resource_desc(res);
		if (rd.type != resource_type::texture_2d || rd.texture.samples != 1)
			return;

		std::lock_guard<std::mutex> lock(s_depth_insert_mutex);
		for (depth_candidate &c : s_depth)
		{
			const uint64_t cur = c.res.load();
			if (cur == res.handle)
			{
				c.count.fetch_add(1);
				return;
			}
			if (cur == 0)
			{
				c.width = rd.texture.width;
				c.height = rd.texture.height;
				c.fmt = rd.texture.format;
				c.count.store(1);
				c.res.store(res.handle);
				return;
			}
		}
	}

	void depth_end_frame()
	{
		std::vector<depth_choice> frame;
		{
			std::lock_guard<std::mutex> lock(s_depth_insert_mutex);
			for (depth_candidate &c : s_depth)
			{
				const uint64_t r = c.res.load();
				if (r == 0)
					continue;
				const uint32_t n = c.count.exchange(0);
				if (n != 0)
					frame.push_back({ r, c.width, c.height, n, c.fmt });
				else
					c.res.store(0);   // not bound for a whole frame: forget it (it may be freed)
			}
			// Compact so empty slots are at the end
			size_t w = 0;
			for (size_t i = 0; i < k_max_depth; ++i)
			{
				const uint64_t r = s_depth[i].res.load();
				if (r == 0) continue;
				if (w != i)
				{
					s_depth[w].width = s_depth[i].width; s_depth[w].height = s_depth[i].height; s_depth[w].fmt = s_depth[i].fmt;
					s_depth[w].count.store(s_depth[i].count.load());
					s_depth[w].res.store(r);
					s_depth[i].res.store(0);
					s_depth[i].count.store(0);
				}
				++w;
			}
		}
		std::lock_guard<std::mutex> lock(s_depth_pick_mutex);
		s_depth_last_frame = std::move(frame);
	}

	resource depth_pick(uint2 size, format &out_format)
	{
		std::lock_guard<std::mutex> lock(s_depth_pick_mutex);
		const depth_choice *best = nullptr;
		for (const depth_choice &c : s_depth_last_frame)
			if (c.w == size.x && c.h == size.y && (best == nullptr || c.count > best->count))
				best = &c;
		if (best == nullptr)
			return { 0 };
		out_format = best->fmt;
		return { best->res };
	}

	// The depth bound most so far in the frame being recorded. UE can alternate between two scene
	// depth textures from frame to frame (the previous one is kept for history), so last frame's
	// pick can be the previous frame's depth.
	resource depth_pick_current(uint2 size, format &out_format)
	{
		std::lock_guard<std::mutex> lock(s_depth_insert_mutex);
		const depth_candidate *best = nullptr;
		uint32_t best_count = 0;
		for (const depth_candidate &c : s_depth)
		{
			const uint64_t r = c.res.load();
			const uint32_t n = c.count.load();
			if (r != 0 && n > best_count && c.width == size.x && c.height == size.y)
			{
				best = &c;
				best_count = n;
			}
		}
		if (best == nullptr)
			return { 0 };
		out_format = best->fmt;
		return { best->res.load() };
	}

	format depth_srv_format(format f)
	{
		switch (f)
		{
		case format::r32_g8_typeless:
		case format::d32_float_s8_uint:
			return format::r32_float_x8_uint;
		case format::r24_g8_typeless:
		case format::d24_unorm_s8_uint:
			return format::r24_unorm_x8_uint;
		case format::r32_typeless:
		case format::d32_float:
			return format::r32_float;
		case format::r16_typeless:
		case format::d16_unorm:
			return format::r16_unorm;
		default:
			return format::unknown;
		}
	}

	// ==== register lookup =======================================================================
	bool find_view(device *dev, const cmd_state &st, descriptor_type want, uint32_t reg, resource_view &out_view)
	{
		if (st.params == nullptr)
			return false;
		const std::vector<layout_param> &params = *st.params;

		const bool want_srv = want == descriptor_type::shader_resource_view;
		for (size_t i = 0; i < params.size() && i < st.roots.size(); ++i)
		{
			const layout_param &p = params[i];
			if (!p.compute_visible || st.roots[i].kind != root_value::table)
				continue;
			for (const layout_range &r : p.ranges)
			{
				const bool srv = r.type == descriptor_type::shader_resource_view || r.type == descriptor_type::buffer_shader_resource_view;
				const bool uav = r.type == descriptor_type::unordered_access_view || r.type == descriptor_type::buffer_unordered_access_view;
				if ((want_srv && !srv) || (!want_srv && !uav) || r.space != 0)
					continue;
				if (reg < r.reg || (r.count != UINT32_MAX && reg >= r.reg + r.count))
					continue;

				descriptor_value v;
				if (!descriptors_read(dev, descriptor_table{ st.roots[i].value }, r.table_offset + (reg - r.reg), v))
					return false;
				out_view = { v.a };
				return true;
			}
		}
		return false;
	}

	bool find_cbv(device *dev, const cmd_state &st, uint32_t reg, buffer_range &out)
	{
		if (st.params == nullptr)
			return false;
		const std::vector<layout_param> &params = *st.params;

		for (size_t i = 0; i < params.size() && i < st.roots.size(); ++i)
		{
			const layout_param &p = params[i];
			if (!p.compute_visible)
				continue;
			const root_value &rv = st.roots[i];

			if (p.type == pipeline_layout_param_type::push_descriptors && p.root_type == descriptor_type::constant_buffer &&
				p.reg == reg && p.space == 0 && rv.kind == root_value::cbv && rv.buffer != 0)
			{
				out = { resource{ rv.buffer }, rv.offset, UINT64_MAX };
				return true;
			}
			if (rv.kind == root_value::table)
			{
				for (const layout_range &r : p.ranges)
				{
					if (r.type != descriptor_type::constant_buffer || r.space != 0 || reg < r.reg || (r.count != UINT32_MAX && reg >= r.reg + r.count))
						continue;
					descriptor_value v;
					if (!descriptors_read(dev, descriptor_table{ rv.value }, r.table_offset + (reg - r.reg), v))
						return false;
					out = { resource{ v.a }, v.b, UINT64_MAX };
					return true;
				}
			}
		}
		return false;
	}

	std::string describe_state(device *dev, const cmd_state &st)
	{
		std::string s;
		char buf[256];
		snprintf(buf, sizeof(buf), "layout %016llx (%s), pso %016llx, %zu root args set:",
			static_cast<unsigned long long>(st.layout.handle), st.params ? "known" : "UNKNOWN",
			static_cast<unsigned long long>(st.pso.handle), st.roots.size());
		s += buf;
		static const char *kinds[] = { "unset", "table", "root-cbv", "root-srv", "root-uav", "constants" };
		const size_t n = std::max(st.params ? st.params->size() : 0, st.roots.size());
		for (size_t i = 0; i < n; ++i)
		{
			std::string ps = "?";
			if (st.params && i < st.params->size())
			{
				const layout_param &p = (*st.params)[i];
				switch (p.type)
				{
				case pipeline_layout_param_type::push_descriptors:
					snprintf(buf, sizeof(buf), "root %s r%u space%u%s", p.root_type == descriptor_type::constant_buffer ? "CBV" : "SRV/UAV", p.reg, p.space, p.compute_visible ? "" : " (not compute)");
					ps = buf;
					break;
				case pipeline_layout_param_type::push_constants:
					snprintf(buf, sizeof(buf), "constants b%u x%u", p.reg, p.constant_count);
					ps = buf;
					break;
				default:
					ps = "table{";
					for (const layout_range &r : p.ranges)
					{
						const char c = r.type == descriptor_type::constant_buffer ? 'b' : (r.type == descriptor_type::shader_resource_view || r.type == descriptor_type::buffer_shader_resource_view) ? 't' :
							(r.type == descriptor_type::unordered_access_view || r.type == descriptor_type::buffer_unordered_access_view) ? 'u' : 's';
						snprintf(buf, sizeof(buf), " %c%u+%u@%u", c, r.reg, r.count, r.table_offset);
						ps += buf;
					}
					ps += " }";
					if (!p.compute_visible) ps += " (not compute)";
					break;
				}
			}
			const root_value *rv = i < st.roots.size() ? &st.roots[i] : nullptr;
			snprintf(buf, sizeof(buf), "\n    [%zu] %s = %s %016llx", i, ps.c_str(), rv ? kinds[rv->kind] : "unset", rv ? static_cast<unsigned long long>(rv->value) : 0ull);
			s += buf;
			if (rv && rv->kind == root_value::cbv)
			{
				snprintf(buf, sizeof(buf), " (buffer %016llx + %llu)", static_cast<unsigned long long>(rv->buffer), static_cast<unsigned long long>(rv->offset));
				s += buf;
			}
			if (rv && rv->kind == root_value::table)
			{
				descriptor_value v;
				const bool ok = descriptors_read(dev, descriptor_table{ rv->value }, 0, v);
				snprintf(buf, sizeof(buf), " (slot 0 %s)", ok ? "tracked" : "NOT tracked");
				s += buf;
			}
		}
		return s;
	}

	// ==== events ================================================================================
	static void on_init_command_list(command_list *cmd) { cmd->create_private_data<cmd_state>(); }
	static void on_destroy_command_list(command_list *cmd) { cmd->destroy_private_data<cmd_state>(); }
	static void on_reset_command_list(command_list *cmd)
	{
		if (cmd_state *st = cmd->get_private_data<cmd_state>())
			st->clear();
	}

	static void on_bind_pipeline(command_list *cmd, pipeline_stage stages, pipeline p)
	{
		if ((static_cast<uint32_t>(stages) & static_cast<uint32_t>(pipeline_stage::compute_shader)) == 0)
			return;
		if (cmd_state *st = cmd->get_private_data<cmd_state>())
			st->pso = p;
	}

	static bool is_compute(shader_stage stages)
	{
		return (static_cast<uint32_t>(stages) & static_cast<uint32_t>(shader_stage::compute)) != 0;
	}

	static root_value &root_slot(cmd_state &st, uint32_t index)
	{
		if (st.roots.size() <= index)
			st.roots.resize(index + 1);
		return st.roots[index];
	}

	static void on_bind_descriptor_tables(command_list *cmd, shader_stage stages, pipeline_layout layout, uint32_t first, uint32_t count, const descriptor_table *tables, uint32_t, const uint32_t *)
	{
		if (!is_compute(stages))
			return;
		cmd_state *st = cmd->get_private_data<cmd_state>();
		if (st == nullptr)
			return;

		if (count == 0)
		{
			// SetComputeRootSignature: all root arguments are reset
			st->set_layout(layout);
			st->roots.clear();
			return;
		}
		st->set_layout(layout);
		for (uint32_t i = 0; i < count; ++i)
		{
			root_value &rv = root_slot(*st, first + i);
			rv.kind = root_value::table;
			rv.value = tables[i].handle;   // raw D3D12_GPU_DESCRIPTOR_HANDLE from the game
		}
	}

	static void on_push_descriptors(command_list *cmd, shader_stage stages, pipeline_layout layout, uint32_t param, const descriptor_table_update &update)
	{
		if (!is_compute(stages) || update.count == 0)
			return;
		cmd_state *st = cmd->get_private_data<cmd_state>();
		if (st == nullptr)
			return;
		st->set_layout(layout);
		root_value &rv = root_slot(*st, param);
		switch (update.type)
		{
		case descriptor_type::constant_buffer:
		{
			const buffer_range &br = *static_cast<const buffer_range *>(update.descriptors);
			rv.kind = root_value::cbv;
			rv.buffer = br.buffer.handle;
			rv.offset = br.offset;
			rv.value = reinterpret_cast<ID3D12Resource *>(br.buffer.handle)->GetGPUVirtualAddress() + br.offset;
			break;
		}
		case descriptor_type::buffer_shader_resource_view:
		case descriptor_type::acceleration_structure:
			rv.kind = root_value::srv_va;
			rv.value = *static_cast<const uint64_t *>(update.descriptors);
			break;
		case descriptor_type::buffer_unordered_access_view:
			rv.kind = root_value::uav_va;
			rv.value = *static_cast<const uint64_t *>(update.descriptors);
			break;
		default:
			break;
		}
	}

	static void on_push_constants(command_list *cmd, shader_stage stages, pipeline_layout layout, uint32_t param, uint32_t first, uint32_t count, const void *values)
	{
		if (!is_compute(stages))
			return;
		cmd_state *st = cmd->get_private_data<cmd_state>();
		if (st == nullptr)
			return;
		st->set_layout(layout);
		root_value &rv = root_slot(*st, param);
		rv.kind = root_value::root_constants;
		if (rv.constants.size() < first + count)
			rv.constants.resize(first + count);
		memcpy(rv.constants.data() + first, values, count * sizeof(uint32_t));
	}

	static bool on_update_descriptor_tables(device *dev, uint32_t count, const descriptor_table_update *updates)
	{
		descriptors_update(dev, count, updates);
		return false;
	}
	static bool on_copy_descriptor_tables(device *dev, uint32_t count, const descriptor_table_copy *copies)
	{
		descriptors_copy(dev, count, copies);
		return false;
	}
	static void on_init_pipeline_layout(device *, uint32_t count, const pipeline_layout_param *params, pipeline_layout layout)
	{
		layout_register(layout, count, params);
	}
	static void on_destroy_pipeline_layout(device *, pipeline_layout layout)
	{
		layout_unregister(layout);
	}
	static void on_bind_render_targets_and_depth_stencil(command_list *cmd, uint32_t, const resource_view *, resource_view dsv)
	{
		if (dsv.handle != 0)
			depth_on_bind(cmd->get_device(), dsv);
	}

	void register_tracking_events()
	{
		reshade::register_event<reshade::addon_event::init_command_list>(on_init_command_list);
		reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
		reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
		reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
		reshade::register_event<reshade::addon_event::bind_descriptor_tables>(on_bind_descriptor_tables);
		reshade::register_event<reshade::addon_event::push_descriptors>(on_push_descriptors);
		reshade::register_event<reshade::addon_event::push_constants>(on_push_constants);
		reshade::register_event<reshade::addon_event::update_descriptor_tables>(on_update_descriptor_tables);
		reshade::register_event<reshade::addon_event::copy_descriptor_tables>(on_copy_descriptor_tables);
		reshade::register_event<reshade::addon_event::init_pipeline_layout>(on_init_pipeline_layout);
		reshade::register_event<reshade::addon_event::destroy_pipeline_layout>(on_destroy_pipeline_layout);
		reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets_and_depth_stencil);
	}

	void unregister_tracking_events()
	{
		reshade::unregister_event<reshade::addon_event::init_command_list>(on_init_command_list);
		reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
		reshade::unregister_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
		reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
		reshade::unregister_event<reshade::addon_event::bind_descriptor_tables>(on_bind_descriptor_tables);
		reshade::unregister_event<reshade::addon_event::push_descriptors>(on_push_descriptors);
		reshade::unregister_event<reshade::addon_event::push_constants>(on_push_constants);
		reshade::unregister_event<reshade::addon_event::update_descriptor_tables>(on_update_descriptor_tables);
		reshade::unregister_event<reshade::addon_event::copy_descriptor_tables>(on_copy_descriptor_tables);
		reshade::unregister_event<reshade::addon_event::init_pipeline_layout>(on_init_pipeline_layout);
		reshade::unregister_event<reshade::addon_event::destroy_pipeline_layout>(on_destroy_pipeline_layout);
		reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets_and_depth_stencil);
	}
}
