# xlup: NVIDIA Streamline Upscaling, Frame Generation, and Reflex Module

Self-contained C++20 module wrapping **NVIDIA Streamline 2.14.16** over D3D12 using Streamline's **Manual Hooking** path (`sl::PreferenceFlags::eUseManualHooking` + `eUseFrameBasedResourceTagging`):

- **DLSS Super Resolution (SR)**: upscales render-resolution HDR color to output resolution (including DLAA), with optimal render-size query and Halton(2, 3) subpixel jitter helpers.
- **DLSS Frame Generation (DLSS-G)**: 2x frame generation (one generated frame between real frames) via hooked swap-chain creation, presentation, and resource tagging.
- **NVIDIA Reflex + PC Latency (PCL)**: low-latency sleep (`slReflexSleep`) and per-frame latency markers (`slPCLSetMarker`) plus Windows ping message handling.

## Module Layout & Build Choice

| File | Purpose |
|---|---|
| `xlup.h` | Public C++ API. Exposes **zero** Streamline headers or types. |
| `xlup.cpp` | Implementation. Dynamically verifies (`sl::security::verifyEmbeddedSignature`) and loads `sl.interposer.dll` at runtime; zero per-frame heap allocations; error logging deduplicated per `(site, code)`. |
| `xlup_test.cpp` | Standalone D3D12 test harness (own window, Agility SDK 1.620.2 device, runtime HLSL compilation via `dxcompiler.dll`, rotating cubes on procedural grid floor + sky with exact camera/object motion vectors and reversed-Z depth, WIC PNG capture). |
| `build_upscale.cmd` | Builds `run\xlup.dll`, `build\obj\upscale\xlup.lib`, and `run\xlup_test.exe`, and copies Streamline/DXC/Agility DLLs into `run\`. |

**Why `xlup.dll` instead of a static library:**
1. Matches the rest of gulfstream (`xlrt.dll`, `xmem.dll`, `xcrdapi.dll`, `d3d12_xs.dll`).
2. Keeps Streamline headers (including `sl_security.h`, which defines non-inline functions and global function pointers) and `sl.interposer.dll` completely isolated from the host application.
3. The host application continues linking native `d3d12.lib` and `dxgi.lib` directly without ever linking `sl.interposer.lib`.

To build and test:
```cmd
src\upscale\build_upscale.cmd
run\xlup_test.exe --seconds 5 --quality quality --fg on --reflex on --capture run\captures
```

---

## Host Application Integration Guide

Follow Streamline's Manual Hooking order (`ProgrammingGuideManualHooking.md` §§2–7, `ProgrammingGuideDLSS_G.md` §§5–18):

### 1. Startup (before creating command queues and swap chain)
1. Create your native `IDXGIFactory6` and native `ID3D12Device` as usual.
2. Call `xlup_init(info)` with your native `ID3D12Device*`, `adapter_luid`, `streamline_dir` (folder holding `sl.interposer.dll` and plugins), `log_data_dir`, and requested `XLUP_FEATURE_*` bitmask.
   - `xlup_init` verifies the embedded NVIDIA signature, calls `slInit` with manual hooking, probes `slIsFeatureSupported`, binds the device via `slSetD3DDevice`, re-checks feature support post-device init, and resolves feature functions via `slGetFeatureFunction`.
   - Returns `false` only if nothing can work; inspect `xlup_get_stats(&stats)` for per-feature availability and reasons.
3. Create your direct command queue via `xlup_create_command_queue(&desc, IID_PPV_ARGS(&queue))` (hooks `eID3D12Device_CreateCommandQueue` and returns the **native** `ID3D12CommandQueue*`).
4. Create your swap chain via `xlup_create_swapchain_for_hwnd(factory, queue, hwnd, &sc_desc, fs_desc, output, &swapchain)` and call `xlup_swapchain_created(swapchain)`.
   - **Important for DLSS-G:** Do **not** set `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` unless you explicitly manage frame latency yourself (`ProgrammingGuideDLSS_G.md` §12.1). Pace frames via `xlup_frame_begin()` (`slReflexSleep`) instead.
   - **Fallback note:** If the host creates the swap chain directly without `xlup_create_swapchain_for_hwnd()`, calling `xlup_swapchain_created(sc)` still upgrades the swap chain via `slUpgradeInterface()` so `sl.common`'s `presentCommon()` runs every frame (preventing memory growth), but DLSS-G will not attach because `eIDXGIFactory_CreateSwapChainForHwnd` was bypassed.
5. Call `xlup_optimal_render_size(output_w, output_h, quality, &rsize)` and `xlup_jitter_phase_count(rsize.render_w, output_w)` to size your render-resolution targets.
6. Enable Frame Generation when gameplay begins with `xlup_set_frame_generation(true)`.

### 2. Window Procedure (`WndProc`)
Forward window messages to `xlup_handle_window_message(msg)` so Streamline PCL latency ping messages (`statsWindowMessage`) emit `ePCLatencyPing`.

### 3. Per-Frame Call Sequence
```
1. xlup_frame_begin(frame_index);          // slGetNewFrameToken + slReflexSleep (always called, even if Reflex Off)
2. xlup_marker_sim_start();
   ... simulation / camera update ...
   xlup_jitter_offset(frame_index, phases, &jx, &jy);
   // Apply (-2*jx/render_w, +2*jy/render_h) to row-major jittered projection; keep unjittered proj for constants!
   xlup_set_constants(consts);             // Call ONCE per frame as early as possible; matrices unjittered, row-major.
3. xlup_marker_sim_end();
4. Render scene at render_w x render_h (color_in, depth, motion_vectors).
5. xlup_upscale(cmd_list, upscale_inputs); // Evaluates DLSS SR with local tags.
   *** RESTORE COMMAND LIST STATE ***      // Descriptor heaps, root signature, root args, PSO (Manual Hooking §7.0).
6. Post-process / tonemap upscaled color -> HUD-less target (matching backbuffer format & dimensions).
7. Obtain backbuffer via:
     UINT idx = xlup_swapchain_get_current_back_buffer_index(swapchain);
     xlup_swapchain_get_buffer(swapchain, idx, IID_PPV_ARGS(&bb));
   Composite UI / copy HUD-less into backbuffer; transition backbuffer to D3D12_RESOURCE_STATE_PRESENT.
8. xlup_tag_for_frame_generation(cmd_list, fg_inputs);
9. cmd_list->Close();
10. xlup_marker_render_submit_start();
    direct_queue->ExecuteCommandLists(1, &cmd_list);
    xlup_marker_render_submit_end();
11. xlup_marker_present_start();
    xlup_present(swapchain, 0, flags);     // Runs DLSS-G + presentCommon() + polls DLSS-G/Reflex stats.
    xlup_marker_present_end();
```
- During menus, pause screens, loading screens, or cutscenes: call `xlup_set_frame_generation(false)` and `xlup_clear_frame_generation_tags()` (`ProgrammingGuideDLSS_G.md` §5.2 & §6.4).

### 4. ResizeBuffers & Fullscreen Transitions
- Release all host references to swap-chain backbuffers and idle the GPU.
- Either call `xlup_swapchain_resize_buffers(...)` (or `xlup_swapchain_resize_buffers1(...)`) directly, **or** bracket your proxy `ResizeBuffers` call with `xlup_swapchain_resizing()` before and `xlup_swapchain_resized(w, h, count, fmt)` after.
- For fullscreen transitions, call `xlup_swapchain_set_fullscreen_state(...)` (suspends DLSS-G during the transition per `ProgrammingGuideDLSS_G.md` §12.0).

### 5. Long-Term Frame Generation Off (Zero Offscreen-Copy Overhead)
Per `ProgrammingGuideDLSS_G.md` §18.0, when the user disables DLSS-G in settings (not just pausing), idle the GPU, release backbuffers, call `xlup_swapchain_destroying()`, destroy the swap chain, call `xlup_set_frame_generation_loaded(false)`, and recreate the swap chain via `xlup_create_swapchain_for_hwnd()`.

### 6. Shutdown
1. Wait for GPU idle on all queues.
2. Release all host backbuffer references.
3. Call `xlup_swapchain_destroying()`, then release your `IDXGISwapChain`.
4. Call `xlup_shutdown()` **before** destroying your `ID3D12Device` and `IDXGIFactory` (`ProgrammingGuideManualHooking.md` §3.0).

---

## Expected D3D12 Resource Formats & States

Under Manual Hooking (`ProgrammingGuideManualHooking.md` §6.1), **every tagged resource must carry its exact `D3D12_RESOURCE_STATES`**. Streamline transitions resources internally and restores them to the state you provided before returning.

| Buffer | Recommended Format | Required Flags | State Expected |
|---|---|---|---|
| `color_in` (DLSS SR) | `R16G16B16A16_FLOAT` (HDR) or `R11G11B10_FLOAT` / `R8G8B8A8_UNORM` | `ALLOW_RENDER_TARGET` (or UAV) | Actual state on `cmd_list` at `xlup_upscale()` (e.g. `NON_PIXEL_SHADER_RESOURCE`). |
| `color_out` (DLSS SR) | `R16G16B16A16_FLOAT` (matching HDR pipeline) | **`ALLOW_UNORDERED_ACCESS`** (mandatory) | Actual state on `cmd_list` at `xlup_upscale()` (e.g. `UNORDERED_ACCESS`). |
| `depth` | **`R32_TYPELESS`** (DSV `D32_FLOAT`, SRV-compatible; do **not** use `DENY_SHADER_RESOURCE`) | `ALLOW_DEPTH_STENCIL` | At `xlup_upscale()`: state on `cmd_list`. At `xlup_tag_for_frame_generation()` with `valid_until_present`: state valid when `xlup_present()` runs (e.g. `NON_PIXEL_SHADER_RESOURCE`). |
| `motion_vectors` | `R16G16_FLOAT` (or `R32G32_FLOAT`) | `ALLOW_RENDER_TARGET` or `ALLOW_UNORDERED_ACCESS` | Same rule as `depth`. Values scaled by `mvec_scale` into `[-1, 1]` UV delta (`prev_uv - curr_uv`). |
| `exposure` (optional) | `R16_FLOAT` / `R32_FLOAT` (1x1) | SRV-readable | State on `cmd_list` at `xlup_upscale()`. If `nullptr`, `useAutoExposure` is enabled automatically. |
| `hudless_color` (DLSS-G) | `R8G8B8A8_UNORM` or `R10G10B10A2_UNORM` (HDR10). **FP16/scRGB is NOT supported by DLSS-G** (`ProgrammingGuideDLSS_G.md` §11.0). | Same dimensions & color space as backbuffer | State valid when `xlup_present()` runs (e.g. `COPY_SOURCE` or `COMMON`) for `valid_until_present`, or state on `cmd_list` for `only_valid_now`. |
| `ui_color_alpha` (optional) | `R8G8B8A8_UNORM` (high-precision alpha; do **not** use `R10G10B10A2_UNORM`). Pre-multiplied RGB. | Same dimensions as backbuffer | Same rule as `hudless_color`. |
| `backbuffer` (swap chain) | `R8G8B8A8_UNORM` or `R10G10B10A2_UNORM` | Swap-chain buffer (`FLIP_DISCARD`) | `D3D12_RESOURCE_STATE_PRESENT` when `xlup_present()` is called. |

---

## What Is Not Done Yet

- **Multi-Frame Generation (>2x) & Dynamic MFG**: `xlup_set_frame_generation` currently fixes `numFramesToGenerate = 1` (2x, one generated frame between real frames per task scope). `xlup_stats` already reports `fg_max_generated_frames` and `fg_dynamic_mfg_supported` for future expansion.
- **UI Alpha (`kBufferTypeUIAlpha`) & UI Recomposition (`enableUserInterfaceRecomposition`)**: `xlup_fg_inputs` currently supports `hudless_color` + `ui_color_alpha`; single-channel UI alpha and recomposition can be added as extra fields when the host UI pass separates HUD alpha.
- **Dynamic Resolution scaling in DLSS-G**: `DLSSGFlags::eDynamicResolutionEnabled` and `dynamicResWidth/Height` are not wired yet (fixed-ratio DLSS SR is used per `ProgrammingGuideDLSS_G.md` §10.0).
- **Custom Streamline resource allocator callbacks** (`allocateCallback` / `releaseCallback`): left `nullptr` (Streamline allocates its own D3D12 resources, optional per `ProgrammingGuide.md` §2.2.2.3). Integrating with gulfstream's VRAM ledger can be wired through `Preferences` later.
- **Multi-viewport support**: uses a single `ViewportHandle(0)` per `ProgrammingGuideDLSS_G.md` §0.0.
- **Host integration into `src\d3d12_xs\`**: intentionally untouched per task constraints (edits restricted to `src\upscale\`).

---

## Open Assumptions for the Engineer Building and Running This

1. **Uncompiled / unexecuted**: Written without running terminal commands; the engineer must run `src\upscale\build_upscale.cmd` and verify zero `/W4` warnings and clean linking.
2. **SDK folder layouts verified from headers**:
   - Streamline SDK: `<workspace>\thirdparty\streamline-2.14.16\` (`include\`, `bin\x64\`). Assumed all 8 production-signed DLLs (`sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll`, `sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`, `nvngx_dlss.dll`, `nvngx_dlssg.dll`) are present in `bin\x64\`. If using unsigned development DLLs, pass `--no-verify` to `xlup_test.exe` (or set `verify_signature = false`).
   - Agility SDK: `<workspace>\sdk\agility\build\native\include\d3d12.h` and `bin\x64\D3D12Core.dll` (package `Microsoft.Direct3D.D3D12` version `1.620.2` -> `D3D12SDKVersion = 620` exported in `xlup_test.cpp`). Verify `D3D12Core.dll` exists at `build\native\bin\x64\`.
   - DirectX-Headers: `<workspace>\sdk\directx-headers\include` (contains `directx\d3dx12.h`; `xlup` and `xlup_test` use plain `d3d12.h` structs so they do not depend on `d3dx12.h` helper version differences, while `build_upscale.cmd` still includes `%DXHEADERS_DIR%` as requested).
   - DXC: `<workspace>\sdk\dxc\inc\dxcapi.h` and `bin\x64\dxcompiler.dll` + `dxil.dll`.
3. **NVIDIA App ID**: `xlup_init_info::application_id` defaults to `0`, which causes Streamline's `PluginManager` (`pluginManager.cpp:160`) to substitute `kTemporaryAppId`. Confirm that NGX DLSS SR and DLSS-G accept `kTemporaryAppId` with the installed production DLLs on the RTX 5080 (if an explicit NVIDIA App ID is required in production builds, pass it via `xlup_init_info::application_id`).
4. **OTA Updates**: `enable_ota` defaults to `true` (`ProgrammingGuide.md` §2.2.5). On an offline or firewalled machine, Streamline's OTA check may log a warning or delay `slInit`; set `enable_ota = false` if offline startup latency is observed.
5. **Hardware-accelerated GPU Scheduling (HWS)**: DLSS-G requires Windows HWS enabled (`ProgrammingGuideDLSS_G.md` §1.0). If HWS is off on the test PC, `xlup_init` will report `dlss_fg.available = false` with reason `"Hardware-accelerated GPU Scheduling (HWS) is disabled in Windows"` while DLSS SR and Reflex continue to work.
6. **Jitter sign convention**: `xlup_test.cpp` shifts row-major projection element `P[2][0]` by `-2 * jx / render_w` and `P[2][1]` by `+2 * jy / render_h`, and passes `jitter_offset = {+jx, +jy}` to Streamline. Verify sharpness on the procedural floor grid in `--capture` PNGs (if static edges shimmer instead of sharpening, flip the sign of `jitter_offset` in `xlup_test.cpp`).
7. **Motion vector sign convention**: `xlup_test.cpp` writes `mv = prev_uv - curr_uv` (current-to-previous UV delta, `+u` right, `+v` down) with `mvec_scale = {1.0f, 1.0f}` (`dlssEntry.cpp:684` multiplies by `renderWidth/renderHeight` to pass pixel-space MVs to NGX). Verify ghost-free rotating cubes in `--capture` PNGs and with DLSS-G on.
8. **Swap-chain backbuffer lifetime under DLSS-G**: `xlup_test.cpp` calls `xlup_swapchain_get_current_back_buffer_index()` and `xlup_swapchain_get_buffer()` each frame and releases the `ComPtr<ID3D12Resource>` right after `xlup_present()`. Verify under the D3D12 debug layer that the backbuffer state is `D3D12_RESOURCE_STATE_PRESENT` on entry to `CopyResource` (the first frame's freshly created swap-chain buffer starts in `COMMON`, which implicitly promotes to `COPY_DEST` / `PRESENT`, so transitioning `PRESENT -> COPY_DEST -> PRESENT` is valid on frame 0 as well as subsequent frames because `PRESENT == COMMON == 0` in D3D12!).
9. **DLSS-G `slSetTagForFrame` with `valid_until_present` + 2 frame slots**: `xlup_test.cpp` uses `kFramesInFlight = 2` distinct target sets (`color_in`, `mvec`, `depth`, `color_out`, `hudless`) synchronized by a fence per slot. Confirm with DLSS-G enabled that 2 slots never stall or overwrite a buffer still being read by DLSS-G's async present queue (if needed, increase `kFramesInFlight` to `3` or wait on `DLSSGState::inputsProcessingCompletionFence`).
10. **Host `d3d12_xs.dll` integration**: Note that `xlup_create_swapchain_for_hwnd()` returns the native `IDXGISwapChain1*` while retaining the Streamline proxy inside `xlup.dll`. The host must route `GetBuffer`, `GetCurrentBackBufferIndex`, `GetDesc`, `ResizeBuffers`, `SetFullscreenState`, and `Present` through `xlup_*` so DLSS-G and `presentCommon()` execute cleanly.

---

## Build and test results (2026-11-30, RTX 5080, driver 621.14, Streamline 2.14.16)

Build: `build_upscale.cmd` builds clean at /W4 (0 warnings). Only fix needed: `LPCWSTR args[]` must be non-const for
`IDxcCompiler3::Compile`.

Fix found by running: with `application_id = 0` the production Streamline refuses NGX ("Please provide correct
application id when calling slInit", `commonEntry.cpp:1658`), so DLSS SR and DLSS-G were unavailable. Streamline's
other documented identity (`sl_core_types.h`, Preferences) is engine type + engine version + project GUID; xlup now
sets `projectId` (`xlup_init_info::project_id`, default is gulfstream's own GUID) when no NVIDIA app id is given. After
that DLSS SR, DLSS-G, Reflex and PCL are all available (NGX 310.9.16, signatures verified).

Run results (1280x720 output, render 853x480 "quality", `--reflex on`, 20 s):
- SR only: ~20,000 frames, DLSS evaluations = frames, app frame time avg 0.98 ms / p99 1.5 ms (unthrottled, Present(0)).
  Captured PNGs are sharp (grid lines and cube edges crisp at 1.5x); the grid at distance shows no shimmer. Small
  faint streaks at the sky/horizon edge in some frames (sky has no real motion vectors in the test scene), no ghost
  trails behind the cubes.
- DLSS-G: `available=yes`, hooked, maxGen=5, but Streamline logs "DLSS-G disabled: window not focused" for a window that
  is shown without activation, so generated frames stay 0. See "Frame generation needs a focused window" below.
- Streamline loads its plugins from `C:\ProgramData\NVIDIA\NGX\models\...` (OTA-downloaded copies, same version) and
  ignores the local ones as duplicates; set `enable_ota = false` to force the local DLLs.
- Windows Hardware-accelerated GPU Scheduling: registry `HwSchMode` is not set (driver default); DLSS-G reported
  available, so the feature check passed.

### Frame generation needs a focused window (not verified)
Streamline's DLSS-G decides per Present whether to interpolate (`dlfgPresent.cpp shouldInterpolate`) and logs
"DLSS-G disabled: window not focused" otherwise. `xlup_test` creates its window non-activating on the secondary monitor
so it never takes the user's focus, and a `--focus` run (SetForegroundWindow, 12 s) was refused by Windows' foreground
lock while the user was working, so generated frames could not be measured: real 13,946 / generated 0. Re-run
`xlup_test --fg on --focus` while nobody uses the PC (or use the Alt-key foreground trick) to see generated frames.
Harmless warnings still seen with FG on: backbuffer tag extent 0x0 (Streamline resets it to the full size), depth tag
alignment 65536 overridden to 0, and `slDLSSGGetState` should run on the present thread.
