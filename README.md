# Aincrad DLSS

A ReShade add-on that replaces Unreal Engine 5.3's TSR upscaler in *Echoes of Aincrad* with NVIDIA DLSS Super Resolution or AMD FSR, plus a small UE4SS script that sets the render scale.

## What's in here

| Path | What it is |
|---|---|
| `src/` | The add-on (C++17, D3D12, ReShade add-on API 20 = ReShade 6.8) |
| `shaders/` | Input preparation, output finalisation and raw velocity copying. The prep header is generated in `build/generated`; the other two are embedded as `src/shader_*.h`. |
| `ue4ss/AincradDLSS/` | UE4SS Lua mod: applies `render_scale` as `r.ScreenPercentage` (the game's Engine.ini is read-only), and puts the game's own values back when the mod is off or a setting is left to the game (`render_scale=game`, the default) |
| `AincradDLSS.ini` | Settings, edited live while the game runs |
| `third_party/` | Headers: ReShade add-on API (BSD-3/MIT), Dear ImGui, NVIDIA Streamline and AMD FSR API (MIT). `get_dependencies.ps1` adds NVIDIA's DLSS SDK and the NVIDIA and AMD DLLs, which aren't in this repository |
| `get_dependencies.ps1` | Downloads those from NVIDIA and AMD and checks their SHA-256 |
| `release/` | Texts for the release archive and the script that makes it (`make_release.sh`, needs a Unix shell and 7-Zip) |
| `build.bat`, `install.bat`, `uninstall.bat` | Build with Visual Studio, copy into the game, remove |

## Build and install

1. Run `powershell -ExecutionPolicy Bypass -File get_dependencies.ps1` once (about 370 MB). By running it you accept NVIDIA's and AMD's licences for those files.
2. Run `build.bat` (needs Visual Studio with the "Desktop development with C++" workload and a Windows SDK containing `dxc.exe`). The build compiles `shaders/prep.hlsl` automatically; if the compiler is not found, set `DXC` to its full path. Output: `build\AincradDLSS.addon64`.
3. Make sure no other TSR replacement, such as AMDLSS, is in `Binaries\Win64`.
4. Run `install.bat "path\to\Echoes of Aincrad"` (without a path it uses Steam's default folder). It copies:
   - `AincradDLSS.addon64` and `AincradDLSS.ini` into `EchoesofAincrad\Binaries\Win64`
   - the UE4SS mod into `Win64\ue4ss\Mods\AincradDLSS`
   - Streamline and FSR into `Win64\streamline` and `Win64\fsr`
5. The game also needs ReShade **with add-on support**, UE4SS and, for DLSS, `nvngx_dlss.dll` in `Win64`: see `release/REQUIRED_DOWNLOADS.txt`.

In game, keep the anti-aliasing setting on TSR and Anti-Aliasing Level at 1, 2 or 3. The script forces `r.AntiAliasingMethod 4` anyway, but level 0 still turns TSR off, so the script also sets the level (`sg.AntiAliasingQuality`) to 3 once at launch. The console outranks the game's settings menu, so the level stays at 3 until the game is restarted, whatever the menu shows.

## How it works

1. **Find TSR.** Every compute pipeline the game creates is checked. The DXIL `PSV0` part lists each shader's resource bindings, and TSR's passes have unique sets:
   - UpdateHistory: `b0 b1 s3(space1000) t0-t9 u0-u2`, 32x1x1 threads
   - Resolve: `b0 t0 u0 u1`, only accepted when its `t0` is the texture UpdateHistory just wrote
2. **Track bindings.** Root signatures, descriptor tables, root CBVs and descriptor heap contents are mirrored (via ReShade events), so at a TSR dispatch we know which texture sits in `t0`, `t3`, `u0`, and where its constant buffer is.
3. **Read TSR's constants** (offsets from the shaders' own reflection): viewport, `InputJitter`, `ScreenVelocityToInputPixelVelocity`, `bCameraCut`, separate translucency rect, output rect.
4. **Depth.** The depth-stencil texture bound most often as a render target so far in the current frame, at the render size, is the scene depth (UE alternates two depth textures, so last frame's pick would be the previous frame's depth; that is only a fallback).
5. **Prep pass** (`prep.hlsl`) at render resolution: composite separate translucency over scene colour (`rgb * a + trans.rgb`, as TSR does), decode TSR's dilated velocity (`e = 4.008016*enc - 2.003992`, `v = e*|e|/2`), copy depth to R32F. With `raw_motion=1` it also writes undilated motion for the upscaler: the game's own velocity texture where the game wrote it, and depth reprojected with UE's `ClipToPrevClip` everywhere else. That texture is copied (`copy_velocity.hlsl`) just before TSR's DilateVelocity pass, because its memory may be reused before UpdateHistory. The pass is recognised by what it binds: a 16-bit unorm render target of TSR's input size as input and a two-channel 16-bit texture of the same size as output. If it isn't found, the dilated motion is used and the log lists the candidates. Frame generation always gets the dilated motion.
6. **DLSS** (NGX, flags HDR | MVLowRes | DepthInverted | AutoExposure), motion vector scale `-ScreenVelocityToInputPixelVelocity`.
7. **Finalize pass** (`finalize.hlsl`) writes the DLSS image into TSR's output and its half-size mip (bloom and eye adaptation read it).
8. **Replace TSR on success and restore** every bit of compute state (heaps, root signature, PSO, root arguments) so the engine's state cache stays correct.

Single-pass TSR (history at 100%) is replaced at UpdateHistory. Two-pass TSR (history above 100%, this game's default 200%) keeps the game's UpdateHistory pass and replaces only its resolve. This makes native TSR a valid fallback if the resolve is missed or upscaling fails, but costs more than the old two-pass shortcut. Keep `tsr_history_100=1` (the mod's default) for performance. Three missed or invalid resolves disable two-pass replacement until the mod is toggled off and on.

## Settings

Open the ReShade menu (Home key) and pick the **Aincrad DLSS** tab. It shows whether DLSS is actually running (green) or why the game's TSR is running instead, and has the settings (a few that only matter for troubleshooting, such as the jitter signs, are only in the ini). Changes are saved to AincradDLSS.ini at once.


See `AincradDLSS.ini`. It is re-read when saved, so you can alt-tab, edit and see the change. `enabled=0` hands control straight back to TSR, which is handy for A/B comparisons.

## DLSS or FSR

`upscaler=auto` (default) uses DLSS where NGX says it's available and FSR everywhere else. `src/fsr.cpp` loads AMD's signed loader from `Win64\fsr\` and lets AMD's API pick the version: FSR 4.1 on Radeon RX 6000/7000/9000 (or a newer one from the driver), FSR 3.1 on every other card. `fsr3` pins FSR 3.1. If the chosen upscaler can't start, the other one is used and the menu says why. Three consecutive DLSS create/evaluate failures also trigger FSR fallback, or native TSR if FSR is unavailable. Changing the upscaler, render scale, preset or auto exposure (or toggling the mod off and on) allows another runtime attempt. The upscaler resets temporal history after a failed evaluation or gap.

Differences from the DLSS path: FSR has no input offsets, so the prep pass writes viewport-sized textures starting at (0,0); it needs the near plane and field of view (read from UE's View uniform buffer) and the frame time; and FSR 3 gets a reactive mask made from the separate translucency (`fsr_reactive`). NVIDIA's libraries (NGX, Streamline) aren't started on non-NVIDIA cards. FSR frame generation is described below.

`test\build_test.bat` builds and runs an offline check of the FSR path: it upscales a jittered, panning test pattern and compares it with the full-resolution one, with the right and the flipped jitter and motion signs.

## Pre-exposure

Unreal multiplies its scene colour by a pre-exposure that follows eye adaptation. NVIDIA's DLSS guide (3.9.2) says it must be passed to DLSS every frame, and AMD's FSR takes it too; without it, earlier frames no longer match while the game's exposure changes. It's read from UE's View uniform buffer (`view_ub` in `src/framegen.hpp`). The two sizes near it were seen in the game, the offset itself follows from the order of UE's View parameters, so `read_pre_exposure` only accepts it when the view size and buffer size next to it and the inverse right after it check out. Otherwise 1 is used, as before v0.21, and the log says so with the values it saw. `pre_exposure=0` turns it off for comparing.

## GPU time

`src/gpu_timer.hpp` puts timestamps around our passes. The menu shows the upscaler's own cost and the cost of the mod's two passes around it, and the log has a `GPU time:` line now and then. Raw-motion agreement is sampled on one in sixteen frames during normal play; `debug_log=1` collects every frame. Sampling does not change the motion vectors given to the upscaler.

## Sharpness and mip bias

- **Sharpness** (`sharpness`, 0-100, 0 = off): DLSS no longer sharpens by itself (since DLSS 3.1), so the finalize pass applies contrast-adaptive sharpening in the style of AMD's RCAS on a 5-pixel cross, in a Reinhard-compressed range because the image is HDR scene colour. Live, no restart.
- **Texture mip bias** (`mip_bias`, default `auto`): Unreal's view mip bias is `max(log2(render fraction) + r.ViewTextureMipBias.Offset, r.ViewTextureMipBias.Min)` (defaults -0.3 and -2). `auto` sets Offset -1 and Min -3, which gives NVIDIA's DLSS recommendation `log2(render / output) - 1` at every render scale. A number (-2 to 1) sets Offset directly with Unreal's Min of -2. Negative = sharper textures, positive = softer.

## Distant townspeople

The game draws its town crowds (Unreal Mass) as full characters nearby and as separate static mesh parts further away. Those parts smear with any upscaler, TSR included. Two settings help; both are off by default and applied by the UE4SS script. Some faces still smear, near and far, and nothing the mod can reach changed that.

- **Detailed townspeople further away** (`crowd_detail`, `crowd_distance`): the game swaps at 30 m on High and 40 m on Ultra (`rod.me.RepresentationQuality`, where 0 is Ultra). At 40 m the script only asks for Ultra. For more, it asks the add-on through `AincradDLSS.crowd.txt` to write a longer distance into a quality set the game isn't using (`src/crowd_memory.hpp`), and switches to that set once `AincradDLSS.crowd_ok.txt` says it's done. The add-on compares everything it finds with the game's own values first, and leaves it alone if something looks different, for example after a game update.
- **Smoother arms and legs on distant townspeople** (`limb_motion`): from about 20 m on the game turns `bPerBoneMotionBlur` off for a townsperson's body, clothes and hair. The upscaler then only knows how the whole character moves. The script turns it back on and has the render data built anew. It needs a UE4SS with `LoopInGameThreadWithDelay`; without it the setting does nothing and UE4SS.log says so.

The script's timers use `LoopInGameThreadWithDelay` where UE4SS has it. `LoopAsync` with `ExecuteInGameThread` uses one Lua state from two threads, and in a test UE4SS then stopped running the scripts of all mods.

## Motion blur

The UE4SS script can override the game's motion blur through console variables (re-applied if the game sets them again, put back when switched to "game"): `off` (`r.MotionBlurQuality 0`) or `custom` (`r.MotionBlur.Amount` = `motion_blur_amount`/100; the game uses 0.5). Unreal has no switch for camera-only blur. (Film grain and chromatic aberration were checked: the game's post-process volumes don't use them.)

## Frame generation (DLSS-G)

Set **Frame generation** in the menu (Off, 2x, 3x, 4x, Dynamic). Streamline has to wrap the game's swap chain when the game creates it, so turning frame generation on needs a restart if it was off at launch; turning it off and changing the mode are live. It isn't loaded while frame generation is off, because its swap chain costs an extra copy and a queue sync per frame even then, and the HUD capture runs too (together 155 vs 171 FPS on an RTX 5080 at 3440x1440). `fg_keep_loaded=1` loads it anyway, so it can be turned on live. (Before v0.21 that was the default, as `fg_load_always`.) **Dynamic** (`src/steady.hpp`) averages the frame rate over seconds and changes the multiplier only when it stays too low, or clearly high enough for the next one down; `dynamic_steady=0` in the ini uses NVIDIA's own Dynamic, which picks again every frame. There is no frame generation preset/model setting in Streamline; the model comes from the DLSS-G DLL NVIDIA's driver supplies. It needs an RTX 40/50 card and Windows' Hardware-accelerated GPU scheduling (Settings > System > Display > Graphics). The add-on loads NVIDIA Streamline from `Win64\streamline\`, has the game's swap chain created through Streamline, turns on Reflex, and hands DLSS-G our depth copy, our motion vectors and UE's camera matrices (View uniform buffer) each frame. Frame generation pauses in menus and loading screens, where DLSS isn't running. **Keep the HUD out of generated frames** (`fg_hudless`, on by default, needs a restart): the game draws its whole UI (Slate) onto the screen in one last batch, so just before the first UI draw each frame the add-on copies the finished scene and gives it to DLSS-G as the HUD-less image. DLSS-G then keeps the HUD from being warped with the scene. Streamline writes its own log to `Win64\streamline\sl.log`. See THIRD_PARTY_NOTICES.txt for credits.

### FSR Frame Generation

**Frame generation type** (`fg_method=auto|dlss|fsr`) picks the technology. Each one needs its own proxy swap chain in place of the game's, and a window can only have one. So it's read at launch, and after a change in the menu frame generation stays off until the game restarts. Automatic tries Streamline first and uses FSR when DLSS-G isn't available (AMD, Intel, GTX, RTX 20/30, or a missing `nvngx_dlssg.dll`). Either kind works with either upscaler.

`src/fsr_framegen.cpp` creates the swap chain through AMD's frame generation swap chain (`amd_fidelityfx_framegeneration_dx12.dll`). Just before each Present it configures AMD's frame generation, runs its prepare pass on a command list of our own (depth, motion, camera) and hands over the same HUD-less copy DLSS-G gets; AMD's swap chain then generates and paces the extra frame. Doing it all at Present keeps AMD's required call order and its frame numbers (which must go up by exactly 1) right even when Unreal records frames ahead. FSR does 2x only. There is no Reflex on this path, so the frame limit is the game's own cap alone. AMD's API picks the version: 4.0 (machine learning) on Radeon RX 9000 with Windows 11, 3.1 elsewhere.

`test\build_fg_test.bat` checks it without the game: it pans a test pattern in a small window and compares each generated frame with the true in-between image. `test\build_swap_test.bat` checks replacing the swap chain while presenting.

### Test build: switching the type live

`build.bat live` makes a build that switches between DLSS and FSR frame generation while the game runs, for comparing them without restarts. It isn't in releases: anyone who can run DLSS frame generation has little reason to swap, and it costs every NVIDIA user one screen copy per frame and about 60 MB at 3440x1440. It was tested in the game on an RTX 5080 (8 switches, 0.1 to 0.4 s each, no errors).

How it works, and what matters:

- The game gets a swap chain of our own (`src/swap_proxy.cpp`) and draws into buffers that never change. Each Present copies the finished one into the swap chain behind it, so that one can be replaced without the game or ReShade noticing.
- `switch_type_if_wanted` in `src/framegen.cpp` does the change, at the start of a Present: turn the old type off, wait for the GPU, release its swap chain completely (a window can have only one), create the new one, then put the colour space and HDR metadata back. If that fails, the old type comes back, or else a normal swap chain.
- `g_mutex` must not be held while swap chains go and come: Windows may send the game's window a message, and its thread takes that lock too.
- Streamline can start late (from FSR to DLSS), and stays loaded after switching away. Reflex is turned off while FSR runs.
- It isn't done in exclusive fullscreen, or for swap chains with a frame latency waitable object.
- Known: the DXGI factory gains one reference per switch to DLSS (seen in `sl.log`), harmless so far.
- `test\build_swap_test.bat` checks the replacing without the game (FSR and a normal swap chain, not DLSS).

## Smooth motion

The UE4SS script fixes judder that comes from the game itself, on by default:

- **Update your character every frame** (`character_full_tick`): the game ticks the player character at most 60 times a second and applies mouse look there, so above 60 FPS the camera turn skipped frames.
- **Turn off Unreal's mouse smoothing** (`mouse_smoothing_off`).
- With frame generation, the frame rate limit is applied through the game's own cap (`t.MaxFPS`), which the script puts back whenever the game resets it (it does on map loads). Unreal waits before it reads its clock, so movement stays even. Reflex keeps a backstop limit just above it.

With **Verbose log** on (at game start), F9 in game logs how one frame reaches the screen (every draw and copy onto the back buffer, as `hud:` lines), for checking the HUD-less capture.

## Troubleshooting

Everything is logged to `Win64\AincradDLSS.log`. It starts with a `setup:` block (`src/diag.cpp`): mod, ReShade and Windows versions, graphics card and driver, the NVIDIA, Streamline and FSR DLL versions, and UE4SS. A missing, misplaced, renamed or damaged `nvngx_dlss.dll` is named there. If NVIDIA refuses DLSS, the log has its error code and what it requires, and the menu gives the reason in one sentence. The UE4SS script writes `AincradDLSS.script.txt` when it starts; the add-on uses that to report whether the script runs and matches its version. `test\build_diag_test.bat` checks these messages without the game. With DLSS frame generation on, Streamline starts NVIDIA's NGX before the upscaler does, and NGX keeps the first list of DLL folders it gets. So `framegen.cpp` gives Streamline `Win64` as well as `Win64\streamline`; up to v0.21 it didn't, and DLSS upscaling failed with 0xBAD00004 (FeatureNotFound) on PCs where NVIDIA's driver has no DLSS copy of its own. If `nvngx_dlss.dll` is only in `Win64\streamline`, the upscaler looks there as well. `test\build_ngx_streamline_test.bat <path of nvngx_dlss.dll>` checks this without the game.

- `found TSR UpdateHistory shader ...` lines should appear while the game loads. If they don't, the game's TSR shaders changed.
- `depth NOT FOUND` in the UpdateHistory line: DLSS runs without depth (worse quality). Please include the log in a report.
- Shimmering that follows the jitter pattern: try `jitter_sign_x=-1` or `jitter_sign_y=-1`.
- Smearing or ghosting on movement: try `mv_encoding=linear` (unlikely to be needed).
- Doesn't work, or looks broken: set `enabled=0` and send the log.

## Regression tests

From the repository root, `sh test/run_portable_tests.sh` runs the C++17 dynamic multiplier, crowd memory and reliability checks, plus the frame cap Lua test if Lua (or TeX Lua) is installed. No game, SDK or GPU is required for these checks. On Windows, `test\build_raw_motion_test.bat warp` compiles the updated prep shader and checks its motion output both with and without diagnostics on D3D12 WARP. The existing hardware-dependent tests remain useful; see the handover for the current test build's validation steps.

## Licence

The mod's own code is under the MIT licence (`LICENSE`), by iinori and Claude (Anthropic's AI assistant). Part of the frame generation code is adapted from DoubleExposureDLSS, also MIT: see `THIRD_PARTY_NOTICES.txt`, which covers everything in `third_party/` too.

NVIDIA's DLSS SDK is not open source. It's under the NVIDIA RTX SDKs License and isn't part of this repository. A built `AincradDLSS.addon64` contains NVIDIA object code, so sharing one means following NVIDIA's terms as well (`release/LICENSE.txt`). Those terms also rule out putting this code under a licence like the GPL when it's combined with the SDK.

This is an unofficial mod. It isn't made, sponsored or endorsed by NVIDIA, AMD, Bandai Namco or the makers of Echoes of Aincrad.
