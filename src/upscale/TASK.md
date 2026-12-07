# Task: an upscaling / frame-generation / low-latency module over NVIDIA Streamline (xlup)

You write a self-contained C++20 module in this folder (`src\upscale\`) plus a test program. Do not change files
outside `src\upscale\`. Do not run terminal commands; you only read and write files. A separate engineer builds and
runs it afterwards, so write it to compile cleanly with MSVC 2022 (`cl /std:c++20 /W4 /EHsc`) on Windows 11 x64.

## Context
The host application owns a D3D12 device (Agility SDK, feature level 12_2), its command queues, and a DXGI swap chain
created with `IDXGIFactory::CreateSwapChainForHwnd` on the direct queue, presented with `Present(0, flags)`. It renders
its frame at a render resolution and needs: DLSS Super Resolution (upscale to the output resolution), DLSS Frame
Generation (one generated frame between real frames), and Reflex (low latency markers + sleep). GPU: RTX 5080.
The application controls device and swap chain creation itself, so use Streamline's MANUAL HOOKING path, not the
interposer's automatic proxies (read `docs\ProgrammingGuideManualHooking.md`).

## Streamline SDK (read only, local)
`<workspace>\thirdparty\streamline-2.14.16\`: headers in `include\` (sl.h, sl_dlss.h, sl_dlss_g.h, sl_reflex.h,
sl_pcl.h, sl_hooks.h, sl_helpers.h, sl_matrix_helpers.h, sl_consts.h), binaries in `bin\x64\` (sl.interposer.dll,
sl.common.dll, sl.dlss.dll, sl.dlss_g.dll, sl.reflex.dll, sl.pcl.dll, nvngx_dlss.dll, nvngx_dlssg.dll), docs in
`docs\` (ProgrammingGuide.md, ProgrammingGuideDLSS.md, ProgrammingGuideDLSS_G.md, ProgrammingGuideReflex.md,
ProgrammingGuidePCL.md, ProgrammingGuideManualHooking.md). Follow these guides exactly; quote the guide section in a
comment where a rule comes from.

## What to write
1. `xlup.h`: a small C++ API, no Streamline types in it (the rest of the application must not include Streamline):
   - `bool xlup_init(const xlup_init_info&)`: device, adapter LUID, the direct queue, the app's data folder for logs,
     which features to enable; loads Streamline from a given folder (verify the signature as the guide says), calls
     slInit with manual hooking, checks feature support per feature (`slIsFeatureSupported`) and reports why one is
     unavailable. Returns false only if nothing can work; features report availability individually.
   - `void xlup_swapchain_created(IDXGISwapChain*)` / `xlup_swapchain_resizing()` / `xlup_swapchain_resized(...)`:
     what manual hooking needs around swap chain creation, ResizeBuffers and Present (see the guide's list of
     required hooks for DLSS-G); provide `HRESULT xlup_present(IDXGISwapChain*, UINT sync, UINT flags)` that the app
     calls instead of Present.
   - Per frame: `xlup_frame_begin(uint64_t frame)` (frame token, Reflex sleep + markers: simulation start/end,
     render submit start/end, present start/end as separate calls), `xlup_set_constants(const xlup_constants&)`
     (camera matrices view->clip and clip->prev clip, jitter offset, motion vector scale, depth inverted?, camera
     near/far/fov, reset flag, frame index), `xlup_upscale(ID3D12GraphicsCommandList*, const xlup_upscale_inputs&)`
     (color in at render size, depth, motion vectors, optional exposure, output texture; resource states given by
     the caller; tags the resources and evaluates DLSS SR with the chosen quality mode or DLAA),
     `xlup_tag_for_frame_generation(...)` (HUD-less color, depth, motion vectors, UI color+alpha optional, back
     buffer) and `xlup_set_frame_generation(bool on)`.
   - `xlup_optimal_render_size(output w/h, quality) -> render w/h` and the jitter sequence helper (Halton 2,3 with the
     phase count the DLSS guide recommends for the ratio).
   - `void xlup_shutdown()`; `xlup_stats` (feature states, last error strings, timings if Streamline reports them).
2. `xlup.cpp`: the implementation. Rules: no allocations per frame; no blocking on the render thread except what
   Streamline requires; every Streamline call's result checked and logged once per distinct error (no log spam);
   thread-safety stated in comments (which calls must be on the render thread).
3. `xlup_test.cpp`: a standalone test program (its own window, its own D3D12 device and swap chain, no other parts of
   the application): renders a simple moving scene at render resolution with jitter (a few rotating colored cubes on a
   grid plane; its HLSL is embedded as text and compiled at run time with `dxcompiler.dll` from
   `<workspace>\sdk\dxc` (inc\, lib\, bin\) — never hand-written bytecode arrays),
   writes correct motion vectors and depth, upscales with DLSS SR to the output size, enables frame generation, and
   presents through `xlup_present`. Command line: `--seconds N`, `--quality perf|balanced|quality|dlaa`, `--fg on|off`,
   `--reflex on|off`, `--capture <folder>` (writes one PNG of the output every second via WIC). It prints a summary:
   features available, frames, real and generated frames presented (from Streamline's DLSS-G state), average and p99
   frame time, and exits 0 on success, non-zero with a reason otherwise.
4. `build_upscale.cmd`: compiles xlup into `run\xlup.dll` (or a static lib, your choice, explain) and `run\xlup_test.exe`,
   copying the needed Streamline DLLs from the SDK's `bin\x64\` next to them. Paths: SDK at
   `<workspace>\thirdparty\streamline-2.14.16`, Agility SDK headers at `<workspace>\sdk\agility\build\native\include`
   (check the folder; if the layout differs, say so in README.md), DirectX headers at
   `<workspace>\sdk\directx-headers\include`.
5. `README.md`: what the module does, the integration steps for the host application (where each call goes relative
   to its swap chain creation, ResizeBuffers, Present, and its frame), the resource states expected, what is not done,
   and a list of every assumption you made that the engineer must check when building.

Quality bar: this is production code for an application whose top priorities are short and even frame times and clean
memory management. Prefer explicit, simple code over clever code. Where the guides leave a choice, pick the documented
default and say so.
