# Gulfstream

An experimental compatibility layer, written from scratch in C++, that runs **your own legally obtained dump of the
Xbox Series version of Grand Theft Auto VI** on Windows PCs through Direct3D 12. It is a research project. It is
**not** a playable product.

> **Status: unfinished, development stopped.** The layer boots the game, streams its data, runs its threads, reaches
> the world and records and executes its command lists on the host GPU. The world renders at roughly 4–7 fps on an
> RTX 5080, and the picture is not yet correct: colours are wrong, lighting and ray-traced effects are missing, and
> characters stay in their bind pose. The code is published as it stands, for study and as a base for others.

## Why another layer (compared with VIctory)

VIctory (Rust) and its forks were the first layers to get this game running on PC. gulfstream started over to build a
cleaner and faster foundation. It does not yet render as well as they do; the gains below are in the architecture.

| Area | VIctory and its forks | gulfstream |
|---|---|---|
| Title memory | Shadow copies of title buffers on the host, written back after GPU work; per-frame copy and copy-back cost | Every byte the title owns has exactly one home, mapped at the title's own addresses; one address map and ledger for RAM and VRAM; no copy-back |
| Command lists | Translated on the CPU every frame (the largest CPU cost in VIctory measurements) | Recorded directly into host command lists while the title records; no per-frame translation pass |
| GPU synchronisation | Fixed waits and timeouts in places | Gates open only when the console's own condition holds; stalls classified (slow, starved, cycle) instead of guessed |
| Shader translation | Translates almost everything, approximating where unsure | Exact or refused: every refusal is named and counted, every accepted form is proven by GPU tests with negative controls; approximations, where wanted, can be added behind named switches |
| Measurement | Frame-level statistics | Per-program GPU timing, census of all ~28,000 pipelines, frame dumps, residency and memory ledgers, GPU job serialisation (`gpurun`) |
| Structure | One large runtime | One host DLL per console module, with clear boundaries |

## Where it stands

- Boots, loads and streams the game, plays intro and menus, reaches the open world.
- About 91 % of the game's ~28,000 graphics/compute pipelines translate exactly (vertex 98 %, geometry/mesh 95 %,
  pixel 93 %, compute 63 %). About 1,400 commands per frame are still left out, among them tile lighting,
  ray-traced passes and some materials.
- The GPU needs about 160 ms per frame (around 6 fps). The main cause found: memory the GPU writes heavily lives in
  system RAM behind PCIe, which made the hottest programs up to several hundred times slower than with VRAM.
- Audio: XMA decoding exists on a development branch that is not part of this release.

## What still has to be done

In order of impact, as planned when development stopped:

1. **Full picture**
   - Serve the remaining refused shader classes, exactly where possible and otherwise with named, counted
     approximations (runtime samplers, typed-view reinterpretation, lane masks read as numbers, typed stores
     without a proven format).
   - Host ray tracing: build DXR structures at the game's BVH-builder import boundary and substitute the software
     ray walks with RayQuery.
   - Find why the HDR target is never cleared or overwritten (colour mush), comparing pass by pass with a working
     layer.
   - Character animation (bind pose): finish the audio context protocol; cutscene progress depends on XMA output.
2. **Speed (target: around 30 fps or more)**
   - Move GPU-hot title memory into VRAM: GPU-owned homes and VRAM mirrors, uploaded at known points.
   - Upscaler (DLSS/FSR) at half render scale in place of the game's own upscaler.
   - Faster translated code for the hottest programs (per-program timing shows the candidates).
   - Optionally raise the game's 30 fps cap.
3. **Independence from the console SDK**
   - Own declarations instead of the SDK headers (only the structures and calls actually used).
   - An own replacement for the SDK's texture layout library `xg_xs.dll`, which the game itself imports (console
     tiling, sizes, alignment), verified once against the real library.
   - BCPack decompression is not needed so far (the game has not used it in the runs measured).

## What it is

The title is not recompiled. Its own code runs natively on the x64 CPU, and gulfstream replaces the console system
libraries it imports with host implementations (one DLL per console module).

| Module | Replaces / does |
|---|---|
| `src/xmem` | The console memory API: virtual/physical allocations, mirrored views, page groups, one address map and ledger for every byte the title owns |
| `src/d3d12_xs` | The console Direct3D 12 driver: records title command lists directly into host lists, plus descriptor heaps, queues, fences and gate synchronisation, texture tiling, pipeline creation and caching, frame dumps, GPU timing |
| `src/shader` | Translator from console GPU (RDNA) shader binaries to an IR, then HLSL, then DXIL. Exact or refused: anything that cannot be proven equal is refused by name and counted |
| `src/runtime` | Kernel, threads, synchronisation, files, the remaining system services |
| `src/xcrdapi` | DirectStorage-style streaming with zlib inflate and texture swizzling |
| `src/acphal`, `src/xapu` | Audio hardware abstraction |
| `src/input` | Controller input (GameInput), with scriptable pad input for unattended test runs |
| `src/upscale` | Upscaler hook-up (DLSS/FSR) at the title's upscaler import boundary |
| `src/rt` | Ray-tracing research: structure builder and node-test benches |
| `src/launch` | `xlaunch` (starts the title with the layer) and `gpurun` (serialises GPU jobs: one test or game run at a time) |
| `tools` | Python helpers for development: census of translated shaders, PE inspection and similar |

Design and findings are documented in depth:

- `docs/unified-memory-design.md`: how title memory maps onto host RAM and VRAM.
- `docs/raytracing-design.md`, `docs/directstorage-design.md`: designs for those two areas.
- `docs/SWITCHES.md`: every environment switch, where it is read and what it does.
- `docs/DEVLOG.md`: the development log (measurements, dead ends and decisions).
- `src/*/README.md`: notes per module.

## What it is not

- It contains **no game data**: no executables, assets, shaders, saves or captures of any title. None will be added.
  You need your own legally obtained copy.
- It contains **no console SDK** files. Building needs the platform SDK headers and libraries, which you must obtain
  yourself under their own licence terms. Nothing from them is included or redistributed here.
- It is not affiliated with, endorsed by or connected to Rockstar Games, Take-Two Interactive, Microsoft or any other
  company. Grand Theft Auto and all related names are trademarks of their owners and are used here only to describe
  compatibility. Use it only with a copy of the game you own, and only where your local law allows it.

## Requirements

- Windows 10/11 x64, an NVIDIA RTX-class GPU (development used an RTX 5080, 16 GB), 32 GB of RAM or more.
- Visual Studio 2022 build tools (MSVC, x64) and Python 3.
- The DirectX Shader Compiler (DXC), the D3D12 Agility SDK, and optionally the DirectStorage SDK.
- **The Microsoft GDK with Xbox extensions (GDKX)**, which you must obtain yourself. It is required both to build and
  to run:
  - to build: its console headers (Direct3D 12 for Xbox, memory, game runtime, audio) and import libraries;
  - to run: the PC builds of its tools folder (`devpctools`), above all `xg_xs.dll`, the texture layout library that
    the game itself imports. The launcher copies it next to the game from the folder named by `GULFSTREAM_SDK_BIN`.
  Without the GDKX the project neither builds nor boots. Removing that dependency is listed under "What still has to
  be done".

## Building

Run `build.cmd` from a Developer Command Prompt for VS 2022 (x64). Paths are taken from environment variables. The
defaults point below `C:\gulfstream-work`; set the variables to your own locations instead:

| Variable | Points to |
|---|---|
| `GDKX_INC`, `GDKX_RT_INC`, `GDKX_AUDIO_INC` | console SDK include folders |
| `GDKX_LIB` | console SDK import libraries |
| `GULFSTREAM_SDK_BIN`, `GDKX_DXC` | console SDK PC tools folder / its shader compiler |
| `DXC_DIR` | DirectX Shader Compiler |
| `AGILITY` | D3D12 Agility SDK (native build folder) |
| `DSTORAGE_INC` | DirectStorage SDK include folder (development tool only) |
| `XL_BUILD_GPURUN` | `gpurun.exe` used to serialise the GPU test phase (built first by `build.cmd`) |

`XL_BUILD_TIER` selects the build tier (quick or full test phase). The output goes to `run\`.

## Running

```
run\xlaunch.exe --game <folder of your title dump> --exe <title executable> --data <folder for saves and caches> --seconds 300
```

The layer writes its log to `gulfstream.log` beside `xlaunch.exe`. Translated shaders are cached in the folder named by
`XL_SHADER_CACHE`. Frame dumps (`XL_FRAME_DUMP`), captures (`XL_CAPTURE`) and GPU timing (`XL_D3D_GPU_TIMING`) write to
folders you choose with their switches. Keep all of these outside the source tree: they contain data derived from the
title and must never be committed.

## Contributing

See `CONTRIBUTING.md`. In short: no game data or SDK files in the repository, ever. Measure before and after a
change, and keep every approximation named, counted and behind a switch.

## Licence

MIT, see `LICENSE`. Notices for third-party material (an instruction table generated from Mesa, MIT) are in
`THIRD_PARTY_NOTICES.md`. Third-party SDKs and tools used to build are under their own licences and are not included.
