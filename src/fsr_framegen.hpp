// AMD FSR Frame Generation (2x) through AMD's signed FSR SDK DLLs. AMD's proxy swap chain stands in for the
// game's own: on each Present it generates the in-between frame, shows it, then shows the game's frame.
// AMD's API picks the version: machine learning frame generation on Radeon RX 9000, FSR 3.1 on other cards.
// Everything here is called on the game's render thread, around swap chain creation and Present.
#pragma once
#include "common.hpp"
#include <dxgi1_6.h>
#include <memory>

namespace adlss
{
	// One frame's inputs. Depth, motion: NON_PIXEL_SHADER_RESOURCE, viewport starting at (0,0).
	// HUD-less image (optional): all shader resource, the back buffer's size and format.
	struct fsr_fg_frame
	{
		ID3D12Resource *depth = nullptr, *motion = nullptr, *hudless = nullptr;
		uint2 render, output;                 // output: the scene's size on screen (centred when smaller)
		float2 jitter;                        // render pixels
		float2 mv_scale;                      // motion * this = previous minus current, in render pixels
		float near_plane = 10.0f;             // Unreal units (cm)
		float fov_y = 1.0f;                   // radians
		float position[3] = {}, up[3] = {}, right[3] = {}, forward[3] = {};
		bool reset = false;
	};

	class fsr_framegen
	{
	public:
		fsr_framegen();
		~fsr_framegen();

		// False (with `error`) if AMD's DLLs aren't there or can't be loaded.
		static bool available(const std::wstring &dir, std::string &error);

		// Creates the game's swap chain as AMD's proxy. On failure the game's normal swap chain has to be created instead.
		HRESULT create_swapchain(IDXGIFactory *factory, ID3D12CommandQueue *queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen, IDXGISwapChain4 **out);
		HRESULT create_swapchain(IDXGIFactory *factory, ID3D12CommandQueue *queue, const DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain4 **out);

		// Right before the proxy's Present. `frame` null: this frame can't be generated from, or frame generation
		// is off. Returns whether an in-between frame will be generated.
		bool before_present(const fsr_fg_frame *frame, bool hdr, bool debug);

		// The back buffers are about to be resized: drops everything that refers to them.
		void release_context();
		// The game is about to let go of the swap chain.
		void release_swapchain();

		bool gave_up() const { return _gave_up; }
		const std::string &version() const { return _version; }
		const std::string &problem() const { return _problem; }

		// For the offline test: called after the generated frame has been recorded (it's in UNORDERED_ACCESS)
		void (*on_generated)(ID3D12GraphicsCommandList *cl, ID3D12Resource *generated) = nullptr;

	private:
		struct context;
		struct recorder;
		HRESULT created(uint32_t r, IDXGISwapChain4 *sc, ID3D12CommandQueue *queue, IDXGISwapChain4 **out);
		bool ensure_context(bool hdr, bool debug);
		bool configure(bool enabled, const fsr_fg_frame *frame);
		bool prepare(const fsr_fg_frame &frame, bool reset);
		void fail(const std::string &why);

		void *_sc_context = nullptr;          // ffxContext
		IDXGISwapChain4 *_swapchain = nullptr;  // not a reference: the game and _sc_context hold those
		ID3D12CommandQueue *_queue = nullptr;
		ID3D12Device *_device = nullptr;
		std::unique_ptr<context> _context;
		std::unique_ptr<recorder> _recorder;
		uint64_t _frame_id = 0;
		LARGE_INTEGER _last_present = {};
		float _frame_ms = 16.6f;
		bool _enabled = false;
		uint32_t _failures = 0;
		bool _gave_up = false;
		std::string _version, _problem;
	};
}
