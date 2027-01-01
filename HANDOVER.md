# 0.22.4 test 2 (Lua update for test 1)

The maintainer reported no stuttering with test 1. Dynamic FG resumed on 11 focus returns. DLSS, FSR 3.1.6, TSR and cap restoration worked in the supplied logs. The 3x to 2x switch at 13:17:10 coincided with a detected external 144 limit. Leave FG unchanged. The two longer settings checks (45 and 37 ms) coincided with crowd configuration changes. Their cause is unconfirmed.

Only replace ue4ss/Mods/AincradDLSS/Scripts/main.lua under Win64. Keep the test 1 binary and INI. UE4SS.log identifies test 2, the native log still says test 1. Normal limb updates stop between characters after roughly 3 ms or 48 changed meshes. Resume from a numeric index on a fresh actor list. Reordering can delay a character until the next sweep. No mesh references survive the pass. Skip empty undo scans. Time crowd object searches and limb restoration separately. Initial validation, fallback and nonempty undo are still synchronous.

Portable tests include a simulated limb timer. No in-game results yet for test 2. Compare the same busy town route for two minutes with limb_motion on and crowd distance at 120 m, then disable both and try a map change. Check distant movement, deferred work counts, worst pass time, search and restore timings in UE4SS.log. Revert to the previous script if movement updates lag. No native rebuild required.

# Handover — 0.22.4 test 1

## Starting point

Main at `3f58e209de72c1481e4988a2b1851aea4113c9ab`: 0.22.3, Claude's `claude/project-thread-s37b1k` merged. This is a separate Codex test branch for the maintainer's approved review recommendations. No changes to preset choice, jitter signs, camera math, reactive-mask calculation or output sharpening.

## Changes

- GPU diagnostics for raw motion: one in 16 raw-motion frames normally, every frame with verbose logging. The stats/reporting code uses 20 sampled frames per normal reporting interval (~320 rendered frames) and skips uninitialised readback slots. Raw motion output is independent of sampling. Avoid allocating/updating the raw-motion texture when unused.
- The prep shader is compiled from HLSL automatically during the normal Windows build and the raw-motion test (cs_6_0, dxc). The old checked-in prep header is removed to prevent stale bytecode. DXC can be specified by path. Other embedded shaders unchanged.
- Fixed FG mode limit respects the GPU's supported multiplier. SDK option calls only update the cached applied value on success, with retries and visible failure messages. Restore the game's original t.MaxFPS when FG is turned off or the mod is disabled; publish runtime cap via atomic replacement.
- DLSS runtime create/evaluate failures after 3 consecutive attempts lead to FSR/native TSR fallback. Explicit setting changes or a toggle permit another attempt. Reset temporal history on evaluation failure, a gap, or re-enable.
- Two-pass TSR keeps native UpdateHistory and replaces resolve only on success. This is a deliberate performance/safety trade-off for non-default history >100%; normal single-pass TSR at the default history 100 still omits TSR when replacement succeeds. Validate output/view rects and keep one settings snapshot across both passes.
- Portable policy tests and Lua t.MaxFPS mock regression test. The D3D12 raw motion test now runs both diagnostic modes, comparing output to the same CPU reference.

## Validation

Linux: `sh test/run_portable_tests.sh` passes steady multiplier, crowd memory, reliability and Lua frame cap tests. `texluac -p ue4ss/AincradDLSS/Scripts/main.lua` passes. Windows full build, DXC compile, D3D12 tests and in-game visual/performance checks have not been run in this environment. No measured FPS benefit claimed yet.

## Maintainer test sequence

1. Check out the Codex branch, run the normal `build.bat` (needs Windows SDK DXC; optional environment variable DXC). Confirm addon version 0.22.4 test 1 and script version 0.22.4. Run `test\\build_raw_motion_test.bat warp` if possible; both passes should succeed.
2. Install using the usual workflow, preserving the user's ini. Run 0.22.3 and test 1 in the same busy area, same resolution/render scale/preset, FG off at launch, debug_log=0, raw_motion=1. Compare base FPS and GPU time from AincradDLSS.log. Confirm raw motion stays active and no new ghosting, and raw agreement updates after several hundred frames.
3. Toggle raw_motion off/on, mod off/on, DLSS/FSR live, travel or alt-tab. Look for lingering ghost images, stale or frozen output, crashes, or unexpected upscaler fallback.
4. Frame gen on launch: try 2x/3x/4x and Dynamic, custom FPS cap, then Off. Test with an unsupported multiplier if possible. Inspect actual presented rate and t.MaxFPS restoration; ensure the game is not limited after disabling the mod's FG.
5. Optional safety regression: `tsr_history_100=0` in a two-pass scene, confirm comparison still works; expect higher GPU cost than 0.22.3. Return to default `tsr_history_100=1` afterward. Do not intentionally break the live GPU SDK to test fallback.
6. Send AincradDLSS.log and UE4SS.log with observations. Do not merge until the Windows build and in-game tests are confirmed.

## Next steps (not done)

GPU fence-based resource retirement/descriptor lifetime, more accurate matching of raw velocity/depth to frame, performance benchmark tooling, atomic INI saves and safe shared-dependency uninstall. Plan these after the test branch is validated.
