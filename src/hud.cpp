// Frame generation stage 2: the image without the HUD ("HUD-less colour").
// The game draws its whole UI (Slate) straight onto the back buffer in one last batch after the scene
// is finished: pipelines with a 6-element input layout and blending, rendering to the back buffer. Just
// before the first such draw each frame we copy the back buffer into our own texture; frame generation
// gets that copy as kBufferTypeHUDLessColor. With no UI draw in a frame, the copy is made at present.
// Diagnostic (Verbose log only): F9 logs every draw and copy that writes to the back buffer, or to any
// render target of its size, for one frame, with what each pipeline looks like.
#include "common.hpp"
#include "config.hpp"
#include "dxil.hpp"
#include "framegen.hpp"
#include <algorithm>
#include <cstring>
#include <shared_mutex>

namespace adlss
{
	namespace
	{
		struct __declspec(uuid("8c1f0b52-6a7e-4b1d-9c55-3e2f4a9d7b61")) hud_cmd
		{
			uint64_t rtv_res[8] = {};
			uint32_t rtv_count = 0;
			uint64_t pso = 0;
			uint64_t cmd_id = 0;
			bool slate = false;      // bound pipeline is a UI pipeline
			bool rt_bb = false;      // render target 0 is a back buffer
		};

		struct pipe_desc
		{
			uint64_t vs = 0, ps = 0;
			uint32_t ps_srvs = 0, inputs = 0, rt_count = 0;
			bool blend = false;
			format rt0 = format::unknown;
			bool slate = false;   // the game's UI: 6 vertex inputs, blending on
		};

		std::mutex g_mx;
		std::shared_mutex g_pipes_mx;
		std::unordered_map<uint64_t, pipe_desc> g_pipes;          // graphics pipelines
		std::atomic<uint64_t> g_bb_fast[4] = {};                   // back buffers, read on every bind
		std::vector<uint64_t> g_backbuffers;
		uint32_t g_bb_w = 0, g_bb_h = 0;
		std::atomic<int> g_state{ 0 };     // 0 idle, 1 armed (next frame), 2 recording
		std::atomic<uint32_t> g_lines{ 0 };
		std::atomic<uint64_t> g_next_cmd{ 1 };
		bool g_key_down = false;
		device *g_dev = nullptr;
		bool g_registered = false;
		bool g_capture = false;               // HUD-less copies on (frame generation + fg_hudless at launch)
		bool g_recorder = false;              // F9 recorder on (Verbose log at launch)
		resource g_hudless = {};              // our copy, same size and format as the back buffer
		std::atomic<bool> g_copied{ false };  // this frame's copy is recorded
		ID3D12Resource *g_ready = nullptr;    // the copy for the frame being presented
		std::atomic<uint64_t> g_copies_ui{ 0 }, g_copies_present{ 0 };
		command_queue *g_queue = nullptr;     // the queue that presents
		std::atomic<bool> g_fg_on{ false };   // frame generation selected in the settings

		uint64_t fnv(const void *p, size_t n)
		{
			uint64_t h = 1469598103934665603ull;
			for (size_t i = 0; i < n; ++i) { h ^= static_cast<const uint8_t *>(p)[i]; h *= 1099511628211ull; }
			return h;
		}

		void on_init_pipeline(device *, pipeline_layout, uint32_t count, const pipeline_subobject *so, pipeline p)
		{
			pipe_desc d;
			bool graphics = false;
			for (uint32_t i = 0; i < count; ++i)
			{
				if (so[i].data == nullptr)
					continue;
				switch (so[i].type)
				{
				case pipeline_subobject_type::vertex_shader:
				{
					graphics = true;
					if (!g_recorder)
						break;   // hashes and bindings are only for the F9 log
					const shader_desc &s = *static_cast<const shader_desc *>(so[i].data);
					d.vs = fnv(s.code, s.code_size);
					break;
				}
				case pipeline_subobject_type::pixel_shader:
				{
					graphics = true;
					if (!g_recorder)
						break;
					const shader_desc &s = *static_cast<const shader_desc *>(so[i].data);
					d.ps = fnv(s.code, s.code_size);
					const shader_info info = parse_dxil(s.code, s.code_size);
					for (const psv_binding &b : info.bindings)
						if (is_srv(b.type))
							d.ps_srvs += (b.upper >= b.lower && b.upper - b.lower < 64) ? b.upper - b.lower + 1 : 1;
					graphics = true;
					break;
				}
				case pipeline_subobject_type::input_layout:
					d.inputs = so[i].count;
					break;
				case pipeline_subobject_type::blend_state:
					d.blend = static_cast<const blend_desc *>(so[i].data)->blend_enable[0];
					break;
				case pipeline_subobject_type::render_target_formats:
					d.rt_count = so[i].count;
					if (so[i].count > 0)
						d.rt0 = static_cast<const format *>(so[i].data)[0];
					break;
				default:
					break;
				}
			}
			if (!graphics)
				return;
			d.slate = d.inputs == 6 && d.blend;
			std::unique_lock<std::shared_mutex> lock(g_pipes_mx);
			g_pipes[p.handle] = d;
		}

		void on_destroy_pipeline(device *, pipeline p)
		{
			std::unique_lock<std::shared_mutex> lock(g_pipes_mx);
			g_pipes.erase(p.handle);
		}

		void destroy_hudless()
		{
			if (g_hudless.handle != 0 && g_dev != nullptr)
			{
				g_dev->destroy_resource(g_hudless);
				g_hudless = {};
			}
			g_ready = nullptr;
			g_copied = false;
		}

		void on_init_swapchain(swapchain *sc, bool)
		{
			std::lock_guard<std::mutex> lock(g_mx);
			g_backbuffers.clear();
			g_dev = sc->get_device();
			for (uint32_t i = 0; i < sc->get_back_buffer_count(); ++i)
				g_backbuffers.push_back(sc->get_back_buffer(i).handle);
			for (uint32_t i = 0; i < 4; ++i)
				g_bb_fast[i] = i < g_backbuffers.size() ? g_backbuffers[i] : 0;
			if (g_backbuffers.empty())
				return;
			const resource_desc d = g_dev->get_resource_desc({ g_backbuffers[0] });
			g_bb_w = d.texture.width;
			g_bb_h = d.texture.height;
			if (!g_capture)
				return;
			destroy_hudless();
			resource_desc td(d.texture.width, d.texture.height, 1, 1, d.texture.format, 1, memory_heap::default_,
				resource_usage::copy_dest | resource_usage::shader_resource);
			if (!g_dev->create_resource(td, nullptr, resource_usage::shader_resource, &g_hudless))
			{
				g_hudless = {};
				logf("hud: couldn't create the HUD-less texture (%ux%u, format %d)", g_bb_w, g_bb_h, int(d.texture.format));
			}
			else
				logf("hud: HUD-less texture %ux%u (format %d) ready", g_bb_w, g_bb_h, int(d.texture.format));
		}

		void on_destroy_swapchain(swapchain *, bool)
		{
			std::lock_guard<std::mutex> lock(g_mx);
			if (g_hudless.handle != 0)
			{
				// Streamline or the GPU may still read the copy: let the queue finish first
				if (g_queue != nullptr)
					g_queue->wait_idle();
				destroy_hudless();
			}
			g_backbuffers.clear();
			for (auto &b : g_bb_fast)
				b = 0;
		}

		// Copies the back buffer (in state `bb_state`) into our HUD-less texture, recorded into `cmd`
		void record_copy(command_list *cmd, resource bb, resource_usage bb_state)
		{
			const resource res[2] = { bb, g_hudless };
			const resource_usage before[2] = { bb_state, resource_usage::shader_resource };
			const resource_usage during[2] = { resource_usage::copy_source, resource_usage::copy_dest };
			cmd->barrier(2, res, before, during);
			cmd->copy_resource(bb, g_hudless);
			cmd->barrier(2, res, during, before);
		}

		void on_init_cmd(command_list *cmd) { cmd->create_private_data<hud_cmd>(); }
		void on_destroy_cmd(command_list *cmd) { cmd->destroy_private_data<hud_cmd>(); }

		// What a resource is, for the log: "BB" (a back buffer), "full" (back-buffer size) or "other"
		const char *kind_of(uint64_t res, uint32_t *w = nullptr, uint32_t *h = nullptr, format *f = nullptr)
		{
			if (res == 0 || g_dev == nullptr)
				return "none";
			for (uint64_t b : g_backbuffers)
				if (b == res)
					return "BB";
			const resource_desc d = g_dev->get_resource_desc({ res });
			if (w) *w = d.texture.width;
			if (h) *h = d.texture.height;
			if (f) *f = d.texture.format;
			if (d.type == resource_type::texture_2d && d.texture.width == g_bb_w && d.texture.height == g_bb_h)
				return "full";
			return "other";
		}

		bool recording() { return g_state.load(std::memory_order_relaxed) == 2 && g_lines.load(std::memory_order_relaxed) < 600; }

		hud_cmd *state(command_list *cmd)
		{
			hud_cmd *s = cmd->get_private_data<hud_cmd>();
			if (s && s->cmd_id == 0)
				s->cmd_id = g_next_cmd++;
			return s;
		}

		void on_bind_rts(command_list *cmd, uint32_t count, const resource_view *rtvs, resource_view)
		{
			hud_cmd *s = cmd->get_private_data<hud_cmd>();
			if (s == nullptr)
				return;
			s->rtv_count = std::min<uint32_t>(count, 8);
			for (uint32_t i = 0; i < s->rtv_count; ++i)
				s->rtv_res[i] = rtvs[i].handle ? cmd->get_device()->get_resource_from_view(rtvs[i]).handle : 0;
			s->rt_bb = false;
			if (s->rtv_count > 0 && s->rtv_res[0] != 0)
				for (const auto &b : g_bb_fast)
					if (b.load(std::memory_order_relaxed) == s->rtv_res[0])
						s->rt_bb = true;
		}

		void on_bind_pipeline(command_list *cmd, pipeline_stage stages, pipeline p)
		{
			if ((static_cast<uint32_t>(stages) & static_cast<uint32_t>(pipeline_stage::pixel_shader)) == 0)
				return;
			hud_cmd *s = cmd->get_private_data<hud_cmd>();
			if (s == nullptr)
				return;
			s->pso = p.handle;
			s->slate = false;
			if (g_capture)
			{
				std::shared_lock<std::shared_mutex> lock(g_pipes_mx);
				auto it = g_pipes.find(p.handle);
				s->slate = it != g_pipes.end() && it->second.slate;
			}
		}

		// Before the first UI draw onto the screen this frame: copy the finished scene
		void maybe_copy(command_list *cmd)
		{
			if (!g_capture)
				return;
			hud_cmd *s = cmd->get_private_data<hud_cmd>();
			if (s == nullptr || !s->slate || !s->rt_bb || g_hudless.handle == 0 || !g_fg_on.load(std::memory_order_relaxed) ||
				g_copied.load(std::memory_order_relaxed))
				return;
			if (g_copied.exchange(true))
				return;
			record_copy(cmd, { s->rtv_res[0] }, resource_usage::render_target);
			++g_copies_ui;
		}

		void log_draw(command_list *cmd, const char *what, uint32_t a, uint32_t b)
		{
			hud_cmd *s = state(cmd);
			if (s == nullptr || s->rtv_count == 0)
				return;
			uint32_t w = 0, h = 0;
			format f = format::unknown;
			const char *k = kind_of(s->rtv_res[0], &w, &h, &f);
			if (std::strcmp(k, "other") == 0 || std::strcmp(k, "none") == 0)
				return;
			pipe_desc d;
			{
				std::shared_lock<std::shared_mutex> lock(g_pipes_mx);
				auto it = g_pipes.find(s->pso);
				if (it != g_pipes.end())
					d = it->second;
			}
			++g_lines;
			logf("hud: cmd %llu %s %u x%u -> %s rt %016llx (fmt %d, %u RTs) | vs %016llx ps %016llx srvs %u inputs %u blend %d",
				static_cast<unsigned long long>(s->cmd_id), what, a, b, k, static_cast<unsigned long long>(s->rtv_res[0]), int(f), s->rtv_count,
				static_cast<unsigned long long>(d.vs), static_cast<unsigned long long>(d.ps), d.ps_srvs, d.inputs, d.blend ? 1 : 0);
		}

		bool on_draw(command_list *cmd, uint32_t vertices, uint32_t instances, uint32_t, uint32_t)
		{
			maybe_copy(cmd);
			if (recording())
				log_draw(cmd, "draw", vertices, instances);
			return false;
		}

		bool on_draw_indexed(command_list *cmd, uint32_t indices, uint32_t instances, uint32_t, int32_t, uint32_t)
		{
			maybe_copy(cmd);
			if (recording())
				log_draw(cmd, "drawidx", indices, instances);
			return false;
		}

		bool on_copy_resource(command_list *cmd, resource src, resource dst)
		{
			if (recording())
			{
				const char *kd = kind_of(dst.handle);
				if (std::strcmp(kd, "BB") == 0 || std::strcmp(kd, "full") == 0)
				{
					hud_cmd *s = state(cmd);
					++g_lines;
					logf("hud: cmd %llu copy %s %016llx -> %s %016llx", static_cast<unsigned long long>(s ? s->cmd_id : 0),
						kind_of(src.handle), static_cast<unsigned long long>(src.handle), kd, static_cast<unsigned long long>(dst.handle));
				}
			}
			return false;
		}

		bool on_copy_region(command_list *cmd, resource src, uint32_t, const subresource_box *, resource dst, uint32_t, const subresource_box *, filter_mode)
		{
			return on_copy_resource(cmd, src, dst);
		}

		void on_execute(command_queue *, command_list *cmd)
		{
			if (!recording())
				return;
			if (hud_cmd *s = cmd->get_private_data<hud_cmd>())
				if (s->cmd_id != 0)
				{
					++g_lines;
					logf("hud: execute cmd %llu", static_cast<unsigned long long>(s->cmd_id));
				}
		}

		void on_reset_cmd(command_list *cmd)
		{
			if (hud_cmd *s = cmd->get_private_data<hud_cmd>())
			{
				s->rtv_count = 0;
				s->pso = 0;
				s->cmd_id = 0;
				s->slate = false;
				s->rt_bb = false;
			}
		}

		void on_present(command_queue *queue, swapchain *sc, const rect *, const rect *, uint32_t, const rect *)
		{
			if (g_capture)
			{
				g_queue = queue;
				g_fg_on = framegen_enabled();   // no copies while frame generation is off
				if (g_hudless.handle != 0 && g_fg_on && !g_copied.load())
				{
					// No UI drawn this frame: the screen as it is has no HUD
					const resource bb = sc->get_current_back_buffer();
					const resource_desc d = sc->get_device()->get_resource_desc(bb);
					if (bb.handle != 0 && d.texture.width == g_bb_w && d.texture.height == g_bb_h)
					{
						record_copy(queue->get_immediate_command_list(), bb, resource_usage::present);
						queue->flush_immediate_command_list();
						g_copied = true;
						++g_copies_present;
					}
				}
				g_ready = g_copied.exchange(false) && g_hudless.handle != 0 ? reinterpret_cast<ID3D12Resource *>(g_hudless.handle) : nullptr;
				static uint64_t frames = 0;
				if (++frames == 300 || frames == 30000)
					logf("hud: HUD-less copies so far: %llu before the UI, %llu at present (frames with no UI)",
						static_cast<unsigned long long>(g_copies_ui.load()), static_cast<unsigned long long>(g_copies_present.load()));
			}
			if (!g_recorder)
				return;
			const int st = g_state.load();
			if (st == 2)
			{
				g_state = 0;
				logf("hud: recording ends at present (%u lines)", g_lines.load());
			}
			else if (st == 1)
			{
				g_lines = 0;
				g_state = 2;
				logf("hud: recording one frame (back buffer %ux%u, %zu back buffers)", g_bb_w, g_bb_h, g_backbuffers.size());
			}
			if (!config_get().debug_log)
				return;
			const bool down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
			if (down && !g_key_down && g_state.load() == 0)
				g_state = 1;
			g_key_down = down;
		}
	}

	void hud_register()
	{
		const config c = config_get();
		// Per-draw callbacks cost a little on every draw call: only when something needs them
		g_capture = (c.frame_gen != 0 || c.fg_load_always) && c.fg_hudless;
		g_recorder = c.debug_log;
		if (!g_capture && !g_recorder)
			return;
		if (g_capture)
			logf("hud: HUD-less capture on (copy before the game's UI pass)");
		g_registered = true;
		reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
		reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
		reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
		reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
		reshade::register_event<reshade::addon_event::init_command_list>(on_init_cmd);
		reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_cmd);
		reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_cmd);
		reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_rts);
		reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
		reshade::register_event<reshade::addon_event::draw>(on_draw);
		reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
		if (g_recorder)
		{
			reshade::register_event<reshade::addon_event::copy_resource>(on_copy_resource);
			reshade::register_event<reshade::addon_event::copy_texture_region>(on_copy_region);
			reshade::register_event<reshade::addon_event::execute_command_list>(on_execute);
		}
		reshade::register_event<reshade::addon_event::present>(on_present);
	}

	void hud_unregister()
	{
		if (!g_registered)
			return;
		g_registered = false;
		reshade::unregister_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
		reshade::unregister_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
		reshade::unregister_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
		reshade::unregister_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
		reshade::unregister_event<reshade::addon_event::init_command_list>(on_init_cmd);
		reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_destroy_cmd);
		reshade::unregister_event<reshade::addon_event::reset_command_list>(on_reset_cmd);
		reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_rts);
		reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
		reshade::unregister_event<reshade::addon_event::draw>(on_draw);
		reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
		if (g_recorder)
		{
			reshade::unregister_event<reshade::addon_event::copy_resource>(on_copy_resource);
			reshade::unregister_event<reshade::addon_event::copy_texture_region>(on_copy_region);
			reshade::unregister_event<reshade::addon_event::execute_command_list>(on_execute);
		}
		reshade::unregister_event<reshade::addon_event::present>(on_present);
	}

	bool hud_capture_active() { return g_capture; }

	ID3D12Resource *hud_take_hudless() { return g_capture ? g_ready : nullptr; }
}
