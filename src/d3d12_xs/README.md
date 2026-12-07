# d3d12_xs: the console's Direct3D 12 on the host's

Our `d3d12_xs.dll`. The title imports four functions from it (`D3D12XboxCreateDevice`,
`D3D12ConfigureVirtualMemoryX`, `D3D12SerializeVersionedRootSignature`, `D3D12CreateRootSignatureDeserializer`);
everything else goes through the objects the device hands out. Started 2026-11-29.

State: the test title `xstest` draws its triangle through this module on the RTX 5080 and checks the picture it
reads back (60 frames, 16.67 ms each, as asked with `SetFrameIntervalX`), checks the memory-value calls (12
checks), and returns everything at shutdown. The game runs its frame loop on this module: it presents continuously
at the 33.3 ms it asks for (75 s runs, 1,800+ frames, no device loss, no GPU timeout, the debug layer silent).
Since phase 4 (branch pipe) its pipelines are built from translated shaders and their draws and dispatches run on the
host GPU: 393 of 28,212 pipelines are real, the rest stand-ins with a verdict each (see "Pipelines from translated
shaders"); the picture is still black (title memory is not visible to the GPU yet).

## Volume UAV format selection and conversion counters

Each descriptor heap and each bind-ring copy carries three extra bits per view
for a proved volume store format, RGB10A2 packing, and UNORM UAV conversion.
Descriptor creation and copies maintain these alongside the existing class
planes. Direct tables retain the expected class and packing until submission.
A rewritten slot with a different class, packing, or proof drops the command list
with a named diagnostic. Ring copies retain the descriptors and evidence from the
same snapshot. The check reads only the slices a program uses.

A backed 3D UAV may select R32_UINT, R32G32_UINT, R32G32B32A32_UINT, R8_UINT,
R32 float channels, R11G11B10_FLOAT, R10G10B10A2_UNORM, R16G16B16A16_FLOAT
([measured](#rgba16f-stores-measured-f16vol)), or R8G8B8A8_UNORM through the shader's
8-bit UNORM selector ([vol32](#rgba8_unorm-volumes-the-consoles-conversion-selected-in-the-shader-vol32));
the title's own null 3D UAV of any
format is served (its stores are discarded on both sides:
[vol32](#null-volume-views-and-the-bad-slot-census-vol32)). Each refused dual
store identifies its first unsupported slot and counts it by DXGI format; every
bad slot is counted by reason and format ("volume bad slot").
A slot without a known UAV view is counted as `DXGI_FORMAT_UNKNOWN`.
[Integer readbacks and refusal checks](#integer-volume-store-fixtures).

`XL_UNEMULATED_CONVERT=refuse` omits draws and dispatches with reachable binary32
log2, exp2 or reciprocal, a writable target with RTV conversion, a float typed
store to UNORM, a float store without a fixed format proof, or a volume store that
relies on the PC Radeon RGB10A2 rule. By default the device serves these cases and
counts candidate commands for each applicable reason. The program diagnostic is
emitted once per pipeline and conversion. A command can count under several names.
These counts measure possible conversions in issued code, including untaken branches.

### RGBA16F stores, measured (f16vol)

`run\f16store_test.exe <host|radeon> [--all] [--mutate]` stores binary32 words
through an R16G16B16A16_FLOAT Texture3D UAV and a Texture2D UAV (the float arm
of a volume twin: `asfloat(register)` to a typed view; kernel compiled like the
translator's output) and compares each half with a CPU reference. The reference
is the functional spec's rule (D3D11.3 §3.2.2): round toward zero, a finite value
beyond 65504 gives the signed 65504 (not infinity), infinity stays infinity, a
binary32 denormal gives the signed zero, half denormals are kept. The spec only
says a NaN stays a NaN; both GPUs keep the sign and the top ten fraction bits,
and set the last bit when those are all zero (a signalling NaN stays signalling).

Measured 2026-12-04 with `--all`: every one of the 2^32 words, both views, on the
RTX 5080 (driver 32.0.16.2114) and on the PC Radeon 1002:13c0 (32.0.21044.64):
0 differences from the reference, and identical result hashes on both GPUs.
Round to nearest even would differ for 2,231,337,984 of the words. The PC Radeon stands
in for the console because a typed UAV's format is not part of a pipeline: its
driver cannot convert in the shader, so the store is the RDNA2 `IMAGE_STORE`
conversion the console runs, chosen only by the descriptor's FORMAT field. The
GFX10/10.3 image descriptor has no rounding or float-mode field (mesa
`registers/gfx10-rsrc.json`). The result is toward zero, while the VALU default
is nearest even, which also shows the conversion is not shader code. The
Scarlett unit itself is not measured, as for the R8_UINT and RGB10A2 entries.
`build.cmd` runs the 648,056-word listed set on both GPUs. This set covers every
finite half, every midpoint between neighbouring halves, and both binary32
neighbours of each, with both signs. It also covers the overflow and denormal
edges, NaN payloads and random words. The control (`--mutate`, a nearest-even
reference) must report differences.

Found on the way and fixed in translator 114 (vol32): the float arm of a translated **d16**
store widened the halves with `f16tof32`. On the RTX 5080 that returns the canonical
NaN for every NaN half, so 2,045 of the 2,046 NaN halves came back as 0x7fff (sign
and payload lost) through any float view, 2D or 3D; all other halves, denormals
included, were exact, and the PC Radeon kept them all. Since 114 the arm widens bit for
bit with integer operations only (`src\shader\xl_half_widen.hlsli`: NaN = sign |
0x7f800000 | payload << 13, a denormal normalised exactly). The kernel of this test
includes the same file, so the proof runs the emitted text: every one of the 65,536
halves comes back through both views on both GPUs (part of the verdict now), and the
control `--d16-f16tof32` (the old form) must fail on the RTX (build.cmd).

R16_FLOAT volumes (nullview fix, 2026-12-05): after the dword views the deferred
lighting chain (23645965ef1c8696, 46cf47210cfb22a1, 4fe8b660764d14ce,
e050324dc3c8d319, 427a550a264fdf56, bc19126ae3a4c823 and others; ~30 commands per
frame) stopped at "volume store bound to a format without an exact packing proof
(DXGI_FORMAT_R16_FLOAT 54)", the only format of that refusal in the world run.
`f16store_test --format r16f` runs the same kernel (the translator's float4 store)
through one-channel R16_FLOAT views (`rg16f`: R16G16_FLOAT), each texel one input:
`--all` gives 0 differences for all 2^32 words through both views on the RTX 5080 and
the PC Radeon, with the same result hash as RGBA16F (3035e28db3bb9c9e: the halves are
the same stream), and every d16 half comes back; `--mutate` differs (294,858 of
648,056 listed results). So R16_FLOAT joined `exact_volume_format`. Control
`XL_VOLUME_R16F=0` (test only): the rule before; `xstest --volume-packing` case 15
(an R16_FLOAT volume without evidence, served, half 0.5) must then fail (build.cmd).
R16G16_FLOAT passes the listed set on both GPUs too but is not admitted (no world
refusal names it; xstest uses it as the unproven float format). World run
(claude-nullview\fix\r1, 300 s, dump at 180 s): 0 packing-proof refusals (29.9 per
frame before), every dispatch of the six chain keys runs (6 per dumped frame); its
32 x 16 x 64 R16_FLOAT volume still reads 0 in the sampled rows, and the commands
next to it in the same list are refused by the translator (buffer_atomic_add on a
TypedBuffer: d586aa93ebdfbdcf, d1fe63afa0bf6daf, 10f6cf27fb2ac4f8; v_cubesc in the
wave model: bd0ab366c8f27ee6), the next blockers of this chain.

### Null volume views and the bad-slot census (vol32)

The world's largest volume refusal (claude-black107 b2, 240 s: 90,844 commands,
"DXGI_FORMAT_R32_UINT, no backed Texture3D view proven"; 57 program keys, about 55
lighting programs, ~114 ExecuteIndirect dispatches per frame) was not a packing
question: in the frame dump every one of those slots is the title's own **null**
R32_UINT Texture3D UAV (`CreateUnorderedAccessView` with no resource, captured
descriptor address 0). The proof wanted a host Texture3D resource behind the view
(`note_uav_channels`: `object && TEXTURE3D`), which a null view never has. The GDK's
contract for a null descriptor is "Direct3D 11-like null binding behavior (reading
0s, writes are discarded)" (ID3D12Device::CreateUnorderedAccessView), the host's
null descriptor does the same, so a store through it is exact whatever the format:
nothing is written on either side, and a twin arm that reads it sees zeros on both.
Since vol32 such a slot carries the store proof (ExactStore) of a volume, for the class
its format names, without RGB10A2 selection or UNORM counting (nothing converts). The
proof travels with descriptor copies, ring copies and the submission check like any
other ExactStore bit; a slot rewritten before submission is checked again.

What is NOT proven: a null view the **layer** writes in place of a title view it
cannot make (no host object, a format or plane the host cannot use, a depth twin
missing). The title's stores would land on the console and are lost here. Such views
used to carry R32_UINT (null_uav_desc's format) and hid among the title's null views;
they now carry the format byte 252 (`kLayerNullUav`, logged as "a null view the layer
wrote for a title resource") and stay refused. Counters: `title_null_volumes`,
`layer_null_volumes` (views written; stats line "null Texture3D UAVs written").
`XL_TITLE_NULL_VOLUME=0` (control) restores the old rule.

A refusal names only its first bad slot. Every bad slot of a refused command is now
counted by reason and format byte (stats lines "volume bad slot: N FORMAT (f): why";
`XsTestCounter("volume_bad_<0..5>")`): 0 no UAV view known, 1 a layer null view, 2 a
Texture2D view, 3 an exact format but no Texture3D view of a host resource, 4 a format
without proof whose store evidence is of the other class, 5 a format without proof and
no evidence class. b2's frame dump (one frame, offline): 117 slots of refused commands
were title null R32_UINT volumes; behind them three backed volumes: R8G8B8A8_UNORM
(51f8dbc8ef1f6dbd, its own refusal, 718 commands in the run), R16G16B16A16_FLOAT (exact
since f16vol) and R16_FLOAT (f7d854261939feb9, behind its null slot 8).

### RGBA8_UNORM volumes: the console's conversion selected in the shader (vol32)

`51f8dbc8ef1f6dbd` stores register words without evidence into a backed R8G8B8A8_UNORM
Texture3D UAV (718 refused commands in b2). The functional spec allows 0.6 ULP for
FLOAT -> UNORM (D3D11.3 3.2.3.6), so the host's conversion had to be measured
(`run\unormstore_test.exe <host|radeon> [--all] [--emulated] [--mutate]`, kernel compiled
as the translator compiles, 3D and 2D views): on the 27,283,970-word listed set (both
neighbours of every k / 255 and (k + 0.5) / 255, every word in [0.5, 1.5] / 255, edges,
NaNs, 1,048,576 random words, both signs) the PC Radeon 1002:13c0 (the console's family,
the stand-in as for RGB10A2 and RGBA16F) gives exactly NaN -> 0, clamp, the exact product
x * 255 rounded to nearest (ties even: only x = 0.5); the RTX 5080's typed store differs
for 1,018,448 of those words (it rounds up only a little above each midpoint, within the
spec's tolerance). So the host conversion cannot serve these stores.

Translator 114 selects the console's value in the shader, as `xl_unorm_1010102` does for
RGB10A2: a volume twin gets, when the program has room for all of them, an 8-bit UNORM
selector bit right below its format bit (`first_volume_unorm8_bit`, Binding::
volume_unorm8; never a bit another twin had in 113), and its float arm applies
`xl_unorm_8888` (`src\shader\xl_unorm8.hlsli`, one source with the test kernel: floor,
an exact residual through the power-of-two scale 256, q / 255 handed to the view). The
selection equals the exact rule for all 2^32 binary32 inputs in binary32 arithmetic on
the CPU (`xl-scratch\claude-vol32\cpu\unorm8_formula.cpp`). The device marks a backed
R8G8B8A8_UNORM Texture3D UAV with plane `Unorm8` and ExactStore, sets the selector, counts
it under the named PC GFX10.3 assumption (gap 32, now "UNORM volume packing (RGB10A2,
RGBA8) assumes PC GFX10.3 rounding": refused under `XL_UNEMULATED_CONVERT=refuse`), and
checks the plane again at submission (`TypedChecks::Word::packed8`). A program without
the selectors refuses such a view as before (or serves it by its evidence class).
`XL_VOLUME_UNORM8=0` (control) restores the old rule. Fixtures: `xstest --volume-packing`
case 12 (no evidence) and the evidence case now read back exactly 0x80800080 for
(0.5, 0, 0.5, 0.5); build.cmd runs `unormstore_test` radeon, host --emulated, radeon
--emulated (must pass) and --mutate (toward zero, must fail).

Fixtures (`xstest --volume-packing`, static, volatile and ring tables): case 4, a title
null R32_UINT volume, is served (the other store lands bit-exact, nothing else is
written); case 14, a Texture3D without unordered access (the layer writes a null view),
stays refused and counts `volume_bad_1` and format 252. build.cmd runs the suite with
`XL_TITLE_NULL_VOLUME=0`, which must fail.

Fable audit of vol32, should-fixes applied in train117 (translator 117): S1, the second pass of `typed_views_ok`
keeps the packing check of every slot the first pass gave a selector (before, it masked them with its own re-read
`by_class`, so a slot rewritten between the passes to a class-served view ran the selector unchecked); S2, both passes
read ExactStore before Unorm8 (the reverse of `write_float_bits`' publication order); S3, `check_twins` refuses a volume
without an 8-bit selector in a word whose volumes have them. Tests: `xstest --volume-race` (test export
`XsTestTypedViewsStep` runs a rewrite inside the check): S1 RGBA8_UNORM -> R16G16_FLOAT between the passes is left out
at submission, nothing written (control `XL_TEST_RECHECK_MASK=1`: half 0x3804 lands in the R16G16_FLOAT view); S2
R32_FLOAT -> RGBA8_UNORM between the two reads is served with the selector, 0x80800080 (control
`XL_TEST_UNORM8_FIRST=1`: dropped); `XL_TEST_VOLUME_FORMAT_BIT=2` (the second volume loses its selector) must be refused
with the bad-format line (it was accepted without the S3 check). Not applied: the audit's notes N1-N9 (documentation and
follow-ups: N6, `f16tof32` in `Opc::F16ToF32` and vertex attributes; N7, Texture2D RGBA8_UNORM float stores).

## Files
| File | What |
|---|---|
| `xs_headers.h` | both headers in one translation unit: the host's (Agility SDK, DXGI) inside `namespace host`, the console's at global scope |
| `xs.h` | objects, counters, pools, the address map, the vram interface |
| `xs_todo.h` | every table starts full of functions that log "not written yet" with the method's name |
| `xs_core.cpp` | exports, host device (Agility runtime through a device factory), counters, what all objects share |
| `xs_device.cpp` | the device's table: creation calls, views, frame events, page pools |
| `xs_list.cpp` | allocators and command lists: each call straight into the host list |
| `xs_queue.cpp` | queues, fences' signals, `PresentX` into a window, frame pacing |
| `xs_resource.cpp` | resources, descriptor heaps (null-filled), fences, root signatures (derived), zero buffers |
| `xs_shader.cpp` | what a pipeline's stage is made from: host DXIL passed through, or the translator's program record |
| `xs_translate.h`, `xs_translate.cpp` | the seam to the shader library (`build\obj\xshader.lib`): program records, the builder pool, derived root signatures, verdicts, the rectangle geometry stage; the one unit that sees the translator's headers |
| `xs_capture.h`, `xs_capture.cpp` | `XL_CAPTURE`: PNG pictures of the presented frame, copied on a copy queue of ours |
| `xs_overlay.h`, `xs_overlay.cpp`, `xs_overlay.hlsl` | `XL_OVERLAY`: live statistics box drawn into the back buffer in the present's own list (one 3-vertex draw, 5x7 bitmap font in the pixel shader) |
| `xs_dxgi.cpp` | the device -> adapter -> output path titles walk before `SetFrameIntervalX` |
| `xs_pipeline.cpp` | every way of making a pipeline; builders on the pool; the pipeline library; derived pipelines; the compile threads |
| `xs_gfxpipe.h`, `xs_gfxpipe.cpp` | offline graphics and mesh pipelines (DeserializeGraphicsPipelineStateX, their derived ones), mesh draws, binding checks against root signatures |
| `xs_compile.cpp` | the compile gate (count, the compiler's measured memory, system commit, growth), the slowest and largest compiles report, the slowest compiles report |
| `xs_meter.h`, `xs_meter.cpp` | bytes other modules hold, counted at their import tables; the shader compiler's working memory per compile, the heavy lane, runaway compiles parked ("Process commit, measured") |
| `xs_census.cpp` | the process's commit by owner: a line every 30 s; `XL_COMMIT_CENSUS=<s>`: address-space walk, heaps, every driver module |
| `xs_xg.cpp` | texture sizes in the console's memory, asked of the SDK's `xg_xs.dll` |
| `xs_sync.cpp` | values in memory the console GPU writes and waits on; fences' GPU addresses; the completion thread; submission, the queue fence, frame points, retirement |
| `xs_cost.h`, `xs_cost.cpp` | time inside our table functions, per call and thread |
| `xs_timing.cpp` | `XL_D3D_GPU_TIMING`: GPU timestamps per list, a per-frame timeline in a CSV |
| `xs_vram.cpp` | host heaps ("blocks"), budgets, the address map |
| `test\xstest.cpp` | the test title (console header + the console SDK's import library) |
| `test\memprobe.cpp` | host-only experiment: what the host GPU can read of title memory in place |
| `..\..\tools\xs_slots.py` | build helper: method names per table slot, read from the header into `build\obj` |

Build: `build.cmd` (calls `build_d3d12_xs.cmd`). Needs the console header (`GDKX_INC`), the console SDK's import
library (`GDKX_LIB`, `gdkx-ref\sdk\lib\d3d12_xs.lib`), the Agility SDK (`AGILITY`), `dxc` of the Windows SDK and
python for the helper. Nothing of the console SDK is in this tree.

Switches (environment): `XL_D3D_STATS=<n>` counters into the log every n frames (`XsLogCounters` is exported for
the same); `XL_D3D_DEBUG=1` host debug layer (works: the Agility SDK's `d3d12SDKLayers.dll` lies in `run\D3D12`;
messages are logged, the first 4 of each kind), `XL_D3D_DEBUG=2` with GPU-based validation; `XL_D3D_DRED=1`
breadcrumbs and page faults, reported when the host device is lost; `XL_D3D_WARP=1` the software rasterizer instead
of the GPU (a hang there cannot reset the display driver); `XL_D3D_TRACE_SYNC=<n>` the first n submissions, signals,
waits and enhanced barriers; `XL_D3D_LOST_CONTINUE=1` keeps the process running after the host device is lost
(otherwise it ends with the reason as exit code); `XL_GATE_STALL_MS` (default 3000), `XL_GATE_STARVED_MS` (default
10000), `XL_GATE_LEGACY_OPEN=1` with `XL_GATE_TIMEOUT_MS` (the old open-after-500-ms control; "Gates that do not open");
`XL_D3D_SYSTEM_RUNTIME=1` the system's D3D12 instead of the Agility SDK's; `XL_VRAM_LIMIT_MB`, `XL_VRAM_BLOCK_MB`;
`XL_FRAME_INTERVAL_US` replaces the title's frame interval (0: none); `XL_WINDOW_HIDDEN=1`; `XL_CONSOLE=series-s`;
`XL_SHADER_CACHE=<folder>` the translator's cache and the pipeline library (default
`<workspace>\xl-scratch\shader-cache`); `XL_PIPELINE_THREADS=<n>` builder threads (default cores - 2);
`XL_PIPELINE_LIBRARY=0` no pipeline library; `XL_RECT_GS=0` rectangles without their geometry stage (negative
control); `XL_OVERLAY=1|2` (1: statistics box top-left from the start, 2: off until F9; F9 toggles while the title's window is in front; unset: nothing created, nothing polled; see "On-screen statistics") ; `XL_CAPTURE=1|<folder>` and `XL_CAPTURE_SECONDS=<s>` pictures of the presented frame (default
`<workspace>\xl-scratch\pipe\frames`, every 10 s); `XL_SHADER_DUMP=<folder>` every container and offline
stage given to pipeline creation; `XL_D3D_GPU_TIMING=1|<file.csv>` the GPU timeline per list (see "Queues, submission and
synchronisation"); controls for A/B runs: `XL_PRESENT_WAIT=1` (the old CPU wait for the present copy),
`XL_BARRIER_BATCH=0` (every barrier to the host as it comes).


## Object model (what the header demands)
- An object is `{function table pointer, 32 bits of flags, reference count}` followed by the members the header
  declares for its interface. The header's inline methods, compiled into the title, call
  `((Table*)m_pFunction)->Method(this, ...)`. The tables are nested structs (`D3D12Device11_Function_Table` begins
  with `D3D12Device10_Function_Table`, ..., `GraphicsUnknown_Function_Table`), so one table per object kind serves
  every interface version: 139 slots for the device, 150 for a command list, 38 for a queue.
- Our objects ARE the header's structs (`struct List : ID3D12GraphicsCommandList8 { our fields }`) and our tables
  the header's table structs, assigned member by member: the compiler checks every signature against the header.
- Command lists: the header's inline methods write the console GPU's packets into the list themselves while
  `m_Putter.m_pCurrent < m_Putter.m_pLimit_Draw / m_pLimit_Api`. Our lists keep the limits null, so every method
  takes its out-of-line branch into our table. `SetPipelineState` reads `pipeline->m_Packet` before that test; our
  pipelines carry a zeroed packet.
- Device: `m_OutOfLineFlags = 1` makes `CreateConstantBufferView` and `CopyDescriptorsSimple` call the table
  instead of writing the console's descriptor formats into heap memory. (A title compiled with
  `D3DCOMPILE_NO_DEBUG` would ignore the flag; this title honours it. If one ever does not: entries get a tag and
  are compared at bind time.)
- Descriptor handles: a CPU handle is a pointer into the heap's memory, entry sizes are fixed by the header (32
  bytes CBV/SRV/UAV, 16 sampler, 112 RTV, 128 DSV), and a GPU handle is 32 bits in the title's packets. So a heap of
  ours is memory below 4 GiB (CPU handle = GPU handle = address) plus a host heap with the same number of entries;
  entry i of one is entry i of the other. Handle to heap: one 128 KiB table indexed by `handle >> 16`.
- The console's `D3D12_RESOURCE_STATE_PRESENT` is a bit of its own (0x100000), not 0 as on PC; states are masked to
  the host's bits.

## The oracle: the console SDK's own driver, built for the PC
`gdkx-ref\sdk\devpctools` holds `d3d12_xs.dll` (a shim) and `xgs12_pc_xs.dll`: the vendor's user-mode driver as an
"Offline" validated build that runs without a GPU ("NULL GPU (infinitely fast hardware)"). `xstest.exe` put in a
folder without our dll and started with that folder on `PATH` runs against it. Compared (2026-11-29):

| | SDK's PC driver | ours |
|---|---|---|
| descriptor sizes RTV / view / sampler / DSV | 112 / 32 / 16 / 128 | the same |
| descriptor heap memory | below 4 GiB, CPU handle = GPU handle | the same |
| upload buffer: `Map` pointer vs GPU address | the same number | the same number |
| device `m_OutOfLineFlags`; list draw/API limits | 1; null (every call out of line) | the same |
| serialised root signature | DXBC container, same bytes as the host serialiser's | host serialiser |
| `D3D12ConfigureVirtualMemoryX` range | 0x80000000 .. 0x10000000000 | 0x80000000 .. pages x 32 GiB |
| references after creation | queue 2, allocator 2, others 1 | 1 |
| `PresentX` of a texture from a heap without `D3D12_HEAP_FLAG_ALLOW_DISPLAY` | error 0x546F0537, break | accepted |
| `WaitFrameEventX` token; `Signal` | 0; "Signaling on PC build has no effect", break | counts; host fence |
| adapter description | "Xbox One" | the host adapter's |

Its validation messages (`OutputDebugString`, shown by `xlaunch --debug`) are the reference for what a correct
title does; that is how the display-heap rule was found.

**What it does with command lists (asked by the coordinator):** it builds the console GPU's real command stream.
`xstest --packets` prints the first frame's: 244 dwords for one clear and one triangle, type-3 packets setting
context registers (`c0016900 ...`), the driver's own packets for vertex buffers, the pipeline (`4005d808`, the 6
dwords of `ID3D12PipelineState::m_Packet`) and the draw (`4003c300`). `ExecuteCommandLists` returns, `PresentX`
logs "Null GPU present frame n" and returns S_OK, `Signal` is refused. The symbols (pdb beside the dll) show the
layers: `D3d12GraphicsCommandList_*` (API) -> `TinyD3D::*` (packet builders: `SetGraphicsRegister<...>`, `Draw`,
`MakeImage`, ...) -> `CGraphicsCommandQueue::SubmitChain` / `RuntimeKickoffGraphicsCommandBuffer` -> `Hook_*`
(`Hook_CommandListAllocate`, `Hook_CommandListEndRecording`, `Hook_IsNullGpu`, ...) and `DeviceIoControl`; graphics
memory comes through `GMemAlloc`, replaceable with `GMemSetAllocationHooks`. So the seams exist: our allocation
hooks would own all its memory, and the stream is readable at the list's put pointers or at the kick.
What taking the stream instead of the API calls would cost: (1) a second pass over every list (parse, then record
host calls) where the direct translation has none, i.e. the old layer's architecture again, one level lower;
(2) state reconstruction from hardware registers (render targets and textures arrive as base addresses with tiling
modes, blend/depth/raster state as register fields, root constants as shader-register writes) back into host
objects per draw; (3) nothing gained for shaders, which are the console GPU's code either way; (4) this build is
the validated offline one (parameter checks on every call, breaks on errors, no fences) and it is SDK material
that cannot be shipped with the layer. Its value is as oracle and as the reference for what each call means at
register level, which the shader translator needs anyway (register layouts of the shader stages).

## Design: memory and VRAM
Rules of the project: no copying of title memory that a decision at allocation time can avoid; nothing committed
per object; explicit budgets; what the layer keeps per object is counted in bytes.

### What the host can do (measured with `memprobe` on the RTX 5080, driver 32.0.16.2114)
1. `OpenExistingHeapFromFileMapping` over a page-file section works (custom heap, CPU write-back, pool L0, flags
   shared | cross-adapter).
2. A buffer placed over that heap is the SAME memory as a view of the section: the GPU reads what the CPU wrote
   before and after, the CPU reads what the GPU wrote, with no copy of ours anywhere.
3. A reserved buffer's tiles can NOT be mapped onto such a heap (`UpdateTileMappings`: device removed,
   0x887a0001). Tile pools must be GPU-only heaps.
4. An ordinary texture cannot be placed there (E_INVALIDARG); a row-major cross-adapter one can (not the
   console's layout, and sampled out of system memory).
5. `OpenExistingHeapFromAddress` over plain `VirtualAlloc` memory works too.

### Title memory the GPU reads as buffers: shared, zero copies
Console GPU addresses are CPU addresses. Everything the title binds by address (vertex, index, constant buffers,
root views, buffer views in descriptors, placed buffers) is translated through the **address map**
(`region_find`): title address -> region -> `host GPU address = region.host_gpu + (address - region.base)`. Two
table reads (a 256 KiB leaf per 4 GiB of address space, 64 KiB granularity), behind a one-entry cache per list.
A region is a run of title addresses that is one host buffer:
- memory xmem backs with a section: one host heap opened over the section, one host buffer over the heap; every
  run of title addresses that is contiguous in the section is a region (finding 2). No write watching, no copies.
- memory from our CPU-visible blocks (the title's committed upload/readback buffers): one region per block.
Because of finding 3 the regions cannot be made contiguous on the GPU side by tile mappings; contiguity has to
come from how xmem lays views out (below).

### Root views: exact or refused by name (branch rootview, 2026-12-03)
A root CBV/SRV/UAV is a title address; the bind translates it through the address map (`XS_ROOT_VIEW`, xs_list.cpp).
Before this branch every root view that resolved to no host buffer got the zero buffer and its draws ran: shaders read
zeros instead of the title's memory, and a root UAV wrote into an 8 MiB scratch buffer (xmem_vram_test's 16 MiB fill
into a pool whose heap was still opening ran past its end: MMU faults, TDR, two nvlddmkm 153, night4fix 62aefc7). Now:
- **a pool whose heap is still being opened**: the bind waits for the open on the title's thread (`mem::bind_wait`,
  bounded 5 s, as creation calls wait in `pinned_region`; it holds no lock while it waits) and binds the real address.
  The bound is the STALL's (audit fixes): one worker opens the pools in turn, so the first wait that runs out marks
  every pin still pending late, and every later wait on any of them, bind or creation call, returns at once (counted:
  `... more at a pool whose wait had run out`): a stuck open costs one 5 s wait, not 5 s per bind nor per queued pool
  (a pool queued later starts unmarked). Controls `XL_POOL_WAIT_PER_CALL=1` (a bound per call) and
  `XL_POOL_WAIT_PER_POOL=1` (only the pool waited for is marked: N queued pools cost N bounds).
  Counted in the pools line: `root views that waited for a pool N (ms, still not open, more at a pool whose wait had
  run out)`.
- **every other unresolved root view** (a null address; a pool that did not open in time, failed or `XL_POOLS=0`; an
  address no host buffer covers; a root CBV whose host address is not on 256 bytes, which D3D12 cannot bind:
  `D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT`, "subject to buffer address alignment constraints" in the
  ResourceBinding spec) is bound to the zero buffer as a placeholder and remembered on the list (parameter and cause,
  `root_placeholders` / `root_cause`; cleared by a later good bind of the parameter, another HOST root signature,
  Reset, ClearState). Two title signatures of one blob share one interned host signature, and D3D12 keeps the
  arguments when the same signature is set again ("existing root signature bindings do not become stale",
  ResourceBinding spec), so the placeholders stay too (audit fix; control `XL_ROOT_PLACEHOLDER_BY_TITLE=1`, the title's
  pointer as before: a later draw reading the placeholder ran). A draw, mesh draw, dispatch or ExecuteIndirect whose pipeline READS that parameter
  (`Pipeline::root_params_read`: the translated programs' reflection; host DXIL: its PSV0 resources, parameter =
  space - 100; unknown: all) is left out with a named verdict (`root view at a null title address that the program
  reads`, `... in a pool whose heap is not open ...`, `... at a title address no host buffer covers ...`, `root
  constant buffer view not on 256 bytes ...`). A pipeline that does not read it runs: its host program does not
  declare that parameter, so the placeholder is provably never accessed. The check runs once per (pipeline,
  placeholders) on a list (`List::root_memo`, forgotten on SetPipelineState, a root view bind, a signature change,
  Reset, ClearState): an allowed draw then costs one load, no call and no shared atomic; what ran is counted on the
  list and added at Close. ExecuteIndirect whose records carry addresses has its own verdict (`ExecuteIndirect whose
  records carry title addresses ...`).
- **Opt-in `XL_ROOT_VIEW_NULL_READONLY`** (default: refuse; the user's choice after a world measurement): a draw or
  dispatch whose read placeholders are ALL admitted null-address views runs on the zero buffer (reads zeros; never a UAV,
  never another cause), counted apart (`draws/dispatches run reading a null root view placeholder`, one `d3d12_xs root
  view null read:` line per pipeline naming the value, first 64). `placeholder` admits root CBVs only: a constant buffer
  addresses at most 4096 x 16 bytes = 64 KiB, inside the 8 MiB zero buffer. `placeholder_srv` admits root SRVs too: a
  root SRV has no bound, so a read past the 8 MiB would fault on the host (audit 2). On the console a GPU access to an
  unmapped address is a memory exception, so a shipped title most likely never reads them. With the opt-in, the first
  bind line of an admitted view says it runs on zeros, and a mixed refusal names the parameter that refused (the UAV or
  SRV), not an admitted CBV below it. The refused tables and raw-UAV alias copies of a list are forgotten on a HOST
  signature change too (as the placeholders), not on the title's pointer.
- Log, every `XL_D3D_STATS` interval and at exit (what the world run reads to judge picture loss):
  `d3d12_xs root views bound to a placeholder, <cause>: graphics CBV n SRV n UAV n compute CBV n SRV n UAV n; read, left
  out: draws CBV n SRV n UAV n dispatches CBV n SRV n UAV n` (four lines, one per cause), then `d3d12_xs root views:
  frames n; pipelines left out for a placeholder they read: graphics n compute n; ran with a placeholder bound that
  their pipeline does not read: draws n dispatches n; ran reading a null CBV/SRV placeholder (...): ...`. Once per
  pipeline (first 256): `d3d12_xs root view refusal: <graphics|compute> pipeline <key> (<ptr>) left out from frame n on:
  it reads root parameter i, a root <kind> bound to a placeholder (<cause>); reads mask, placeholders` (key: compute =
  program key, graphics = the record's name / first stage's key). Once per cause: the first bind with its title
  address. XsTestCounter `root_view_<null|pool|region|misaligned>`, `root_view_refused_<cause>`, `root_view_unread`,
  `root_view_null_read`, `root_view_pipelines`, `mem_bind_waits`, `mem_bind_wait_timeouts`, `mem_bind_wait_late`.
- What the world showed before (lead-night3 w1, 2,330 frames): 14,362 zero-buffer root views, of them 1 unresolved
  address (an ALIAS range), 0 misaligned CBVs, 0 pools still opening: ~6 per frame are NULL addresses the title binds.
  Whether their programs read them (draws now left out) is for the next world run to show (the refused counters).
- Fixture: `xmem_vram_test --root-view` (a root UAV into a pool held unopened by `XL_POOL_TEST_HOLD`, byte-compared;
  a root UAV at a plain host allocation and at 0 left out; a null root SRV the program does not read runs; a CBV at
  +16 classified; bind cost; audit fixes: (g) a pool held past a 300 ms test bound (`XL_POOL_TEST_WAIT_MS`): the second
  bind returns at once; (h) two title signatures of one blob: the placeholder stays; (i) a null root SRV the program
  reads: left out, or with the opt-in run on zeros; (j) the memo forgotten on SetPipelineState and on a bind; (k) the
  cost of a dispatch with an unread placeholder); audit 2: (g2) four pools queued behind one held open, one list binding
  into each: one bound in all; (l) a null root CBV the program reads (runs with either opt-in value) and a mixed refusal
  counted by the UAV's kind. Controls, each must fail: `XL_ROOT_VIEW_ZERO=1` (the old behaviour),
  `XL_POOL_WAIT_PER_CALL=1` ((g)), `XL_POOL_WAIT_PER_POOL=1` ((g2)), `XL_ROOT_PLACEHOLDER_BY_TITLE=1` ((h));
  `XL_ROOT_VIEW_NULL_READONLY=placeholder` and `=placeholder_srv` run with their own expectations. Every GPU write in them is at most 1 MiB, inside the 8 MiB zero buffer.
- Not done: binding host address 0 for a null title root CBV/SRV (PC drivers may treat it as a null descriptor; root
  descriptors are raw addresses, so it needs a GPU fixture that proves no page fault first).
- Not covered: a root view into a PAGED region whose run ends before the range the shader touches (root views have no
  size; the host buffer of a paged run is only as long as the run). Pools are one buffer over the whole pool. Since translator 132 the
  routed root SRVs read past the run through the directory (below).

### Root views past their run (translator 132, branch rootfar, 2026-12-05)
The shader side and the proofs: src\shader\README.md "Root views past their run (132)". A routed root SRV reads past
the bytes its bind resolved (its room) through the raw-window directory by title address; this module gives it the
address and the room.
- **Signature** (xs_rootsig.h `append_root_far`, after the channel-class constant): per title root SRV parameter i one
  constants parameter of 3 dwords at b<i>, space 94 (`kHostRootFarSpace`), visibility all, while the signature has
  room (64 dwords, 64 parameters); `RootSignature::far_param[i]` (0xff: none) and `far_mask`. Keyed by the title's
  parameter number, so a translation does not depend on the signature. `XL_ROOT_FAR=0`: no far parameters (the
  signatures, and so the pipeline names, of before 132).
- **Binds** (xs_list.cpp `XS_ROOT_VIEW` -> `root_far_bind`): a root SRV with a far parameter sets {title address low,
  high, room} with every bind: room = the region's bytes from the address (`host_address(..., &room)`), rounded down
  to 4 and saturated at 0xfffffffc; an unresolved bind or a placeholder: room 0 (every read through the directory;
  such draws are still left out by the root-view check, as before). Graphics only unless `XL_ROOT_FAR=all` (compute
  programs are routed only then). Heap-indexing signatures (xs_windows.cpp) keep the values with the view and give
  them again when they re-set the view.
- **Invariant**: a far parameter describes the host view bound at its title parameter, or is zero. A signature change
  to another host signature zeroes its far parameters (`root_far_zero`); setting the same host signature again keeps
  the host's arguments, and so the far values with them (zeroing there would break the invariant).
- **Pipelines**: a stage that routes a root view (`Binding::root_far == 1`) under a signature without its far parameter
  gets the verdict "root view past its run: no root dwords left for the view's address" (offline graphics
  xs_gfxpipe.cpp, stream graphics and compute xs_pipeline.cpp; counted).
- **Log** (with the root-view lines): `d3d12_xs root views past their run (translator 132, XL_ROOT_FAR): derived
  signatures with far parameters n, without n; far parameters zeroed at a signature change n; pipelines refused (no
  root dwords left) graphics n, compute n; binds owned / pinned / paged / BAR / unresolved n / n / n / n / n, with less
  than 64 KiB of room n`, and the per-list counters `root-far binds in ...` of `XL_D3D_STATS`.
- **XL_ROOT_FAR**: unset (graphics), `0` (off), `all` (compute too), `direct` (the A/B arm: the same programs and
  pipelines, room 0xfffffffc: every read direct, as before 132), `always` (room 0: every read through the directory,
  the cost bound; must give the default's picture).
- **T3** (`xmem_vram_test --root-far build\obj\xs\root_far.cdxil`, build.cmd, `XL_ROOT_FAR=all`): a root SRV at
  A + 0xffe0 of a page-mapped range whose pages P0 (A) and P2 (A + 64 KiB) are not neighbours in their home: the bind
  resolves 32 bytes (the four pages were used before, so they stay in their page group instead of the placeholder's
  range home, as in the title's runs of one page); P1, P0's neighbour in the group, is mapped elsewhere and holds a
  marker. The program is the fixture's ACO cook given to DeserializeComputePipelineStateX (the title's descriptor form;
  its native code has the stride bit and keeps the direct path by name). Four lanes copy 64 bytes
  of the view: (a) P2 written by the GPU earlier in the same list, (b) P2 remapped between two submissions of one
  closed list, (c) P2 unmapped (0): all 16 dwords right in each. Control `XL_ROOT_FAR=direct` (the compute program is not
  routed): the first wrong dword at +32, the room, exactly.
- Not covered (S2): root UAVs and CBVs; indirect root-view arguments (ExecuteIndirect records carry title addresses: not
  translated before 132 either); far reads into bytes of host objects with memory of their own (kRegionOwned: the
  home's bytes or 0; the bind counter by region kind shows whether it happens).
- **Unbound under the host signature (rootfar2, Fable audit of rootfar finding 1)**: a draw or dispatch whose pipeline
  routes a root view (`Pipeline::root_far_routed`, per title parameter) that the title has not bound since the last
  change of HOST signature (`List::far_need & ~far_bound`; `root_far_zero` clears `far_bound`, `root_far_bind` sets
  it) is left out by name, verdict "root view past its run not bound under the host signature" (its far constants are
  zero and the host root view is undefined after a signature change in D3D12; reads would go to title address 0 + o).
  Tested in `root_views_ok` with the placeholder test (one AND of two masks per draw). Log: `root views past their run
  not bound under the host signature (rootfar2): graphics draws n (bound earlier in the list n), compute n (n)`, and
  the first 24 cases with the masks. `XL_ROOT_FAR_UNBOUND=run` lets them run (diagnosis). World runs (u1, c1-c3,
  2026-12-05/06): 0 such draws, so this was not the source of the flat triangles; it closes the hole. T3 case (d): a
  bind under signature 1, a change to signature 2 and back to 1 without a new bind: left out (destination untouched);
  bound again: all 16 dwords right.
- **The same far values again** (audit finding 3): `root_far_bind` keeps the values given last per title parameter
  (`List::far_last`, valid where `far_bound` is set) and gives none when they are equal: the cut shadow's constants
  log no longer fills with repeats. Counted as "the same values again (not given)". Not in windowed (heap-indexing)
  lists, whose window copy `s.far_values` is kept by `windows_root_far` with every bind; in the world every routed bind
  is in such a list, so the count is 0 there (c3, before that guard: about 4 % of the binds; f1 after it: 0).
- **Heap-indexing windows** (audit finding 6): `windows_root_far` re-gives far values only on a side that routes
  (`root_far_side`: compute only under `XL_ROOT_FAR=all`).
- **Is the room split consistent? `XL_ROOT_FAR_CHECK=1` (diagnosis)**: each routed bind's (title address, host
  address, room) is kept with its recording and resolved again at submission (`root_far_check_submit`, start of
  `execute`): did the run move, grow or shrink, and does the directory (as `refresh` builds its rows: a home page at
  `raw_home + home_offset`, private or alias-of-private memory through `pinned_region`) name exactly the bytes the
  direct view reads, page by page over the room. Log: `root far check (XL_ROOT_FAR_CHECK=1): ...` plus the first cases.
  World run c3 (200 s, 2026-12-06): 2,551,748 binds; the run moved 0, grew 0, shrank 86, gone 10; 211,186,968 room
  pages where the directory names the direct view's bytes, 0 other, 0 unresolved. So the direct part (bind time) and
  the far part (submission time) of one `xl_rf<i>` read the same memory: `XL_ROOT_FAR=always` and the default can only
  differ by the 86 + 10 binds whose run changed before submission (open: the direct part reads the home's bytes of the
  old run there; the console reads the new mapping). Picture differences between single world runs of the two arms
  are run-to-run differences of the scene (streaming, camera), not of the routing.
- **The black centre square of the 180 s G-buffer dumps is not root far** (rootfar2, s1 rows dump in
  xl-scratch\claude-rootfar2\s1): it is the portal scissor (578,0)-(1778,1358) of 2,040 draws of the frame. The depth
  prepass (list L03, 0 targets + depth) drew all 435 of its draws with that scissor; of the 1,401 G-buffer draws with it
  (6 targets + depth, depth func GREATER_EQUAL) 367 were left out by translator verdicts: "a scalar value that is
  undefined on some paths is read where that matters (s# in s_load_dwordx#)" 272 (records a087f879cba4ef00,
  21d47afe9168cfc4, 6987616414c94f7e, ...), "SCC that is undefined on some paths" 69, "image store to a resource that is
  not a UAV" 34, "image_sample_d_cl on a cube map" 19. Their pixels keep the clear value, and with their depth from the
  prepass nothing behind them can fill those pixels either (inferred: the dump keeps no depth): black holes with
  polygon edges, as large as the refused objects.

### Title memory the GPU reads as textures: one copy at a known point
Console textures lie in the console's tiled layouts and (finding 4) cannot be sampled in place. A placed texture
is a 64-byte record until it is used; then it gets a host texture in a GPU block and ONE upload from title memory
(de-tiled with the SDK's `xg_xs` layout computer, see the coordinator's note in the report). When it is uploaded
again is decided by events, never by scanning: a DirectStorage read that lands in its pages (xcrdapi says so), a
page-mapping call that changes the pages under it, or a CPU write into it after the upload (the pages are made
read-only for the CPU after an upload; the first write faults once, marks the texture stale and lifts the
protection). GPU-written resources (render targets, UAV textures) exist only on the host until the title reads
their memory; their CPU pages are no-access, the read faults, and that is when (and only when) a copy back is made.

### What this needs from xmem (to agree with its author)
1. `xmem_query(address) -> { section handle, offset in section, bytes contiguous from here, protection and
   XMEM flags as the title asked, generation }`: "what is at this address".
2. A callback (or generation counter per 64 KiB page) for every map, unmap, protect and free:
   "tell me what was remapped". `CopyPageMappings(Batch)X` arrives in this module and is passed to xmem the same
   way, since it changes only the GPU's view.
3. Graphics allocations inside the range `D3D12ConfigureVirtualMemoryX` returns (2 GiB .. 32 GiB per 4 MiB of page
   table; 32-bit ones 2..4 GiB), sections created page-file backed and read-write, FEW and LARGE (one per pool the
   title creates), and a virtual range mapped in the order of the section wherever the title did not ask for
   another order: then a pool is one region.
4. Fault forwarding: xmem owns the vectored handler; this module registers ranges (stale-on-write textures,
   GPU-written resources) and gets `fault(address, write)` for them.
5. Its allocator must leave the memory below 4 GiB that descriptor heaps take (we allocate with address
   requirements, so only fixed-address requests of the title can collide).

### Host memory: blocks, budgets, eviction
- One allocator (`vram`) over host heaps of 64 MiB (16 MiB for CPU-visible ones); resources larger than half a
  block get a heap of exactly their size. Resource heap tier 2: buffers and all textures share GPU blocks.
- Nothing is committed per object. A committed resource of the title is a placed resource in a block; an upload or
  readback buffer is not a host object at all but a range of the one buffer that spans its block (its `Map` pointer
  is its GPU address, as on the console; 4 KiB granularity).
- Alignment is asked from the host per resource with the smallest it accepts (4 KiB for small textures instead of
  64 KiB: 100,000 small textures are 0.4 GiB instead of 6.4 GiB). The Agility runtime reports tight alignment as
  supported on this GPU (the system runtime does not); using it for buffers is next.
- Budget: `IDXGIAdapter3::QueryVideoMemoryInfo` (15.2 GiB here); our limit is the budget minus 768 MiB for what is
  not in blocks. Passing it is logged; eviction is the step that follows (not written): host textures of placed
  resources are a CACHE of title memory, so the least recently used (`last_use`, the frame number, 4 bytes per
  record) are simply dropped and uploaded again on their next use. Only GPU-written resources cannot be dropped.
- An empty block goes back to the host unless it is the last of its class.
- Free ranges are sorted lists of 12-byte nodes from one array; allocation is first fit under a lock that only
  creation and destruction take. A draw or a bind takes no lock anywhere in this module.
- **New resources are not zeroed, by design (branch volflake, 2026-12-04).** GPU blocks are made with
  `CREATE_NOT_ZEROED` and freed ranges are refilled, so a new committed texture or buffer may hold what an earlier
  resource left there. That is the console's contract too: its driver takes resource memory from `XMemAlloc` (this
  title installs allocation hooks; without them `XMemVirtualAlloc`, whose 64 KiB / 2 MiB pages the title partition
  returns uninitialised: SDK docs `system-memory-details.md`, `xmemvirtualalloc.md`), and the console's
  `D3D12_HEAP_FLAGS` has no `CREATE_NOT_ZEROED` because nothing is zeroed to opt out of. Render and depth targets
  still get their discard/clear when placed (`target_initialize`, a host requirement, not a content guarantee).
  Tests that check "nothing was written" must zero their resources first (`xstest_volume.cpp` `Zeroer`); build.cmd
  runs `--volume-packing` also with `XL_RESOURCE_RELEASE_NOW=1`, which makes the reuse immediate. Found as an
  intermittent `--volume-packing` failure under GPU load: deferred releases go after a queue point taken once the
  oldest has waited 1 s, so only a test that ran longer than 1 s (a busy PC) reused ranges mid-run (VRAM trace: 0 of
  90 placements at a freed offset in a 2 s idle run; 87 of 90 with immediate release, 13 of 42 cases failing).

### What is kept per object
| | bytes |
|---|---|
| resource record (`Resource`): table, references, host pointer, address, packed description, place, last use, region | 64 |
| descriptor: title-side memory (demand-zero until touched) + host descriptor | 16..128 + host's 32 |
| region of the address map | 40 |
| free range node | 12 |
100,000 placed textures are 6.4 MiB of records; host objects exist only for those in use. Records come from pools
(64 KiB slabs, never returned, reused through free lists). Names (`SetName`) and private data are not kept.

## Frames and presentation
`SetFrameIntervalX` sets the rhythm; origins lie on absolute deadlines (a late frame is followed by a shorter wait;
more than one interval late starts a new rhythm), waited for on a high-resolution waitable timer of the waiting
thread. As the docs say: an origin wait that times out returns S_FALSE, with `PROCESS_TOKEN_ON_TIMEOUT` still handing
out the frame's token; `PresentX` of a frame begun early waits for its origin; `DISPLAY_FLIP` waits until the token's
frame is presented and its interval is over; `DISPLAY_VBLANK` the next tick. The game polls the origin (timeout 0,
`PROCESS_TOKEN_ON_TIMEOUT`), presents and waits for the flip: one frame per 33.3 ms (before, every wait returned at
once and it ran ~250 frames a second). `PresentX` copies the title's texture into the back buffer of a flip-discard swap chain on a
window of ours and presents without waiting for vertical blank (tearing allowed where available). TODO: a second
plane, scaling when the texture is not the swap chain's size, `SuspendX`, frame statistics (S_FALSE = none yet).

Closing the window ends the run (2026-12-04, branch winclose). The picture goes into the title's own top-level window
when it has one (else a window of ours). Before, only our own window's procedure handled WM_CLOSE; the title's window
(class `sgaWindowClass`) got the close in the title's procedure, which passes it to DefWindowProc: the window was
destroyed and the title ran on, presenting into a window that was gone, for minutes with ~20 GB, its GPU slot and the
game-run lock (xl-scratch\user-run-1204\run94.log and serve.log: no "window was closed" line, frames went on, no
top-level window left). Now the title's window procedure is wrapped (`watch_title_window`, the
same character set as the title's; `XL_WINDOW_CLOSE_WATCH=0` leaves it unwrapped), and a close in either window
(WM_CLOSE, or WM_SYSCOMMAND SC_CLOSE: close button, Alt+F4, taskbar) ends the run the way xlaunch's `--seconds` limit
does: on a thread of its own, the exit-report request, at most 3 s for the modules' answers, then TerminateProcess with
0x7fff0002, which xlaunch prints as "the game window was closed". Backstop: WM_DESTROY of the title's window (the
title destroying it itself) ends the run the same way. No other thread is needed: a blocked render thread
delays the end by 3 s at most. Limit: the close reaches the title's window only through the title's message pump; a
pump stalled for more than 5 s makes Windows show its "not responding" ghost, whose close offers to end the program.
Test: `xstest --window-close` (build.cmd; own window, ANSI and Unicode title windows with a slow pump, a title that
destroys its window itself, and a control with the wrapper off whose window DefWindowProc destroys while the child
keeps running: the user's case).

## Shaders: the seam
`shader_ref(stage, bytes)` gives a pipeline's stage: host DXIL passed through (the test title; its shaders follow
the binding rule below), else the translator's record of the console program (`xs_translate.h`). Nothing is
compiled on the caller's thread. See "Pipelines from translated shaders".

## Counters
`log_counters` (at unload, on `XL_D3D_STATS`, through `XsLogCounters`): objects alive/created by kind, host heaps
and bytes used per class, video memory budget and usage, descriptors, record bytes, per-frame averages of draws,
dispatches, pipeline changes, root and table binds, vertex/index buffers, barriers, render target changes, clears,
copies, addresses that resolved to nothing, calls into functions not written.

## The game on this module (phase 2 and 3, 2026-11-29)

State: the title runs its frame loop on this module and presents continuously (75 s runs: 1,800 frames at 33.3 ms,
no device loss, no GPU timeout in the System log, the debug layer silent) with stand-in pipelines (nothing drawn).
Runs: `run\xlaunch.exe --seconds 75` with `XL_D3D_STATS=600`. Until the audio branch lands, the run needs an acphal
that hands out memory: main's placeholders return S_OK without filling `SHAPE_CONTEXTS`, `ApuAlloc`'s pointer or
`AcpHalCreate`'s object, and the title then writes through null (see "Facts for the others").

Phase 3 (branch d3d2): the loader-thread stop at title+0x9DFC18 was the title's int 3 after its PSIN parser (the engine's
binary metadata, title+0x14407E700) failed with "required chunks missing" (status 3) on data that the then unwritten
zlib requests had not filled (main's DirectStorage module fixed it). After that the GPU hung (TDR) on the second
frame: the cause was ours, see "The GPU hang" below.

"Oracle" below is the console SDK's own PC driver (`devpctools`), asked through the same `xstest`; "XG" is the
SDK's layout library `xg_xs.dll`; "docs" the SDK's reference pages; "title" a check the title itself makes.

| Call (table slot) | What the title passes | What we answer | Verified |
|---|---|---|---|
| `D3D12ConfigureVirtualMemoryX` | flags 0, page table 4 x 4 MiB | 0x80000000 .. 0x2000000000 | docs (32 GiB per 4 MiB of table); oracle gives the same start |
| `D3D12XboxCreateDevice` | version 0x20004, ring 1 MiB, scratch 0/0, no GS / tessellation / DXR, flags 0x20 | the device, out-of-line flag 1 | oracle: same flag, same layouts |
| `GetCustomHeapProperties` (26) | node 1, types 1, 2, 3 | custom, pool L0, write-combine (default, upload), write-back (readback) | oracle: identical |
| `CreateCommandQueueX` | 1 direct, 4 compute (pipes 1, 2, 3; pipe 0 queue 1) | host queues | xstest |
| `CreateCommandListX` | flags 0x2 (no automatic kickoffs) | host lists | xstest |
| `SyncBottomOfPipeX` / `SyncTopOfPipeX` (132 / 131) | cache flush masks, no range | nothing to record | docs; oracle accepts the same calls |
| `GetDisplayModeListX` (output 21) | format 0, count then list | 3840 x 2160 at 60 and 30 Hz | oracle: identical list |
| `SetFrameIntervalX` | 33333 us, period 3, twice | a frame every 33.3 ms (the period is pipeline depth, not a multiplier) | docs; xstest timing |
| `CreatePlacedResourceX1` (133) | 0x80B00000: ONE buffer of 174 MiB over its 32-bit graphics range, UAV + indirect, layout undefined | a record | docs |
| `CreateDescriptorHeap` | CBV/SRV/UAV 1,245,184 entries visible; samplers 128 + 128; RTV 4096; DSV 2048; later 3128-entry ones | memory from the title's allocator (below); host heap of 1,000,000 for the big one | title: checks the heap's start (passes) |
| `CreatePlacedRawShaderResourceViewX` (70) | a description + the address of the data: buffers in its pools (R16/R32 views), 1x1 and small textures | a null view of that kind (TODO) | docs |
| `CreateCommittedResource3` (127) | 2 x 3840 x 2160 RGBA8, RT + UAV, heap flag ALLOW_DISPLAY, layout UAV | host texture; its address from the title's allocator, 33,423,360 bytes each | title: budget check passes; XG = oracle's `GetResourceAllocationInfo` |
| `D3D12SerializeVersionedRootSignature` | flags with 0x3000000 (memory-based ABI, compute spill area) | host blob + a tail carrying the console's flags | xstest (both drivers create it) |
| `CreateComputePipelineState`, `CreatePipelineState` (86, stream) | console containers; stream kinds 0 1 2 3 4 5 8 9 10 21 17 12 14 15 16 | stand-in pipelines; every container dumped | host creates them |
| `CreateQueryHeap` (39) | occlusion, 2460 queries, x4, with readback buffers of 19680 bytes | host query heaps | host |
| `CreateCommandSignature` (41) | draw, draw indexed, console type 105 (single dispatch), dispatch, dispatch mesh; no root signature | host signatures (105 as dispatch) | host |
| `CreateSamplerX` (61) | the console's description (filters one by one) | host sampler | docs |
| `RegisterPagePoolX` | 0xE20A00000, 99,776 pages (6.2 GiB) | kept | docs |
| `GetResourceAllocationInfo` (25), `...2` (108) | textures it is about to place, alignment 4096 | the CONSOLE's size and alignment (XG) | oracle: identical for three textures; title asserts on the result |
| `DeserializeGraphics/ComputePipelineStateX` (57 / 67) | from loader threads: root signature, the console GPU's state packet, native instructions + metadata per stage | stand-in without a host pipeline; packet and stages dumped | - |
| `ResetX` (139), `ResourceBarrierX`, prefetch / scratch-space / launch-parameter hints | | Reset, barriers, nothing | docs |
| `Barrier` (List7) | enhanced barriers | the host's, resource pointers translated | host |
| `PresentX` | 1 plane, 3840 x 2160 RGBA8 | copied into our swap chain | picture not judged (stand-ins draw nothing) |
| `Write32BitValueBottomOfPipeX` (71) | its GPU markers: label page 0xE1C800000 (64 KiB, `PAGE_GRAPHICS_NOCACHE`), index then a name hash (0x29a5ee15), per frame | written by the CPU when the list has completed | xstest; oracle takes it |
| `Write64BitValueBottomOfPipeX` (72) | GPU timestamps (flag 1) into an array at 0xD04196xxx, two per frame | host GPU ticks from the queue's clock calibration, at completion | xstest; oracle takes it |
| `Wait64BitValueX` (74) | 0xE1C800000 >= 1 (PFP engine), once per frame, after work in its list | checked at submission (always satisfied so far), else a gate fence; waited before the list | xstest (both kinds) |
| `ID3D12Fence1::GetGpuAddressX` (fence 12) | 4 fences at start-up; it reads the completed value there with the CPU (title+0x4FB0AEC: `mov rdx,[rax]`, compares with -1 = device removed) | 8 bytes of ours; every signal mirrored when the host completes it | xstest; oracle gives a graphics address with value 0 |
| `CreateDerivedGraphicsPipelineStateX` (55) | one blend group (type 2) from stand-ins, ~43,000 in a run, from loader threads | a stand-in (host pipelines would share theirs, groups counted) | xstest; oracle faults on a DXIL source |
| `IASetPrimitiveTopology` | 17 = RECTLIST (console-only), about twice a frame | TRIANGLELIST (counted) | the GPU hang, see below |
| `RSSetShadingRate` (126) | 1x1 with combiners | the host's (VRS tier 2 here) | xstest; oracle takes it |
| `SetPixelShaderDepthForceZOrderX` (75), `OMSetSampleMaskX` (142) | FALSE; all ones | nothing; nothing (anything else is counted) | xstest; oracle takes them; docs |

### The GPU hang (TDR on the second frame) and what fixed it
Every run of the game until 18:42 on 2026-11-29, main's build included, hung the RTX 5080 (`nvlddmkm` event 153,
`DXGI_ERROR_DEVICE_HUNG`, a display driver reset each time; the title then took its device-lost path, title+
0x142474500, because a fence read UINT64_MAX). DRED showed the second frame's lists never starting. Found by leaving
list calls out group by group on the GPU, each run checked against the System log: without
`IASetPrimitiveTopology` no hang. The title sets topology 17, the console's RECTLIST; the PC has no 17 and the driver
hangs on it even with every draw left out (WARP takes it silently, which is why the frame loop ran there). Fixed in
`host_topology` (xs_list.cpp). Found and fixed on the way (each would have made trouble on its own): console barrier
layouts 30-32 (PRESENT is 31 on the console, 0 on the PC); resource flag 0x80 (acceleration structure); placed
render/depth targets used without initialisation (now discarded once when placed); copies out of shader-visible
descriptor heaps (the PC may not read them: CPU-only mirrors); invalid views (console-only formats, formats the
host cannot use for a view kind, planes a texture does not have, depth resources with UAV/RT flags): the runtime
removes the device for one (`DXGI_ERROR_INVALID_CALL` after ~11,000 unpaced frames), now null views (counted). A
lost host device now ends the process with the reason, DRED and the counters in the log.

### What this taught about the title (for everyone)
- **The driver's memory is the title's.** The executable exports its allocator (`__XMemAllocationHooks__`); the
  console's driver takes heap and resource memory through `XMemAlloc` with allocator id 128 and the title decides
  where it lies and checks it. We ask the same way: descriptor heaps with object type 4, 64 KiB pages and
  alignment, 32-bit address, exactly count x entry size (the 38 MiB heap landed at 0x80000000, where the title
  wanted it); committed resources with the console's size from XG, and 2 MiB pages for presented textures (the
  title's callback tells them by the page-size field and stops unless they use up its 64 MiB budget to the last 2
  MiB: 2 x 33,423,360 bytes does).
- **Its descriptor heap is its own memory**: 1,245,184 entries at 0x80000000..0x82600000, across three pieces with
  different protections, and the last 27 MiB of it also lie inside the 174 MiB UAV buffer it placed at 0x80B00000:
  the title (or its shaders) can write descriptors as data. The host allows 1,000,000 entries in one visible heap.
  See "Descriptor heaps larger than the host's" below.
- **Most pipelines arrive without a description**: `Deserialize*PipelineStateX` hands over the console GPU's state
  packet (396 or 388 bytes for graphics, 28 for compute, first words `4005cf00 6c090102`) and raw native
  instructions with metadata per stage, from several loader threads. 512+ in the first seconds; 9 distinct packets
  and 55 distinct stage programs were dumped. Blend, depth, raster state and target formats of these pipelines
  have to be read out of the packet.
- **Textures have no resource objects**: surface textures are raw placed views (description + address).
- The console's layouts and sizes come from `xg_xs.dll` exactly (checked against the SDK's driver).
- Console-only pieces seen: `D3D12_RESOURCE_STATE_PRESENT` = 0x100000; root signature flags 0x1000000 /
  0x2000000; indirect argument type 105; query heap types 9-11; pipeline stream kinds 23/24 (AS/MS; the PC's are
  24/25) and 25-29 (console tuning).

### Facts for the others (phase 3)
- Audio (acphal placeholders on main): `AcpHalAllocateShapeContexts(SHAPE_CONTEXTS*)` must fill the six array
  pointers and APU addresses (the title asks for 350 XMA contexts and memsets them); `ApuAlloc(void**, APU_ADDRESS*,
  size, alignment, flags)` must return memory (2,240,000 bytes, alignment 2048, then 420 MB); `AcpHalCreate(IAcpHal**)`
  must return an object (6 methods: Connect, Disconnect, SubmitCommand, PopMessage, GetNumMessages, Release).
  Returning S_OK without them crashes the title (a write to null + 0x40); returning E_NOTIMPL from the first makes it
  assert at title+0x43ad94e. A scratch acphal doing just that (bump allocator below 2 GiB, an object without messages)
  carried the frame-loop runs; it is not in the tree.
- DirectStorage fences: signalling a fence through its table (`fence->Signal(v)`) is all it takes; when the title has
  the fence's address, its memory follows at once.
- Console enums that differ from the PC's (a diff of the two headers): barrier layouts 30-32, resource state PRESENT
  (0x100000), resource flag 0x80, primitive topologies 6 and 17-32, the console's own formats. Sync and access bits
  are the PC's.
- `GetCopyableFootprints` answers with the console's 256-byte placement; this host reports
  `OPTIONS13.UnrestrictedBufferTextureCopyPitchSupported`, so copies at such offsets are legal here.
- XMemAlloc object types (docs `d3d12x-xmemalloc-objecttypes.md`): we take descriptor heaps and committed resources
  as type 4 (Resource) and the title's allocator places both where it wants; presented textures would be 19
  (Presentable) on the console, but the title's callback tells them by their 2 MiB pages and accepts type 4.
- xlaunch writes `run\gulfstream.log` anew for every run.

### Shader containers for the translator
With `XL_SHADER_DUMP=<folder>` every container given to pipeline creation is written once as
`<32 hex digits of its HASH part>.<vs|ps|gs|hs|ds|cs|ms|as>.bin` (826 so far), and for offline pipelines
`<16 hex of FNV-1a 64>.<stage>.gpu` (instructions), `.<stage>.meta` (their metadata, under the instructions' name)
and `<16 hex>.packet` (the state packet). A console container is told from host DXIL by the `XDAT` directory in its
DXIL part (both have a DXIL part). Translations are looked up as
`%XL_SHADER_CACHE%\<32 hex>.<stage>.dxil`; when the shader library's `translate(container, stage, options)` is on
main, `shader_for` in `xs_shader.cpp` is the one place that calls it. A pipeline without translated shaders is a
stand-in: it is not given to the host, and a list that has it set leaves its draws and dispatches out (counted as
"draws left out").

### Descriptor heaps larger than the host's
The title's visible heap has 1,245,184 entries; this driver allows 1,000,000 (1,048,576 is refused too). Entries
0..398,975 keep their index on the host; a table reaching beyond is copied into a bind ring at its bind (section "The
bind ring", branch world; the mapping meant to replace it: section "Heap windows", a design). Still open: the entries
inside the title's UAV buffer (descriptors written as data), and heap-indexing programs (`ResourceDescriptorHeap[i]`) with an index beyond the host part (they would need the ring's
copy too; none seen).

### Cost per call
Every table function is timed per thread (`xs_cost.h`); `XL_D3D_STATS=<n>` prints, each n frames and at the end,
the time inside our functions per frame per thread and the costliest slots. xstest: 22 calls and 0.13 ms a frame
unpaced, of which `PresentX` 0.106 ms (copy + present + wait), `ExecuteCommandLists` 11 us, `Reset` 2.3 us,
`Close` 2.2 us, `ClearRenderTargetView` 1.5 us, `ResourceBarrier` 0.74 us.

The game's frames (2026-11-29, RTX 5080, 600 frames at 33.3 ms, stand-in pipelines, after start-up):

| thread | calls per frame | us per frame in our functions | costliest slots (time per call) |
|---|---|---|---|
| render (records the lists) | 140 | 56 | ResetX 4 x 4.1 us, Close 4 x 2.5, Barrier 6 x 1.2, ClearRenderTargetView 1 x 4.9, Reset 1 x 4.1, OMSetRenderTargets 3 x 0.7, SetDescriptorHeaps 5 x 0.4, CreatePlacedRawShaderResourceViewX 2 x 0.8 |
| present (submits, presents) | 8 | ~320 without the pacing wait (33,327 with it) | PresentX 1 x 33.27 ms = 32.95 ms waiting for the frame's origin + ~0.32 ms copy, present and the copy's fence; ExecuteCommandLists2X 2 x 21.7 us; Signal 2 x 7.8 us; WaitFrameEventX 2 x 0.25 us |
| loader threads | 0-14 | 0-24 | DeserializeGraphicsPipelineStateX ~1.9 us, CreateDerivedGraphicsPipelineStateX 0.3-0.7 us, CreateShaderResourceView 6-80 us (host realisation of placed textures) |

Per frame the title records about 4.9 pipeline changes, 10 table binds, 8.5 vertex buffers, 7 barriers, 3 render
target changes, 1 clear, 10 draws (left out: stand-ins), 14 addresses that resolve to nothing yet (title memory not
bound), 3 memory-value writes and 4 timestamps, 1 GPU wait. Not timed: the completion thread (one wake per
submission with writes) and our present copy on the GPU. Cheapest next: the present path (copy + host Present +
waiting for the copy's fence, ~0.3 ms) and ExecuteCommandLists2X (two per frame, 21 us each, most of it the host's).

### Memory counters and leaks
At the device's last release and at exit the log has: objects alive/created by kind, host heaps and bytes in use
by class, title memory taken through `XMemAlloc` (heaps, resources), descriptors, our own pools, swap chain
buffers. When the device is released the swap chain and every empty block go back to the host and one line says
whether everything returned. xstest: "0 objects alive, host heaps 0 bytes (0 in use), title memory 0 bytes,
descriptors 0, swap chain buffers 0: everything returned" (0.56 MiB of record pools stay for reuse, by design).
Where resource memory is placed is behind three functions, so that the unified memory design can replace it:
`vram::place` / `vram::release` (host side), `title_memory_for` (the title's address for a committed resource) and
`heap_memory` (descriptor heaps), all in `xs_vram.cpp` / `xs_resource.cpp`.

## Pipelines from translated shaders (phase 4, branch pipe, 2026-11-29)

### Design and what it costs
- **Creation records, the pool builds.** Every pipeline call (`CreateGraphicsPipelineState(X)`, the stream form,
  `CreateComputePipelineState(X)`, `Deserialize{Graphics,Compute}PipelineStateX`, `CreateDerivedGraphicsPipelineStateX`)
  makes a record, copies what the call only lends (input layout, host bytecode), finds or makes the translator's
  record of each program (one per distinct program for the process: hash lookup; the title's bytes are copied the
  first time and freed once translated) and hands the pipeline to a pool of builder threads (cores - 2, below normal
  priority). A builder translates (`xs::translate` / `xs::translate_offline` through the translator's on-disk cache:
  a file read on the second start), builds the host pipeline with the title's state and publishes it. Cost on the
  title's threads (cost table, warm start): `DeserializeGraphicsPipelineStateX` 0.8-1.3 us (was 150-350 us),
  `DeserializeComputePipelineStateX` 15-65 us (the program record and the copy of code + metadata + packet), derived
  pipelines 0.2-1 us.
- **Pending, real, stand-in.** A list that sets a pipeline still being built leaves its draws out (counted:
  "pipeline still being built"); nothing waits and nothing compiles inside a frame. A stand-in (translation refused,
  host refused, no reader for its stages) has no host object at all (before: one stand-in host pipeline each, 28,000
  of them) and a verdict; its draws are counted by that verdict. Derived pipelines use their base's host pipeline
  (a reference on the base; its state decides; TODO the replaced state groups, the title replaces blend).
- **Pipeline library.** Host pipelines come out of one `ID3D12PipelineLibrary1`, `<cache>\xl_pipelines.<vendor><device>.lib`
  (named by a 128-bit hash of the root signature, every stage's DXIL and the whole state). A saver thread writes it
  when the pool is idle (at most every 5 s, every 30 s while busy): the title is ended, not shut down. Measured: the
  first GPU start compiled 381 host pipelines in 366 s of builder time (14 threads; the wave-model compute programs
  are slow to compile for the driver); the second start loaded all 393 from the library, 0 compiled, 2.0-2.4 s of
  builder time in all.
- **Per-list state.** Graphics and compute pipeline state are separate (they were one flag); a draw costs one byte
  compare before the host call.

### Binding (what the translator's binding rule needs from this module)
- **Root signatures are derived** (`xsb::derive_root_signature`): the host blob our serialiser made for the title is
  read back, `xs::derive_host_root_signature` sets registers and spaces (space 100 + parameter, static samplers in
  space 99), the result is serialised and created; root arguments pass through unchanged. Tables are made
  **covering**: each table of the derived signature is unbounded ranges at offset 0 (SRV, UAV and CBV, or samplers):
  register k of the table's space is heap entry start + k, exactly what the console's code reads, whatever ranges
  the title declared. Needed because the title's offline compute programs read table entries its root signatures do
  not declare (a table declared as SRV, UAV, CBV read as SRV 0, UAV 1 and 2, CBV 3; the host refused 298 pipelines
  before). Range flags volatile (the console makes no static promise). The debug layer takes it (xstest, WARP).
- **Channel classes** (translator 60, `src\shader\README.md` "Channel class"): every covering SRV range has a twin in
  space 200 + parameter (same entries, same registers: the uint4 declaration of compute Texture2D reads the code gives no
  channel evidence for), and one root constant (b0, space 95) is appended after every other parameter (`class_param`;
  0xff when the signature has no dword left: such programs get the verdict "channel-class reads need a spare root dword").
  `bind_channel_classes` (xs_list.cpp) sets it before every dispatch of such a program from the heap's float-channel bits
  (`bound_float_views`, the bits `integer_texture_conflict` reads). This replaced the refusal "integer Texture2D load
  bound to a backed float-channel SRV" for those reads (the world's deferred lighting, branch picture). Counters at exit:
  `channel classes: N dispatches set (M with a float view)` and per program in the translator's summary line.
- **Graphics channel classes** (translator 106, branch gtwins, `src\shader\README.md` "Graphics channel-class twins"):
  pixel, vertex and mesh programs declare typed-buffer and Texture2D loads of fixed tables both ways too. Both stages
  share the dword: pixel bits 0-15, vertex / mesh bits 16-31 (`TypedViewWord::band`; a word never mixes two stages'
  numberings). `check_twins` (xs_translate.cpp) verifies the numbering for compute, for offline graphics records
  (xs_gfxpipe.cpp) and container pipelines (xs_pipeline.cpp); a mismatch is the pipeline's verdict. At every draw
  `typed_views_ok` packs the bound views' float bits of each twin word at its `first_bit` (as for compute) and sets
  them with `hs::constants(l, false, class_param, ...)` (through the cut shadow: the first draw after a list cut
  gets it too; audit F1); the submission revalidation (`TypedChecks`) covers the twin
  slots like any typed slot, so a view rewritten to the other class between recording and execution leaves the list
  out by name ("changed channel class before execution"). Refusals of draws are counted per reason like compute's and,
  at exit, `d3d12_xs typed views, graphics (translator 106 twins): N draws selected twins (M with a float bit); of the
  refusals above graphics: ...` (draws counted in `ListCalls`, summed at Close: no shared atomic per draw; audit F8).
  A static table (no volatile range) exempts a word from the submission check only up to the entries its signature
  declares; a word reaching past them is checked like a volatile one (audit F5, the raw-UAV rule; compute too). A twin slot whose bound float view is sRGB or BC1-5 (heap plane
  `Decoded`, written where the view is made and carried with every copy) adds the conversion gap "sRGB or BC1-5 view
  loaded through a channel-class twin (decode not bit-exact)": served and counted (`d3d12_xs conversions:` at exit),
  refused by name with `XL_UNEMULATED_CONVERT=refuse` (audit F4, the user's decision). BC7_UNORM_SRGB counts too (audit
  N1). Limit (audit N2): the decoded gap is judged as bound AT RECORDING; a volatile direct table rewritten from a
  plain view to an sRGB/BC view between Close and ExecuteCommandLists is not recounted (the arm is still right: the
  plane never selects an arm). Test:
  `xstest --windows gtwins` (case 13), run by build.cmd with each arm marked (`XS_TEST_MUTATE=twin-float / twin-uint`;
  this GPU returns a view's bits through either declaration); control: the marked run with `XL_TEST_CLASS_FLIP=1`
  (tests only: every twin word gets the other class) must fail case 13.
- **Compute channel classes for every exact typed access** (translator 107 = 104 of branch ctwins on main 106, F1; `src\shader\README.md`
  "Compute channel-class twins for every exact typed access"): compute twins now also cover stores and loads with
  evidence, read-write UAVs, Texture1D / 1D and 2D arrays / Texture3D SRVs / typed buffers, textures used both ways and
  programs with heap-indexed typed views. `check_twins` admits these kinds for compute (Texture3D UAVs only as volume
  stores). The dispatch path is unchanged: `typed_views_ok` packs the float bits per twin word and sets the dword through the host shadow (`hs::constants`, audit F1); the
  submission revalidation covers the new twin slots. The sRGB / BC1-5 gap of the float arm (audit F4)
  and the declared-span rule (F5) above apply to compute twins alike. Test: `xstest --windows ctwins` (case 14), with
  `XS_TEST_MUTATE=twin-float / twin-uint` (loads and stores marked) and the control `XL_TEST_CLASS_FLIP=1`, which now
  flips compute dispatches too and must fail case 14. `XsTestCounter` adds `typed_uav_float_refused` /
  `typed_uav_uint_refused`.
- **Table extents at dispatch** (translator 66 / hdrprod): the title binds generic root signatures to programs that
  read further into a table than the signature declares (the HDR producer `e7c9a221c8ed1615` runs under the mip
  chain's root `6ea7c688d1520842`, root 1 declares 10 entries, the program reads 23: the console reads a table by its
  base address, and the covering tables make that exact). A bound table's span (descriptor identities in
  `descriptor_sync`, the bind ring's copy, channel and d16 evidence) is max(declared, read by every built program of
  the signature); a bind recorded before the program was built and widened the signature therefore made only the
  declared entries current (frame 1437 of dark3: entries 19-22 stale). `Pipeline::view_extent` (highest entry + 1 per
  table 0..7, from the reflection in `gfxpipe_program_check`) is compared with the bound span before every direct and
  indirect dispatch (`table_extent_bound`, xs_list.cpp): a shorter span leaves the dispatch out with the verdict
  "compute table bound shorter than its program reads", counted at exit (`compute tables bound shorter than their
  program reads`). It can only happen in the recording during which the program became ready.
- **Castable R32 targets** (translator 66 / hdrprod, `src\common\xs_cast.h`): R32-family textures with unordered access
  are made with a castable list (R32_FLOAT/UINT/SINT, R9G9B9E5_SHAREDEXP) on the enhanced creation paths
  (`CreatePlacedResource2`, `CreateReservedResource2`) when OPTIONS12 has relaxed format casting; the record keeps
  `kResourceCastable`, and `texture_view` gives R9G9B9E5_SHAREDEXP views of them the host texture instead of a null view
  (the HDR producer packs R9G9B9E5 texels with integer stores into an R32_UINT target, entry 19). Proof: `xshader_gputest
  --r9e5-proof` decodes all 2^32 patterns through such a view on the GPU and 65,536 of them on the CPU; the null view
  (the old result) fails it. `XL_CASTABLE_TARGETS=0`: no list (the control). Textures made through the legacy paths keep
  no list and their cross-family views stay null (counted, first eight logged with their formats).
- **Heap indexing**: a program whose reflection asks for `ResourceDescriptorHeap` / `SamplerDescriptorHeap` needs the
  title's own root signature to have the `*_HEAP_DIRECTLY_INDEXED` flag (passed through); otherwise a stand-in with
  that verdict (none seen). Shader model 6.6 is in the DXIL already.
- **Descriptor heaps**: host heaps keep the title's order (entry i = entry i, as before); shader-visible ones start
  with a null SRV (or a point sampler) in every entry, so that an entry the title never wrote reads zeros instead of
  whatever was in the heap. Samplers: `CreateSampler` and `CreateSamplerX` (16-byte console entries, translated
  filter by filter) write the heap and its CPU mirror (CreateSamplerX did not write the mirror before).
- **Title memory not backed yet** (the unified-memory work): views in tables were null views already (counted in
  `views made null`); root CBV/SRV/UAV at such addresses bind a zero buffer (8 MiB, one for reads, one for writes)
  only as a PLACEHOLDER since branch rootview (next section): a draw or dispatch whose program reads it is left out by
  name; tables that cannot be served (a handle in no heap, the bind ring
  full) bind the heap's null block (branch world; before: entry 0 of the heap, or left unset); indexed draws whose index buffer is not backed are left out; vertex buffers become null views (zeros). All
  counted per frame.

### Rectangles (console topology 17, pipelines of topology type RECT 19)
An index expansion cannot make the fourth corner: it exists in no buffer, every output of the vertex program would
have to be extrapolated. So the builder puts a geometry stage behind the translated vertex program of every RECT
pipeline (known at creation, nothing decided per draw): generated HLSL from the vertex program's output signature,
compiled once per signature on the pool through the translator's DXIL content cache (`xs::compile_hlsl`: keyed by
the DXC binary, the arguments and the whole generated text, verified on read, written atomically; the private
`rect_<hash>.gs.dxil` files, keyed by the struct text only, are gone, AUDIT-fable F3); it finds the corner vertex (shares
x with one, y with the other), adds a + b - corner for every float output and emits the rectangle split along the
corner's diagonal (both triangles start at the corner). xstest draws three corners and checks both halves: PASS on
the RTX 5080 and WARP; `XL_RECT_GS=0` fails, as it must. The game's RECT pipelines are offline graphics pipelines
(stand-ins), so no game rectangle has run through it yet ("rectangle pipelines 0").

### The game with real pipelines (RTX 5080, 80 s runs, warm caches, main's runtime merged)
| | |
|---|---|
| pipelines | 28,212 made: 25,450 offline graphics, 2,689 offline compute, 53 compute (containers), 20 stream graphics; 43,070 derived |
| real | 393 (the 20 stream graphics pipelines, which all share one clear vertex program, and 373 compute); stand-in 27,819 (verdicts in the log, `d3d12_xs verdict:` lines) |
| programs | 2,735 distinct (all compute and the 2 stream programs), 384 translate, 2,351 refused by the translator |
| per frame | ~12 draws and dispatches recorded: 1 draw runs on the host (a full-screen clear quad), 10.4 left out (offline graphics stand-ins), 0.95 dispatches left out (translator verdict "operand scc read as a 64-bit value") |
| the one draw | vertex program reads its corners and colour from a root SRV at title memory, bound to the zero buffer: draws nothing |
| frames | 2,059 presented in 80 s at 33.3 ms, no device loss, no nvlddmkm event (also 70 s on WARP with the debug layer: no error at draw time) |
| pictures | `xl-scratch\pipe\frames\frame_00{20..80}s_*.png`: all black (0.00 % of pixels not black) |

Cost table (time in our functions per frame, the game's frames after start-up; before = main 6e73fa1, stand-ins):
| thread | before | now |
|---|---|---|
| render (records the lists) | 53.2 us, 140 calls (ResetX 3.9 us, Close 2.5, Barrier 1.15, ClearRenderTargetView 4.3) | 57.8-62.5 us, 140-148 calls (ResetX 4.1-4.3, Close 2.6-2.9, Barrier 1.15-1.28, ClearRenderTargetView 4.2-4.7, DrawInstanced 0.75-0.83 with 1 of 3 to the host) |
| present (submits, presents) | 33,328 us paced; ExecuteCommandLists2X 21.7 us x 2, Signal 7.8 | 33,328 us paced; ExecuteCommandLists2X 20.6-22.5 x 2, Signal 7.2-8.4 |
| loader threads | Deserialize graphics 150-350 us, compute 180-350 us | Deserialize graphics 0.8-1.3 us, compute 15-65 us |
The render thread's +5-9 us: the draw that now reaches the host, the zero-buffer root view, and 8 more title calls
per frame since main's runtime (148 against 140).

### Offline graphics and mesh pipelines as host pipelines (branch gfxpipe, 2026-11-30; `xs_gfxpipe.cpp`)
`DeserializeGraphicsPipelineStateX` (25,450 calls in the title) and the 43,071 pipelines derived from them are real
host pipelines now, from the translator's reader of the console packet (`xs::translate_offline_graphics`).
- **Creation** (title's thread): every blob the call lends is hashed (`pcache::hash64`); the pipeline's INPUTS record is
  found by content (packet, pipeline metadata, code + metadata per stage); a new record copies the packet and metadata
  and interns the stage blobs (refcounted, freed as soon as the record is translated: peak 13-24 MiB held, 0 at the end).
  25,450 calls -> 25,208 records, 40,730 distinct stage blobs.
- **Builder** (pool): translates the record once (translator cache: 49,099 stage files read, 0 translated), converts
  `GraphicsState` into host descriptions (blend, sample mask, raster, depth-stencil with depth bounds, RT/DSV formats via
  `host_format`, samples, strip cut, topology; RECT through the rectangle geometry stage), keeps ~500 bytes per record
  (19.6 MiB for all) for derived pipelines, and asks the persistent cache for a VS+PS or MS+PS host pipeline named by its
  whole description. Input layout = the translated vertex program's `refl.vertex_inputs`.
- **Checks before the host is asked** (each a verdict, no debug-layer error): bindings against the title's root signature
  (`RootSignature::layout_params/param_kind`, filled by `root_layout`; also for container and compute programs via
  `gfxpipe_program_check`), static samplers by count, immediate samplers (space 98), heap flags, render-target formats
  the host cannot render to (`CheckFeatureSupport`, e.g. R9G9B9E5), console-only depth formats, mesh->pixel linkage by
  component masks (ISG1 always-read vs OSG1/PSG1 never-written), no DSV format where nothing tests/writes depth.
- **Derived pipelines** apply their state groups (depth-stencil, raster, blend, sample mask; the console-only groups are
  ignored and counted); the replaced groups are interned. They are LAZY (`XL_GFXPIPE_LAZY=0`: eager): built at their first
  bind, because their host descriptions are nearly all distinct (an eager start compiled 39,000 of them in 100 s).
- **First-bind promotion**: `pipeline_use` (xs.h) promotes a pending pipeline the moment a list binds it: its builder job
  goes into the pool's first-bind FIFO (`xsb::submit_urgent`), which workers drain ahead of background translation.
  With at least two builders, one serves first binds exclusively so cold startup work cannot occupy the whole pool.
  Journal replay uses all builders. `pcache_test builder-reserve` verifies progress while a regular builder is held.
  The host compile moves to the head of its compile queue. `pcache_test builder-order` holds a worker, enqueues
  three first binds and a background job, and checks the order after release. The old builder deque reverses the first binds.
- **Compile threads and the compile gate** (superseded in part by "Process commit, measured": the gate now budgets
  the compiler's measured memory, one compile at a time may be heavy, runaways are parked and listed) (`xs_compile.cpp`,
  `pipeline_host_async` in xs_pipeline.cpp): a builder
  loads what the cache file holds itself (`pcache::pso_known`); compiles go to `XL_PIPELINE_COMPILES` (default 4) compile
  threads, graphics before compute, compute on at most half of them (a wave-model compute program compiles for up to
  47 s and its compile took the process's commit from 2.9 to 7.9 GiB). A compile beyond the first waits while the
  SYSTEM's free commit is under `XL_PIPELINE_COMPILE_RESERVE_MB` (8192). A first version gated on the PROCESS's private
  commit and blocked builders: the title's own commit grows past any such budget (16-31 GiB at 100 s, with or without
  offline pipelines: A/B with `XL_GFXPIPE=0`), so compiles ran one at a time behind 30-47 s compute compiles and every
  builder waited: records stopped at 10,241 in every run until this was changed.
- **Mesh draws**: `DispatchMesh` / `DispatchMeshX` (list table entries set by `gfxpipe_list_table_init`); the console's
  counts are one-dimensional, X not bound by 64K (SDK docs "Mesh Shaders on Xbox Series"); counts the host cannot take
  and amplification launches are left out and counted. Indirect `DISPATCH_MESH` signatures are gated by the graphics
  pipeline (they were gated by the compute one).
- Switches (compile memory: `XL_PIPELINE_COMPILER_MB`, `XL_PIPELINE_COMPILE_LIGHT_MB`, `XL_PIPELINE_COMPILE_HARD_MB`,
  `XL_PIPELINE_COMPILE_GUESS_MB`, `XL_PIPELINE_COMPILE_GROWTH_MB`, `XL_PIPELINE_HEAP_COMPACT`, `XL_COMMIT_CENSUS`;
  "Process commit, measured"): `XL_GFXPIPE=0` (all offline graphics pipelines stand-ins: the A/B control), `XL_GFXPIPE_LAZY=0`,
  `XL_GFXPIPE_TRACE=<n>` + `XL_GFXPIPE_DUMP=<folder>` (records from the n-th: start/end lines and their inputs),
  `XL_GFXPIPE_TRACE_NAME=<hex[,hex...]>` traces selected records through first bind, builder, host cache and verdict,
  `XL_PIPELINE_COMPILES`, `XL_PIPELINE_COMPILE_RESERVE_MB`.

Proof: `xstest --offline <folder>` (material: `test\xstest_cook.cmd <folder>`: the SDK's compiler + PC driver cook
`test\xstest_offline.hlsl`): an offline vertex pipeline (9 vertices, 3 triangles of both windings) and an offline mesh
pipeline (`DispatchMesh(3, 1, 1)`, the group number used) against the same HLSL compiled for the host: 86,300 and 64,553
values written, **0 differ**, on WARP with the debug layer and on the RTX 5080; the negative control differs (21,575).

The game (RTX 5080, 100 s, start.pad, warm translator cache, `xl-scratch\gfxpipe\runs\gpu12final.log`):
| | |
|---|---|
| offline graphics | 25,450 made: real 10,539 vertex + 3,127 mesh (24 rectangle) = 13,666, stand-in 11,788 (verdicts below) |
| all pipelines | 28,213 made, real 13,809, stand-in 13,775, pending 629 (compute compiles of a cold cache); 43,071 derived lazy (4 bound) |
| per frame | 31.1 draws run on the host (was 1), 1.3 left out (stand-in: a static sampler the root signature lacks), 0.0 pending |
| frames | 2,883 at p50 33.4 ms, p99 34.0 ms (34.4 while pipelines were built), max 1,572 ms (a start-up frame) |
| render thread | 165-199 us per frame in our functions (363 calls; SetPipelineState 0.8-0.9 us) |
| host pipelines | 13,490 loaded by builders from the cache file (0.2 ms each), 1,073 compiled (3.3 ms each, longest 54.7 ms) |
| memory | the title's bytes held: peak 24 MiB, 0 at the end; records 19.6 MiB; host DXIL 18.3 MiB in 2,118 modules; VRAM 4.2 GiB used of 15.2 GiB |
| commit | process private 30 GiB at 100 s (A/B off: 23.6 GiB; the title's), system free commit down to 3.2 GiB; system commit before/10 s after the run: 22.6 / 22.5 GiB |
| device | no loss, no nvlddmkm event (GPU with and without DRED and the debug layer) |
| pictures | `xl-scratch\gfxpipe\frames\gpu12final\*.png`: all black (0.00 % not black), as before |

Not done / open:
- WARP with the debug layer loses the device after ~50 frames; GPU-based validation shows a pixel shader reading a CBV at a
  table entry that holds an SRV (heap index 491375; the console has one kind of buffer descriptor for both). The GPU
  runs do not lose the device; on WARP it is undefined behaviour. Needs a decision on buffer descriptors read as CBVs.
- The title's loader threads spend 0.6-2 ms per `Deserialize{Graphics,Compute}PipelineStateX` (also with
  `XL_GFXPIPE=0` and in the compute path): reading the lent bytes (hashing 14.2 s, copies 7.4 s for 25,450 calls) runs
  at ~50 MB/s, which looks like first-touch faults of title memory (not measured further).
- Black picture: 1.3 draws per frame are stand-ins (static/immediate samplers), and 544 pipelines use D16_UNORM_S8_UINT
  (console format 118), which has no host format yet (resources and views too).

### Translator gaps, by what they cost (for the shader engineer)
1. **Offline graphics stages: no reader.** 25,450 pipelines (+ their 43,070 derived), 10.4 draws per frame, i.e.
   every draw of the frame but the clear. `DeserializeGraphicsPipelineStateX` passes PS + VS, or PS + GS (NGG:
   vertex work in the GS stage, 7,498 of the dumped stage blobs), with stage metadata in a format other than the
   compute one (header word 2 instead of 0x403) and a 388/396/472-byte state packet. A fresh dump with real bytes
   (the old one was taken before the zlib requests filled them): `xl-scratch\pipe\dump` (9,991 ps, 7,498 gs,
   1,340 vs, 2,680 cs stage programs with metadata, 6,328 packets). The module needs from the translator:
   `translate_offline` for these stages, and the input layout / vertex fetch (there is no input layout in the call:
   it is in the packet or the fetch stage `FS`); the module then decodes blend/depth/raster/target formats from the
   packet (TODO here).
2. Offline compute programs (2,351 of 2,689 refused), by pipelines: `operand scc read as a 64-bit value` 843 (and
   0.95 dispatches per frame), `s_nor_b64` 402, `s_mulk_i32` 148, `s_pack_hh_b32_b16` 114, several static samplers
   108, `s_bitcmp*` 76, an s register the root layout does not describe 74, `image_store` with tfe/lwe/d16 57,
   `s_pack_ll` 49, `v_addc_co_u32` in the wave model 35, s register holding a descriptor word 31,
   `buffer_atomic_add` 29, `s_wqm` outside the quad model 28, `s_not_b64` 28, descriptor words from several loads
   27, `v_fma_mix_f32` 25, pointer in root constants 24, `v_cubetc_f32` 21, `v_writelane_b32` 18, `v_swap_b32` 14,
   DXC refuses the HLSL (undeclared `xl_p<n>_r...`) 13 and (validation, `Derivative` opcode in compute) 8, and a long
   tail (`d3d12_xs verdict:` lines).
3. 8 offline compute pipelines bind a static sampler (s2/s3/s12, space 99) their root signature does not have (0
   static samplers): the "immediate sampler" built from constants needs a sampler the host signature can carry.

### What the memory work must provide first (by how many draws need it)
1. **Root SRV/CBV at title addresses** (the zero buffer now): the frame's one host draw (the clear quad: its corners
   and colour are in a root SRV); 1 per frame, and every root view the stand-ins would bind.
2. **Vertex and index buffers in title memory**: 10.4 vertex-buffer sets and 2.9 index-buffer sets per frame are
   unresolved (13.2 unresolved addresses per frame in all); every offline graphics draw needs them once it is real.
3. **Placed raw SRVs (textures)**: every raw view (hundreds per run, 2 per frame) is a null view; textures of every real draw.
4. **Placed buffers / UAVs** (4,031 SRV and 1,961 UAV null views per run, the 174 MiB UAV buffer at 0x80B00000) for
   the compute passes.
5. Descriptors beyond the host heap's 1,000,000: 3.2 table binds per frame point there (bound to entry 0 now).

### Persistent caches (branches pcache, cache2; 2026-11-29/30)
Files: `xs_pcache.h/.cpp` (host pipelines: names, intern, the cache file, the journal), `xs_pipeline.cpp` (names built
from the whole host description, journal records, the warm-up `warm_pipelines` / export `XsWarmPipelines`),
`xs_resource.cpp` (root signatures interned, journalled, primed in the journal's order), `xs_translate.cpp` (DXIL
interned, programs handed to the journal, pool timing, `XL_PIPELINE_SALT`), `xswarm.cpp` (the warm-up tool),
`test\pcache_test.cpp` (the file and the journal across processes), `test\pcache_probe.cpp` (driver behaviour).

- **Cache file, format 2** `<cache>\xl_pipelines.<title>.<vendor><device>.<umd driver>.pcache`: header (title, adapter,
  subsys, revision, driver, runtime; starts; a generation +1 per write; hashes of header, index and payload), index
  (name, last start that used it, flags, blob range), payload = one cached pipeline blob per entry (GetCachedBlob,
  created again through a CACHED_PSO sub-object). Format 1 kept one ID3D12PipelineLibrary; blobs instead because an
  entry is its own bytes: compaction copies the kept entries' bytes from the mapped old file and loads nothing (a
  library can only be rebuilt from live pipeline objects, so it only grew), two processes' files merge, and creation
  from a blob was 19x cheaper than a library load in pcache_probe (0.04 against 0.78 ms each).
- **Title identity**: the executable's file name + PE link time stamp, image size, checksum. xstest, the game and the
  warm-up tool no longer share (and churn) one file; `pcache::set_title` lets xswarm fill the game's.
- **Shader identity**: D3D12's persistent PSO key includes the host DXIL bytes, the derived root signature key
  and the host pipeline description. The separate translation cache names stages by console inputs and compiler
  configuration (shader README, section 0).
- **Saving** (saver thread, lowest priority, every 5 s when the pool is idle / 30 s when busy; `XL_PIPELINE_CACHE_SAVE_MS`
  for tests): a snapshot under g_lock (references on the immutable new blobs and on the mapped views, microseconds),
  then, outside every lock of the module and under a named mutex per file (`Local\xl_pcache_<hash>`): map the file on
  disk, merge what another process wrote since this one read it (generation differs), write `<file>.<pid>.tmp`
  through a mapped view, flush, rename over, map the new file; then the entries are pointed at the new view (short
  g_lock). The saver never holds g_lock through serialise, flush or rename (audit finding 4). A failing save backs
  off 5 s, 10 s ... 10 min (was: every 6 s). If the new file cannot be mapped the entries keep their old sources.
- **Loading** is a view of the file; header, index and payload hash-checked, every entry bounds-checked (out of
  bounds: left out and counted), reads of the view guarded against in-page errors.
- **Interning**: `pso_release` counts down under g_lock (audit finding 6: the 1 -> 0 outside it raced an acquire +
  release of the same name and freed the object twice; main's code crashes 5 of 5 times in pcache_test's race case
  with 0xC0000374). `intern_dxil` (finding 15): a zero digest falls back to a key over all bytes, a hit compares bytes.
- **The journal** `<cache>\xl_journal.<title>.bin` (adapter-independent, append-only, content-addressed, records with
  a check word): ROOT records hold the title's root signature blobs in the order the title made them (written when a
  blob is interned the first time), BLOB records the title's programs (container bytes, or code + metadata + packet of
  an offline program) and host bytecode, GRAPHICS / COMPUTE records a pipeline (root by intern key, stages by blob
  name, every state field by value). Pipeline records are made when the title's call hands the pipeline to the pool
  (~1 us; a pipeline still waiting for a builder when the process ends must be recorded too), programs by the saver
  (`drain_new_programs`) or by the builder that translates one first, before the title's bytes are freed. Appended by
  the saver every 2 s under `Local\xl_journal_<hash>`; a record cut short is cut off at the next start.
  `XL_PIPELINE_JOURNAL=0`: off.
- **Static samplers**: the driver hands out static-sampler slots in root-signature creation order and cached
  pipelines keep their compiler's slots (README of pcache_probe, below). Every root signature with static samplers
  folds the running sequence into its host key, so a wrong load is impossible, and now the journal's root signatures
  are created FIRST, in the journal's order, before the title's first one (`root_signatures_prime`), in the game and in
  the warm-up: the sequences agree, so the entries are found.
- **Warm-up**: `xswarm.exe [--title <exe>] [--threads n] [--changed-only]` (run\; default title run\<title-exe>.exe) loads
  d3d12_xs.dll beside it and calls `XsWarmPipelines`: host device, roots primed, every pipeline record handed to the
  same builders the title's calls use, wait for the pool, save. Idle priority class, logical processors 8-15, at most 8
  builder threads. Run via `gpurun.exe` and point `XL_DXIL_CACHE` at the shared recount cache. The log
  (`GULFSTREAM_LOG`, default `run\xswarm.log`) records translation, DXC, content lookup and host PSO timings.
  `--changed-only` uses the same stage translation and full PSO keys, then retains existing driver-cache entries
  without opening their host PSOs. A cache miss still builds the PSO. Use the regular warm-up when the cached
  blobs need driver validation. The title validates them as it opens them.

Still true from the pcache branch (format 1, library):
- **Static samplers (NVIDIA 621.14, RTX 5080), CONFIRMED and explained** (`pcache_probe sampler <dir> "<order>"`):
  pipelines loaded from a library OR created from a cached blob keep the static-sampler slots of the process that
  compiled them; the driver assigns slots in root-signature creation order. Same order: 0/16 pictures differ;
  decoys created after: 0/16; other static samplers created first: 16/16 differ (library and blob); reverse order:
  16/16 (library), 10/16 (blob); a fresh compile is always right. Workaround in place: a root signature with static
  samplers folds a running hash of the creation sequence into its host key, so a cached pipeline is only found under
  the same slots. The title's order is deterministic (same sequence hash 0c0f95db5c8f7339 in two runs), so they hit.
- **ID3D12ShaderCacheSession** (probe `session`): FindValue 5-9 us vs 32 us per translator file read; StoreValue 133 us;
  but it lives in `%LOCALAPPDATA%\D3DSCache\<hash of the exe path>` (per exe: a warm-up tool or another worktree
  cannot fill the game's), Disk Cleanup removes it. Decision: not used; our files stay. The driver's own cache
  (D3DSCache, `..._VEN_10DE&DEV_2C02...dxcache`) took +17.5 MiB on a cold start, +3.3 MiB warm: a double of the
  25 MiB library we cannot switch off (`ShaderCacheControl` -> 0x887a002d, needs developer mode). NVIDIA DXCache: +0.
- Support flags here: single PSO, library, in-process, disk, driver-managed, control clear, session delete.


Numbers (2026-11-30, RTX 5080, driver 621.14; caches and logs in xl-scratch\cache2):
- Recording start (60 s, empty cache file): 28,212 pipelines made, 322 host pipelines asked for, 276 compiled (305.7 s
  of builder time, 1.1 s each, longest 21 s), 2,094 jobs still waiting at the end; frames while building p50 33.4 /
  p99 34.4 / max 1,811 ms, 1,167 frames with draws left out (last at +52 s). Journal: 98,129 records, 269 MiB (mostly
  the offline graphics stages' code), 105 root signatures.
- Recording the offline graphics calls cost 24.9 us per DeserializeGraphicsPipelineStateX on the title's thread in the
  first build (two hash passes per part, a pending buffer reallocated); now one 128-bit pass per part and 4 MiB chunks.
  NOT re-measured in the game yet (logged as "offline graphics pipelines recorded on the title's thread in ... us per
  call"). If it stays above ~2 us: record on the title thread only what identifies the call, copy on first sight.
- Warm-up (xswarm, 8 threads, idle, that journal, cache file deleted first): journal walk 0.73 s (105 roots, 20 graphics
  + 2,732 compute submitted, 25,208 offline graphics made as stand-ins, 0 blobs missing); still building at the
  hand-off (135 entries written after ~6 min: the compute programs compile at ~1 s each, translations were cold).
  The first xswarm crashed (0xC0000005): console function tables are filled at device creation; fixed (tables_init).

Hand-off (next steps, in order):
1. Let `xswarm` finish on a recorded journal (`XL_SHADER_CACHE=<dir> run\xswarm.exe`), then one game start: full
   warm-up time; compiled vs loaded, builder time, frames with skipped draws, frame p50/p99/max during start-up.
   Expect "with static samplers N (from the file N)"; if not, compare the "made in the order" hash of both logs.
2. Measure the title-thread cost of the offline graphics records and shrink it if needed (above).
3. First-bind promotion (urgent queue when SetPipelineState meets a pending pipeline), then the builder priority A/B
   with XL_PIPELINE_SALT.
4. gfxpipe (offline graphics builders): their records are type 5 already; the warm-up replays them through
   pipeline_offline_graphics, so their PSOs are warmed as soon as that path builds them.

## Unified memory, graphics side (branch gpumem, 2026-11-29; docs\unified-memory-design.md steps 0, 2, 4)

Files: `xs_mem.cpp` (pools as regions, ledger, audit, the xmem hand-shake), `xs_texture.cpp` (textures in title memory),
`test\xmem_vram_test.cpp` (harness, pattern (d) + the texture path), `test\gpumem_probe.cpp` (M7, and `leak`).

- **Hand-shake with xmem** (design 14.3): `xl_mem_set_adapter`, `xl_mem_on_range` then `xl_mem_ranges` under the open
  lock, `xl_mem_ledger_baseline` at the first present, `xl_mem_report_commit` for every heap of ours (VRAM blocks,
  staging, readback), `xl_mem_on_pressure` (level >= 1: empty blocks go back). Callbacks follow the third xmem audit's
  contract (`xl-scratch\xmem-audit3\CONTRACT.md`).
- **Pools are regions (zero copies).** Every SHARED_CACHED / SHARED_WC range (one section and one view in xmem) is opened
  on a worker as a host heap with ONE buffer (UAV allowed) over it; region: host GPU address = title address + delta.
  Root CBV/SRV/UAV, vertex and index buffers, CBV descriptors, buffer SRV/UAV descriptors (first element moved by the
  offset in elements, checked against the buffer), raw buffer SRVs, placed buffers (`kHeapPool`) and committed buffers
  whose title memory lies in a pool (`kHeapTitlePool`) are the title's own bytes. RELEASING: region out, queues
  drained (bounded; not at shutdown), buffer and heap closed, synchronously.
- **Heaps from the view's ADDRESS, never from the file mapping**: `OpenExistingHeapFromFileMapping` leaves the
  section's whole commit in the system after the process has ended, even with heap, buffer, section and device all
  released (gpumem_probe leak, 16 x 256 MiB: +4,173 / +4,176 / +4,219 MiB left; from the address: -8 / +111 / +143).
  Price: `VirtualProtect` inside such a view is refused (error 87): xmem must keep the title's protection changes in
  pinned pools as book-keeping (branch mem3). Opening costs 87-102 us/MiB from the mapping, 380-550 us/MiB from the
  address (measured under system-commit pressure): 2.3 s for the title's 4.6 GiB, on the worker.
- **M7** (gpumem_probe, 256 MiB, RTX 5080): GPU read through a buffer over a section 13-21 GiB/s (VRAM 856-874),
  GPU **shader writes** to any system memory **0.09-0.11 GiB/s** (sections, custom L0 heaps, address heaps alike;
  VRAM 670-810), copy engine into system memory 26.6 GiB/s, a dispatch reading 256 bytes of root constants 1.64 us
  from RAM against 1.02 us from VRAM, GPU upload heap: read 870 / write 807 / CPU write 19-20 GiB/s. Choices: pools in
  place for everything the GPU reads (step A, as designed); GPU-written buffers in RAM are correct but 8,000 times
  slower than VRAM: the write-combined pool should become a GPU upload heap (design step B, xmem's backing
  provider) before compute passes run in earnest; the cached (coherent) pools keep step A. A write-combined view of a
  section is not write-combined for the CPU (reads 29-45 GiB/s), a custom WC heap is (0.16 GiB/s).
- **Textures (D8)**: a raw placed SRV of title texels = one host texture in a GPU block in the view's format (same
  bits; the console reinterprets formats, the host does not), one upload: `xg_xs` `CopyFromSubresource` on the upload
  worker into cached memory, streamed into 64 MiB of staging, copied on a copy queue of ours; title queues wait for
  submitted uploads on the GPU. Re-upload only on journal entries over it (WRITTEN / MAPPED / ALIASED), dropped when
  its pages are unmapped or released, records end with xmem's RELEASING. Eviction by last view under the VRAM limit
  (`XL_TEXTURE_BUDGET_MB` forces it): slots pointed at a null view, memory freed three presents later. Raw views of
  GPU-written placed targets show their host texture once it exists (never realised by a raw view: aliased targets).
  `CopyPageMappingsBatchX` goes to `xl_mem_alias` (applied at the call).
- **Descriptors beyond 1,000,000**: entries live in a full-size CPU-only mirror; a table there is copied into one of 64
  windows of 256 entries at the top of the visible heap, cached until an entry under it is written.
- `XL_OFFLINE_PIPELINES=refuse|refuse-graphics|refuse-compute`: diagnostic only, off by default, not measured.

The game, 45 s, frames 600-1200 (before: main af8ca03; after: gpumem):

| per frame | before | after |
|---|---|---|
| binds by address resolved / unresolved | - / 12.9 | 10.3 / 3.0 (all PAGED_SHARED: the 174 MiB buffer range at 0x80B00000) |
| root views on the zero buffer | 1.0 | 1.0 (the frame's one draw: its root SRV is at 0x80b9ff80, PAGED_SHARED) |
| tables beyond the host heap | 3.0 to entry 0 | 3.2 through windows (3,840 copies, 0 hits: the title rewrites them every frame) |
| CBV descriptors (run) | all null | 18 translated, 15,956 in page-mapped ranges, 32 finer than 256 bytes |
| raw buffer SRVs (run) | all null | 791 translated, 2,379 in page-mapped ranges, 886 not on an element |
| placed buffers as ranges of pools | 0 | 3,257 (286 MiB) |
| textures (run) | all null | 481 host textures, 122.9 MiB, each uploaded once at start-up, 0 re-uploads, 0 evictions |
| CPU in our functions, render thread | 120.7 us (53-62 in quieter runs) | 66.6 us |
| VRAM: process / our GPU blocks | 4,419 / 4,168 MiB | 4,612 / 4,296 MiB (+128 = textures) |
| RAM pinned for the GPU | 0 | 4.54 GiB (22 pools) |

### Page-mapped memory (branch pagemap, 2026-11-29/30; `xs_paged.cpp`; design 14.5 and 14.6)
- xmem stores the title's physical pages in **homes** (a page group per 1 GiB of a batch, a range home per
  PAGED_SHARED placeholder), one section and one view each. In whole-group mode the paged worker opens a host heap
  with one buffer when xmem creates the home; it takes homes a title thread waits for first, then homes a bind or
  view wanted while they were queued (sticky for the generation; `XL_PAGED_WANT=0` forgets wants, the control of
  `--home-want`), then the oldest (`XL_PAGED_DEMAND=0`: oldest only, the control of `xmem_vram_test --home-priority`).
  A title thread's wait ends when its home's generation changes, i.e. the home went and its id was reused
  (`--home-reuse`; control `XL_PAGED_TEST_ANY_GENERATION=1`). The log line `d3d12_xs paged: range homes (open time
  each)` gives each range home's open time. Every run of
  64 KiB slots whose pages are consecutive bytes of one opened home is a region of the address map (`kRegionPaged`,
  `Region::buffer_offset`). Zero copies: the GPU reads and writes the title's own page bytes.
- Regions are made where a use finds nothing (binds: `paged::want`, no wait; CBVs, raw SRVs, placed buffers:
  `paged::wait`, bounded), checked at every xmem mapping event (a slot that changed takes its region out), taken out at
  a range's RELEASING; a home's RELEASING drains the queues and closes its heap before xmem unmaps the view. Placed
  buffers hold their region (`Region::holds`). Ledger rows `paged.homes_as_heaps`, `paged.regions`; one log line
  (`d3d12_xs paged: ...`); `XL_PAGED=0` switches it off.
- A placed buffer that fails to attach emits one `unbacked placed buffer #n` line with the address, logical bytes,
  number of physical runs, unmapped slots and the first break relative to the start, the time since process start,
  and its first 16 runs as `home:page index+pages`. The range revision lets a trace distinguish a stable placement
  from a mapping change during the census. At most 64 lines (all are counted). The first view or bind of each of the
  64 that found no host buffer there, and the kinds seen (srv, uav, cbv, raw-view, root-bind), are noted on those
  failure paths only and reported with the counters (`unbacked placed buffers: N`, one line per entry with the delay
  from creation to its first view).
- Address map: slots written size-last, read size-first (`region_size`), reused only after their frame retired
  (`frame_retired`): audit #13 and the map's part of #9. Pin table: audit #11. `XsAddressMapStats` for the harness.
- The game (75 s, at frame 1,800; control `XL_PAGED=0`): binds unresolved 3.0 -> 0 per frame, root views on the zero
  buffer 1.0 -> 0; CBVs without a host buffer 23,612 -> 0 (3,317 translated, 19,304 finer than 256 bytes stay null);
  raw SRVs without one 3,579 -> 0 (2,725 translated, 2,532 not on an element); placed buffers without one 129 -> 20
  (views across two page runs); 5 homes = 1,151 MiB opened in 641 ms on the worker; render thread 148-173 us per frame
  (control 169-180); frame times unchanged; no zombie view, no device removal. Still black: the frame's draw runs a
  stand-in pipeline. Next: views across page runs (tile mappings onto the opened heaps), CBVs finer than 256 bytes
  (shader side), group opening off the title's thread.

### Texture upload path at memory speed (branch detile, 2026-11-29; hand-off before a reboot)
Files: `xs_detile.h/.cpp` (de-tiler), `xs_texture.cpp` (worker, slots), `test\detile_test.cpp`, `test\xmem_vram_test.cpp`
(new texture block), small hooks in `xs_device.cpp` (slot claim, copies), `xs_resource.cpp` (heap gone), `xs.h`.
- **Census** (game, 45 s, log lines `d3d12_xs textures census`): 481 textures, every 2D/3D one in 4KB_S on every mip
  (tail too), 1D and a few 2D LINEAR; BC1/2/3/4/5/6H/7, 1/2/4/8/16 bytes per element, 112 volumes (17x16x16..33x33x33,
  RGBA16F), arrays up to 16, non-power-of-two sizes; the big BC textures lie in page-mapped memory (one span in xmem's
  window), only a few MiB in pinned pools. The world will add (SDK list): 64KB_D (tiled resources), 64KB_S, 64KB_R_X /
  64KB_Z_X (GPU-written; not uploaded), 256B_*: all proven below.
- **De-tiler**: per mip four tables (x, y, z, slice) read from xg_xs GetTexelElementOffsetBytes once per description,
  block part added, in-block part XORed, checked at 52 sample points per mip and slice; copy walks the output in order
  straight into the write-combined staging (one pass). `detile_test prove`: 3380 descriptions, 56,862 subresources,
  2.8 GiB byte for byte against CopyFromSubresource, 0 differ, for default/Lockhart/Anaconda; modes 0 1 2 5 6 9 10 17
  18 21 22 24 25 26 27 (the library refuses 3 4 7 8 11 16 19 20 23 for colour formats; VAR unsupported); 220
  subresources (64KB_D_X volumes) the library would not copy (plans passed the checks). `detile_test bench`: library
  27-418 MiB/s; ours 12.7-61 GiB/s cached, 4.5-25 GiB/s from a cold 512 MiB source into WC (one thread; 4 threads
  ~28 GiB/s). Game: 102 MiB of 4KB_S in 12.2 ms = 8.4 GiB/s (before 905 ms = 136 MiB/s); 152 plans in 11.2 ms.
- **Choice (a) CPU over (b) GPU, by measurement**: (b) needs a GPU-visible source, and the census says the bulk is in
  page-mapped memory that no host buffer covers yet; both cross PCIe once (CPU write into staging ~20 GiB/s vs GPU read
  of sections 13-21 GiB/s, M7); (a) costs ~0.1 ms of a below-normal worker per MiB and no GPU time in the title's
  frame. Revisit (b) when page-mapped ranges get host buffers (pagemap/vramhome); the pool must then stay pinned until
  the GPU read retired.
- **Host textures made on the worker** (step 3; game, 45 s: 481 made on the worker in 8.4 ms, the title's thread 1.9 us per raw view, most 29.6 us (before 19.9 / 2,157 us); null-view frames 0 on average, 1 most; latency ask->usable 12.9 ms average, 116 ms most; 102 MiB de-tiled at 12.7 GiB/s; most upload bytes in one frame 68 MiB; no device loss, no nvlddmkm event):
  the title's thread makes the record and writes a NULL view into the slot under g_lock; the worker makes the texture
  (CreatePlacedResource, eviction, vram blocks), de-tiles, copies, waits for the copy, then writes the real view into
  every slot that still shows the record (pooled slot list with the view's description; copies of a pending slot are
  tracked; `texture_slots_claim` makes a title write always win: entry busy bit + CAS). Before: 19.9 us per raw view on
  average, 2.2 ms most, 18.4 us per host texture on the title's thread (game); harness after: 11.7 us per view (most
  64 us), the rest is xg_layout (an XG computer per view: next, cache title_bytes by description) and the null SRV.
  Slots beyond the visible heap (windows) still make the texture on the calling thread (counted), to avoid a late
  write a window copy could read half-done. Counters: `d3d12_xs textures: host textures made on the upload worker ...`
  (null-view frames, latency ask->usable, slot writes/lost, copies tracked).
- **Audit findings, done on branch tex2 (2026-11-30)**, each with a harness mode of `xl-scratch\tex2\repro_tex2.cpp`
  (+ `modes_tex2.inc`; the auditor's modes included; build `mkrepro.cmd`, run `run.ps1 -Which before|after -ArgLine
  "<mode>"`; `before` = main af2b0a6's dll):
  | finding | what was done | test: before -> after |
  |---|---|---|
  | gpumem 1 | every 64 KiB page held (xl_mem_hold) around the worker's read; private memory in one step; a missing page sends the record to waiting; reads under an access-violation guard | `pagefree 24 4`: AV in 'xs texture uploads' -> 24 cycles, 14-22k holds, holds back to 0, no zombie pages |
  | gpumem 6 | failed/waiting records retried on MAPPED/ALIASED/WRITTEN/COMMITTED; XL_MEM_PAGES_WRITTEN matched by the pages each record read; `lost` was never seen (the loop's last call reset it): now every live record is re-enqueued; entries older than a record's read epoch ignored; journal read inside long batches | `scatter` (pre-pagemap) upload failed 1 -> uploaded; `pageswritten` 0 hits -> 1 (other pages 0); `journallost` lost 0 -> 1, 3 re-enqueued; `pagehole` zero-filled upload -> waits, uploads once mapped |
  | gpumem 2 | slots beyond the visible heap tracked (texture_of covers the mirror; writes under the window lock, generation after); pinned = a copy we could not track; a pinned host object is never released while pinned, and after its range only with that heap | `beyond`: made on the calling thread 1 -> 0; `pinkeep`: B released under its copy (1 object) -> kept (2) |
  | gpumem 8 | entries name SLOTS (no duplicates, O(1) copies, swept lists); eviction off unless XL_TEXTURE_EVICT=1 / XL_TEXTURE_BUDGET_MB; use signal = frame of the last table bind per 4,096 entries (prefix rule: host tables are unbounded); heap-indexing root signatures: no victim | `pinkeep` 65,600 views 4,248 ms -> 27 ms; eviction A/B in the game NOT run (budget) |
  | gpumem 10, audit2 5 | deferred releases: frame_retired + our copy fence of the last upload; a full table: one drain, one bounded copy wait; without presents one drain a second | `deferfull` (5,000 at once): 904 drains (by reading) -> 2 |
  | gpumem 14, audit2 2 | a flush asks the fence each time; a batch not done in 10 s PAUSES uploads (staging/allocator untouched) and resumes at its fence; start() checks every object; worker buffers in the ledger + xmem commit; queues_drain uses the queue fences (since sync) | `stall 3000` / `stall 12000` (XL_TEXTURE_TEST_STALL_MS): 4/4 uploaded, 'late batches recovered 1' |
  | gpumem 12 | windows: generation raised after the write (Written guard), every page of a multi-entry write, never for a copy's source; copies past host_count go to the mirror; tables keep declared lengths, long tables get window runs, the last window stays null | `windows source` 0 hits -> 1; `windows pages` stale hit -> copy; `windows cross` stale hit -> copy + split; `windows long` 4-window run |
  | audit2 4 | worker takes g_lock at normal priority, journal 64 entries per hold, a waiting release raises the worker; claims SwitchToThread every 64 spins | by reading; harness all pass |
  | audit2 7 | descriptor copies hold g_drop_lock (shared) from claim to tracking; paths that drop host textures take it exclusive before g_lock (holding g_lock itself across the host copy made views wait up to 58 ms in the game) | by reading |
  | audit2 16 | plans checked at every element of mips up to 256 elements a slice (<= 8,192 per plan) | `detile_test prove`: 0 differ, 0 plans refused, 2.44 M checks |
  Also: xg_layout answers cached by description (lock-free reads), asked before the texture lock; record key hashed
  by words; view-time spread in the log. Harness `viewnew 3000 150`: title thread per raw view 2.5 us -> 0.8-1.0 us.
- **Game (RTX 5080, XL_D3D_STATS=300, tex2 tree, branch dll vs main 7ea65c7's dll built from main's sources into the same
  run folder, other agents' runs interleaved)**:
  | 60 s, back to back (A4 branch / M3 main) | branch | main |
  |---|---|---|
  | title thread per raw view (543 views) | 2.2 us, max 33 us | 13.6 us, max 5,951 us |
  | host texture made on the worker | 35.1 us | 32.4 us |
  | latency ask -> usable | 31.6 ms avg, 127 ms max | 13.8 ms avg, 134 ms max |
  | textures (ledger) | 481, 122.9 MiB, 481 uploads, lost 0 | the same |
  | process commit at 30 s / at the end | 12.3 / 18.6 GiB | 11.8 / 16.7 GiB |
  | system commit before / 10 s after | 25.4 / 45.0 GiB (another tree's game started at once) | 25.4 / 44.6 GiB (the same) |
  | device loss, nvlddmkm | none | none |
  Earlier 120 s runs under heavy load (pipeline compiles, other games): A2/A3 (before 030dacc: views up to 58-650 ms,
  latency 0.3-1.1 s, one journal lap = 438 re-uploads) against M1/M2 (main: 5.5 / 2.5 us, latency 21 ms / 1.3 s).
- **Private memory in these runs** (the auditor's 40 GiB): it grows the same with MAIN's d3d12_xs in this tree (M1 38.9,
  M2 36.4 GiB process commit after 120 s), and our ledger rows are identical in both (textures 481 / 122.9 MiB, staging
  64-68 MiB, tables 6-7 MiB): the growth is not the texture path. It coincides with the pipeline builders compiling in
  the driver (threadtop: 6 'xl pipeline builder' threads in nvgpucomp64.dll; M1 compiled 98 pipelines in 424 s of
  builder time; M2 one pipeline took 34.7 s); runs of 60 s stay lower. For the pipeline/pcache owners.
- **Next steps**: (1) the journal laps the worker in the game (one lap = all 438 records re-uploaded): an address index
  for journal_entry and a priority/CPU budget for the worker against the pipeline builders; (2) the eviction A/B in the
  game (XL_TEXTURE_BUDGET_MB=64, before/after); (3) windows never hit in the game (the title rewrites the upper heap
  every frame: 2.6 copies per frame); (4) a Fable audit of the lock changes (g_drop_lock, lock_x, slot entries).

Open, by what it blocks: page-mapped graphics ranges (PAGED_SHARED needs xmem X3, PAGED_MIRRORED the mirror tiles of
D7): the frame's one draw, the 174 MiB buffer, 16,000 CBVs; GPU-written buffers want step B; 66 dedicated host heaps
(4.1 GiB) of placed render targets the title aliases on the console (D5.3 / step 3); de-tiling by `xg_xs` runs at
72-173 MiB/s (M4: own tables or a GPU pass); host textures are made on the creating thread (0.8 ms per raw view at
start-up), the design wants them on the worker; CBVs finer than 256 bytes need the shader side.

## Queues, submission and synchronisation (branch sync, 2026-11-29)

Goal: nothing of ours leaves the host GPU idle or holds a title thread on the GPU. Files: `xs_queue.cpp` (queues,
present, drains, frame events), `xs_sync.cpp` (submission, memory values, the queue fence, frame points, retirement,
the counters below), `xs_list.cpp` (recording, barriers), `xs_timing.cpp` (the GPU timeline).

### What the title does (the game, RTX 5080, frames 600-1800, per frame)
| | |
|---|---|
| queues | 1 direct (pipe 0), 4 compute (pipes 1, 2, 3 queue 0; pipe 0 queue 1), 1 copy; all flags 0 (default priority, no timeout flag) |
| submissions | direct queue only: 2 `ExecuteCommandLists2X` (5 lists in all, largest batch 4); compute and copy queues: none in the steady frame |
| signals and waits | 2 queue `Signal` on the direct queue (a fence with a GPU address: its memory mirrored), 0 queue `Wait` |
| lists | 4 `ResetX` + 1 `Reset`, 4-5 `Close`, 1 allocator reset; ONE thread records every list; 625 lists and 450 allocators created at start-up |
| barriers | 7 in 6 calls: enhanced `Barrier` on the 3840 x 2160 RGBA8 target: RT -> SRV and SRV -> RT twice (around draws that are stand-ins: nothing between on the host), RT -> PRESENT (layout 31) and PRESENT -> RT; 1 legacy `ResourceBarrier` |
| SyncTop/BottomOfPipeX | at start-up only: Bottom 0x100000 (CS partial flush, range all), Top 0xc380 / 0xc280 (scalar + vector cache invalidate, GL2 invalidate + writeback, control GCR_SEQUENCE_REVERSE) |
| memory values | 3 writes to its label page, 4 GPU timestamps, 1 `Wait64BitValueX` (>= 1, after work in its list, satisfied at submission every time); 0 gates |
| present | 1 `PresentX` from the direct queue; `WaitFrameEventX` origin poll + flip wait; paced at 33.3 ms |
| CPU waits of the title on us | only the frame events (its pacing); `SetEventOnCompletion` 0 per frame once running |

### Every wait of ours, and what became of it
| where | what it was | required by the console's semantics? | now |
|---|---|---|---|
| `PresentX` copy | CPU wait for the copy's fence every frame: since the copy is behind the frame's lists on the same queue, the presenting thread waited for the WHOLE frame on the GPU (no CPU/GPU overlap on that thread) | no | removed: a ring of 4 own lists per queue, each reused when the queue fence has passed its submission; a full ring waits (bounded 1 s, counted: 0 in every run). `XL_PRESENT_WAIT=1` restores the wait (control) |
| frame origin, flip wait | sleeps on the title's rhythm | yes (the title asks for 33.3 ms) | kept |
| memory waits (`Wait*BitValueX`) | host queue `Wait` before the list; split the title's batch at every list with a wait, even when satisfied | waiting: yes; the split: no | satisfied waits cost nothing; only an unsatisfied one splits the batch (0 per frame in the game) |
| gates (waits on title memory) | GPU waits on a fence the completion thread opens, polled every 1 ms | yes (title memory written by its CPU) | kept; signalled only when satisfied (gatefix: stall classes, "Gates that do not open") |
| writes at completion | one `SetEventOnCompletion` per recorded write (7 per frame) | no | one per submission with writes |
| title `SetEventOnCompletion` | through the completion thread once any write was seen (one thread wake more per wait) | only while writes are pending | direct to the host unless writes are pending or the signal is not submitted yet |
| title's blocking wait (null event) | `WaitForSingleObject(INFINITE)` | yes | bounded (`XL_TITLE_WAIT_MS`, default 10 s, device check every 2 s); not reached: `ERROR_TIMEOUT` (was S_OK), said |
| `queues_drain` | 64 extra fences, 2 s | yes (pinned pool released, texture retirement without presents) | the queue fences; counted (`drain_timeouts`); returns false on a timeout: every caller then frees nothing the GPU may use (below, "Releases after a drain that timed out") |
| placed render/depth target discard | CPU wait per target on the creating thread (0.8 ms each, 494 at start-up = 0.4 s) | no | ring of 8 lists; title queues wait on the GPU for the inits before their next submission |
| texture uploads | GPU wait of the title queue for the copy queue | yes | kept (counted: GPU waits "uploads") |
| descriptor windows | reused when "three presents old" (a guess) | - | `frame_retired` (fence values) |
| pipelines being built | draws left out, nothing waits | - | unchanged |
| completion items full | `Sleep(1)` loop | - | counted (0) |
| texture worker staging, texture deferred release (frame + 3, drain after 1 s without presents) | the texture engineer's | worker thread only | proposal: `retire_after(frame, fn)` / `frame_retired` instead of frame + 3 and the drain |

### Waits that time out, queues that go (branch sync2, audit merge4 findings 2, 10, 11, 12)
- `cpu_wait_fence` waits until the fence HAS the value: its thread's auto-reset event may carry the late signal of an
  earlier wait that timed out, so a wake is only a hint. Timeouts are counted (`cpu_wait_timeouts`).
- A list of ours whose wait timed out is never reset or released under the GPU: it is parked (`own_park`, 64 places)
  with the fence value that ends it and released at a later frame point when the fence is there, at the end after one
  bounded wait, or left to the process (counted `own_leaked`); the ring gets a new entry in its place. Present ring and
  target-init ring. Before: the reset of a pending allocator removed the device (#541 on WARP).
- Frame points keep each queue's serial: a slot used by a new queue no longer holds retirement back for 256 frames;
  when the point that would retire a frame has left the ring, the oldest point kept stands for it (values only grow),
  and nothing is retired until it is complete (before: retirement jumped to frame - 256 without the GPU being there).
  `retire_after` checks room and pushes under one lock hold; when full after three bounded drains an item is left undone
  (counted) instead of run early.
- A title event of a fence with an address is set only after the fence's memory has the value.
- A queue the title releases is waited for (bounded) before its own lists go (parked if still running) and before the
  swap chain made on it goes; the next present makes a swap chain on its own queue.
`xstest --sync` covers each (13 checks; `XSTEST_SYNC_CASES` picks cases; all fail on the code before, pass after).

Hand-off (sync2, 2026-11-30). Game, 75 s, XL_D3D_STATS=600, other agents' runs interleaved (commit and per-call
costs confounded): before = main 7ea65c7, after = sync2. Steady frames p50 33.35 / p99 33.85-34.45 / max 34.65-42.0 ms
both ways; render thread 156 -> 157-184 us per frame in our functions (noise band), presenting thread outside PresentX
~65 vs ~95 us (Signal 10 -> 115 us without the debug layer, but 80 us on main with it: the host call, not ours);
debug layer: no barrier, layout or queue error either way, but sync2 shows the hint #1356 about once per frame (a title
list reaches ExecuteCommandLists with only barriers, not NO_ACCESS/SYNC_NONE) that main does not: cause not found yet
(next: XL_D3D_TRACE_SYNC on one frame, which list, which barrier). Open from the audit: 3-7, 13-16 (others' areas);
xmem_test is not in build.cmd (1 min); its two timing checks were made robust (#13 counts calls inside the free, #8
checks spinning, not wall time). Callers of `queues_drain` honour its result since drainfix (below; xs_texture.cpp's
deferred releases already used points). retire_after has no caller yet (its fix has no test).

### Releases after a drain that timed out (branch drainfix, 2026-12-02)
The callers of `queues_drain` freed their object whether the 2 s drain got through or not (XCL comparison,
`xl-scratch\claude-xcluma\REPORT.md` item 1; seen in the game: "did not drain within 2 s (targets over the tile arena
ended without presents)" 3x in one run, each after a title queue parked at a gate). Now:
- **Arena targets** (`xs_home.cpp` gone_run): an ended target goes when its frame is retired, or when the drain got
  through, or when a point of every queue taken after a drain that timed out has completed (`queues_point` /
  `queues_point_done`, polled at each run; no second drain while that point is outstanding). The gone table grows
  (address space for 2^20 entries, committed 64 KiB at a time); from 4,096 waiting entries on, `target_realize` gives a
  new target memory of its own (S_FALSE, counted `arena_backlog_refused`) instead of taking tiles. The old "table full:
  drain, then free all" is gone.
- **BAR pools** (`unprovide`), **pinned pools** (xs_mem.cpp `release_pin`) and **page homes** (xs_paged.cpp
  `home_releasing`): the drain stays (zero cost when it gets through); when it times out the heap and buffer go to a
  deferred list stamped with `queues_point()` (`release_after_point`, xs_queue.cpp, 256 places), run from every frame
  point and from the texture worker's loop (every 4 ms) when the point is done; `sync_stop` runs what has passed its
  point and keeps the rest (said in the log; the process takes it). The
  heap kept over xmem's view makes xmem's unmap fail (error 87), so the view becomes a zombie that xmem's governor
  retries until the heap is gone (the "hold" the report asked for is the heap itself). A full list keeps the object
  for good (counted, logged).
- Counters (`XsTestCounter`): `drain_timeouts`, `point_releases_deferred/done/waiting/full`, `home_gone_by_point`,
  `home_gone_drain_timeouts`, `home_arena_backlog_refused`, `home_pools_deferred`, `mem_pins_deferred`,
  `paged_homes_deferred`; the targets' log line shows them.
- Test `xmem_vram_test --gated-release` (build.cmd): the title's queue waits on a CPU-opened gate (~10 s: four drains
  time out) behind a clear of an ALIAS arena target and a dispatch that reads a page home, binds a BAR pool and a
  pinned pool and writes into a pool that stays; while closed the title ends all four: nothing is released, 3 releases
  wait behind a point; after the gate each goes exactly once, the dispatch's words are exact, no
  OBJECT_DELETED_WHILE_STILL_IN_USE (debug layer on), audit 0. Control `XL_DRAIN_TIMEOUT_FREE=1` (free after the
  timed-out drain, as before) must fail (it skips the GPU's use of the objects, so the frees cannot fault the GPU).
- Not covered: work recorded but not yet submitted when the point is taken (as for every point user; the game submits
  every recording within a frame).
- **The tile-mapping queue** (`g_mq`, its mappings and first discard of an arena target; report item 2, 0 seen in
  runs): its 2 s CPU wait used to go on regardless and ignore a refused Signal. Now each target keeps the queue's value
  (`map_value`) and `gone_run` frees it only once that queue has passed it (one fence read per run). On a timeout the
  value goes to `g_mq_pending`; every title queue waits for it on the GPU once before its next submission
  (`home::arena_before_execute` beside `target_before_execute`: one atomic load and a compare per submission). While
  the queue is behind (its list and allocator are still in use) a new target gets memory of its own (counted); a
  refused Signal breaks the queue for good (the target is kept, every later target has memory of its own).
  `texture_before_execute` / `target_before_execute` / `arena_before_execute` no longer record a Wait the host refused
  as done. Counters `home_mq_timeouts`, `home_mq_gpu_waits`, `home_mq_behind_refused`, `home_gone_map_held`; log line
  "the tile-mapping queue: ...". Test `xmem_vram_test --map-gate` (`XL_TEST_MAP_GATE_MS=4000`: the queue's first
  mappings wait for a fence the module signals after 4 s, its CPU wait gives up after 50 ms): a second target meanwhile
  gets memory of its own; the ended first target is not freed while frames retire and a drain gets through; a title
  clear waits on the GPU until the gate opens; then the target goes once, tiles back, no #921, audit 0. Control
  `XL_MAP_QUEUE_OLD=1` (no GPU wait, `map_value` ignored) must fail (the title's fence completes inside the gate; the
  control ends the target only after the gate, since its early free would release a resource the gated queue maps).
- **Fable audit fixes** (`xl-scratch\claude-drainfix\AUDIT-fable.md`, 2026-12-02):
  - S1 `map_queue_wait`: the CPU wait is `cpu_wait_fence` (the fence decides; a wake is a hint). The auto-reset event
    before kept the late signal of a timed-out wait, so the next target's wait ended at once: neither waited for nor
    published, its first title submission could run before its mappings and discard. `--map-gate` now also gates a
    second arena target after the first gate opened (every target waits at a gate of its own with
    `XL_TEST_MAP_GATE_MS`): a second timeout and a second GPU wait. Control `XL_MAP_QUEUE_EVENT_WAIT=1` (the event
    wait) fails there ("(second gate): CPU waits timed out 0").
  - S2 `queue_forget`: a queue the title lets go with work outstanding (its 2 s wait ran out) stays in a small table
    (its progress fence, a reference of ours, and last value, 64 places); `queues_point_done` and `queues_drain` count
    it until its fence is there (UINT64_MAX after device removal counts as there), then it leaves. Before, a queue
    gone from the table counted as passed for every point, so a deferred release could run under its gated work.
    Counters `queues_forgotten`, `queues_forgotten_waiting`; `XL_QUEUE_FORGET_OLD=1` keeps nothing (as before). No test:
    measured 2026-12-03 (a test written for it, then removed): on this host (RTX 5080, driver 621.14) the progress
    fence of a title queue released while parked at a gate reaches its value within about a second of the host
    queue's Release, with the gate still closed: the host completes (or drops) a released queue's pending work, the
    entry leaves at once and the deferred release runs. Whether that work is dropped or still runs when the gate opens
    was not measured (open: a write behind the gate, read after it). The table stays for hosts that keep it pending.
  - S3 the map queue's fence and value live for the process: `targets_idle` releases list, allocator and queue only,
    `map_queue_locked` reuses them. Before, targets the title released after its device were held for good
    (`map_value >= 1 > 0`), and a second device's queue restarted values under an old `g_mq_wait_fence`.
  - S4 `probe_stale`: its `bar_read` runs inside `guarded` like `fill`'s (a pool freed meanwhile faults only the read).
  - N1 `targets_idle`: ended targets all go only behind `queues_drain("the device goes")` that got through.
  - N2 audits count deferred objects: kClosing pins (their ledger row drops with the state, under `g_state_lock`),
    paged homes and BAR pools out of their tables whose heap has not gone (`g_closing*`, `g_pools_closing*`, changed
    with the row under the table's lock). `--gated-release` audits while its releases wait (0).
  - N5 (xmem) `host_protect_of`: memory that is not xmem's gets the raw value; the no-op `& ~PAGE_NOCACHE` is gone.
  - Open (follow-ups): N3 `point_releases_run` scans every entry (in point order: stop at the first not done) and can
    run a large heap release on the presenting thread via `frame_point` (leave it to the worker's poll); N6 a deferred
    release keeps its address range (a fixed-address alloc there fails; a WC pool made meanwhile sees the old VRAM
    held and is declined as SPILL): one log line each; N7 the probe's read at the title address materialises lazy
    mappings (development switch only; read through the upload's source instead); N8 `Queue::arena_waited` (and
    `target_waited`, `texture_waited`) is read and written without `submit_lock` (worst case one extra Wait); N9 a
    by-point entry held for `map_value` loses `by_point` at the next run (a full drain per run until the map queue is
    through). Frame retirement (`point_complete`, xs_sync.cpp) still skips a forgotten queue (S2 covers points and
    drains only).

### XL_TEXTURE_PROBE: raw views over targets, raw records changed unseen (branch drainfix, 2026-12-02)
A development switch (default off; off it costs one load and a predictable branch per placed target, raw view, upload
and present, and allocates nothing) for report item 3 (`xl-scratch\claude-xcluma\REPORT.md`): two suspected causes
of wrong pictures, measured before anything is built for them. Logged with the counters (every 30 s and at the end):
"d3d12_xs textures probe (XL_TEXTURE_PROBE): ...".
- (a) `target_at` matches a GPU-written target only at its exact address. With the switch, every placed GPU-written
  target is an interval [address, address + console size) (`xg_layout`, asked before any lock); a raw view that finds
  no target at its address but overlaps one placed elsewhere is counted (and whether it lies wholly inside it). Such a
  view shows the title's bytes under the target, not what the GPU wrote.
- (b) GPU writes into pool / paged memory through buffer views or copies are never journaled, so a raw record's
  snapshot could stay stale. With the switch every upload of a `kClsRaw` record stores a hash of the bytes it read
  (by record index); every 300 presents the worker re-hashes up to 32 shown, current raw records (round robin, at most
  32 MiB; video-memory pools through `bar_read`, else a guarded read at the title address) and counts: same, changed
  while the record is still current with no journal entry and no upload since (unseen), changed with one (seen),
  unreadable. The first 16 unseen changes are logged with address, size and format.
- World run (2026-12-02, xl-scratch\claude-drainfix\w1: ingame.pad, 240 s, warm cache of translator 61, DRED on):
  (a) 206,141 raw views, 310 over a target placed elsewhere (0.15 %; 33 of them wholly inside one; 1,248-1,325
  targets tracked): small; (b) 8 probes, 256 records checked: 140 same, 4 changed without a journal entry (all
  128 x 72, format 41 = R32_FLOAT, 55,552 bytes, one upload each, in one block of addresses: a small GPU-written
  buffer read as a raw texture), 0 changed with an entry, 112 unreadable (the guarded read at the title address
  faulted or bar_read refused; not looked into). So (b) exists but is rare in this scene; (a) is
  not the cause of large picture errors here. Same run: two arena drains timed out (both kept behind a point, then
  freed by retired frames), no pool / pin / home drain timed out, tile-mapping queue never timed out, the title's
  VirtualProtect with PAGE_NOCACHE / PAGE_WRITECOMBINE 0 times, no device removal, no nvlddmkm event; frames p50
  33.2-33.6 ms, p99 96-200 ms per 300 frames (another agent's load on the PC: commit 53 of 65 GB).

### One fence per queue, frame points, retirement
Each title queue has ONE host fence (`Queue::progress`), values monotonic, signalled under the queue's submit lock:
after submissions with memory-value writes, after our own work (present copy), when drained, and at each present for
every queue that got work since the last present ("frame point", one Signal per busy queue per frame, none for idle
queues). `frame_retired(f)`: everything recorded while `counters.frames` was f has completed (point f + 2 complete;
one frame of margin for work submitted after its frame's present). `retire_after(f, fn, context)` runs `fn` at a
present once frame f is retired: a queue of 4,096, drained without waiting; full: one bounded drain. The title's own
allocators are the title's (it resets them on its fences, as the console requires): nothing to pool there. Our own
lists come from fence-driven rings (present copy: 4 per queue; target discards: 8).

### Barriers (console kind -> host action)
All barriers of a list wait in its batch until the next call that does work on the host (a draw or dispatch that
reaches the host, a copy, a clear, a discard, a query, `Close`) and go out as ONE host call per API (one
`ResourceBarrier`, one `Barrier` with up to three groups). Decided per kind with the SDK's barrier and sync docs:
| console | host |
|---|---|
| `ResourceBarrier(X)` transition, host states differ | legacy transition (PRESENT 0x100000 -> COMMON, compression bits dropped) |
| transition that is the same host state after masking (e.g. only PRESERVE_COMPRESSED_* changed) | dropped (no-op) |
| transition of a range of an upload/readback block, of a record without a host object | dropped (no state on the host) |
| transition of a range of a pinned pool, read -> read | dropped (the pool buffer has no state; nothing to order) |
| transition of a pool range with a write on either side | enhanced BUFFER barrier on the pool's buffer, sync/access from the two states fitted to the list type (compute: graphics stages -> compute shading; a side naming vertex/index/stream-out/render access on a compute list, or anything but copies on a copy list: SYNC_ALL / ACCESS_COMMON); all pool barriers of a batch merge into one (union; ACCESS_COMMON on either side stays COMMON); without enhanced barriers: UAV barrier |
| transition of a buffer or texture of ours on a compute or copy list naming a state that list type does not have (#537) | buffer: masked to the list type's states (buffers decay every submission); texture: left out whole (counted, said: the host resource keeps its state) |
| transition / UAV barrier of a depth resource (the host's depth has no unordered access) | UNORDERED_ACCESS -> DEPTH_WRITE; UAV barriers left out |
| A -> B, then B -> A, same subresources, no host work between | cancelled when A orders itself (render target, depth write, reads, common); UAV barrier when A is unordered access |
| A -> B, then B -> C, no host work between | one A -> C |
| BEGIN_ONLY / END_ONLY | as they are (never merged) |
| UAV barrier | as it is; the same one twice in a batch: once; on a record without a host object: dropped |
| aliasing | as it is |
| `ResourceBarrierX` PREVENT_PIPELINE_SYNC | the transitions as above (a host transition always orders); summary actions empty |
| `Barrier` texture | console layouts 30-32 mapped (31 PRESENT -> host 0); depth resources: UAV and direct-queue UAV layouts -> depth write with UAV access -> depth write and that side's sync -> ALL (#1331), the compute queue's UAV layout -> its common layout, UAV-to-UAV barriers left out, any depth layout/access on a compute or copy list left out (#1332, counted, said); inverse pairs cancelled only when both ends (sync, access, layout) are the same and nothing needs ordering, else one barrier from the first's before to the second's after; chains merged; same layout without sync: dropped |
| `Barrier` buffer | on the host buffer (pool ranges: the pool buffer, whole); same buffer in a batch: merged; no sync on either side: dropped |
| `Barrier` global | one per batch (union); ACCESS_COMMON on a side makes both sides COMMON (the host's rule, #1331); no sync: dropped |
| `Sync*OfPipeX`, cache bits only (I$, K$, V$/GL0, GL1, GL2 invalidate/writeback, metadata, color/depth block flush/invalidate) | dropped: the host driver keeps its caches coherent at its own barriers |
| `Sync*OfPipeX` with CS / VS / PS partial flush, stream-out flush, IDLE or CPDMA sync | one global barrier ALL -> ALL (unordered-access and copy writes -> every read), in the batch, when host work was recorded since the last SyncX of the list or the list has just begun (earlier lists of the submission may have written); a flush of resource barriers does not count as one; otherwise dropped |
| PFP_SYNC_ME alone, control flags | dropped (command processor internals) |
Every shape above, on direct, compute and copy lists: `xstest --barriers` (build.cmd runs it, debug layer on): the
host list closes, executes and finishes, the debug layer says nothing, and the batch's decisions are checked on the host
barriers themselves (`XsTestBarriers`). Audit merge4 findings 1, 8, 9 (branch sync2): before, 41 of its 95 checks failed
(Close E_INVALIDARG on compute and copy lists, #1331/#1332/#537/#524, device removed on WARP).
Checked: xstest with `XL_D3D_DEBUG=1` and `=2` (GPU-based validation) and the game with both: no message about
barriers, layouts or queues (the remaining ones are other modules': `GetResourceAllocationInfo` alignment #1380,
pipeline library misses #971/#972, `CheckFeatureSupport1` #989).

### Numbers (before = main 6888674, after = sync)
Game, RTX 5080 (other agents' runs interleaved: noise of +-30 % on per-call costs). base0 = main 6888674; newA/newC =
sync 10e6dec; ctlD = sync with `XL_PRESENT_WAIT=1 XL_BARRIER_BATCH=0`. Logs in `xl-scratch\sync\logs`.
| per frame | before | after |
|---|---|---|
| CPU waits of ours on the presenting thread | 1 (present copy: waits for the whole frame on the GPU) | 0 (the ring was never full) |
| host ExecuteCommandLists | 3 (2 title + present copy) | 3 (title batches unsplit, 0 splits) |
| barriers to the host | 7 in 6 calls | 5 in 4 calls (2 cancelled: RT/SRV pairs with nothing between) |
| GPU waits inserted | 0 fence, 0 gate, 0 upload (steady frame) | the same |
| SetEventOnCompletion per submission with writes | 7 | 1 |
| ExecuteCommandLists2X (presenting thread) | 20.1-26.4 us | 11.5-24.2 us |
| render thread in our functions | 72.0 us, 148 calls | 62.1-66.5 us (the barriers' cost moves into the first work call after them) |
| unpaced (`XL_FRAME_INTERVAL_US=0`), 50 s | ctlD: 34,500 frames, steady p99 1.85-4.95 ms, max up to 16 ms | newC: 40,500 frames, steady p99 1.95-2.65 ms, max 2.4-3.9 ms (p50 1.55 both) |
| paced 33.3 ms | p50 33.35 ms | p50 33.35, p99 33.95, max 34.0 ms (steady) |
| debug layer / GPU-based validation (xstest and game) | - | no barrier, layout or queue message |
| device loss, nvlddmkm 153 | none | none |

Start-up: placed-target discards no longer wait on the CPU (494 targets, ~0.8 ms each on the creating thread before).
System commit: confounded by other agents' game runs between mine (deltas -5.5 to +13 GB both ways); the layer's exit
line says "everything returned" (xstest) and no counter grows.

### Profiling a world frame

Set `XL_WORLD_PROFILE=1` and `XL_D3D_GPU_TIMING=<absolute scratch CSV path>` to record per-list and per-program GPU timestamps. `XL_PROFILE_FROM=<first frame>` delays per-program sampling and the ring and CPU detail until the interval of interest. Each program row names the compute stage or the vertex/pixel pair. For compute the wave flag is 0 or 1. For graphics, bits 0 and 1 identify the vertex and pixel wave models respectively. A negative value means unknown. Overlapping queue intervals must be merged before comparing GPU time to the interval between presents.

The adjacent `.cpu.tsv` records per-thread CPU time and cycles, cycles in instrumented D3D calls, pipeline deserialization, cold host builds, X4 handler time, pacing and CPU fence waits. `ring` rows give the list, queue and fence, reserved entries, copied and shared entries, total live entries and five table-size buckets. A closed recording retains replay rights until reset, destruction or allocator reset. Timestamp banks are bounded and the log reports dropped samples. The normal dispatch tables omit the profiling scopes.

### XL_D3D_GPU_TIMING=1: the GPU timeline
`XL_D3D_GPU_TIMING=1` (or `=<file.csv>`): two timestamps per list (at Reset and Close, resolved by the list itself into
one readback buffer, 16,384 pairs in flight), read when the queue fence says the list completed, written as
`list,frame,queue,queue_type,list,submitted_us,start_us,end_us,gpu_us` plus a `present` line per frame, in microseconds
of the CPU clock (each queue's clock calibration); default `xl-scratch\gpu-timing\timeline_<pid>.csv`, flushed every
30 presents. The present copy is list 0. Copy-queue lists are not timed. Off: one byte compare per Reset/Close.
Use: overlap of queues = intervals of different queues that intersect; GPU idle = gaps between consecutive intervals
of the direct queue; submission latency = start - submitted.

### What only the real frame can show
- Queue overlap: the title submits to its compute and copy queues only at start-up; with the real frame the timeline
  (`XL_D3D_GPU_TIMING=1`) shows whether async compute overlaps graphics and where the direct queue idles.
- Whether removing the present wait pays: today the GPU frame is ~60 us (stand-ins), so the old wait cost 0.04 ms; with
  a GPU-bound frame it held the presenting thread for the whole GPU frame.
- Pool buffer barriers: all ranges of a pool are ONE host buffer, so their barriers merge into one (cheap on the CPU)
  but may order unrelated ranges (false dependencies between dispatches). Check in the timeline once compute runs.
- GPU cost of the global barriers from SyncX partial flushes (0 per frame now).

### Hand-off (2026-11-29, reboot)
Committed on sync: 10e6dec (rings, queue fence, frame points, retirement, barrier batching, SyncX, counters, timeline),
9163866 (async target discards, chunk reuse, frame-time percentiles), 6b19eec (merge of main bbbccb1: shader4 with
12,274 translated pipelines; NOT yet built or run on this branch). The commit after it also holds two changes that were
not built: console queue priority -> host HIGH (xs_queue.cpp queue_create) and GPU-clock recalibration every 30 frames
(xs_timing.cpp timing_frame). Next steps, in order:
1. `build.cmd` (full: the merged shader lib), xstest with `XL_D3D_DEBUG=1` and `=2`, a game run with `XL_D3D_DEBUG=1`.
2. The A/B `xl-scratch\sync\ab.ps1` (base = main 6888674 + frame-time measurement, `d3d12_xs.base.dll`; new =
   `d3d12_xs.new.dll`, built before the merge with the same shader lib): paced and unpaced; refresh the table above.
3. A game run with `XL_D3D_GPU_TIMING=1` on the merged build (real draws now): overlap and idle gaps.
4. For the texture engineer: `deferred_run` in xs_texture.cpp could use `frame_retired(d.frame)` / `retire_after`
   instead of frame + 3 and the drain after 1 s; the upload worker's CPU wait per staging flush could use a ring.
5. The worktree `<workspace>\xl-sync-base` (detached 6888674 with a measurement patch) is scratch: remove it.

## The first picture (branch pic, 2026-11-30)

The start screen reaches the presented frame: `xl-scratch\pic\frames\cap5\frame_0029s_000752.png` (dark blue-grey,
"KONTOAUSWAHL (Y)  PLAYER (A)" at the bottom right), first with the stopgap `XL_CBV_COPY=1`, since branch rawcb without
it (constant buffers read raw, below). Without it the UI
target is right (`xl-scratch\pic\dump6\L02_P01_rt0.png`) but the composite into the presented texture draws nothing
(its constant buffer was not on 256 bytes). The start screen is ONE list of 12 draws: a clear quad, 10 UI draws into a
4K RGBA8 target (full-screen background rectangle, glyph and button meshes), and one rectangle compositing that
target into the presented texture (double-buffered, cleared at the start of the list).

### XL_FRAME_DUMP: one frame taken apart (`xs_framedump.cpp`, off by default)

Set `XL_FRAME_DUMP=<present number>` and `XL_FRAME_DUMP_DIR=<scratch folder>`.
`XL_FRAME_DUMP_SECONDS=<s>` starts at the first present after the delay.
`XL_FRAME_DUMP_COUNT` defaults to one full diagnostic frame. Set it to zero
for a value series alone. The default output directory is `xl-scratch\pic\dump`.

- `XL_FRAME_DUMP_LISTS=3,7-12` selects reset-ordered list indices, starting at
  zero when capture begins. `XL_FRAME_DUMP_PROGRAMS` selects comma-separated
  hexadecimal compute keys, graphics record keys, or translated graphics stage
  keys. A graphics pass qualifies when a matching draw runs.
- `XL_FRAME_DUMP_ADDRS` restricts output to matching hexadecimal title addresses
  of the bound render targets and written UAVs. A UAV at a named address can
  qualify with this switch alone. `XL_FRAME_DUMP_UAV=1` also includes written
  UAVs without an address filter. `XL_FRAME_DUMP_UAV_PROGRAMS` can narrow the
  UAV program set further. For a raw texture UAV, enable `XL_D3D_DRED=1` to
  provide the installed descriptor identity. Capture requires a live backing
  and an observed compatible texture layout when the view has no title object.
- `XL_FRAME_DUMP_LAST_PASS=1` publishes the last captured pass of each list.
  The copies still occur at the original pass boundaries, where the targets
  have the right layout and contents. `XL_FRAME_DUMP_UAV=2` includes UAVs and
  selects last-pass output. `XL_FRAME_DUMP_DRAWS=1` adds a boundary after each
  draw.
- `XL_FRAME_DUMP_VALUES` names small textures and buffer locations by
  hexadecimal title address. `XL_FRAME_DUMP_VALUE_FRAMES` gives the number of
  consecutive frames to sample. `XL_FRAME_DUMP_VALUE_BINDINGS` accepts
  `compute_key:root_parameter:table_slot`, with the key in hex and the indices
  in decimal. This resolves the title address from the current binding when
  allocations move between runs. Captures print up to 64 texels individually or
  up to 16 buffer bytes as float32 words and hex. The first completed sample
  per selector and frame is published. The footer reports missing samples.
  `XL_FRAME_DUMP_VALUE_PROGRAMS` optionally limits the address selectors to
  writes by the named compute keys (hex, comma-separated); this excludes
  graphics clears and earlier reset dispatches of an indirect argument
  buffer. The binding selectors remain independently qualified by their keys.
  `XL_FRAME_DUMP_EI_VALUES=1` instead reads address selectors at the
  **consumer**: just before a single-record, dispatch-only ExecuteIndirect
  (max=1, stride=12, no count buffer), even when the layer refuses that
  pipeline. The program filter now names the consumer key. It uses the
  actual argument resource and offset, exactly 12 bytes through the
  existing budgeted readback, no title-side CPU read. Unmatched addresses
  are reported missing; ordinary producer address snapshots are disabled
  in this mode. The build's fixture copies different GPU argument bytes
  at a nonzero offset in three frames, verifies them after the fence, then
  tests an adjacent wrong address (three missing, no copies).
- `XL_FRAME_DUMP_ALL_ROWS=1` requests full textures. `XL_FRAME_DUMP_PNG=1`
  requests full textures and first-slice PNGs with the existing square-root
  mapping. The default copies rows at 1/8, 3/8, 5/8 and 7/8 of the height, or
  the entire texture when its height is at most four. Large depth/stencil
  subresources require full rows and a known depth layout. Statistics use
  finite values for min, max and mean and count each kind of non-finite value.
- `XL_FRAME_DUMP_BUDGET_MB` defaults to 512 MiB. Each live readback is charged
  in 64 KiB units. A value series reserves from one eighth to half the budget,
  according to the number of requested samples.
  Each queue signals completion of its submitted readbacks. A writer streams
  available results to `snapshots.txt` and flushes them before decoding any
  PNGs, so exhaustion does not hide results already captured. `frame.txt`
  records list and pass metadata. `XL_FRAME_DUMP_VERBOSE=1` adds shader-binding
  details without reading any title pages.
- Each draw line ends with the scissor rectangle in force (`scissor (l,t)-(r,b)`, rootfar2): the G-buffer's portal
  rectangle (578,0)-(1778,1358) of the 180 s scene is found this way. While the dump frame is recorded and submitted,
  `frame.txt` also gets the queues' own events in order with the `submitted:` lines: `queue Q: page mappings, n
  batches, n pages (pool, flags): [destination +pages kind] ...` (CopyPageMappingsX / BatchX; the layer applies them
  at the call, TODO D10), `Signal`, `SignalX`, `Wait`, `WaitX`.

With capture disabled no function table entry changes. The dump records copies
into private readbacks, restores texture layouts at the copy site, and adds
no CPU drain or GPU queue-to-queue wait.

### Causes found and fixed, in the order the dump showed them
1. **The title copies descriptors itself** (plain stores from a CPU-only heap into the shader-visible heap: the
   header's inline `CopyDescriptorsSimple` or its own loops), so the host heap never saw them: every table of the UI
   pass named null views. Fix (`xs_device.cpp`, "Descriptors the title copies itself"): every write of ours into a
   CBV/SRV/UAV entry puts the entry's identity into the title's 32 bytes (words 4..7: magic | heap slot, index, write
   count, check; words 0..3: ~check, 0, 0, 0); a title copy carries it. At each table bind (`host_table`) the entries
   of the table's span whose words name another entry get that host descriptor (one host copy through our copy path:
   mirror, windows, texture slots as for any copy, and the entry is tagged as itself), or a host view when the words
   are a constant buffer view the title wrote in place (inline `CreateConstantBufferView`, decoded from the header's
   native stride/format constants). Up-to-date entries cost a compare of 3 words; the shader-visible heap's shadow is
   cacheable memory now (the host GPU never reads it; write-combined memory would make the compare an uncached read).
   Measured (60 s, start screen, steady state): 8.9 table binds, 432 entries looked at and 12.1 host copies per frame,
   5.2 us per frame in all; render thread 81.6 us/frame against 75.7 with `XL_DESCRIPTOR_SYNC=0` (the A/B switch: no
   identities, no syncs). A dirty-page signal (write watch, guard pages) would cost a syscall or a fault per page, more
   than the compare. Words that are neither (the title keeps constant data inside its descriptor heap: floats seen in
   entries) are left alone and counted. Test: `xstest --title-copy` (memcpy of a CBV from a CPU heap into the visible
   heap): PASS; with `XL_DESCRIPTOR_SYNC=0` FAIL (the negative control); in build.cmd.
2. **Tables read beyond their declared length**: the composite reads entries 1 and 2 of a table its root signature
   declares with one entry. `RootSignature::read_span` (interned per signature, atomic maximum raised by the pipeline
   builders from the translated bindings) gives the span used for the identities AND for the windows of tables beyond
   the visible heap (entries 983,616.. of 1,245,184). Before, the window copied only the declared entries: the title's
   descriptor ring passes through the windowed range about 1 frame in 4, and those frames presented black (proved with
   `XL_FRAME_DUMP_COUNT`: the composite's output was zero exactly in frames whose tables lay beyond the visible heap;
   captures every 2 s: 6 of 23 black before, 0 of 23 after).
3. **Immediate samplers**. The composite's pixel program builds a sampler from constants. Its original root signature
   had no matching static sampler, leaving 1.3 draws per frame out. Space 98 now uses the shared
   [immediate sampler table](#immediate-sampler-tables-translator-45).
4. **Typeless "typed" buffer views**: the composite's vertex data is a placed raw view in R32_TYPELESS without the raw
   flag, invalid as a typed view on the host; made raw (1,418 per run). The program reads it as a StructuredBuffer
   (stride 64): on the RTX 5080 that works, GPU-based validation on WARP calls it a mismatch (see the translator need).
5. **The capture raced the title's next frames**: the copy on a queue of ours after the present fence ran after the
   title's next two frames (queued behind the present on its queue) had cleared the texture. The copy is now recorded in
   the present's own list while the texture is a copy source: no queue, no cross-queue wait (cheaper too). This alone
   did not explain the black captures (cause 2 did), but a capture is now exactly the presented frame.

### Constant buffers and structured buffers as raw views (branch rawcb; replaces the stopgap XL_CBV_COPY)
86 % of the title's constant buffer views (24,533 of 28,422 in 90 s) are on 16 or 32 bytes, not 256 (by address %
256: 16:1944 32:4466 64:2585 96:3871 128:1941 160:1942 192:1942 224:5817, others ~0), which no host CBV can express;
and the title puts SRVs where programs read constant buffers and raw or typeless views where they read "structured"
data (GBV on WARP). The translator (version 13, src\shader\README.md section 0, "Buffers are read raw") reads constant
buffers of tables and of the heap, and every structured buffer, as ByteAddressBuffers at the same binding. So
`create_cbv` writes a RAW SRV of the view's bytes (16-byte start; a view not on 16 bytes becomes a null view, counted:
none seen), and structured views (`create_srv`, `create_uav` without a counter, the console's raw placed SRVs) become
raw views when their start is on 16 bytes (else kept structured, counted). No copy, no per-bind work: one host view per
title write as before, descriptor identities and the title's own copies (`descriptor_sync`) unchanged; the stopgap
(a per-bind copy of title memory into a 32 MiB ring, `XL_CBV_COPY=1`) is deleted. `buffer_view_place` now also refuses
a raw view whose first element is not on 16 bytes (the host removes the device for one). Exit log line: "constant buffer
views as raw views: ..., structured buffer views made raw ..., left structured ...". `xstest`'s pixel shader reads its
table constant buffer raw (the title-copy test and its negative control `XL_DESCRIPTOR_SYNC=0` hold).
Measured (2026-11-30, 60 s, `start.pad`, `XL_CAPTURE=1`, no XL_CBV_COPY): 31,872 constant buffer views written as raw views (0 without a host buffer, 0 off 16 bytes), 5,483 structured views made raw, 0 left structured; captures at 30 s 99.9 %, 50 s 86.5 % (the subtitle menu after the script's A), 60 s 70.6 % of pixels not black (40 s: the known green frame); process commit at the end 9.03 GiB (peak 10.99), system commit 23.86 GiB before and 23.67 GiB after the run; no driver events from the run. The translator recount is unchanged (18,331 of 28,139), DXIL 232.2 -> 226.1 MB.

### Dword views (translator 118, branch nullview, 2026-12-05; supersedes the raw views above)
Raw views must start on 16 bytes; the title's views do not (a world run nulled 405,938 of them: constant buffers at 4
mod 16, structured views at element offsets, the lighting chain's inputs among them). Since translator 118 every title
buffer view a translation reads as dwords (constant buffer views, structured views with or without a counter, raw
views, R32_TYPELESS views; created, placed and heap descriptors alike) is written as a **dword view**: a structured view
of stride 4, Format UNKNOWN, no flags, the default component mapping, starting at the title view's exact byte
(`xs_dword_view.h`); the translations declare `(RW)StructuredBuffer<uint>` (or `<int>`, src\shader\README.md section
0, "Buffers are read as dwords"). Declared stride = bound stride, so the access is defined (a raw declaration on a
structured view is not: the RTX 5080 read it truncated). One span rule for every path (`xs_range.h` `dword_span`, unit
test `test\hang_bounds_test.cpp`): a start off 4 bytes is null ("not on 4 bytes": the console masks the final address
of a raw access, no dword view expresses it), fewer than 4 bytes null, past the host buffer null, `bytes % 4` covers
floor(bytes / 4) dwords and is counted as a tail, more than UINT32_MAX dwords (0x3fffffff for views that are not
structured) null ("4 GiB or more"). A counter stays attached where the rule before kept it (same host buffer, 4 KiB);
typed views stay typed, an R32 one gets a dword alias (`xs_alias.cpp`, "Raw UAV aliases" below: aliases are dword views
now, at any 4-byte start). Root SRV/UAV arguments off 4 bytes go to the placeholder ("SRV/UAV not on 4 bytes",
`xs_list.cpp`). Null stand-ins of these kinds are null dword views (SRV 0 elements, UAV 1): a layer-made null UAV keeps
its alias kind "unbacked", so a translation that writes it is still refused; the title's OWN null view (a null
resource) is a null dword view and the dispatch runs (before 118: a typed null UAV, refused when written; GBV and
`dword_probe_test` show stores and atomics on it are no-ops). The layer's own raw views stay raw (counted: "raw host
views of the layer not on 16 bytes", must be 0). The module asserts `kTranslatorVersion >= 118` (`xs_dword_view.h`): an
older translation never meets these views (the stage cache is keyed by the version). Exit log lines: "d3d12_xs dword
views written by origin: ..." and "dword views null by origin (not on 4 bytes / other rule): ...; with a tail ...; 4 GiB
or more ...; title component mappings that are not the default ...". Tests: `xstest --raw-outputs` case 6 (four outputs
with every view 4, 8, 12 bytes past 16, counters attached; 2 bytes past: null, refused "not on 4 bytes"), the reason
test (an R32_UINT view 2 bytes past a dword), `dword_probe_test` (the host's behaviour on WARP with GBV and the RTX,
controls: GBV id 1387 on a stride mismatch, the runtime refusing a raw view at 12 past 16), shader_test (declarations,
`>> 2`, int elements, the M3 refusal, six text mutations caught), the benches' `--view-offset` and `--views old`.
The title's own null TYPED buffer UAV (no resource; world run w1: R32_UINT null views with 0 or more elements in the raw
UAV slots of the lighting chain's ExecuteIndirect programs, 23645965ef1c8696 and others, refused as "no dword form")
gets a null dword view as its alias (`xs_alias.cpp`): the console's null buffer descriptor has no records whatever its
format, so a raw access reads 0 and stores go nowhere, as on the null dword view. Layer-made nulls stay "unbacked".
Exit log: "null dword aliases of the title's null typed views". Test: `xstest --raw-outputs` case 10 (elements 0 and 8);
control `XL_TITLE_NULL_ALIAS=0` (refused as before; test control only).
A PLACED buffer UAV of no element (CreatePlacedRawUnorderedAccessViewX with NumElements 0 over a resource narrower than
one element; world run r1 of 2026-12-05: root 1 slot 2 of the geometry-pool writers 5f05e50f1a65d821, ebad65b1c9448167,
d198d70b65873618, structured stride 16 at a title address) is the title's own null view too: its console descriptor has
no records, so loads read 0, stores and atomics are dropped and the size query says 0, whatever the address. It was "a
raw buffer view of title memory no host buffer covers", refused as unbacked, and the pool writers were left out (the
mesh draws then read a stale geometry pool). Now a null dword view (structured, raw kinds) or a null typed view with
the null dword alias (typed). Exit log: "buffer UAVs of no element written as the title's null views". Test:
`xstest --raw-outputs` case 10 (structured 16, raw, R32_UINT over block 0, which keeps every word); control
`XL_EMPTY_UAV_NULL=0` (refused as before; build.cmd).

### Placed textures the GPU does not write: through the texture path (X4 step A, branch x4a, 2026-11-30)
Design: `docs\unified-memory-design.md` 15.2 ("Step 1 of the green finding") and 15.6 step A. Files: `xs.h`
(`placed_cpu_texture`, `kResourceGpuWritten`), `xs_device.cpp` (`placed_cpu_srv`), `xs_resource.cpp`
(`resource_realize` refuses them, `resource_gpu_written`), `xs_list.cpp` (copy / resolve), `xs_texture.cpp`
(`texture_placed_take` / `_gpu_written` / `_source`, `record_take`, `record_free`), test `test\xstest_cpu.cpp`.
- A texture placed at a title address without render-target / depth / UAV flags gets NO host texture of its own any
  more. `CreateShaderResourceView` of it is the raw view of its description and address (`texture_view`): one record,
  one upload at the first view, again on the journal's events (MAPPED / ALIASED / WRITTEN / PAGES_WRITTEN), a GPU-written
  twin at the same address shown instead (no upload). Barriers on it are left out (no host object), as before.
- The first copy or resolve INTO it makes it GPU-written for good (flag bit `kResourceGpuWritten` in `Resource::flags`,
  masked from `GetDesc`): its record's complete host texture moves to the resource (no second VRAM copy; the slots that
  showed it keep the same object), or it gets one of its own in COMMON (the copy promotes it); its address is then a
  target (`g_targets`), the records of its description there end (slots get its texture, or a null view across format
  families), and nothing uploads it again. As a copy SOURCE it lends its record's host texture (a copy before any
  upload is left out and the record queued: counted).
- Cost: nothing per draw or bind; one table pass per resource that turns GPU-written (TODO: by address with C1's page
  chains). Exit line "placed textures the GPU does not write"; first 32 views logged with their address.
- Control: `XL_PLACED_CPU_TEXTURES=0` restores the empty host texture. `xstest --cpu-texture` (R8 512 x 512 over 4 pages
  aliased into an ALIAS reservation by `CopyPageMappingsX`, filled before its first view): first view exact (1 upload),
  pages written by number -> exact again (1 upload), render-target twin: shows its clear, 0 uploads, 0 textures made;
  copy into a viewed texture: the view made before the copy shows the copy (record's texture moved), a later CPU write
  + journal uploads nothing; copy source exact (lent); ledger audit 0. With the control it fails 10 of 29 checks
  (build.cmd requires both).
- Game (60 s, `start.pad`): the video planes ARE viewed through this path now (9 R8 planes, three sets, viewed once in
  frame ~506-618), but the green stays (captures 40 s and 50 s: G 135, 100 %): (1) the views come before the decoder
  has written anything: the first upload of every Cb/Cr plane read 0 of 2,088,960 bytes not zero, so a "first upload
  only" picture is all zero; only the watch (steps B/C) can show the video. (2) The Y planes (3840 x 2160) never upload:
  their console size is 8,355,840 bytes = 127.5 pages and the title maps only 127 (the page at offset 0x7F0000 is never
  aliased), so the texture path waits for it for ever. Needed: a read that takes pages the title never maps beyond
  the texels it samples as zeros (or the size the title maps), else the Y plane stays null after the watch too.

### The device loss after the legal screens (branch lost, 2026-11-30)
The user's 4-minute run (start.pad + host input) got past the legal screens, then black, then `0x887a0005` with
"video memory: budget 13955 MiB, process usage 21182 MiB". Two reproductions here (start.pad, 240 s, `XL_D3D_DRED=1`,
logs `xl-scratch\lost\run-base.log`, `run-fix1.log`); both caused nvlddmkm 153 resets (10:57, 11:05), so no third run
was made: the rest is offline.

**Where the video memory went (user's run, ledger at the loss):** GPU blocks 16.9 GiB = host textures 16.47 GiB
(55,391 records) + placed targets/committed ~0.4 GiB; the write-combined pool's home in VRAM 2.2 GiB; target tile heaps
1.15 GiB; ~0.9 GiB outside the VRAM owner (descriptor heaps, 85,177 pipelines, swap chain, driver). The page-group homes
opened as host heaps (19 = 4.7 GiB, all 29 = 7.1 GiB in fix1) are the title's own pages in SYSTEM memory
(`OpenExistingHeapFromAddress`, non-local segment: 7.7-10.3 GiB non-local), not VRAM, and not copies. The textures were
our leak, not the title's demand: the title streams textures through the same memory; every record kept its host
texture until its pages were unmapped or its range released (neither happens: the title rewrites pages in place),
eviction was off, and journal writes re-uploaded records nobody showed any more (23,618 re-uploads). Measured at the end
of fix1: 11,478 live host textures (5.6 GiB) shown by no descriptor; the sweep had already ended 31,301 records and
dropped 23,746 host textures (8.95 GiB). The base reproduction reached 30.5 GiB of process video memory and 55.6 GiB of
process commit (every host heap is charged to system commit; system commit 89.0 of 89.6 GiB).

**What changed (`xs_texture.cpp`):**
- the sweep (`gc_slice`, upload worker, every 100 ms, at most 4,096 records and 0.5 ms under the locks): stale slots
  back to the bounded pool (it ran full: 11,228 / 53,164 views without a slot), records with no live slot, not pinned,
  not queued and not viewed for 120 frames (`XL_TEXTURE_ORPHAN_FRAMES`) end and their host textures are dropped
  (deferred behind the GPU); journal entries do not re-upload such records. `XL_TEXTURE_SWEEP=0` is the old behaviour.
- eviction on by default (`XL_TEXTURE_EVICT=0` off), one sorted pass instead of a scan per victim. NOTE: this title has
  heap-indexing root signatures, so eviction never runs for it (`over budget ... of it with heap-indexing 78100`): there
  is no use signal per texture; the sweep is what releases.
- never beyond the budget: a host texture that does not fit after eviction is refused (null view, `budget_wait`), and
  asked again by the sweep when there is room (fix1: 78,100 refusals, 27,551 retries; the VRAM owner stayed at 13.4 of
  14.0 GiB). The textures' limit is now the OS budget minus what the process holds OUTSIDE the owner (measured, 2.9 GiB
  at the end of fix1; the fixed 1 GiB reserve let the process pass the budget by 1.7 GiB) minus 512 MiB.

**The three calls (`xs_list.cpp`, `xs_device.cpp`):**
- `AllocateFromCommandAllocatorX` (memory with the allocator's lifetime, CPU writes, GPU reads at the same address):
  bump allocation in 64 KiB pages of the UPLOAD blocks of `xs::vram` (each block is a region of the address map, so the
  pointer IS the title's GPU address); pages kept across `Reset` (high-water mark), freed with the allocator, at most
  256 MiB per allocator, null as the console answers when nothing is available. No host object per call, no lock
  unless a new page is needed. fix1: 2,035 calls, 42 pages (2.6 MiB). Before, the TODO thunk returned `0x80004001`
  (E_NOTIMPL) as the POINTER and the title wrote 640 bytes there (memory below 4 GiB that is mapped: corruption).
- `DispatchX`: `USE_THREAD_DIMENSIONS` divides by the program's group size (translator reflection; PSV0 for host DXIL),
  ordered append counted (no host equivalent), the other flags are launch hints.
- `CreatePlacedRawUnorderedAccessViewX`: buffers (what the game makes: raw/typed/structured, 32 B .. 128 KiB at
  0x83xxxxxx) are UAVs of the region's buffer with the element offset (zero copies); textures view the placed target at
  the address, else a null view (TODO, counted).
- Tests: `xstest --lost` (shader reads allocator memory at its address, also > 1 page, same memory after reset; DispatchX
  thread/group counts; raw UAV writes exactly its range; sweep drop and re-make; 15 x 4 MiB under a 64 MiB budget are
  partly refused) with controls `XL_TEXTURE_SWEEP=0` and `XL_TEXTURE_EVICT=0` (must fail; build.cmd); main's module fails
  7 of its 21 checks.

**Still open (evidence, hypotheses):**
- fix1 still ended in a TDR (`0x887a0006` DEVICE_HUNG, nvlddmkm 153) at ~220 s. DRED: no page fault; all 64 breadcrumb
  lists complete (no list in flight), so the hang is not in a recorded command. At that point: process video memory
  16.3 GiB over a budget of 15.0 (1.7 GiB "SPILL"), system commit 74.9 of 75.6 GiB (pressure 2, 1.1 GiB free), process
  commit 42.4 GiB (4.5 GiB at the first compile). Both reproductions and the user's run died with system commit near
  its limit (base 89.0/89.6). Hypothesis 1: VidMm cannot demote/page under commit exhaustion and the paging work times
  out (fits "no command in flight"). Hypothesis 2 (GPU waits on values nobody writes) was wrong: the values are
  written by the title's own lists; our order deadlocked them (fixed on branch gates, next section).
- process commit: ~28 GiB was explained (title 11.6, GPU blocks 12, WC pool heap 2.2, tile heaps 1.2); the other ~14 GiB
  were the driver's shader compiler, up to 13 GiB for four runaway compiles (measured and bounded on branch commit,
  "Process commit, measured" below).
- the descriptor slot pool (65,536) was too small for this title's copy traffic (pool full 53,164 in fix1; that count
  was doubled by the view path: 26,582 views and copies). Sized on branch gates (next section).
- 7.1 GiB of page groups opened as heaps when the GPU touches one page of each: pinned system memory.
- The two reset bursts (10:57: 9 events, 11:05: 16 events) fell inside these game runs; another agent's xmem_vram_test (step B, GPU fill into a VRAM pool) hung the GPU at about the same times, so the attribution is not clean. fix1 itself was reported HUNG (the guilty process), not RESET. xmem_vram_test --cycles 6 with XL_D3D_DRED=1 in this tree, alone on the GPU: passed, no event; no shared cause shown.

### The gates after the legal screens: a write before a wait, and the slot pool (branch gates, 2026-11-30)
**Who writes the values.** `XL_D3D_TRACE_VALUES=<lo>-<hi>[:<n>]` (hex; `xs_sync.cpp`) logs every recorded write and
wait in the range (list, host work before it, the title's code that called; run with `XL_D3D_TIMING=0` so the caller
is the title, not our timing wrapper), each submission of such a list (queue, place in the batch, its values in order),
gates opened and writes done. One 150 s run with start.pad (`xl-scratch\gates\run-trace.log`) showed that nothing is
missing: every awaited value at `0xb4417fe00..fff8` is written by the title's own lists with Write64BitValueBottomOfPipeX
(title+0x7d2198, +0x6c6678; waits from title+0x248ff82, +0x2484b12), a frame counter per value. Each frame a compute
queue's list records `Wait(fe00 >= n); Write(fe08 = n); Wait(fef8 >= n); Write(ff00 = n)` with no host work between,
and the direct queue has `Wait(fe08 >= n)` in list 18 of a 25-list batch and `Write(fef8 = n)` in list 25. On the console
the compute queue writes fe08 before it waits for fef8. We did ALL writes of a list after it, so the compute queue
waited for fef8 before writing fe08, the direct queue waited for fe08 before list 25: both stood until the gates'
timeout (500 ms), several times a frame (816 late gates in the 4-minute fix1 run, 309 in the trace run).

**Fix (`apply_in_order`, `xs_sync.cpp`).** A list with a wait that is not satisfied at submission is taken in its
order: writes recorded before any host work of the list (bottom of pipe of everything the queue had before it) and
before a later wait are done before that wait (one signal of the queue's fence per run of them, the CPU write when it is
reached), then the wait; the rest stays as it was (waits before the list, writes after it). Cost: one more host fence
signal per such list (about 3 per frame in the game), no batch split more than before. A write after host work and
before a wait of the same list would need the host list cut there: counted (`writes after work before a wait`, 0 in the
game then; ~399 per run on branch depthcls: "Lists cut at a wait" below now cuts them) and said. `XL_SYNC_IN_ORDER=0` is the old order. Test: `xstest --sync` case `handoff` (the game's pattern on a
compute and a direct queue): 0 late gates, done at once; control `XL_SYNC_IN_ORDER=0` fails (2 late gates, 516 ms;
build.cmd runs it). Also fixed: the completion thread read the time before taking its lock, so a gate pushed meanwhile
had `now - since` wrap around and was opened at once as late ("not satisfied in 1844674407370 ms", 3 times in the
verification run: the queue went on without the value).

**Descriptor slot pool (`xs_texture.cpp`).** Address space for 4,194,304 slots (64 bytes each, 256 MiB reserved once)
committed in 64 KiB steps as the high-water mark rises: no allocation per view, slot numbers stay valid. Full is counted
once per failure (the view path counted it twice) and said once; the texture log prints live, peak, high-water and the
committed MiB. `XL_TEXTURE_SLOTS=<n>` sets a smaller pool. Test: `xstest --lost` check 6 (100,000 views of one texture
get 100,000 slots in 47 ms, all back with their heap); control `XL_TEXTURE_SLOTS=65536` fails (34,466 views find it full).

**Verification run** (ingame.pad, 400 s asked, DRED, `XL_D3D_STATS=900`, captures every 15 s in `xl-scratch\gates\cap`;
log `xl-scratch\gates\run-verify.log`). It ended at ~122 s with `0x887a0006` (DEVICE_HUNG), one nvlddmkm 153 (11:51:22).
Until then: gates 15,787, late 27 (3 of them the wrap-around above, the rest at the hang: the stuck queue's writes never
came), writes done before a later wait 1,050, writes after work before a wait 0. Slot pool: peak 93,786 live (69,710 at
the end), 5.8 MiB committed, full 0. Video memory 13,980 MiB of a budget of 14,113 (VRAM owner 7,048 of its limit
13,089; non-local 10.3 GiB, of it pinned 2.4); process commit 35.2 GiB, system commit 69.4 of 70.6 GiB (pressure 2).
Compute dispatches 105.5 per frame (19.5 in fix1: the compute queues no longer stand). Screens: 105 s the green prologue
video (see Open), 121 s black with the loading spinner (loading into the world after the prologue was skipped).
**The hang (found and fixed on branch world, next section):** DRED: page fault at GPU virtual address 0 (no allocation there); compute
queue pipe 1 (host queue of title queue 64A7FD20) stopped in a list of 3,659 commands, nearly all Dispatch, after 1,224;
every other queue waits behind it. So a compute program of the world loading reads or writes through a descriptor or
root view that is address 0 (an entry never written on the host, e.g. beyond the host heap: "uses beyond the host heap
1,050,479", or a root view at an address no host buffer covers). Next: replay that list offline (frame dump of the
loading frames) or log the pipeline and the table/root bindings of the dispatches on that queue near the hang.
### Lists cut at a wait (branch syncsplit, 2026-12-03; `xs_cut.cpp`, `xs_sync.cpp`)
**Problem.** In play the compute queue's list is `WAIT(fe00>=n)@0 W64(fe08=n)@1 WAIT(fef8>=n)@1 W64(ff00=n)@9` (@ = host
work before it): the write of fe08 comes after work, so `apply_in_order` could not do it before the wait for fef8; it
was done at the list's end, the direct queue waited for fe08 before writing fef8, both stood until the gates' timeout
(500 ms). Run m1 (`xl-scratch\claude-depthcls\ab\m1`): 399 `writes after work before a wait`, 3,470 late gates, frames
1381-1800 at 486-500 ms in 45 % of frames (75 % of the time).

**Fix: the host list is cut at such a wait, while it is recorded.** `record_wait` (xs_sync.cpp): if the current part
of the list has a write after work (`List::seg_wrote`), the cut is due (`cut_pending`; barriers recorded before the wait
go out into the first part); it is made at the next host work or barrier flush, whichever comes first (`list_cut_now`
from `work()` and from `flush_barriers`: barriers recorded after the wait go into the part after it also when the batch
flushes inside a barrier call (full, legacy and enhanced texture barriers mixed) or with `XL_BARRIER_BATCH=0`; audit B1).
With neither before Close, the wait stays the list's tail wait as before and the test case `handoff_work` is unchanged. `list_cut` (xs_cut.cpp) closes the host list, opens a second
one (made once per title list, kept with it, at most `kCutHosts` = 8 parts) on the same allocator with the current
pipeline, and sets the host state again from `List::shadow` (`HostShadow`, xs.h: every state call of the list goes
through `hs::` and is kept there: heaps, root signatures, tables, root views, root constants (a log, compacted at 160
to one entry per parameter and offset), pipeline, topology, viewports, scissors, blend factor, stencil reference,
index and vertex buffers, render targets and depth, depth bounds, shading rate). Render targets are not replayed from
the title's descriptor slots: before the first host list closes, the bound RTV/DSV descriptors are copied into two
small heaps of the cut's own (`ListCut::views`, made once per list) and the count of RTV/DSV writes
(`g_target_views_written`, bumped by every writer before its host write) is read again; unchanged, the next host list's
`OMSetRenderTargets` reads the copies (no window for a `create_rtv` on another thread); changed, the cut is refused
while nothing is closed yet (audit B2). `hs::targets` reads that count before the host call. With `XL_SYNC_SPLIT=0` the
`hs::` calls keep no shadow (one branch each). Each sync op carries its part (`seg`).
At submission the parts of a cut list go one ExecuteCommandLists each, with the same order as for whole lists, per part
(waits before, writes before a later wait, writes after): the write of fe08 is done after the first part, then the
wait for fef8. Cost: one more ExecuteCommandLists and one fence signal per cut, the state calls replayed (counted,
`d3d12_xs cuts:` line). The boundary between parts is a full flush on the host (stronger than the console's order) and
buffers decay to COMMON as at any batch split. Refused by name (counted, the write stays at the list's end, the old
behaviour): host list not open (no TODO: nothing more of that recording reaches the host), a query open across the
wait, render-target or depth descriptors written since the targets were set or while the cut copied them, constant log
lost, more than `kCutHosts - 1` cuts, the host list recording into another allocator than the title's (a failed Reset),
list, heap or reset failure (after a failed Reset of the second host list the rest of the recording reaches no host
list: its executions are left out, said). `XL_SYNC_SPLIT=0` cuts nothing (the old order). Known, not changed here:
barriers recorded after a TAIL wait (no work after it) still go out before it (Close settles, then flushes).
Counter wording: `waits_hoisted` (the stats line's "recorded after work") counts waits recorded after work of their list,
tail waits included; those are done after the list and counted again as "waits after their list's last work".
GPU timing (`XL_D3D_TIMING`; train103 audit R5/I4, diagnostics only): a cut list's timestamp pair is begun in part A
(at Reset) and ended and resolved in its last part, so its measured span covers every part AND the gate waits between
them (the other queue's work before part B's wait opens): the hand-off compute lists look slower in the timing file than
their GPU work is. Per-program pairs are taken after `work()` and never straddle a cut; a left-out list gets no entry.

**Test.** `xstest --sync` case `handoff_mid` (shader `test\xstest_sync.hlsl`): the game's pattern with dispatches on
both queues; checks the GPU results (A before the direct queue's dispatch, B after it with the state of before the cut)
and 0 late gates; one buffer barrier before the wait and one call of 17 buffer barriers after it (the batch flushes
inside the call): the host barrier log (`XsBarrierRecord::part`) must show 1 in the first part and 17 in the second;
build.cmd runs it again with `XL_BARRIER_BATCH=0`. Control `XL_SYNC_SPLIT=0` fails, and build.cmd requires it to fail
for its reason (`gates opened late 2, lists cut 0` in `run\xstest_sync_control3.txt`). Case `targets_cut`: a direct
list with a render target, viewport, scissor, signature and pipeline set once, cut at two waits in one recording
(the compute queue writes the awaited values between): three draws land in three columns of the same target (pixel
check), 0 late gates; then the same list with an RTV written after `OMSetRenderTargets`: the cut is refused by name
(`cuts_refused_targets`), both draws still land.

**With the submission checks and audit N2 (integ98, translator 98).** Every check at submission (`host_refuses`,
`d16_execute_check`, `typed_execute_check`: viewtype / colorchain2 volume packing / UNORM) is per title list and reads
one evidence table per recording; commands of part A and part B add to the same table (a cut never clears it). So a
table rewritten after Close invalidates the whole list and part B is never left out on its own. A list left out
(`List::gpu_left_out`) has every part skipped in `execute_host` (`no_host_list`), so neither part runs; `sync_execute`
still walks its parts in order (`submit_part`): part A's writes after a queue signal, part B's waits, part B's writes and
fence signals after them: the console's value order, as for a left-out list that was not cut. Removed from the batch as
before (values not applied): closed by us, Close failed (also a cut whose Close or second Reset failed), executed while
open (`host_open` of the current part). `host_refuses`' allocator test covers all parts (a cut is refused unless the
host list records into the title's allocator; every part is Reset on it). Viewtype's channel-class root constant goes
through `hs::constants`, so part B gets it replayed. Test: `XSTEST_LEFT_OUT_CUT=1 xstest --left-out-values` (the N2 list
cut at a mid-list wait, then left out: one cut, part A's value while part B's wait is still closed, part B's signal only
after it, no dispatch ran); control `XL_SYNC_SPLIT=0` must fail (part A's value only after the wait).

### Process commit, measured (branch commit, 2026-11-30; `xs_census.cpp`, `xs_meter.cpp`, `xs_compile.cpp`)
The process's commit grew 8.5 -> 38-42 GiB after the legal screens and the system ran out of commit. Measured, not
guessed: `XL_COMMIT_CENSUS=<s>` walks the address space every <s> seconds (private / image / mapped, private commit by
allocation size), sums every heap (`HeapSummary`) and counts what each module holds through its import table
(`xs_meter.cpp`: HeapAlloc/ReAlloc/Free, VirtualAlloc/Free and the CRT's malloc/free of nvwgf2umx, nvgpucomp64, every
nv*.dll, D3D12Core, DXC and this module). Without the switch one line every 30 s: process and system commit, our heaps,
the shader compiler's memory, video memory, host pipelines alive, compiles in flight (kinds), frame times of the last
30 s. Logs in `xl-scratch\commit` (base = main + census, fix1..3 = the steps below; start.pad, 240 s, DRED on).

**What held the commit (base, 120 s; process 30.2 GiB, system 64.4 of 65.6 GiB, the title had stopped presenting)**
| owner | GiB | how it moved |
|---|---:|---|
| graphics module heaps (VRAM; every byte is private address space of the process, so commit) | 13.6 | 4.1 at 30 s -> 13.5 at 60 s (textures; capped by the VRAM budget), then flat |
| the driver's shader compiler (nvgpucomp64: heap 9.1 + VirtualAlloc 1.4) | 10.6 | 0.4 at 10 s, 3.5 at 50 s, 0.13 heap at 60 s (compiles ended), then 4 compiles in flight: 4.8 -> 9.1 |
| xmem: the title's private memory (its section pages are NOT process commit) | 4.6 | flat |
| process heap, not attributed (freed compiler blocks the heap keeps committed, other modules) | 3.1 | 0.2 -> 3.1 |
| nvwgf2umx (the user-mode driver; 8,367 host pipelines alive) | 0.5 | flat after 30 s |
| this module's malloc 0.3, D3D12Core 0.1, the kernel's charge without address space 0.1 | 0.5 | flat |
- Host pipelines are cheap: ~70 KB each in the user-mode driver (8.3-10.1 k alive). The "85,180 pipelines" of the
  device loss were the title's 28,216 pipeline objects + 56,964 derived records (lazy: 136 bound), not host objects. A
  bounded host-pipeline cache would save < 0.7 GiB; not built.
- The compiler is the whole growth: ordinary compiles take 12-48 MiB (offline vertex) and up to 143 MiB (offline mesh)
  of working memory; a few programs RUN AWAY: compute `78a7916ffecf6bc3` (200,056 bytes of DXIL) grew to 8.7 GiB alone in
  200 s and never ended, `fc9ce944a9f7da10` (200,212 bytes) the same, offline vertex `22c2bc0183b2f92e` and
  `e84933078a36e3be` (74.5 KB pixel stage) ran 194 s at ~3 GiB. Nothing frees it but the compile's end. The compiler
  also keeps ~2.3 MiB per compiled program after the pipeline is released (VirtualAlloc, 1.4-1.8 GiB in the game).
- The title stops presenting when the system's commit is gone (base: 1,142 -> 1,152 frames from 90 to 120 s).

**What changed**
- Gate by count only (first try, fix1, `compile_gate_decide` with the compiler's measured memory): useless against
  runaways: the four started small and grew to 13 GiB. Admission cannot bound a compile that grows after it starts.
- Heavy lane (fix2, `xs_meter.cpp`): the compile threads' calls into the compiler's allocator are counted per thread;
  only ONE compile at a time may pass `XL_PIPELINE_COMPILE_LIGHT_MB` (512); another one that would waits inside its
  next allocation (before the original call: no heap lock held) until the heavy one ends; a watchdog lets it go when
  the heavy one stops allocating for 2 s or no frame is presented for 500 ms (it may hold a driver lock others need).
  Held compiles do not count at the gate and the pool has twice the gate's threads, so ordinary compiles go on.
  Not enough alone: one runaway took 8.7 GiB by itself.
- Runaways parked (fix3): a compile whose working memory would pass `XL_PIPELINE_COMPILE_HARD_MB` (1024, 7x the largest
  ordinary one) is parked for good at that allocation (a driver compile cannot be cancelled in the process): its
  memory stays at 1 GiB instead of growing, it gives up the heavy slot, the pool starts a replacement thread, and the
  pipeline goes on `<cache file>.runaway.txt` (name, kind, program key, DXIL sizes): no later start compiles it
  (`pso_acquire` answers E_OUTOFMEMORY, the pipeline is a stand-in). Delete the file after a driver or translator
  change to try again.
- The gate itself (`compile_gate_decide`, a pure function): one compile always runs; another while (the working memory
  of the compiles in flight, or their expectations) + the new one's expectation <= `XL_PIPELINE_COMPILER_MB` (4096;
  expectation = largest measured for its kind, at most the light limit), the system's free commit stays over the
  reserve after it, the process commit no ledger explains has grown < `XL_PIPELINE_COMPILE_GROWTH_MB` (4096) and xmem
  reports no pressure. After a compile that took >= 256 MiB the process heap is compacted when no compile runs
  (`XL_PIPELINE_HEAP_COMPACT=0` off; not reached in the runs: heavy compiles park now).
- Cost: the meter patches only the compiler module's imports by default (a HeapSize before each free, on compile
  threads); the census's other modules run on title threads too, so they are counted only with `XL_COMMIT_CENSUS`.

**Numbers (start.pad, 240 s; process commit / the compiler's memory / system commit, GiB)**
| | 30 s | 60 s | 80-90 s | 120 s | end |
|---|---|---|---|---|---|
| base (main + census) | 8.7 / 1.9 / 43.1 | 19.6 / 1.8 / 53.7 | 25.4 / 6.6 / 59.5 (90 s) | 30.2 / 10.6 / 64.4 | froze (no exit report), 0 nvlddmkm |
| fix1 (gate, no lane) | 7.8 / 1.1 / 42.6 | 19.3 / 9.5 / 54.2 | 30.7 / 13.1 / 65.5 (90 s) | 31.4 / 13.1 / 66.1 | 31.8 at 213 s, froze, 0 nvlddmkm |
| fix2 (lane) | 9.6 / 3.1 / 44.5 | 19.5 / 9.0 / 54.5 | 29.5 / 10.5 / 64.8 (91 s) | 31.6 / 11.9 / 66.4 (144 s) | froze, 0 nvlddmkm |
| fix3 (lane + parking) | 9.8 / 2.8 / 44.1 | 19.0 / 2.3 / 53.6 | 19.4 / 2.4 / ~54 (80 s) | TDR at ~85 s | 1 nvlddmkm 153 (+33 event 13) |
fix3 held 19.1-19.4 GiB from 60 to 80 s (graphics heaps 12.9, title 4.6, compiler 2.4 of which 1.0 parked); frames in
the 30 s before 60 s: 369 at p50 33.4 ms, p99 500 ms (loading); the whole run 1,108 frames at p50 33.35, p90 76, p99 200,
max 1,817 ms. Then `0x887a0006` DEVICE_HUNG with all 64 DRED breadcrumb lists complete and "page fault at GPU address 0
(allocation there: none)" — the same signature as the lost branch's fix1 TDR at ~220 s (system commit then was NOT
exhausted: 53.7 of 65.6 GiB at 60 s): the hang is not the commit. The runs before froze first (commit exhausted), so this
run got further. Per CONTRIBUTING.md no further game run was made after the 153; the 400 s `ingame.pad` run is still owed.

Proof (`pcache_test`, run by build.cmd): `meter` (this program metered as the compiler: heap, re-allocation,
VirtualAlloc bytes per thread and in all, peak; CRT allocations are not compiler memory), `lane` (a second compile over
the light limit waits for the first to end; CONTROL without the lane: no wait; watchdog after 2.0 s; a compile over the
hard limit parks at 768 MiB and the next heavy one goes on at once), `runaway` (a listed pipeline is not compiled by the
next start; CONTROL: another one is), `gate` (the rule case by case; 32 real driver compiles on 4 threads: at most 1 at
once under a 1 MiB budget, 13.8 MiB working memory per compile measured; CONTROL with 100 GiB: 4 at once).

Open: the TDR above (another agent's: gate values / descriptors); a compile helper PROCESS (job-object memory limit,
killable; blobs back through the cache file) would bound runaways without a parked thread and without the 1 GiB they
keep, but static-sampler slots follow root-signature creation order per process (see "Static samplers"), so it could
only take pipelines without static samplers; the four runaway programs belong to the translator owner (why does
NVIDIA's compiler grow without end on them: loop shapes, huge switch?); the textures' 13 GiB of heaps are the next
largest part of the commit.

### The bind ring: tables beyond the host heap (branch world, 2026-11-30)
**Cause of the world-loading hang.** The verification run above bound 1,050,479 tables "at the heap's first entry":
`tables beyond the visible heap: window hits 28, copies 12857, all windows in flight 1050479`. World loading binds ~1,300
tables a frame on ~135 lists, a large part of them at entries above 982,848, and the 63 cached windows of 256 entries
ran out in the first loading frame; every further table there was bound at entry 0, i.e. compute programs read and
WROTE through whatever views the title keeps at entries 0.. (views of other kinds). The device hung with a page fault
at address 0 in a list of 3,659 dispatches. The user's 4-minute run (`lost\run-fix1.log`) had 141,021 such binds too.

**Attempt 1, the fold (commit aa9d9f2, replaced).** Title entries beyond the host part shared host entries with the
entries 262,336 below them, checked per entry (a write took a shared entry only when the other half's tables were
retired, a bind used it only when it held its half). xstest passed, but one game run (ingame.pad,
`xl-scratch\world\run-verify1.log`) showed the title's ring live in BOTH halves within the same frames: 1,924,437
writes blocked, 355,830 binds sent to the windows, 349,556 bound null; the device hung again at ~65 s (3 nvlddmkm 153).
No static mapping of 1,245,184 entries onto 1,000,000 works for this title: its upper heap is in use all over at once.

**The bind ring** (`xs_ring.cpp`). The CPU-only mirror spans the full title heap. A bind that
crosses the directly visible prefix receives an immutable copy of its known extent. Unknown,
overlong and out-of-range copies are counted and refused before reserving entries. A failed bind
blocks dependent work on that side of the list and has a named skip verdict.

Each recording suballocates contiguous tables from runs of 128 descriptors. It may share a previous
copy when the heap, entry, extent, optional raw-view substitution and revisions match. Writes to
any of the source's 64-entry revision groups invalidate the proof. This includes host descriptor
copies, native CBV materialization and asynchronous texture publication. Each host submission that
reads ring entries signals its queue fence. List reset, list destruction or allocator reset drops
the recording's right to replay. Reuse then depends on the last signal of every queue that executed
it. A failed allocation leaves the free space available to other lists.

Raw UAV aliases (2026-12-02, branch rawalias; since translator 118 the aliases are dword views, only typed R32 views
need one, and "no raw form" means a start off 4 bytes: section "Dword views"). Every translation reads buffers raw; the title binds typed R32_UINT
and structured views where programs read bytes (compute d639cccd115c67e0: a 32-byte and a 16-byte structured view and
an R32_UINT view on three of its four raw outputs). On the console a buffer descriptor is base, size and stride or
format, so a raw read covers exactly the view's bytes; the host needs a raw view of those bytes (NVIDIA reads zeros
through a structured view read raw: mandy, another project descriptor/host.rs; learned there, no code taken). So:
- placed structured UAVs (`CreatePlacedRawUnorderedAccessViewX`) without a host counter are written raw at once, as
  `CreateUnorderedAccessView` and the placed SRVs already did (no per-dispatch cost);
- for a typed R32_UINT view and a structured view that keeps its counter, the alias directory (xs_alias.cpp) keeps a raw
  view of the same bytes beside the entry (first byte FirstElement * element size, NumElements * element size / 4
  words, no counter: translations have no counter operations); a view with no raw form (start off 16 bytes, a typed
  view with a counter) is marked incompatible;
- the pipeline keeps every raw UAV its reflection reads from view tables (up to 8; the title has up to 6). At a
  dispatch, only for such programs and only when the heap has alias pages, each of those entries is looked up: an
  incompatible one refuses the dispatch by name; tables with aliased entries are bound again as one ring copy with all
  their aliases (up to five per table since finalpic 2026-12-06, part of the ring cache key; xs.h `raw_alias_add`: a
  4-bit count and five 12-bit table slots, so a slot is below `kRingMaxTable`), made only while the table's revision is the one it
  was bound with. A later program that needs other aliases or none gets the title's binding back. Rebinding the table
  or changing the signature drops the alias. Volatile direct tables also require the checks below.
Counters in the log: "raw UAV aliases", "raw placed structured UAVs written raw", the alias CPU heaps. Test: xstest
--raw-outputs under the host's GPU-based validation (three replaced outputs at once with guard words and counters, ring
and direct tables, the restore); control XL_RAW_ALIAS_MULTI=0 (one alias at most, as before) fails it. XL_PLACED_STRUCTURED_RAW=0 keeps placed structured
UAVs structured (served by their aliases instead).
Case 11 (finalpic): a table of six raw outputs with five R32_UINT views (the shape of the title's compute
3974114b949091ad, which writes the half-size HDR pyramid read by 25f6d354's draws into the HDR) runs with five aliases
in one copy; six typed views are refused by name ("alias or ring capacity"). Control XL_RAW_ALIAS_LIMIT=4 (the
capacity before) fails 11a. The verdict is now "more than five raw UAV aliases in one table".
The CPU descriptor pages for aliases are allocated on demand and released with their heap.

**DRED markers (`XL_D3D_DRED=1`).** Before every draw and dispatch the list gets a marker: pipeline object, each table
parameter's title entry and how it was served (`d` direct, `r` ring, `n` null), `z` when a root view is the zero buffer;
breadcrumb contexts are on, and the report prints every STOPPED list (the gates run's stopped list was beyond the first
64 nodes it printed) with the markers around the command it stopped at.

The production default is 196,608 descriptors. With the larger calibration ring the measured peaks were 151,296 and 103,552 across two prologue runs. Both subsequent 200-second runs using the smaller default had zero exhaustion. The heap keeps its host capacity and uses the reclaimed descriptor indices for direct binds.

**Test** `xstest --ring` covers a table across the real direct/ring boundary, completed work reused
without a present, repeated binds and source revisions, a recording retained for replay while another
queue submits, and a table of unknown extent. With 16,384 entries and 9,000 two-entry requests,
8,192 tables wrote the correct slices and 808 were refused. The atomic cases use one thread to
check the returned and stored words for native raw, copied typed R32_UINT and misaligned typed views.

**Verification run (branch world with main f7ac9fd merged; ingame.pad, 400 s asked, DRED, `XL_D3D_STATS=900`,
captures every 15 s; `xl-scratch\world\run-verify2.log`, `cap\`).** The table problem is gone: 930,029 tables copied
into the ring (5.73 M entries, 6.2 per table; most in one frame 71,934; 13 laps), 5 found it full and bound null (was
1,050,479 bound at entry 0). The host heap came out as 0..503,359 at their index and a ring of 495,616 (the size is
capped at half the heap). Captures: 30 s the green start video, 45 s the start screen, 60 s the loading screen's artwork
(dimmed), 75 s green again (the prologue video's planes, see Open). **The device still hung at ~78 s** (`0x887a0006`,
3 nvlddmkm 153 at 12:58:42-48), DRED again a page fault at GPU address 0, this time on the DIRECT queue (title queue
64C6FE40): a list of 485 commands = 242 marker+Dispatch pairs stopped at dispatch 126; the other queues wait behind it.
So the descriptor tables were a real fault (entry 0 / null bound to UAVs) but not the only one behind the address-0
fault. The breadcrumb context strings did not come back (`BreadcrumbContextsCount` 0 although the SETMARKER ops are in
the history), so the stopped dispatch's pipeline is not known yet. At the end: process video memory 14,290 MiB of a
budget of 14,304 (non-local 9.3 GiB); last 30-s sample process commit 19.4 GiB, system commit 54.8 of 65.6 GiB
(pressure 0; run 1 before main's commit work: 37.7 GiB and 72.0 of 72.6).
**Open, next:** (1) get the stopped dispatch's identity without DRED contexts: a per-list journal of our own (host list
-> recording -> per breadcrumb op: pipeline, root views' host addresses, table bases), printed for the STOPPED node by
matching `BreadcrumbCount`; or `XL_FRAME_DUMP` of the loading frames (frame ~1370). (2) Hypotheses for address 0, in
order: a heap-indexing program (`ResourceDescriptorHeap[i]`) whose index lies in the ring or beyond 1,000,000 (the ring
slots hold other tables' copies; past the heap is out of bounds); a buffer view whose host resource is a placed buffer
with GPU VA 0 / not yet resident (`CreatePlacedRawUnorderedAccessViewX` textures are null views, counted); a compute
program reading a 64-bit address out of memory (global/flat loads) that the translator maps to something unbound.
#### Compute tables within their span of the heap's end (branch eifix, 2026-12-05)
A table's span is max(declared, read by any program built for its signature) (`host_table`). The title's per-frame
descriptor ring sometimes puts a table closer to the heap's end (1,245,184 entries) than that span, e.g. the one-entry
table of compute 7ddd8310a2702d7a (it writes the ExecuteIndirect record (0,1,1) of b7d3fdc27846c8ae). Before, such a
bind failed (`descriptor ring ... invalid extent N`), every dispatch of the table was left out ("descriptor table
unavailable at bind"), the record's reset with it, while 9d6a9514 and the ExecuteIndirect b7d3fdc2 ran on an
uninitialised record: garbage group counts, an async dispatch that never ends, the title's watchdog (train117's world
freeze; xl-scratch\claude-eiroot e1: 3 such recordings in 1,393, the third stalled). Now a compute table's span is cut
at the heap's end (entries past it do not exist on the console either) and `table_extent_bound` leaves out, by name
("compute program reads its table past the end of the title's descriptor heap"), exactly the dispatches whose program
reads past it. Graphics tables keep the old refusal (no per-program extent check there; counted). Exit line:
`d3d12_xs compute tables bound shorter than their program reads ...; tables whose span passed the heap's end: compute
cut there N (dispatches left out for reading past it M), graphics refused G`. Fixture: `xstest --ring` case 9 (a table
of 8 declared entries 2 before the end, the program reads 2: runs and writes both; 1 before the end: left out, writes
nothing). Control: `XL_TABLE_HEAP_END=refuse` (the old bind) must FAIL case 9 (build.cmd).
Open, not covered by this fix: any OTHER refusal of a record producer (7ddd8310) while its consumer (b7d3fdc2) runs
would freeze the same way; a refusal does not follow data dependencies between dispatches. (Covered since: next.)
#### ExecuteIndirect records of left-out producers (eitaint, branch eifix, 2026-12-05)
A refusal now follows the data into ExecuteIndirect records. Pieces (funnels):
- **Range table** (xs_device.cpp `uav_range_at`): each buffer UAV entry of a shader-visible heap keeps its view's title
  range [address + first * stride, + count * stride), keyed by the entry's publication (`tag_gen`). Stored at
  `CreateUnorderedAccessView` / `CreatePlacedRawUnorderedAccessViewX` (`end_buffer_uav`), carried by
  `carry_view_tags` (API and bind copies). Every other write moves the publication and voids the range: a missed path
  reads as "unknown", never as a stale range. Pages of 256 entries on demand; freed with the heap.
- **Writes** (`Pipeline::taint`, xs_gfxpipe.cpp `taint_writes_note`): the buffer UAVs the pipeline's programs write
  (table entry or root UAV, <= 6, else "heap"), from reflection, built in a local by the build job and published with
  `known` last (release; readers load it first with acquire: audit S3).
- **Leave-outs** (xs_list.cpp `TaintGuard` / `taint_after`): Dispatch, DispatchX (also its own early return: audit S6),
  Draw, DrawIndexed, mesh draws and ExecuteIndirect; whatever path returns before the host call adds the written ranges
  (table: entry of the latest bind, also a failed one; root UAV: its address to its region's end) to the recording's
  taint (`List::ei`), else an unknown reason (no reflection, heap write, entry without a range, root UAV outside).
  **Narrow** ranges (views of <= 64 KiB, `kTaintNarrowBytes`) take the 16 slots, deduplicated on (range, program);
  **broad** ones are counted beside them and never take a slot (audit M1: in world run e6 all 31,107 stored ranges were
  broad and crowded narrow ones out). A narrow one that does not fit marks the recording (`narrow_lost`): every later
  ExecuteIndirect of it is left out by name ("ExecuteIndirect after more than 16 narrow taints in its recording").
  **Copies** (audit S5): CopyBufferRegion without a host buffer and CopyMemoryToMemoryX left out (an end outside title
  memory, overlapping ends, `XL_COPY_MEMORY=0`) taint their exact destination range under the key "COPY" (narrow
  whatever its size: the range is exact, not a view); a copy that runs over it clears it (copies that run are noted
  once any copy was left out).
- **Runs** (`taint_ran`, audit S1/S2): a dispatch or draw that reaches the host notes the narrow ranges it writes, with
  its program (<= 32 per recording, in order): it clears this recording's taints of the same program that it covers,
  and at submission the queue's (below). A broad view clears nothing; another program's run clears nothing (audit M4:
  7ddd8310 and 9d6a9514 write the same record; a run of one does not stand for the other's reset).
- **Check** (`ei_taint_check`, in execute_indirect before the last gate): an ExecuteIndirect whose argument range
  [address + offset, + stride * max_count) or count word intersects a narrow taint (record-sized, as 7ddd8310's view,
  which starts at b7d3fdc2's record) is left out by name ("ExecuteIndirect record's producer was left out"). A broad
  taint (the title binds pool-wide views: in world run e4 d639cccd115c67e0's written view was 174 MiB and held
  b7d3fdc2's records, 273274139bb38820's 1.4-1.6 GiB) does not tell which bytes the program writes: counted with the
  unknown ones, left out only under `strict`. (View-granular taints made every b7d3fdc2 a hit and left out ~1 list per
  frame whole.) What an ExecuteIndirect that reaches the host reads is noted after the last gate (audit N5), sorted;
  when 16 are held the two nearest merge into one covering range: no read is dropped (audit M2: the title has ~180
  dispatch and ~1,500 draw ExecuteIndirects per frame).
- **Across lists** (R1b, `ei_queue_submit` from xs_queue.cpp execute, outside the submit lock; its log lines outside its
  own lock: audit N2): a list's residual narrow taints join its queue's set (<= 32, deduplicated on range and
  program) always, also when the list is left out whole or has nothing for the host (audit M3); a list left out whole
  adds the ranges its writers wrote too, since they did not happen (audit S1). A later list on that queue whose
  ExecuteIndirect reads a taint that no earlier run in its own recording of the same program covers is left out whole
  at submission, like the d16/typed/alias proofs; a list that runs clears the queue's taints its runs cover (same
  program). Sticky marks (audit S4): the set lost a taint (full, or a list brought a lost one) or took an unknown one;
  lists with ExecuteIndirects on such a queue are counted by name, and left out under `strict`. The set is counted in
  the memory ledger's table row; a set that cannot be made is said and counted (audit N6).
`XL_EI_TAINT=count` counts and logs only; `enforce` (default) leaves out narrow hits and what follows a lost narrow
taint; `strict` also every ExecuteIndirect after an unknown or broad taint and every list on a queue with a sticky
mark; `0` off. Cost per dispatch and draw that reaches the host and writes buffer UAVs: the ranges of its writes
(one `uav_range_at` each) and a scan of <= 48 entries; per ExecuteIndirect a sorted insert of <= 16; per submitted list
with a taint on its queue one lock and <= 16 x 32 range compares. Exit lines `d3d12_xs eitaint ...` (left-out writers,
ranges narrow/broad/lost, runs noted, reasons, ExecuteIndirects checked/hit/after a lost taint/left out, reads merged,
across lists with the sticky counts) and `d3d12_xs buffer UAV ranges ...`. Fixture: `xstest --ring` case 10 (10a same
list, 10b cleared by a covering run, 10c next list left out whole, 10d cleared across lists, 10e a 128 KiB view: broad,
runs; 10f 17 broad taints then a narrow one: a hit; 10f2 a 17th narrow taint lost: left out; 10g the 17th read of a list
across lists; 10h and 10i a list left out whole keeps its taints and taints what it wrote; 10j and 10k another
program's run does not clear, in a list and across lists; 10l a left-out copy, cleared by a copy that runs). Controls
(build.cmd): `XL_EI_TAINT=0` must FAIL 10a, 10c and 10f2; `XL_EI_TAINT_MUTATE` (a test's control only: the rule before
each fix) `shared` 10f, `reads` 10g, `whole` 10h and 10i, `key` 10j and 10k, `copy` 10l.
Not covered (listed): texture UAV, render-target and texture-copy writes (an ExecuteIndirect reads buffers only, but a
producer may write its record through a typed buffer UAV: covered; through CopyBufferRegion or CopyMemoryToMemoryX:
covered; through a texture copy or ResolveQueryData: not); taints across queues (a producer on the async queue, its
ExecuteIndirect on another: per-queue sets only); writers that ran in a list left out whole beyond 32 ranges, or
writing through broad views (marked lost, or not noted); copies that ran before the first copy was ever left out are
not noted (no clear from them; a list left out whole then does not taint their destinations); stale bind state after a
root-signature change or ClearState can give false taints (audit N4); a graphics pipeline's key may be its first
stage's (audit N7); "unknown" taints are only counted under `enforce` (see the count-mode numbers in
xl-scratch\claude-eitaint). A GPU-side check (R2: validate the record before the indirect command) would close these,
at the cost of a dispatch per ExecuteIndirect; not built.

### Heap windows: the title's whole heap on three host heaps (DESIGN, branch heapmap, 2026-12-01; implemented, see the end)
**Question.** The bind ring keeps running out (one recording held 311,552 ring entries; a 393,216-entry ring logged
15,976 failed binds, `xl-scratch\codex\hang4\world14.log`). Can a copy ring work at all? **No, not provably**, and the
reason is in the title's own allocator. A mapping without copies fits by construction. Evidence, raw files and the
probe are in `xl-scratch\fable-heapmap` (`heapprobe.cpp`, `probe4-agility.txt`, `dumps.py`, `journal-tables.txt`,
`windows_sim.py`, `decomp\`); the separate device loss from NVIDIA's local-memory size check (hang4, fixed by group
memory) is not part of this.

**Measured on this card (RTX 5080, driver 32.0.16.2114, Agility 620; `heapprobe --agility` under gpurun, 4 runs, 0
driver resets).**
- A shader-visible CBV/SRV/UAV heap: 1,000,000 entries are accepted (4.3-6.9 ms, +30.6 MiB VRAM, +30.6-33.6 MiB
  commit); 1,000,001, 1,048,576, 1,245,184 and 2^21 are refused (0x80070057); bisection gives exactly 1,000,000, which
  is also `OPTIONS19.MaxViewDescriptorHeapSize`. The heap flags have no member that lifts it. Sampler heap 4,080 (2,048
  with static samplers). Eight visible heaps of 1,000,000 alive at once: +244.5 MiB VRAM, no refusal. A CPU-only heap of
  1,245,184 is accepted (+38.1 MiB commit; 360,448 entries: +11.0 MiB).
- `SetDescriptorHeaps` inside a list (20,000 dispatches or one-pixel draws per list, 7 rounds, every result word
  exact): a call that changes the heap costs +21-23 ns of recording (+9-11 ns when it names the same heap); GPU time is
  unchanged for dispatches (500.4 against 502.0 us per 20,000) and +1.4 ns per draw when every draw changes the heap
  (63.6 against 36.1-38.1 us); with the tables set again after each change, as the API demands, nothing is left of it
  (three heaps in turn 85.9 us, one heap 87.2 us). No flush: Close 0.01 ms, ExecuteCommandLists 0.03 ms and
  submit-to-done (dispatches 0.59-0.69 ms, draws 0.11-0.19 ms) are the same with and without changes, four heaps in
  turn included.
- Heap indexing across a change (`ResourceDescriptorHeap[root constant]`, root signature flag
  CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED, three heaps in turn, the root signature set again after each change as the SM 6.6
  rule demands): every word exact, +22.9 ns per change, GPU 544.1 against 544.2 us.
- Writing: `CopyDescriptorsSimple` from a CPU-only heap into a visible one 1.41 ns per descriptor (3.6 ns for a single
  one); `CreateShaderResourceView` 59-60 ns into either kind of heap.
- Spec (`refs\directx-specs\d3d\ResourceBinding.md`): after the heaps change, descriptor table state is undefined (set
  every table again); a driver MAY wait for idle on a change (this one does not, above). SM 6.6
  (`HLSL_SM_6_6_DynamicResources.md`): the heaps must be set before a root signature with a `*_HEAP_DIRECTLY_INDEXED`
  flag, and may not change between that call and the draw. PC shader-visible heaps cannot be the source of a copy (the
  console's can: GDKX `d3d12x-differences-from-pc.md`), so the CPU-only mirror stays.

**What the title's heap is (decompiled, `decomp\f_*.txt`; layout confirmed by the XMemVirtualAlloc lines of every log).**
The 1,245,184 entries (0x80000000 + 39,845,888 bytes) are three regions made by the title's device set-up
(title+0x2478440, layout in title+0x1E86440, sizes in title+0x5C5FF00):
| title entries | size | what the title does with it |
|---|---|---|
| 0 .. 327,679 | 327,680 (10 MiB, the slot count rounded up to 64 KiB) | single slots from a lock-free free list (title+0x55AC240): the long-lived view of each resource; source of the title's own copies; what its heap-indexing programs index (52 of its 105 root signatures carry CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED, 1,647 of 2,732 compute pipelines use one of them) |
| 327,680 .. 360,447 | 32,768 (1 MiB) | bump allocator (title+0x156C240): tables that live long (every table 0 in the logs: 327,880, 328,080, 328,264, 329,592, 330,472, 331,532, 340,872, 341,412) |
| 360,448 .. 1,245,183 | 884,736 (27 MiB) | 216 transient blocks of 4,096 entries (title+0x247AC20), also inside the 174 MiB UAV buffer the title places at 0x80B00000 |

The transient blocks are general linear memory of a recording context: every draw and dispatch gets its tables written
fresh into the context's current block (plain stores, top down), next to other per-draw data. A full block is followed
by the oldest block of a FIFO queue whose fence has passed (title+0x5C280); a submitted context hands its chain of
blocks back to the tail with the fence value of that submission (title+0x1F75EB0, +0x24749D0); with no block free the
recording thread sleeps 1 ms and asks again (title+0x31B90). Three consequences:
1. The FIFO walks through ALL 216 blocks whatever the load: at the start screen one block per frame (the tables of
   frame 900 lie in block 37, those of frame 1,000 in block 137, two runs of one script; `green\dumpmany\frame.txt`
   binds tables in all 216 blocks). That is why the fold found "both halves live in the same frames" and why the
   cached windows were "never hit".
2. A draw's tables are new entries each time: neighbouring bases of one parameter lie 7 or 4 entries apart (179 of
   254 strides in the DRED journals). Only tables set once for several draws repeat.
3. The title bounds what is in flight only by the pool: up to 884,736 entries, and it waits rather than use less.
In every log (278 distinct journal operations with 314 table entries, 31 frame dumps with 1,653 table bases) no table
is bound below 327,680.

**Why one recording needed 311,552 ring entries.** `ring_table` copies max(declared, read) span at every bind, keyed
by (entry, span, raw slot) within ONE recording, and keeps the pages until the recording is reset and every queue that
ran it has passed its fence. Because of (2) the key hardly ever repeats: world14 shared 1,657 of 38,617 served binds (4.3 %);
the 64-entry revision groups play no part, there is nothing to invalidate. A 246-entry request takes two 128-entry
pages and the 10 left never fit the next one: 311,552 = 1,217 binds x 256. The ring is therefore a second copy of the
title's transient pool, held longer (to the recording's end) and rounded up; it would have to hold what the pool holds
in flight, up to 884,736 entries, and with the 360,448 entries below it that is the whole heap again. Sharing "per
title frame" or across recordings and queues finds nothing to share for the same reason. A ring of any size below the
pool works only while the title stays below its own limit: 196,608 held for the prologue (peak 151,296) and failed in
the world.

**The options, weighed.**
- (a) One full-size heap: refused by the driver, no flag or heap type changes it. Out.
- (c) A ring per frame / per revolution, shared across recordings: no repeats to share (4.3 %); needs the pool's size
  to be safe; does not fit beside the prefix. Out as the main path; kept as the small residual below.
- (d) An index offset per binding in the programs: tables do not need it (the host handle is arithmetic on our side)
  and it shows no entry that one heap does not hold. Only the completion for heap indices into shifted thirds (Open).
- (e) One heap with the slot region cut short (slots 0..P at their index, everything from 327,680 on shifted down):
  fits while the highest slot in use stays below P = 77,373. The free list hands out low slots first, so the highest
  slot is the peak number of live views; nobody has measured it in the world and the title reserves 327,680. Not
  provable; it fails hard. Counter planned (`slot high-water`); if every world run stays far below, this is the
  30.6 MiB variant.
- (b) Host heaps as windows: chosen, in the form below.

**The design: three windows, each shows the prefix and two thirds of the transient region.**
- Prefix P0 = 360,448 (slots + long-lived tables), third M = 294,912 entries (72 blocks), cuts at 360,448 / 655,360 /
  950,272 / 1,245,184. Window w (0, 1, 2) is a host heap of 1,000,000 that lacks third w:
  `host_w(i) = i` for i < cut_w, `i - M` for i >= cut_w + M, absent between (cut_w = P0 + w x M). Window 2 is the
  identity for entries 0..950,271. Each window shows 950,272 title entries; its tail holds a bind ring of 44,544
  entries (host 950,272..), 1,024 null entries (994,877..) and the 4,099 raw-window slots.
- **Why three.** The missing thirds are pairwise disjoint, so any two entries of the heap have a common window: a
  draw whose transient tables lie in at most two thirds (two blocks, wherever the title's FIFO took them from) is
  bound directly, with no copy, for ANY order of blocks. Two windows cannot do that (at most 154 of 216 blocks each; a
  table in the first 62 and one in the last 62 have no common heap), four windows of pairwise disjoint gaps do not
  fit (162 blocks + prefix > 1,000,000). The thirds divide every power-of-two block size up to 32,768, so the layer does
  not depend on the title's 4,096.
- **Table bind** (`host_table`): `mask` = the windows that lack no entry of [entry, entry + span) (two compares; 7 for
  the prefix); stored per parameter; the host handle is made at draw time from the window in use. No lock, no copy,
  no pages, no revision sum.
- **Draw / dispatch**: `need` = AND of the masks of the side's view tables. If the list's window is in `need`:
  nothing. Else if `need` is not empty: change to its lowest window that is set, preferring window 2 for programs that
  index the heap: `SetDescriptorHeaps(window, sampler heap)`, then, lazily per side before its next draw: the root
  signature again when it has a `*_HEAP_DIRECTLY_INDEXED` flag (then every root argument from the list's shadow), else
  only its tables, sampler tables included. If `need` is empty (tables in all three thirds, or a table whose span
  crosses a cut into an absent third): take the window that shows the most recently bound table and the most others,
  and bind the rest as copies in that window's ring (the existing `xs_ring.cpp` path, one ring per window, source the
  mirror, per recording, freed by fence as today). Raw-alias tables stay ring copies.
- **Writes.** `host_slot` returns every place of an entry: the mirror and each window that shows it (prefix: 3,
  transient: 2). View calls create once and copy to the others (3.6 ns each); `descriptor_sync` and the texture worker
  write all of them, the worker under the mirror lock as now. Invariant: a window that shows an entry holds its current
  descriptor.
- **Written after the bind, before execution.** Console: the GPU reads the entry when the draw runs, so it sees the
  write. Direct binds (all of the above): a write through a device call, a texture published by our worker, a view
  nulled because its texture went, all reach the windows at once and are seen, as on the console. The ring's
  snapshot hid all three (its copies kept the null view of a texture still loading). A plain store of the title into
  its heap memory after the LAST bind of that table is still missed (it is picked up at a bind, `descriptor_sync`);
  the title builds a table and then binds it. Diagnostic planned: re-check the bound tables at Close, counted.
  Ring-served residue: snapshot at bind, as today.
- **Lifetimes, fences, queues.** A direct bind owns nothing. A host entry is rewritten only when the title rewrites
  the same title entry; the title does that only after the fence of the submission that used the block (its fence
  value names the queue), and our host execution of that submission lies before that fence value on the same host
  queue. Invariant I1 (already true, to be asserted in the test): no draw of a title submission executes on the host
  after the title can see that submission's fence passed. Nothing to free per queue. The residual ring keeps its
  per-recording readers.
- **Memory.** VRAM 91.8 MiB (three heaps; today 30.6): +61.2 MiB. Commit +61.2 MiB (the runtime's side of two more
  heaps); mirror unchanged (38.1 MiB). Per list a root shadow (2 sides x 64 arguments x 16 bytes + constants, ~3 KiB).
- **CPU.** Bind: the direct path of today plus two compares and a byte. Change of window: ~23 ns + ~8 ns per table
  set again (+ the root signature and its arguments for heap-indexing signatures): ~60-100 ns; the model below has
  16-29 changes per frame. Third place of a transient entry: +1.41 ns per descriptor the title changed (40,000-60,000
  per frame in the logs: 0.06-0.08 ms summed over the recording threads); the ring copy it replaces cost the same.
- **Occupancy for the measured workload.** The 311,552-entry recording, the 15,976 failed binds and the 36,960 copies
  of world14 take 0 ring entries: all direct. The ring is left with draws over three thirds and with alias tables.
  `windows_sim.py` (the decompiled FIFO, recordings of 40 blocks, 246-entry tables, a pass table and a material table
  that outlive draws, 690,000 draws): 0 copies with blocks returned in order; with shuffled returns at most 768
  entries for one recording and 2,048 in flight, against 3 x 44,544. Two windows in the same model: 1,280 and 7,936
  against 2 x 19,968: also enough there, but without the two-thirds guarantee (`XL_DESCRIPTOR_WINDOWS=2` saves
  30.6 MiB VRAM; decide from the game's counters).
- **The bound that remains.** (1) Copies for draws over three thirds: one per recording, window and table that
  outlives its block, into 133,632 ring entries in all; exhaustion is counted and named as today. (2) A heap index computed
  by a program that points into the transient region: exact in window 2 up to 950,271, not visible beyond it and
  shifted by M in windows 0/1; today's layer has the same gap from 798,269 on (601,661 with the larger ring); indices seen as root
  constants get a counter; the exact fix is a cut/offset pair in the translated index (shader module). Slot indices
  (the prefix) are exact in every window. (3) Descriptors the GPU writes through the UAV buffer: unseen, as before.

**Proof plan** (`xstest --windows`; a heap of 1,245,184 with the host limit forced to 1,000,000 so that WARP with the
debug layer runs it too; every case reads back a distinct word per table):
1. one table in the prefix and in each third: the expected window, exact; 2. the three pairs of thirds, each with a
prefix table: 0 ring copies, exact; 3. three thirds in one draw: exactly one copy, exact; 4. a span across each cut;
5. heap index (root constant) into the prefix in each window, into a third in window 2; 6. a view written by a device
call between bind and execute is the one read (direct), the ring case reads the old one; 7. a texture published after
the bind is sampled; 8. 20,000 draws alternating windows: exact, recording cost and GPU time reported; 9. block reuse
behind a fence, twice; 10. capacity: all 216 blocks bound in ONE recording (3,456 tables of 256 = 884,736 entries,
2.8 x the recording that failed): 0 ring entries, 0 refusals; 11. the FIFO model, in order and shuffled, ring peak
reported. Negative controls, each must fail: `XL_DESCRIPTOR_WINDOWS=1` (today's ring) on 10: exhausted; tables not set
again after a change; writes into one window only (fails 2); a shift one block off (fails 1). Then a warm world run
(gpurun/xlaunch): `exhausted 0`, the "unavailable-table" omissions of world14 (62.72 per frame) gone, window changes,
copies, ring peak, cut crossings, heap-indexing draws outside window 2 and the slot high-water in the log.

**Order of work** (Opus; a Fable audit of step 2: the worker's writes against binds, the root shadow):
1. geometry, three heaps, `host_slot` with all places, write-all (binds still window 2 + its ring: behaviour of today
with a host part of 950,272); 2. root shadow, masks, window choice and re-emission; 3. one ring per window for the
residue; 4. the tests and controls above; 5. the world run. Later: two windows if the counters allow, the mirror cut
to what copies read, the offset for transient heap indices.

**Implemented (branch heapmap, 2026-12-01; Opus).** `xs_windows.cpp` (geometry, the write fan-out, the list side),
`xs_ring.cpp` (one ring per window), `xs_device.cpp` / `xs_texture.cpp` (writes), `xs_resource.cpp` (creation, null
fill), hooks in `xs_list.cpp`, `xs_raw_window.cpp`, `xs_gfxpipe.cpp`, `xs_pipeline.cpp`. Switches: `XL_DESCRIPTOR_WINDOWS`
(3 default, 2, 1 = one heap and its ring as before), `XL_DESCRIPTOR_HOST_LIMIT` (tests: the host's limit on a device
that allows more), and the controls `XL_WINDOWS_TEST_SHIFT`, `XL_WINDOWS_TEST_WRITE_ONE`, `XL_WINDOWS_TEST_NO_REEMIT`.
- **Heaps.** Every `DescriptorHeap` has `win[]`: window 0 = `h` showing [0, host_count) for ordinary heaps; the title's
  heap gets three (window w lacks [360,448 + w x 294,912, + 294,912); window 2 = `h`, identity for 0..950,271) or, with
  `XL_DESCRIPTOR_WINDOWS=2`, two (window 0 = `h` shows 0..974,847, window 1 lacks 360,448..630,783; rings of 19,968).
  Each window: bind ring of 44,544 entries at host 950,272.., null block at 994,877.., raw-window slots after it.
- **Writes.** `host_slot` returns ONE place: the mirror for shader-visible heaps, the host heap for the others. The
  caller makes the view there once and `heap_fan_out` copies it (`CopyDescriptorsSimple` from the mirror) into every
  window that shows it, split at the window's gap. This applies to every visible heap (sampler heaps and small heaps
  too: one view and one copy instead of two views). Copies (`CopyDescriptors*`) go into the mirror whole and fan out
  per destination range (the old split at host_count is gone). The upload worker writes the mirror and fans out under
  the mirror lock as before.
- **Binds.** `host_table` returns `table_how = 3` for a table of the list's windowed view heap (known span);
  `windows_table` keeps entry, span and mask per parameter and gives the host handle at once when the bound window
  shows it and the side is not stale, else marks it dirty. Sampler tables, the null block and other heaps' tables are
  kept by handle (null block: per window). Before every draw, dispatch, mesh dispatch and ExecuteIndirect,
  `windows_ready` (one byte and two words when nothing is pending) picks the window, changes it (`SetDescriptorHeaps`
  with the sampler heap), and gives the side's pending tables; after a change all of the side's tables again and, for
  `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED` signatures, the root signature, its constants and root views from the shadow;
  the immediate-sampler block, the raw-window table and a raw alias are set again lazily (block_bind, bind_global_window,
  raw_uav_table). The other side is marked stale and set again before its next draw.
- **Decisions where the design left room** (for the audit):
  1. A title `SetDescriptorHeaps` of the windowed heap marks both sides stale: what the shadow holds is given again
     before the next draw (tables are undefined after it on the host; before, the layer relied on the title).
  2. "Prefer window 2 for programs that index the heap" uses the program's translated flag (`Pipeline::heap_index`,
     from `xsb::kResourceHeap`); the preference applies only when the window changes (as written): a heap-indexing
     draw whose tables window 0 or 1 shows stays there and is counted (`heap-indexing draws ... outside the identity
     window`). The signature is set again after every change for every signature with the flag (the API's rule).
  3. Residue (`need` empty): among the windows that show the latest table, the one that shows most of the side's
     tables; on a tie the bound one, else the lowest.
  4. Unknown spans of the windowed heap are refused as with the ring (`unknown span`, counted).
  5. Root constants and root views are shadowed only for heap-indexing signatures; root arguments that an
     ExecuteIndirect command signature changes are not (TODO: none seen with heap-indexing signatures).
  6. Not done: case 7 of the proof plan as a separate test (the upload worker's publication is the same
     `heap_fan_out` as case 6, under the mirror lock), the re-check of bound tables at Close.
  7. `xstest --defer` check 1 relied on the ring's snapshot (a table at entry 1,200,000 keeps naming a texture whose
     slot went null after the bind). With windows that table is direct and reads the null view, as the design wants;
     the test now runs with `XL_DESCRIPTOR_WINDOWS=1` (it tests the ring's lifetime rule, which the residue still
     needs). `xstest --ring` likewise.
- **Tests (RTX 5080, under gpurun, 0 driver resets).** `xstest --windows`: 109 checks, 0 failed. Case 2: windows 0, 1, 2
  in one list, 3 changes, direct binds 5 / 5 / 5, tables set again 9, 0 copies; case 3: exactly 1 ring copy; case 5:
  3 changes, the signature set again 3 times, the constants set once survive (10 slices exact, heap index into T1
  exact in window 2); case 6: the direct table reads the view written after its bind, the ring-copied one the view of
  its bind; case 10: 3,456 tables of 256 entries in one recording, 0 copies, 0 refusals, 1 change; case 11 (FIFO, in
  order and shuffled, 4,992 dispatches each): exact, 5 changes, 0 copies. Controls, all fail: `XL_DESCRIPTOR_WINDOWS=1`
  (case 10: ring full 978 times, 1,956 of 6,912 slices wrong; case 6: the ring misses the write after the bind),
  `XL_WINDOWS_TEST_NO_REEMIT=1` (cases 2, 3, 5 on the counts; the GPU results stayed exact: NVIDIA's table handles
  are absolute addresses, the API leaves them undefined), `XL_WINDOWS_TEST_WRITE_ONE=1` (cases 1-5 wrong slices),
  `XL_WINDOWS_TEST_SHIFT=4096` (cases 3, 5). `xstest --ring` (one heap) still passes, 90 checks.
- **CPU (xstest --windows bench, gpurun --no-idle, 3 rounds each, 3 windows / one heap).** A table bind of the prefix
  or of a third the bound window shows: ~106 / ~97 ns (+9 ns: the shadow per parameter, the mask, the per-recording
  counts); a dispatch with two such tables, constants and the dispatch: ~311 / ~294 ns. A dispatch whose two tables
  force a change of window every time (20,000 in a row): ~860 ns, against ~810 ns for the one heap copying 13,334 of
  them into its ring: a change costs ~550 ns of recording here (SetDescriptorHeaps, two tables again, the slow path),
  more than the design's 60-100 ns. GPU: 20,000 such dispatches 0.85-1.4 ms submit-to-done against 0.63-0.84 ms
  without changes.
- **Memory.** Two more host heaps of 1,000,000 entries: +61.0 MiB of shader-visible descriptor memory (VRAM; the log
  line says it), the same in commit for the runtime's side; per window a ring page map (348 runs, 1.4 KiB); per list
  that binds the heap a shadow of 3.0 KiB (pooled, kept for the list's life). Writes: one view and one or two copies
  per entry instead of two views (visible heaps).
- **Game (one 45 s run, warm translator-48 cache copied from `xl-scratch\warm48`, no input script: start screen,
  `xl-scratch\claude-heapwin\run1.log`; gpurun --exclusive, 0 driver resets).** "heap windows: 3 windows (61.0 MiB
  of host descriptors beyond the first)"; 1,134 frames; table binds given directly in window 0 / 1 / 2: 732 / 0 / 1,660,
  held for the draw 360, window changes 360 (0.32 per frame), tables set again 366, root signatures set again 0;
  draws over three thirds 0, ring copies 0, `descriptor ring: ... exhausted 0`, reserved peak 0; heap-indexing draws
  0 (no translated program with ResourceDescriptorHeap ran); tables across a cut 0; slot high-water 11,680 of 327,680;
  writes fanned out 18,176 (16 per frame, 2.7 host copies each). For comparison, main's warm runs in `warm48
un1.log`
  (old ring): at the start screen 1,346 copies / 100,410 entries and exhausted 0 at frame ~600; the run with the pad
  script into the world: exhausted 19,203 by frame ~1,160. The world load with windows is not measured yet.
- **Warm world runs (translator 52, branch with main bb81a85 merged; `ingame.pad`, 240 s, copies of
  `xl-scratch\warm52-main`; logs in `xl-scratch\claude-heapwin\world*.log`; reference: main's old ring,
  `xl-scratch\main52-run1\run.log`).**
  | | main (ring) | windows 3 (`world2.log`) | windows 3 + DRED (`world-dred.log`) |
  |---|---|---|---|
  | frames | 2,410 | 1,798 | 1,977 |
  | "descriptor table unavailable" skips | 247,537 (102.7 per frame) | 287 (0.16) | 320 (0.16) |
  | ring copies / exhausted | 867,517 / 479,939 | 0 / 0 | 0 / 0 |
  | window changes | - | 8,111 (4.5 per frame) | 7,874 (4.0) |
  | three-third draws | - | 0 | 0 |
  | heap-indexing draws (outside window 2) | - | 57,569 (57,087) | 1,662 (1,446) |
  | slot high-water | - | 158,319 | 159,752 |
  | writes fanned out | - | 9,808 entries per frame, 2.1 copies each, ~117 ns per write | |
  Frame times: p50 33.4 ms in both until the world load; the 200 ms frames of the load begin at ~frame 1,500 with
  windows and at ~1,800 on main (the ~100 draws per frame main left out now run). Heap-indexing draws mostly have a
  table in third 2, so window 2 cannot show them: moving them there when it can (978c59d) changed little; exact heap
  indices into the transient region need the shader-side offset (Open). Slot high-water 159,752 > 77,373: option (e)
  is out. `XL_DESCRIPTOR_WINDOWS=2` (`world-w2.log`, to frame 1,588): 1 three-third draw (1 ring copy), 0.69 changes
  per frame: two windows look sufficient for the load so far, not proven for the world itself.
- **The device removal with reason 0x887a0001 (DXGI_ERROR_INVALID_CALL): found and fixed (audit 2026-12-02,
  `xl-scratch\fable-audit`).** It was not the windows: `install_cbv` made a raw buffer view of NO elements when the
  title's 16 bytes of a constant buffer view name a real, 16-byte aligned address with a size of 0 (`want == 0`
  passed every check). The host's runtime removes the device for such a view at the call, without its debug layer
  and without a word (`hostprobe` case p; a view past its buffer's end does the same, case q; that one was checked
  already). The title has such an entry in a table it binds when the world load starts, in about half of the runs
  (frames 1,618 and 1,741 in `fix1.log` / `fix3.log`: "constant buffer view of 0 bytes ... the title's own words, at a
  table's bind"); the host view is made at the bind (`descriptor_sync` -> `materialize_native_cbv`). Now a null view,
  counted ("of 0 bytes over a host buffer"); `xstest --windows` case 5c, control `XL_CBV_EMPTY_VIEW=1`. The code is
  main's too; why main's runs did not meet it is not known (same path, same checks).
  How it was found: the loss is noticed by whichever thread asks the device next (three runs named three innocent
  descriptor sites), so with `XL_D3D_PROBE=1` every thread's frames are now taken first when the device is found
  lost: one thread stood in the runtime's removal (`D3D12Core+0x31597`), called from `install_cbv` (`st1.log`, map
  of the same objects). No kernel call fails and nothing is marked in the kernel for this kind of removal, and the
  runtime's "D3D12: Removing Device." debug output did not reach the handler in the game (it does in `hostprobe`).
  Ruled out on the way, each measured on the host without the debug layer (`hostprobe`): a clear of a null render
  target or depth view (the debug layer's #646; the title does it when the world load starts, and the layer raises
  its break exception 0x87D for it, which is what ended `world-debug.log` with 0x87d: now said and continued);
  descriptor copies onto themselves, overlapping, out of a visible heap, of another heap type; one thread making views
  in a mirror entry while another copies it into a visible heap (33 M writes against 17 M copies: the suspected torn
  fan-out copy does nothing); two threads making views in one visible entry. What DOES remove the device with this
  reason: a closed list executed after its allocator was reset, and a list executed while open. The layer did not look
  at either on the host's side (only recordings with bind-ring copies were marked at an allocator reset, and with
  windows hardly any list has one): `xs_queue.cpp` now leaves such an execution out from the host list's own state
  (`List::host_open`, `host_stamp`; `xstest --lists` check 5, control `XL_LIST_HOST_STATE=0`). In the audit's 13 world runs it left
  out nothing (4 of them lost the device all the same): a guard, not this loss's cause.
- **The GPU time-out (DXGI_ERROR_DEVICE_HUNG, nvlddmkm 153 at 06:34:31) in `fix2.log`, frame 1,618: analysed offline
  (2026-12-02, `xl-scratch\claude-heapmap2`), not reproduced.** It is a time-out, not a fault: the System log has the
  one event 153 and no NVIDIA MMU or warp exception (picture run d6, which did have a bad view, logged 16 MMU faults).
  The windows took no part: in fix2 ring copies 0, three-third draws 0, refused tables 0. It fell exactly where the
  world load starts its heavy GPU work: the two sibling runs of the same build and cache (`fix1.log`, `fix3.log`) had
  their longest frame there (1,499 ms by frame 1,559 and 1,595 ms by frame 1,660; fix2 itself 1,514.5 ms by frame
  1,613), then ~1.5 fps (p50 500 ms) for the rest of the run: with frames of 1.5 s against the host's 2 s limit, one
  slower submission is a TDR. The candidates there are the software-wave compute programs measured since (Codex hang5,
  v58: 39d429730ed3212c median 217 ms, max 317 ms; 0c1abc84c891272c up to 389 ms per retired interval) and
  d639cccd115c67e0 (four raw UAVs bound with two structured and one typed view; in v57 DRED found it in flight at frame
  1,641 on two queues), whose wrong views could also make a data-dependent loop run long. The translator-52 journal
  of fix2's cache holds d639cccd's identity, so it may have run; no breadcrumb says which one did. main now refuses
  d639cccd by name (merged here, e4f0edc). Next: the world run with `XL_D3D_DRED=1` and GPU timing
  (`xl-scratch\claude-heapmap2\world.cmd`, translator 58).
- Merged with main 08ed364 (translator 58: 0-byte CBV guard, D16S8 DSV marks following copies, D30 table-UAV fix,
  world-exit list_reset order) and `review/hang5-astra` e4f0edc; full `build.cmd` passes with every control.
  Integration 5 merged branch `rawalias` (several raw aliases per table, `List::alias_params`) with the windows:
  `switch_window` and `emit` (stale) clear `alias_params`, and `emit` clears `aliases` of each compute table it sets
  again (the alias copies lie in the old window's ring); every `ring_table` call passes 0 aliases where it passed
  `UINT32_MAX` as the raw slot; `raw_uav_tables` copies into the ring of the bound window (`windows_alias_window`),
  tells a direct table by `windows_direct` (any window's direct part: with the windows nearly every table is direct, so
  a raw-alias table of a signature with volatile descriptors refuses the dispatch) and names DRED handles with
  `windows_cpu_of`; placed structured UAVs written raw go through `host_slot` + `fan_out` like every view. The d16
  proof refuses a slot bound as an alias (`alias_bound`). Test: `xstest --raw-outputs` case 5 (an aliased table across
  a change of window 0 -> 1 gets a new copy in window 1's ring) and case 6 (a volatile table bound directly in window 0:
  refused); controls `XL_WINDOWS_TEST_KEEP_ALIASES=1` and `XL_WINDOWS_TEST_ALIAS_WINDOW0=1` fail case 5 (the second
  dispatch reads the structured and typed views raw: the host's GPU-based validation reports 3 / 4 errors; NVIDIA's
  words stay right, so only the counters and the validation see it).
- Also fixed by the audit: a heap-indexing signature set again got ALL its root constants from the list's shadow, also
  those set before the recording's SetDescriptorHeaps (zeros); now only the dwords seen since the shadow began
  (`xstest --windows` 5b, control `XL_WINDOWS_TEST_CONSTANTS_ALL=1`). The title sets its heaps first: latent.
- **Next:** a warm world run (pad script) for the counters under load (window changes per frame, three-third draws,
  heap-indexing draws outside window 2, slot high-water against option (e)'s 77,373); then decide `XL_DESCRIPTOR_WINDOWS=2`;
  the per-bind cost (+9 ns) can drop by computing the mask lazily in the slow path.

### X4 C1 / C2: textures the title's CPU writes after their upload (branch x4b, 2026-11-30)
Design and numbers: `docs\unified-memory-design.md` 15.9. In `xs_texture.cpp`: page chains (`PageNode`, `watch_begin` /
`watch_finish`, `nodes_drop`, `ends_flush`), `cpu_dirty`, the sync thread (`sync_round`, `sync_main`), tickets
(`texture_sync_before_execute`, called from `xs_queue.cpp` before every title submission), D21's bound
(`sync_force_check` on the upload worker), `ReadCtx` (the worker's and the sync thread's reads), `texel_end` and the zero
tail of a never-mapped last page. In `xs_resource.cpp` / `xs.h`: `Resource::layout` (the title's texture layout; was
dropped, which scrambled the video).
- Switches: `XL_TEXTURE_WATCH=0` (nothing armed: as before X4), `XL_TEXTURE_SYNC=0` (written textures go to the upload
  worker: C1 alone), `XL_SYNC_WAIT_MS` (100), `XL_SYNC_STAGING_MB` (32), `XL_SYNC_TEST_STALL_MS` (tests).
- Log: three lines `d3d12_xs textures X4` (watch; sync with ticket cost and latency percentiles; xmem's statistics).
- Tests: `xstest --cpu-texture` (case 5: zero tail and its negatives), `--cpu-watch`, `--cpu-video [frames]
  [double|single|straddle|stall|target|pattern]` and its control `XL_TEXTURE_WATCH=0` (must fail); all in build.cmd.
- The game: the intro video, the legal screens and the loading art show real pictures (no green, no violet).
- **For the Fable audit of C2** (the ticket relaxes "a GPU waits only on values already asked to signal"): (1) every
  title queue waits for `g_sync_fence >= T` before T's signal is asked: is the sync thread really never blocked by the
  title (its CPU waits: the half's copy fence 2 s, the frame points `XL_SYNC_WAIT_MS / 2`, `g_lock`), and is
  `sync_force_check`'s "only when completed >= queued" enough to keep the fence monotonic (CPU Signal vs. a GPU Signal
  still queued), also with the worker starved; (2) deviation 1 of 15.9: the copies follow each ticket queue's last
  FRAME point waited for on the CPU instead of a GPU wait on its progress point: is that ordering enough for a race-free
  title, and is any cycle left (title queues -> ticket -> copy queue -> nothing); (3) `kAfterSync` / `sync_ready`: every
  path that releases or moves a host texture of a `kSyncing` record (drop_host, keep_pinned, the range release, the
  GPU-written conversion, texture_placed_take) must wait for the round's copy fence, and the patch in (d) must reach
  `g_deferred` and `g_kept`; (4) node lifetime: a read's new nodes are in the chains before `xl_mem_watch_add`; an end
  only after its add (`nodes_forget` when no add happened); a record index freed and reused while a read's nodes still
  name it (a spurious dirty, never a missed one?); (5) I12 at a read's end: `dirty_seq` is updated by `cpu_dirty` on the
  sync thread only (in C2), and the drain before (d) covers writes during the round; the worker's reads rely on a round
  running concurrently: is a write during a WORKER read that lands after the round's last drain ever missed; (6) the
  worker's `ready = g_submitted + 1` prediction with the copy queue shared (`g_copy_lock`); (7) the ticket ring (64,
  `AddRef` of the point's fence) and `g_sync_seen`'s CAS; (8) the zero tail (`texel_end`'s bound for block modes; a
  texture whose first page is missing still waits); (9) `Resource::layout` (20-bit `region`; every reader of `desc_of`
  now sees the title's layout, also `GetDesc`); (10) eviction, the sweep and journal unmaps leave `kSyncing` alone; the
  range release waits for `g_sbusy` without boosting the sync thread.
- **Audited (Fable, `xl-scratch\audit-x4c\FINDINGS.md`) and fixed on branch x4fix** (design 15.9, "After the audit"):
  a round takes only records whose worker upload is published (#1, #2); no queue drain under `g_lock` (#3, the deferred
  table grows); frame points only before the round's oldest ticket (#4, `Queue::point_ticket`); the ticket fence's GPU
  signals counted by `g_sync_sig_fence` and the bound on the thread "xs ticket watchdog" (#5); classes kClsCpu (placed:
  tickets, rounds) / kClsStreamed (a CPU write = stale, the valve) / kClsRaw (re-read by the worker, no ticket), only
  urgent hits take tickets (#6); xmem's priority ceiling, ends that back off and fault histograms (#8); minors 7, 9-16.
  New switches `XL_SYNC_SELECT=shown` (the old choice), `XL_SYNC_POINT_ALL=1`, `XL_SYNC_WATCHDOG=0`,
  `XL_TEXTURE_ORPHAN_MS` (4000); tests `xstest --audit-x4c`, `--x4fix drain|points|watchdog|lend|budget|classes|tail|grace`
  with four controls (build.cmd). Log lines: `d3d12_xs textures X4 faults` (t1 / t2 / hold histograms), `X4 classes`,
  `placed CPU-filled`. Game (2 runs, design 15.9): the device is lost in the world's loading at ~frame 1,200 as on main
  (not reached: the prologue and the menus' body text); until then watch faults worst 4.4 ms (was 48.6 / 477 ms), ticket
  latency p99 10.2 ms (was 25 ms), points late 0, no tickets for the world's CPU writes over streamed records.

### The hang while the world loads: what it is not, two defects fixed, what is still open (branch fault, 2026-11-30)
**NOT solved: the device is still lost when the world starts (70-105 s with ingame.pad).** Six runs of this branch
(`xl-scratch\fault\run-fault1..6.log`); what they showed, in order:

**1. "Page fault at GPU address 0" never was one.** The report printed an EMPTY page-fault record (address 0, no
allocation named) as a fault. No run of the gates, world or lost branches recorded one, and the System log agrees: they
have nvlddmkm 153 only; a real fault looks like the commit run's 12:01:52 and another agent's 13:11:26 (events 13,
"Graphics SM Warp Exception ... MMU Fault"). `0x887a0006` without a fault is work that did not end in the GPU's time
limit. The report now says "no page fault recorded" for an empty record.

**2. The device-loss journal (`xs_list.cpp`, with `XL_D3D_DRED=1`) names the stopped work.** DRED returns the breadcrumb
operations but not our markers' strings on this driver (`BreadcrumbContextsCount` 0). Each marker now also gets a
record of ours (pipeline, program key, job group, group counts and size, how the tables were served); closed recordings
are kept (the latest 2,048) under their host list and the report prints the records around the command every STOPPED
list was at. run-fault1 (DEVICE_HUNG at ~92 s, 3 x nvlddmkm 153): the one list in flight was on the direct queue, 306
dispatches, at #174: the title's own offline compute programs `4bea255d6efa3fb8` (32 x 32 threads) and
`cb5504663ce5b027` (64 threads), `Dispatch(1, 1, 1)` each, table 0 from the bind ring (entries 6334xx). Both are
straight-line code (dumps in `xl-scratch\pipe\dump`, `xshader disasm`): a constant buffer, typed buffer loads, a packed
16-bit float add, one typed buffer store; no loop. So the hang is not a loop of a translated program: such a dispatch can
only stall on what it reads or writes (the typed views of the table, the memory behind them) or on state around it.

**3. Fixed: root constants set past the end of their parameter (`xs_list.cpp` root_constants_spill).** The host's debug
layer (run-fault3) reported, in the seconds before the loss and only then: #709 `SetComputeRoot32BitConstants ...
parameter [3] ... Num32BitValues 3 ... Num32BitValuesToSet of 4 ... out of bounds` (and 6 values on a parameter of 5).
The console's root arguments are consecutive user-data dwords and its inline call stores what it is given; on the host
the call is undefined (not checked without the debug layer; the driver copies the values over what follows in its root
arguments). In the game the parameter is the title signature's LAST one (485-579 calls per run), so the extra value
landed on the parameter our derived signature appends: the table of immediate samplers. Now: values past a parameter's
end go to the following constants parameters as the console's dwords lie; values that would land on a table, a root
view or beyond the signature are left out (counted, said); the host never gets a count beyond the parameter. One
compare per call while the values fit. Exit line `d3d12_xs root constants: ...`.

**4. Built: jobs of middleware modules run whole or not at all (`xs_pipeline.cpp`, `xs.h` pipeline_use).** The title's ray
tracing structure builder (`XboxBvhBuilder.dll`, 52 compute pipelines + 1) had 20 real passes and 32 stand-ins
(translator 19 offline on the DLL's containers: global_load / global_store / global_atomic 22, `s_load` through data 8,
`v_min3_f16` 2); the module left the 32 out and ran the 20 (ConstructBVH4, the radix and prefix-sum passes,
CopyAndCompactBVH ...) on scratch memory the others never wrote. That is the rule `docs\raytracing-design.md` section 5
asks for ("all 52 builder pipelines present before any builder dispatch runs, else none"), which nothing implemented.
The pipelines a module other than the title's executable makes are one job group (key: the module, from the creating
call's return addresses); a real pipeline of a group answers "stand-in" while any pipeline of the group is not real.
Cost: a stack walk of a few frames per pipeline made through the device, one load and compare per SetPipelineState of
a grouped pipeline. `XL_JOB_GROUPS=0` is the old behaviour. In the game: `job group 1 (XboxBvhBuilder.dll): 53 pipelines
alive, 20 real: the job does not run`, 141-2,434 binds withheld per run. It was NOT the hang (run-fault1 had it and
hung).

**Test** `xstest --jobs` (`test\xstest_jobs.cpp`; the middleware is `run\xstest_mw.dll`): a job of two passes whose first
is a stand-in and whose second loops over a count the first would write: 0 marks, bind counted as withheld; the same
programs made by the executable are no job (200 marks); the job is whole again when the stand-in is released; 4 root
constants on a parameter of 3 followed by one of 1 read as 11 22 33 | 44, and the host's debug layer says nothing.
Controls (both in build.cmd): `XL_JOB_GROUPS=0` (the pass runs on what its job never wrote: 3 checks fail),
`XL_ROOT_CONSTANT_SPILL=0` (values past the end only left out: the next parameter keeps 99).

**Runs (ingame.pad, 300 s asked, DRED + journal, captures every 15 s in `xl-scratch\fault\cap-fault<n>`).**
| run | build | setting | end | video memory at the end | nvlddmkm |
|---|---|---|---|---|---|
| fault1 | job groups | | HUNG `0x887a0006` at ~92 s, journal above | 13,636 of 13,548 MiB (over) | 3 x 153 |
| fault2 | job groups | `XL_VRAM_LIMIT_MB=9000` | REMOVED `0x887a0005` in ExecuteCommandLists, ~72 s | 8,496 of 15,209 | 0 |
| fault3 | job groups | 9000 + `XL_D3D_DEBUG=1` | REMOVED, ~105 s; the #709 burst before it | - | 1 x 153 |
| fault4 | + root constants | | REMOVED (a fence's value), ~80 s | 14,149 of 14,352 | 0 |
| fault5 | + root constants | `XL_D3D_DEBUG=1` | REMOVED, ~80 s; no #709 any more | 15,116 of 14,405 (over) | 1 x 153 |
| fault6 | + root constants | 9000 | REMOVED in ExecuteCommandLists, ~80 s | 10,284 of 15,209 | 0 |

Every run shows the same pictures: 30-45 s the green start video (Open, below), 60-75 s the loading screen's artwork,
complete and right (`cap-fault2\frame_0075s_001493.png`), then (fault1, 91 s) black with the loading spinner; no run
reached a frame of the world. Since the root-constants fix no run ended in a GPU time-out with a list in flight (2
runs without the debug layer: too few to call the hang gone; fault2 had none either). The two limits of 9 GiB show
that the loss does not need video memory pressure.

**Open, in the order to try.** (a) `0x887a0005` at 8.5-10 GiB of video memory with no driver event (fault2, fault6:
"found in ExecuteCommandLists") is removal by the host runtime, not the GPU: the debug layer's remaining errors in
that phase are #553 (a command list executed again before the queue's fence passed its previous execution: 4 of them
shown), #1334 / #1417 (a barrier layout COPY_DEST where COMMON is expected; a resource used after a barrier with
SYNC_NONE in the same ExecuteCommandLists), #887 (a cached pipeline blob that does not match its description: 32
shown). #553 is the first to follow: which of our lists is submitted twice (own lists of `xs_sync.cpp`? a title list
whose allocator the title reset by its own fence?). A run with `XL_D3D_DEBUG=1` and a break on the first #553 names it.
(b) Uncapped, the process passes the OS's video memory budget when the world starts (13,636 of 13,548 MiB in fault1;
15,116 of 14,405 in fault5; the budget itself falls from 14.85 to ~13.5 GiB during a run) and dies within seconds: the
GPU blocks hold 9.2-9.9 GiB for 4.6-7.9 GiB of textures in use (blocks are released only when empty), and the limit
follows the budget only for new textures. (c) The builder: raw global memory in the translator (22 programs), then
`DispatchX` with thread counts needs the threads beyond the count masked (we round up to whole groups; `xstest --lost`
check 2 pins 200 -> 256), and its root views are raw addresses with offsets up to 2 GiB that must not fall back to
the 8 MiB zero buffer.

**For the others.** The builder's 52 containers are the only ones of the title with real DXIL bitcode beside the native
program (shader model 6.5, root signature and source name inside; every other container has the 4-byte "NOBC" stub):
`dxc -dumpbin` reads them as DXIL with resource names. 43 of them call `xbox.*` intrinsics (`global_load_dword*` on
64-bit addresses, atomics on raw addresses, lane swizzles, `Ballot64`), so they are not runnable on the host as they
are, but they are an exact reference for the translator's work on them.
### Textures with one home, S0-S2 (branch onehome2, 2026-11-30; design `docs\unified-memory-design.md` 16.10)
- `xs_vram.cpp` `place_texture`: host textures in blocks of their size class (<= 64 KiB, <= 1 MiB, larger: 8 / 16 / 32
  MiB), best fit over EVERY block of the class (fullest first), the block under evacuation excluded; a new block only
  while `heap_bytes() + block <= limit` (smaller when less room is left). `texture_blocks`, `evacuate_pick` (the emptiest
  block whose records fit into FULLER blocks), the spare block kept per class and kind.
- `xs_texture.cpp`: limit = budget - max(usage - the owner's HEAP bytes, 1 GiB) - 512 MiB (holes are ours, not
  foreign); the valve over slot-less records; compaction on the upload worker (16 MiB per present, VRAM -> VRAM, slots
  rewritten after the fence); uploads paced (64 MiB per present, shown first); typeless host textures for raw views
  (twins); page chains with byte ranges for every read; the address index; `mark_written` (exact extents, kStale, read
  once when used and no DirectStorage request is pending on its pages; orphans end at the write); supersede in both
  orders; the S0 line `d3d12_xs onehome:` (also every 30 s with the commit line).
- xmem / xcrdapi: `xl_mem_pages_wrote2` (the extent in the journal entry), `xl_mem_pages_pending`, `xl_mem_page_state`;
  xcrdapi counts page-list destinations from Submit to done.
- Switches: `XL_TEXTURE_SUPERSEDE`, `XL_TEXTURE_PENDING`, `XL_TEXTURE_PACE_MB`, `XL_VRAM_COMPACT` (0 / hold),
  `XL_VRAM_COMPACT_MB`, `XL_TEXTURE_LIMIT_OLD`; tests `XL_VRAM_TEST_BUDGET_MB`, `XL_VRAM_TEST_OUTSIDE_MB`.
- Tests: `xstest --blocks`, `xstest --supersede` (each with controls that must fail, in build.cmd); `--lost` checks 4/5,
  `--cpu-watch` check 4 and xmem_vram_test's commit check follow the new rules (16.10).
- The game (run 2, ~65 s, world loading): process video memory 9,242 MiB (was 13,980), texture blocks 5,184 MiB for
  5,079 placed (holes 2.0 %, was 62 %), refused 0 (was 188,864), 0.50 bytes uploaded per byte streamed (was 3.5), a raw
  view 2.1 us on the title's thread (was 238 us). Then a GPU stall in the world's loading (our copy queue stopped at
  330; not the texture path by all signs, 16.10). Table and open items: 16.10.

### The device removal while the world loads: the debug layer's errors, one by one (branch removed, 2026-11-30)
Runs in `xl-scratch\removed` (`run-dbg1..5`, `run-run1..`), captures beside them. Every host debug-layer ERROR now
logs its callers as module+offset (`host D3D12 #n called from:`), our own lists log their host pointers at creation
(present lists, target-init ring, tile-mapping and read queues), so a host list named by a message can be told apart.

**NOT solved: the device is still removed at the first frame of world loading.** (Traced further on branch removal2: the section "The stall and the device removal while the world loads: what each is" below.) **What came before every loss: a
deadlock of two queues our wait placement made (fixed, `apply_around` in `xs_sync.cpp`; not the last cause, see trace1
below).** In every run of this branch and of branch fault (fault1-6, dbg3-5, run1-3) the loss comes seconds
after the one-time line `TODO d3d12_xs: a list writes a value after host work and then waits for 0xb4417fef8`, and in
most of them after 2-8 gates that ran out of time ("a GPU wait for the 64-bit value at 0xb4417fef8 ... was not
satisfied in 509 ms: the queue goes on"). The list (printed with its ops now) is the compute queue's, as the world
starts to load: `WAIT(fe00 >= n)@0 [7 dispatches] W64(fe08 = n)@7 WAIT(fef8 >= n)@7 W64(ff00 = n)@7` (@k: host work
before the op). The direct queue waits for fe08 and writes fef8 later. The host cannot wait inside a list, so every
wait was placed before its list: the 7 dispatches and the write of fe08 waited for fef8, the direct queue waited for
fe08: both stood until the gates' 500 ms timeout, then went on with the other's data not there, every frame of the
loading, and the device was gone within seconds (with the debug layer and capped video memory: DEVICE_REMOVED, no
nvlddmkm event, no DRED breadcrumbs; uncapped: a TDR, 153). The earlier hand-off fix (branch gates) covered writes at
work 0 only. **Fix:** a wait after its list's LAST host work orders nothing of that list on the console, only what
follows. Such a list now goes: its head waits (and the writes at work 0 before them) before it, the list, then its
remaining ops in their order after it (writes behind one signal of the queue's fence, each tail wait, the writes after
it). No host list is cut; one fence signal more per such list. A write after work before a wait that has work after it
would still need a cut (counted, said; not seen). `XL_SYNC_TAIL=0` is the old placement. Test: `xstest --sync` case
`handoff_work` (the game's pattern with a copy before the write): all values written, 0 late gates; control
`XL_SYNC_TAIL=0`: 2 late gates, 734 ms (build.cmd). (The case reports ~200 ms: the harness's `finish()` polls the
title fence's event every 50 ms; the trace shows every value written within 0.1 ms.)

**#553 ("the command queue fence has not advanced past previous executions of the command list") is the title's
empty list.** The title's FIRST command list (direct, flags 0x2, created at start-up) is closed once with nothing in it
and executed on its direct queue every frame, never reset again (`lists executed again without a reset` ~ 1 per frame).
On the console that costs nothing; the host forbids executing a recording again before its previous execution has
completed (drivers may assume it, D3D12 CPUEfficiency spec), and here the previous one is often still queued: run1
counted 42 such executions in 112 s (exact: a batch with a re-executed recording gets a queue-fence signal of its own).
Its recording has no draw, dispatch, copy, clear or barrier (`its recording: ... other 2`), but memory values. **Fix:**
a recording with no host work, no barrier given to the host and no timestamp query (`host_empty`, set at Close) stays
in the title's batch for its memory values, but its host list is not given to the host (`execute_host`; counter
`lists_empty_left_out`); that is exact, and it saves a host list per frame. `XL_EMPTY_LISTS=1` is the control. Non-empty recordings executed again while in flight are counted and said (`TODO ... executed again ...
while its previous execution ... is still in flight`): 0 in the runs since. Measured on the way: a list RESET and
executed again while its previous execution still runs is legal on the host (xstest --lists check 1, real GPU work in
flight: no #553), so no host list is rotated for it (a first version did; removed).

**#543 (an allocator reset while a list records into it).** Seen once in run-dbg1 (11 s, then the process crashed:
the debug layer refused the reset and the title went on with a failed HRESULT). The title resets an allocator while a
list it gave that allocator is still open: it is done with that recording. **Fix:** the allocator remembers the list
recording into it; such a reset closes the host list first (counter `allocator_reset_under_list`, said); the title's
later Close of it is a no-op, calls in between are counted, an execution of that recording is left out (its memory is
gone). `XL_LIST_CLOSE_ON_RESET=0` is the control.

**#1334 (barrier LayoutBefore COPY_DEST, the resource is in COMMON): NOT fixed, cause narrowed.** Called from the
title's ExecuteCommandLists; 4- and 9-mip textures. Most likely a placed CPU-filled texture (no host object; its views
go through the texture path) that becomes GPU-written at its first copy destination (`resource_gpu_written`): its host
texture is made in, or taken over in, COMMON, while the title's barriers before that were left out (no host object),
and the title's next barrier names its own idea (COPY_DEST). A first fix (the next barrier of such a resource starts
from COMMON, flag consumed at record time) was tried in run1/dbg5 and withdrawn: it produced other mismatches (SR vs
COMMON, COMMON vs COPY_DEST), because lists execute in another order than they are recorded. The right fix: keep the
title's layout of a record without host object (the LayoutAfter of its left-out barriers) and make or take its host
texture in that layout. For the texture-path owner (`xs_texture.cpp`, `xs_resource.cpp`).

**#1417 (a subresource used after a barrier with SyncAfter NONE in the same ExecuteCommandLists): NOT fixed.** Two
subresources of one resource (a depth-stencil's two planes, most likely), from the title's direct-queue batch. The
title's texture barriers with SYNC_NONE on a side are counted and the first 6 logged now (`d3d12_xs barriers: texture
... sync ...`) for the next look.

**#887 (a cached pipeline blob that does not fit its description) is NOT a removal cause.** The fallback is clean:
`from_file` fails, the entry is marked, the pipeline is compiled again and stored. But it happens ~2,000 times per start
(~2,000 extra compiles, 33-54 ms each, with their compiler memory), and the same entries again next start: the host
description of those names is not the same from start to start. The first mismatches are logged now (`the entry ... did
not fit its description (flags ...)`): mostly static-sampler pipelines (flags 0x1), some without (flags 0). For the
pipeline-cache owner: something of the host description that the name does not cover changes between starts.

**#887, measured again (fastloop, 2026-12-03).** The cost is large: integ74's run v1 compiled 1,213 pipelines (913 s of
compiler time, 753 ms each), 1,123 of them only because the file's blob was refused. The warm-up after the bump to 74
had 6,059 refusals among 13,252 static-sampler pipelines; only 3,632 of those loaded. The same names are refused in
every process, the warm-up and the game alike (`cdcd0796...`, `e5c95183...`, `edda9f6e...`, `64ae1ec3...` in xswarm, m1,
v1 and v2), although each process stores its own blob again, with the same root order hash `3a30507ef60d6d7e`. The
name covers the whole description: root signature bytes plus the static-sampler creation order, DXIL bytes
(`blob_key`), every state field, and the input layout by text. So a blob made by one process does not fit the same
description in the next one. New diagnostics:
- every entry keeps the kind of process that made its blob (flags bits 8-15: executable name hash, DRED, debug layer;
  older readers take the low byte). The log line `pipeline cache origins` counts loads and refusals by same/other
  kind and static samplers, and the refusals by HRESULT.
- the first 8 refusals log the refused blob against the one compiled now (`refused entry ... against the blob
  compiled now`: sizes, how many bytes differ, where).
- `root signatures: N primed from the journal after M host samplers had been written`.
- `pcache_probe sampler <dir> "<how>"` takes `heap` (16 samplers written into a shader-visible heap before the root
  signatures) and `debug` (the debug layer) for its second process. `pcache_probe sampler-release <dir> [decoys]`:
  one process, blobs created again after their pipelines were released (with `decoys`: six other root signatures with
  other static samplers and pipelines on them made meanwhile).

What the diagnostics showed (two xswarm warm-ups on the same translator-73 cache, A then B, RTX 5080, 621.14):
- every refusal is `E_INVALIDARG` (A 5,174, B 9,218; none for driver version or adapter), and 99.6 % are pipelines with
  static samplers (A: 5,150 of 8,673 static-sampler pipelines tried from the file; B 9,179 of 13,129).
- the primed root signatures came before any host sampler (`after 0 host samplers`), in the same order in both runs:
  sampler writes before priming are not the cause.
- B refused 9,218 of the 9,759 entries that A had compiled and stored, and none of the 13,630 older entries (origin 0).
  The blobs that are refused are mostly the ones compiled in the process before: a fixed set of pipelines whose blob
  does not load in a new process, stored again each time.
- refused blob against the blob compiled now: the same size, 20-23 bytes differ, the first 16 of them at offset 832
  (a field that changes from process to process; the next 8 bytes `6c02000069300c8d` are the same), the rest scattered.
  One entry (`c4c2d9e8...`) was refused although its blob was byte for byte the blob compiled right after: the
  refusal depends on the process's state at load time, not only on the bytes.
- not reproduced in the probe (16 pipelines, 8 root signatures with static samplers): heap samplers written first,
  the debug layer, blobs used again after release, other static samplers in use meanwhile: 0 refusals each. A slot
  order that differs (`reverse`) gives wrong pictures, not a refusal.
- cost when the driver's own shader cache has the pipeline: B compiled its 9,219 at 10.3 ms each (A had compiled them
  just before); A, which met them first, at 607 ms each. The game's 685-753 ms per refused pipeline says that its
  driver cache did not have them (a guess, not measured: the driver keeps its cache per executable path, and each
  worktree has its own `run\`).
Not fixed: the cause is in the driver's check of a cached blob and has not been found. A fix must not change what a
name covers.

**CopyMemoryToMemoryX** (the most frequent "not written yet" call over all logs) is written: both ends through the
address map, each must lie whole in one region, one host CopyBufferRegion between the regions' buffers (no copy of ours,
no allocation); an end outside title memory of ours or overlapping ranges are left out, counted and said. In the game
it is called once per start (16 KiB at 0x105dba0000, a source in no region of ours: left out).

**Test** `xstest --lists` (`test\xstest_lists.cpp`, with the debug layer): 1. a list reset and executed again while 48
copies of 4 MiB ahead of it still run: both executions do their work, no #553; 2. an allocator reset under an open
list: the reset, the list's Reset and Close succeed, its copy is done, no #543; 3. CopyMemoryToMemoryX 64 KiB in a pool,
twice, bytes exact, the bytes after untouched, an end outside title memory left out; 4. an empty recording executed
again while its first execution is in flight: no #553, both executions left out. Controls (build.cmd):
`XL_LIST_CLOSE_ON_RESET=0` fails 2 (#543, failed HRESULTs), `XL_COPY_MEMORY=0` fails 3, `XL_EMPTY_LISTS=1` fails 4 (the
debug layer says #553).

**Runs** (ingame.pad, DRED + journal, `XL_D3D_STATS=900`, captures every 15 s in `xl-scratch
emoved\cap-<run>`):
| run | build | setting | end | video memory at the end | nvlddmkm |
|---|---|---|---|---|---|
| dbg1-4 | instrumentation, rotation (later removed) | debug | dbg1 crash at 11 s (#543); dbg2-4 lost 80-110 s | over budget | 3 x 153 |
| run1 | + #543 fix, CopyMemoryToMemoryX | | REMOVED at 112 s; split TODO + 8 late gates just before | 14,600 of 14,242 (over) | 1 x 153 |
| dbg5 | + empty lists | debug, 9000 | REMOVED ~100 s, no DRED breadcrumbs; split TODO + late gates before | 10,575 of 13,535 | 0 |
| run2 | same | 9000 | REMOVED; split TODO printed the list's ops (above) | 5,003 of 15,209 | 0 |
| dbg6 | + tail waits | debug, 300 s | REMOVED 101 s; #553 and #543 0; 23 late gates on OTHER values (fe20, fe38, ff38, ff68, 180078, "now 0") | 14,682 of 14,479 (over) | 1 x 153 |
| trace1 | same | 9000, value trace | REMOVED at the first world frame; 0 late gates; no DRED breadcrumbs | - | 0 |
| final | same | 300 s | REMOVED ~78 s; 3 late gates (fe38, fe20, fe58 never written); no breadcrumbs | 14,669 of 14,567 (over) | 0 |
Process commit at 90 s: 19.8 GiB (run1), 23.0 GiB (dbg6), system 60.9-63.3 of 65.6 GiB (xmem pressure 2); the shader
compiler holds 2.5-4.8 GiB. Frame times while the loading screen shows: p50 33.4 ms, p99 36-42 ms (run2); once the world
loads: p90/p99 200 ms, max 1.5-3 s (gate timeouts and paging). Pictures: 30-60 s the start video, 75-121 s the loading
screen's artwork, complete and right (`cap-run2rame_0121s_002901.png`), 90 s black during the switch (dbg6); no run
reached a frame of the world.

**trace1** (`XL_D3D_TRACE_VALUES=b4417fe00-b44180100:400000`, 9 GiB cap, no debug layer; `run-trace1.log`): the first
world-loading frame (values 0x5ae) hands work through 14 values across the direct queue and four compute queues (lists of
7 to 539 host works, e.g. `WAIT(fe58)@0 ... W64(fe60)@489 W64(fe68)@489` on pipe 1); with the fix every gate opened in
time (4-101 ms, 0 late), and the next frame was being recorded when the device was REMOVED: no gate timeout, no
nvlddmkm event, DRED with no breadcrumbs at all ("no list recorded any"). So the deadlock was real and is gone, but it is
not the last cause: the loss comes at the first frame of world loading without any work the driver saw in flight.

**Still open, in the order to try (hypotheses with their evidence).** (1) A host call outside command lists that the
kernel refuses as the world starts: DEVICE_REMOVED (not HUNG), no breadcrumbs, no 153 points at the video memory manager
(a GPU virtual address update), not at a GPU job. Candidates of ours that run exactly then: the tile-mapping queue's
UpdateTileMappings for targets over the tile arena (`xs_home.cpp`), page-mapped homes opened as host heaps over xmem's
views while xmem maps and unmaps pages under them (`xs_paged.cpp`; 50,000+ unmaps by then), CopyPageMappingsBatchX.
Next: log every UpdateTileMappings and heap open/close of the last second with their arguments, and check
GetDeviceRemovedReason right after each such call (one call per site, cheap) to name the call that removes it.
(2) dbg6 (uncapped, debug layer, after the fix) still had 23 late gates on fe20/fe38/ff38/ff68/180078 ("now 0") and a TDR
with video memory over the OS budget (14,682 of 14,479 MiB) and system commit at 63.3 of 65.6 GiB: under that pressure
the writers of those values had not run in 500 ms. The memory side (blocks released only when empty; `XL_VRAM_LIMIT_MB`
does not hold the GPU blocks: 9,598 held of 9,000 in dbg5; the shader compiler holding 2.5-4.8 GiB) is the texture and
compile owners' to fix first. (3) #1334 / #1417 above. (4) #887: the pipeline cache's names do not cover all of the host
description.

### The stall and the device removal while the world loads: what each is (branch removal2, 2026-11-30)
Runs and tools in `xl-scratch\removal2` (`run-*.log`, `stacks-dbg2.txt`, `nv\` = pseudocode of the driver's functions
named below; none of it in the tree). Two different failures ended every `ingame.pad` run of main at the first frame of
the world's loading. **The stall is fixed. The removal is NOT fixed; it is traced to one check inside the NVIDIA
driver's ExecuteCommandLists, and what our lists do to trip it is the open question.**

**1. The stall (main after the onehome2 merge: 4 of 5 runs; fixed).** The title's queues stopped, no time-out of the
GPU, no removal, the title then ended itself (exit `0xc0000005`). The frames of every thread at the stall
(`XL_D3D_PROBE=1`, below): the texture worker held the texture lock in `defer_release` -> `queues_drain` (the table of
4,096 deferred releases was full: the world's loading ends more textures than that between two retired frames; up to
15,374 = 4.3 GiB waited in one run); the title's direct queue waited (on the GPU) for an X4 ticket; the sync thread
that signals tickets waited for the texture lock (`ends_flush`); the worker, which is also the watchdog that forces a
late ticket, was the one waiting. After the 2 s the old code went on to wait 2 s per entry for our copy queue, lock
held. **And it then freed every entry** whether the drain had got through or not and whatever recordings were open
(a table bound through the bind ring is a copy of the descriptors: the null views a gone texture's slots get do not
reach it). **Fix (`xs_texture.cpp` deferred_run, `xs_list.cpp` recordings):** the list has address space for a million
entries (committed as it grows: 1.0 MiB in the game); an entry goes when its frame is retired, or, without presents,
when no recording of the title is pending and a point of every queue taken after that has completed (`queues_point`,
polled); nothing waits for the GPU and nothing is freed on a guess. Recordings not yet given to a queue are counted;
the game gives every recording to a queue in the frame of its Reset or the next (5,191 given, 152 in the next frame, 0
later), which is the margin `frame_retired` has. Host objects of resources the TITLE releases go by the same list
(`host_object_gone`; the console's resource object names memory only, the host's lists name the object): 3 per run in
the game. Ended targets over the tile arena go when their frame is retired (was: three presents later).
Tests (build.cmd, each with its control): `xstest --defer` (4,301 textures end under a pending recording that reads one
through the bind ring: none freed, the read exact; all freed by a point once it ran; 83 view calls while the title's
queue waits 1.5 s, the longest 0.1 ms) / `XL_TEXTURE_DEFER_DRAIN=1` (4,096 freed under the recording, a view call 1,505
ms); `xstest --release` / `XL_RESOURCE_RELEASE_NOW=1`. Measured on the way: this driver does NOT remove the device for
a list that names a released placed texture through a ring copy or a released render target (both executed once by
hand, `XL_TEST_DEFER_EXECUTE=1` / `XL_TEST_RELEASE_EXECUTE=1`): the frees were wrong, but they were not the removal.

**2. The removal: where it is decided (measured, 13 runs, the same every time).** `GetDeviceRemovedReason` is
`0x887a0005` (DEVICE_REMOVED; never INVALID_CALL, never a time-out in these runs), no kernel call of the graphics stack
fails before it (52 of them watched), no exception is raised in the driver, the debug layer says nothing new.
- The debug layer's #234 and the kernel-call watch give the same stack: `ExecuteCommandLists` (ours, of a TITLE queue)
  -> `nvwgf2umx.dll` -> the runtime's `UMSetError_` -> `RemoveDevice` -> `D3DKMTMarkDeviceAsError(0x80000006)` (driver
  error). The device is removed BY the driver's user-mode part, synchronously, in a submission of ours.
- Inside the driver (user-mode driver of 32.0.16.2114; offsets in `xs_core.cpp` kNvPoints; read with the thread's debug
  registers, `XL_D3D_PROBE_NV=1`): its ExecuteCommandLists asks a check "must this submission be ordered against the
  other queues of its group?" The check says yes when a list of the submission has entries in one of its two per-list
  vectors (count at +0x2f0 of the driver's list object) and another queue of the group has not completed the last
  submission it marked. Then the driver wants to run the submission through a companion of the queue; our queues have
  none, and it returns E_FAIL (`0x80004005`): logged as `the submission as a whole -> 0x80004005`.
- **In a whole run the count is 0 for every list until the first frame of the world's loading** (and in every list of
  every xstest case). The first list with a count is always the same one: the compute queue of pipe 3, one list, 7
  dispatches of program `b79a15dc3e31a051` (tables: one direct at entry 328,264, one through the bind ring) and one
  texture barrier (unordered access -> shader resource, a 2048 x 2048 R32 texture): count **38**, in every run. The
  direct queue's list 7 of 23 of the same frame has 39. The other queue "not done" is the direct queue (completed
  51,258 of 51,337 in one run). With that program answered as a stand-in (`XL_D3D_PROBE_SKIP`) the direct queue's next
  submission fails the same way.
- **Not the cause (each tested):** video memory over the budget (capped runs fail the same); a kernel refusal of tile
  mappings, heap opens, placed resources (the probe after each call is clean; no D3DKMT failure); the tile arena
  (`XL_TARGET_ARENA=0`: the same); the page-mapped homes opened as heaps over xmem's views (`XL_PAGED=0`: the same list, count 38); the driver's heap of pipeline code (hypothesis of another layer: with
  `XL_PIPELINE_CODE_MB=200`, 200.9 MiB of cached blobs alive instead of ~350-450 and 3,194 pipelines left as stand-ins,
  the same list fails with the same count 38); released objects under lists (above); a list given to another queue
  than its last one, a target cleared on the direct queue and copied on a compute queue, a texture turned from
  unordered access to shader resource on a compute queue, a texture written through unordered access on a compute
  queue, each while another queue is held with work pending (`xstest --queues`, `--owner clear-copy | uav | uavtex`:
  count 0, no removal; also with DRED on); a list type other than its queue's (0 in the game); unsupported view formats
  (typed unordered access needs the format's typed store on the host: checked for textures and, now, typed buffers;
  the debug layer's #599 for B4G4R4A4 / B5G5R5A1 targets is the allocation query only, those get no host object);
  heap-indexing root signatures without heaps (#1419: never reported; our host lists are never cut).
- Driver-reported messages (`ID3D12Debug7`, asked for under `XL_D3D_DEBUG`): this driver sends none.

**Open, next.** What fills that per-list vector: something the game's lists of the world frame record and no test
does. `XL_D3D_PROBE_NV=<n>` prints the count for the first n submissions and `NVIDIA counter` lines name every list
that has one, with what it recorded: add one kind of call at a time to `xstest --owner` until the count is not 0
(candidates not yet tried: the barriers' sync and access fields as the title gives them (my notes kept
layouts only); DispatchX thread counts; root views into AllocateFromCommandAllocatorX memory
together with tables; 3D unordered-access textures). Then either the layer stops recording that on a queue while
another has work, or the queue gets what the driver calls its companion.

**XL_D3D_PROBE=1** (diagnosis; `xs_core.cpp` namespace probe, `xs_kmt.cpp`): a ring of the host calls outside lists with
the removed reason asked after each; the frames of every thread when a queue stops; the submission in flight when the
device is lost, with what its lists recorded (draws and dispatches from the device-loss journal, copies, clears,
targets, barriers); the kernel calls of the graphics stack (failures, the device state, MarkDeviceAsError with the
calling thread's latest calls); a sampler of threads inside a long ExecuteCommandLists; `XL_D3D_PROBE_SKIP=<program
keys>`; `XL_D3D_PROBE_NV` (above; that driver version only).
| run | setting | end |
|---|---|---|
| dbg1, run1, dbg2, run3 (main) | - / debug layer | STALL at 60-110 s (queues stopped; exit 0xc0000005) |
| run2 (main) | - | REMOVED ~75 s |
| fix1, dbg3, kmt1-3, gone1, samp1, nv1-nv4 | the fix of 1. | REMOVED at the first world frame (63-110 s), the stall gone |
| skip1 | program b79a... skipped | REMOVED, in the direct queue's next submission |
| arena0 | XL_TARGET_ARENA=0 | REMOVED (1 nvlddmkm 153) |
| code200 | XL_PIPELINE_CODE_MB=200 | REMOVED, the same list, count 38 |
| paged0 | XL_PAGED=0 | REMOVED, the same list, count 38 |
### The title's CPU faults during the world load: three defects of ours (branch hang2, 2026-11-30)
- **Inline CBVs own 16 bytes, not 32.** The fault at title+0x4e9b4b2 walks a list `{next @0, ptr @8, u32 @0x10}`
  whose node sits at byte 24 of a CBV/SRV/UAV heap entry (the title packs its own data right after a 16-byte inline
  CBV, which is all the SDK's inline `CreateConstantBufferView` writes). Our bind-time materialisation wrote a
  16-byte identity stamp after the view; the faulting cursor 0x5841026a0000001c is exactly the stamp's second qword
  (`dred_views_test` rebuilds it from the harness value). Now creation and copies write only the console's bytes; the
  "is the host view current" cache lives in the layer (direct-mapped, 2048 slots = 48 KiB per heap, full compare).
  Range `CopyDescriptors` carries inline CBVs and tags the other entries (it tagged nothing after Codex's WIP).
  Checks: `xstest --title-copy` (link next to the view survives creation, both copies and a draw; range copy leaves the
  view's 16 bytes).
- **Save reads after the title closed the container** (`src\runtime\rt_save.cpp`): `~ReadWork` read the provider
  through the freed `Container` and decremented a count inside a freed heap block (the debugger's "Free Heap block
  modified after it was freed", c0000374, and an AV in xgameruntime.dll 15 s into a run). Works own their copy now;
  `rt_test` closes the container before the result (old code: AV, run in scratch).
- **Texture record table committed past its reservation** (`take_index`, `xs_grow.h`): record 130,955 of 352 bytes
  straddled an uncommitted page, AV in d3d12_xs at 155 s. `grow_test` and its control (stops at exactly 130,955).
  The table reached 131k records in 155 s although ~16k host textures were live: why records pile up is open
  (`d3d12_xs texture records` line in the stats).
- Result (ingame.pad, 200 s, DRED, no nvlddmkm event): no fault; the title reaches the prologue's gameplay (UI hints
  "move / move camera", "PROLOG") at 14 fps, but the 3D scene is black: 164.6 draws per frame left out on stand-in
  pipelines against 39.1 drawn. Frame times p50 57 ms, p99 193 ms; VRAM 8.0 of 14.9 GB, commit 50.4 of 65.6 GB. The
  texture record table was full (131,071) from about 100 s on: new textures get no record after that.

### Open
- **Green frames at the start (SOLVED on branch x4b: X4 C1/C2 above and the texture layout; the text below is the
  finding as it was).** Not a shader
  bug. Measured with `XL_FRAME_DUMP` (frames 500..1000 of a 60 s run, `xl-scratch\green\dumpmany`): the green
  (0, 135, 0) comes from ONE draw, record 0f1fcd9ec2e9ac0f, the title's YCbCr -> RGB video pass (constants 1.402,
  -0.71414, -0.34414, 1.772 and biases -0.7037, 0.5312, -0.8895): it samples three R8_UNORM planes (Y 3840 x 2160, Cb/Cr
  1920 x 1080, two sets, double-buffered) that read as 0 on the host, so R and B clamp to 0 and G = 0.5312 = 135/255
  exactly. The planes are PLACED resources (`CreatePlacedResource`, no render-target/UAV flag) at GPU-only addresses
  (class ALIAS, physical pages shown by the GPU's page-mapping copy) whose pages the title's CPU fills each frame (the
  video decoder): the dump reads those pages through xmem and finds 64,800 of 69,632 sampled bytes not zero. No GPU copy
  or dispatch writes them. Our side: `resource_realize` gives a placed texture an EMPTY host texture and nothing ever
  uploaded it (the TODO there; step A, above, done on branch x4a), and CPU writes into pages under a texture are not seen at all (design X4, the write
  watch, not built). The video plays for ~15-20 s after the start screen first shows (start varies 20-40 s with load),
  which is the "first ~15 s" of the earlier note. The fix needs both halves: (a) SRVs of placed textures the GPU does
  not write go through the texture path (`texture_view` with the resource's description and address: one upload at
  first view, re-upload on journal events), and (b) xmem X4: a one-shot write watch on the CPU views of pages under an
  uploaded texture (needs the page -> CPU address reverse entry), journal kind CPU_DIRTY by page number, which the
  texture journal consumer can match like XL_MEM_PAGES_WRITTEN; cost for this video about 190 faults (64 KiB pages)
  and 12 MiB of re-upload per video frame. DESIGN of both halves (not built): `docs\unified-memory-design.md`
  section 15 (watch by page protection, re-upload at the next submission, ordered on the GPU; steps A, B1-B3, C1-C2
  with their tests). The earlier note's (0, 1, 0, 0) of the background rectangle
  914f17b70fa173d8: its derived pipeline turns blending OFF (the dump showed the base's state then; it now shows the
  derived groups), so (0, 1, 0, 0) was its program's output, i.e. its constant buffer read (0, 1, 0, 0) on the GPU (row
  1 of an identity matrix of another view) while the title's bytes were 0: a stale host entry of the XL_CBV_COPY ring.
  On main since the pic merge it writes (0, 0, 0, 0) (frames 200 and 600 dumped); no (0, 255, 0) frame in 7 runs.
- 31 pipelines in that run had no immediate-sampler block (blocks of the needed size instead of 48).
- Descriptor identities look at bounded spans only; tables of unknown or unbounded length with no built program
  reading them are not looked at (counted: 0 at the start screen).

## World compute pipeline replays (shader13, 2026-12-01)

The two PSOs in the wave32 compiler-budget report shared a root signature
with eight root UAVs and three DWORD constants. Replaying their DXIL and the
recorded root signature with the D3D12 debug layer crossed the 1 GiB
stop point in both cases. Bounded replays with lane loops kept rolled created
both PSOs. A failure recovered from the runaway list now carries its compiler
budget verdict through shared pipeline creation.

### Immediate sampler tables (translator 45)

The device proves the four reflected sampler words before building a pipeline.
Point and linear XY filters use D3D12 filter bits, fixed-point LOD bounds and bias,
and the matching host normalized address modes. Fixed transparent black, opaque
black and opaque white use the D3D12 border values. The SDK cook sets
`MIP_POINT_PRECLAMP` on ordinary point and linear states. Supported samples
ignore the Z filter and cube-wrap control on 1D or 2D images and array slices.
Reduction modes, unnormalized coordinates, custom border tables, and unknown
tuning and LOD fields keep named verdicts. A missing title static sampler has
its own verdict.

`anisotropic_api_equivalent` covers anisotropic linear XY and linear mip
filtering, including implicit gradients. The D3D12 sampler uses the same
filter and the console's encoded maximum anisotropy. The SDK and recorded
anisotropic threshold and mip-performance settings describe implementation
choices within that filter. Other fields still pass the ordinary validation.
`XS_SAMPLER_ANISO_EQUIV=0` refuses this class with a named verdict.

`volume_sdk` covers Texture3D with zero Z-filter bits and ordinary linear XY
filtering with point or linear mip selection. The local SDK cook emits both
combinations for D3D12 volume sampling. The host uses the corresponding
D3D12 filter, including its volume-axis filtering. Explicit console Z
overrides retain a named refusal. The device reports allocated pipeline
counts for both classes, and the optional sampler census names the class
for each binding. Both checks run during pipeline creation.

The old allocator reserved 48 descriptors per layout, so 40 layouts filled its
1,920 private slots. In the cold census, 6,439 complete pipeline records request
immediate samplers. Their 22 word-and-comparison states make 98 distinct sets and
150 register layouts, with one to eight states per pipeline. Those layouts
contain 528 live positions. At 48 entries per layout they would use 7,200 slots.
Replaying the layouts in three orders takes 269–323 occupied slots and a highest
slot position of 343, including states that still need a binding proof.

SM 6.6 direct indexing would store the 22 states once and also needs to deliver
the per-pipeline indices. A uniform root SRV index table costs a GPU lookup
and two root DWORDs. Packed root constants can avoid the lookup and would still
need two DWORDs for eight 5-bit indices and a larger layout for unseen states.
Derived static samplers need a variant per root layout and sampler set. NVIDIA's
persistent-cache keys also depend on static-sampler creation order.

Space 98 uses a single 32-register table. Pixel and compute registers occupy
0–15, and pre-raster registers occupy 16–31. Each compiled stage keeps fixed
register references. The pipeline builder finds a table base whose live positions
can share existing identical descriptors and adds only the missing states. The
table takes one root DWORD. The command recorder compares the selected base
and issues the existing table bind when the base, root or heap changes. The
shader needs no index load. Title sampler indices stay intact.

Each occupied slot is immutable until process exit. A volatile table can
overlap another table in positions none of its compiled shaders read. No later
allocation rewrites a position that a recorded or submitted list can use.
The process-owned fallback heap also stays alive across replay. Fence-scoped
recycling would have to account for closed lists that can be submitted again
after their previous fences pass. The allocator avoids those references and
retirement checks by keeping every published slot. An exhausted heap or a root
signature without space for the table produces its own stand-in verdict.

`xshader pipelines --samplers <tsv>` dumps immediate states from complete
recorded pipeline translations. `XL_D3D_SAMPLER_CENSUS=1` records the translated
title bindings and state verdicts during pipeline creation. Normal stats report
the occupied slots, high-water mark, state count, requests, reuse, exhaustion and
mean allocation cost.

The graphics proof samples SDK-cooked point and linear states in both stages.
It compares against independently created D3D12 descriptors and adds an unused
slot to the bound window after closing the list. The readback checks three border
colours and a fractional mip level. The static reference on this driver sampled
the lower mip alone in that probe. The explicit dynamic reference and the
translated dynamic sampler both blend the two levels. The wrong-table and
wrong-border controls each alter the readback.

The journal replay and the 200-second title run each exposed 6,308 pipeline
keys with immediate samplers. Their 22 raw states make 98 sets and 150 layouts.
The title published 17 host states in 160 of 1,920 slots, with a high-water
position of 161. Of 5,493 allocation requests, 5,435 reused existing slots
without descriptor writes. Allocation averaged 0.54 µs per request, including
the allocator lock and any descriptor writes. There were zero exhaustions.

The last complete 300-frame interval in the strict run left out one draw
per frame. The earlier frame dump identifies the startup
composite's pixel program as `b2e813c0805d55cf8c1656ea3e1a1f52`. Joining its
stage metadata to the journal gives current offline record
`ff03ed12afb26b8d`. It requests an implicit 2D sample with words
`00010400 08c00000 18f00000 00000000` and the anisotropic verdict applies.
The title's captures stayed black apart from the overlay.

The journal identified 83 compute keys whose immediate samplers are used by
Texture3D. Their states have zero Z-filter bits. The graphics bench checks
the SDK-cooked volume mapping at a fractional depth and the anisotropic
mapping with implicit gradients against independently specified host samplers.

The follow-up title run accepted the startup record as
`anisotropic_api_equivalent` and drew the composite again. The device counted
9 allocated pipelines in that class and 91 in `volume_sdk`. It wrote 140 of
1,920 slots for 13 host states across one title heap. Of 2,997 requests,
2,951 reused slots without writing, with zero exhaustion and 0.55 µs per
request. The last complete 300-frame interval was on the copyright screen
and recorded zero stand-in and pending draw skips. The prologue remains
unmeasured with these classes admitted.

The numerical sampler lookup is a separate translator contract. Three programs
in the recorded compute journal request that route when enabled. Their path
needs publication of the GPU table and its fence-scoped miss counters.

## The CPU exit after the world load, and D16_UNORM_S8_UINT (branch worldexit, 2026-12-01)

**A list's bind-ring records left its old allocator too late (xs_list.cpp list_reset).** world16 of
`xl-scratch\codex\hang4` (warm v52 cache) ended at 207.7 s with process code 0x80000003 (a breakpoint). Its log has
exactly one unusual line in the whole run, 3 s before: a compute list "executed after its allocator was reset under it
(left out)" with "executions since its reset 0". A list is marked closed-by-us by `ring_allocator_reset` when the title
resets an allocator the list's bind-ring records hang on (xs_ring.cpp). `list_reset` cleared that mark FIRST and only
after the host Reset moved the records off the previous allocator: the title resetting the previous allocator on
another thread in between (the world records on 6 threads, 116 list resets and 39 allocator resets a frame) marked the
NEW recording dead. Its Close then skipped the host's, its execution was left out, and the next Reset of the list met
a host list that was still open (the host refuses it). Fixed: the records leave the previous allocator (under the
ring's lock) before the mark is cleared; the old allocator's `recording` pointer is cleared whenever it names the list.
Test: xstest --ring check 7 (XL_TEST_RESET_RACE=1 puts the other thread's reset into that window); control
XL_LIST_RESET_RING_LATE=1 (the old order) fails it (build.cmd).

**D16_UNORM_S8_UINT (118) is the host's D16_UNORM.** The census of the title's journal (963 offline pipelines with
DSV format 118; 9 with the stencil test on; none with depth bias or depth bounds) and world16 (112.48 operations a
frame left out as "a depth format with no host format", the 2560 x 1440 and 1024 x 1024 depth targets not made):
- the texture is R16_TYPELESS; its depth view D16_UNORM; its data view R16_UNORM_X8_TYPELESS (119) is R16_UNORM (the
  SDK's xg lays the depth plane out as a plain 2-byte plane); a clear value in 118 is D16_UNORM. Exact: 16-bit values,
  the depth test on z rounded to 16 bits, the depth-bias unit 1/65535, comparison sampling with a 16-bit reference
  (D3D11.3 15.10, 17.11, sample_c). D32_FLOAT_S8X24 or D24S8 (other layers) differ in each of these;
- the stencil plane has no host home. Refused and counted: pipelines (offline, derived, runtime) with the stencil test
  on (verdict "the stencil test on D16_UNORM_S8_UINT"), views of plane 1 (format 120: null), transitions and texture
  barriers of plane 1 alone (left out; ranges over both planes keep plane 0), copies of plane 1, discards past plane
  0. With every reader refused, the stencil part of a clear cannot be observed and is left out; the read-only-stencil
  flag of a depth view is dropped. Log line `d3d12_xs D16_UNORM_S8_UINT:` with every counter. (Since branch
  depthcls the stencil plane has a home of its own for views, UAVs and clears: "Depth twins and the stencil home"
  below; the stencil test stays refused.)
- Test: xstest --d16s8 (a 118 texture, its views, a depth-only pipeline real and its stencil twin a stand-in, a
  triangle at z = 0.123456789 read back through a copy of plane 0 in format 119: 8091 = round(z * 65535), the clear
  value 65535 outside it; plane-1 transitions and views counted).
- Measured (`xl-scratch\claude-worldexit\run3.log`, same v52 cache and pad script as world16, 320 s, not under the
  debugger): "a depth format with no host format" 112.48 -> 0 a frame (world frames 1201-1500 of world16 against
  1501-1800 here); left out instead by the stencil refusal 24.42 a frame (7 pipelines), then 12.42; the 2 targets made;
  76 stencil parts of clears and 1,008 plane-1 barriers left out; no list left out at execution, no breakpoint, the
  title ran until xlaunch ended it at 320 s; 0 driver resets in the run.
- **Breakpoints are logged now** (src\runtime\xlrt.cpp `fatal_watch`): without a debugger, 0x80000003 / 0xC0000409 /
  0xC0000374 / 0xC0000420 log `xlrt: FATAL exception ...` with module + offset and the return addresses on the stack
  (xlaunch --debug slows pipeline loads 15-20x, so the title does not reach the world in the same time under it).
  Since 2026-12-03 an unhandled-exception filter (`fatal_unhandled`) logs any exception nobody handled the same way,
  access violations with the address read or written: the depthcls world run ended with 0xc0000005 after 41 s and
  nothing in the log, and the same run under --debug (XL_DEBUG_FAULT_SUMMARY=1, 360 s) did not end at all.
  That filter was replaced by the title's C runtime at start (the host's SetUnhandledExceptionFilter replaces, it
  does not chain; audit S4): since depthcls 4 the title's import of SetUnhandledExceptionFilter is replaced too, so
  ours stays the process's filter and hands on to whatever the title installed (the title gets back what the host
  would have returned). A stack overflow (0xC00000FD, audit S5) is handed on at once with one fixed line
  (`xlrt: FATAL stack overflow ... at 0x<rip> on thread 0x<id>`, written without formatting): the full report needs
  several KiB of stack the thread no longer has. The return addresses are two lines of 8 (`FATAL return addresses
  1-8:` / `9-16:`; one line of 1024 characters cut them off). Tested by xlrt_test 4 (children that fault after a
  CRT-style filter install; a control that bypasses the hook logs nothing; with the S5 path off both stack-overflow
  checks fail).

### Buffer UAV publication and raw alias refusals

An Xbox buffer descriptor occupies 16 bytes. Buffer UAV guest copies now
carry the source heap slot, entry, publication generation and a check tied
to that heap's incarnation in those four words. The existing per-entry
generation word also records the scalar UINT width of the installed host
view. Explicit descriptor copies publish a destination identity. Guest
copies resolve against the source publication at bind, and a stale or
recycled source cannot supply the destination's type proof. Direct d16
bindings are checked again at each submission. Bind-ring copies retain
their revision and recording lifetime.

Two archived traces of `2aab0283b6ad1e0a` showed the same DXGI format 42
as a backed R32_UINT view. In both traces the actual view was a null UAV
with a current tag. The ring trace linked it to a 24 MiB PAGED_MIRRORED
resource that failed to attach to a pinned host backing span. D16 logging
now reports the backing state and title address when DRED metadata is on.
The current bind path requires a backed view.

Raw aliases for aligned R32_UINT and structured UAVs cover the same
backing bytes and follow the same descriptor copies. The exit summary
counts first failing slots by backing, alignment, counter, extent, format,
identity, volatility, revision and capacity. Empty and unbacked views
remain refused. A biased raw view would require lowering that checks
every original access width against the original byte extent before
adding the bias. Coverage includes vector boundary accesses, atomics
and their return values, counter exclusion and ordering. A typed variant
for a four-byte view would need equivalent bounds and atomic operations
for every access in the shader. Both designs also need the same descriptor
revision and volatile-table visibility guarantees.

#### Raw UAV aliases in volatile direct tables

The host binds a single contiguous range for each root table. When a raw alias is needed, one descriptor gather
copies the bound span into the ring, using the raw view at each alias slot and the mirror at the remaining slots.
Dispatches that keep the same binding reuse that copy. Its GPU descriptors follow the existing recording and queue
fences. The CPU evidence lives until the recording is reset or released.

Every submission, including a replay, checks the revision and guest descriptor words of the volatile copies used
by recorded commands. The 64-entry revision groups provide the fast check. When one moved, the runtime checks
the individual entries in the copy. The per-entry revision pages are allocated only for heaps and ranges that
have supplied a volatile alias copy. Native buffer views and inline CBVs occupy the low 16 bytes of their guest
slot. A write to a copied descriptor invalidates the list's GPU work, and the existing submission path preserves
its synchronization values. Unknown raw UAV entries and a buffer UAV in a reflected raw SRV slot have named refusals.

`xstest --raw-outputs` case 6 checks two aliases in one volatile table under GPU-based validation. It checks API
and native rewrites after `Close`, an API rewrite with the guest words restored, a wrong view, a neighboring
descriptor rewrite, a write to a guest link outside the descriptor, and a ring lap.

Spurious refusals of the submission proof (branch aliasfix, 2026-12-04; world run e3 of branch expo: 793 lists left out,
760 of them with the copy's guest words unchanged). A cause, shown by fixture (how many of the 760 it made is for the
next world run to say, see the diagnostics below; the texture worker's republish is the other writer that leaves the
guest words alone): an inline constant buffer view (the title's 16 native bytes) is
made on the host at a bind and remembered in a direct-mapped cache of 2,048 slots (`xs_cbv_words.h`) for a heap of
1,245,184 entries; with about 8,600 puts per world frame a slot lives a fraction of a frame. Every later bind of a span
that reaches the entry (the same table set again, a neighbouring table whose declared span is longer than the title
filled, the second look `ring_table` takes after a new copy) then made the same view again from the same words:
`bind_cbv` -> `host_slot` (alias clear, ring revision) -> host view -> `fan_out` (ring revision). The proof reads the two
revisions as a rewrite. Rule `cbv_same` (`xs_device.cpp`, at `bind_cbv` and `cbv_side_clear`): the bind makes the view
it resolved in its thread's scratch entry and compares the host descriptor bytes with the entry's; when they are equal
(and the entry has no class planes, volume format or raw alias, which a constant buffer view never has) the host write,
the fan-out, the alias clear and both ring revisions are left out. The write protocol itself runs unchanged (begin from
the word read under the stripe, the title's bytes read again, end), so a title write in flight still sees its word
moved. The address map is asked at every cache miss as before: memory that moved to another host buffer, or a null view
whose buffer exists now, gives other bytes and is written with its revisions. Why it is exact: a host descriptor is its
bytes (every window and ring copy of ours is a `CopyDescriptors` of them), so a write that would store the bytes in place
changes nothing a reader of the mirror, a window or a ring copy can see; between the caller's read of the publication
word under the stripe and the bind's begin from that word no writer began (generations only grow), every writer of the
host view moves the word first, and the texture worker's republish, which does not, is shut out by the slot claim before
the compare. What still refuses, by design: a rewrite with other guest words; the same words over another host view (a
title API write and the old words stored back; a texture record's view published by the worker); the title's own API
call that makes the same view again (its revisions stay: a write of the title's is not second-guessed).
- Diagnostics: `ring_changed` takes the writer (`RingWriter`, `xs.h`); each watched entry remembers the writer of its
  last revision. Log: `... changed before submission (slot N: entry rewritten, last written by <writer>, guest words
  equal|differ)` and at exit `d3d12_xs volatile raw UAV alias refusals at submission, first changed entry last written by
  <writer>: N (A with the copy's guest words, B with other words)`; `d3d12_xs constant buffer views at binds (rule
  cbv_same): N resolved after a miss of the view cache, of them M found in place`.
- Fixture: `xstest --raw-outputs` case 6c (a closed list; another recording binds an entry 2,048 further, then the table
  again): the list runs and all 32 words are written; a view resolved again on a cache hit; another inline view stored
  and made by a bind (left out); another view made through the API with the old words stored back (left out, equal
  guest words, last writer a title call). Control in `build.cmd`: `XL_DESCRIPTOR_RULE_OFF=cbv_same` must leave the list
  of the first case out, by a bind's constant buffer view, with equal guest words.
- Cost (`xstest --descriptor-cost`, ns per bind, median of 5 x 20,000, one run per arm; rule on / rule off with
  `XL_DESCRIPTOR_RULE_OFF=cbv_same`): an inline view with other words before each bind (made anew) 532.1 / 485.5 (the
  compare and the copy from the scratch entry: +47 ns); a pair of binds whose views take each other's cache slot 619.6 /
  992.7 for the pair (199,998 of 200,000 views found in place / none); the same words on a cache hit 124.9 / 125.6.
- Open: the world run that names the writers (control run with the rule off first); the texture worker's republish
  still refuses (a real change of the host view); the direct-mapped cache still misses about as often as before (each
  miss now costs a region lookup, one view in the scratch entry and a compare under the stripe instead of a rewrite).

Audit fixes of 2026-12-03 (branch night3fix, `AUDIT-fable.md` U1/U2 and the cost item):
- U1, the writer race: a guest copy carries the publication it validated before its host copy, not the one it reads
  after. The publication is read again after the host copy and the alias copy; if it differs, the destination is
  tagged invalid (`kSyncMoved`) and its host view becomes a null UAV. API copies (CopyDescriptorsSimple and the
  ranged CopyDescriptors) snapshot the source publications before their host copy in the same way. A title's buffer
  UAV write starts its publication (`begin_buffer_uav`) before the host view. The host view and the publication's end
  are written under one of 64 entry stripes (`EntryLock`), and a bind's guest copy into that entry holds the same
  stripe. The lock order is the heap registry lock, then one stripe. Fixture: `xstest --d16-race`, where a title
  thread rewrites a source R32_FLOAT/R32_UINT while binds resolve its copy (`XL_TEST_COPY_STALL_US=20` widens the
  window). Control: `XL_DESCRIPTOR_CARRY_UNCHECKED=1`, the carry before U1.
- Cost: a side table per heap (`BufferMemo`, 256-entry pages, 16-byte aligned entries) remembers for each destination
  the four words it was resolved from, keyed by the destination's own publication. When the title stores the same
  words again, the next bind only re-tags the words (`reused`): no host copy and no ring revision. Any write to the
  destination changes its publication and so voids the memo. The `has_alias_pages()` early-out stays out: a reused
  entry keeps its alias kind from its last real copy, and a fresh destination still needs `alias_copy` for its kinds.
- U2: raw views keep Original even when they are null; a typed host view with a counter is the only counter refusal.
  R32_SINT and R32_FLOAT get raw aliases like R32_UINT: the geometry is identical and raw access ignores the format.
- Log lines: `d3d12_xs buffer UAV guest copies <outcome>: N (x per frame, at most M in one frame)` (outcomes:
  published, reused, unavailable, self, moved, copy failed); `d3d12_xs buffer UAV identities: ...`;
  `d3d12_xs descriptors the title copies itself: words of neither kind that are 16-byte copies of a 32-byte identity
  ...` (buffer SRVs); `d3d12_xs d16 program <key> dispatches: A accepted, S skipped (... per frame; reasons); L entries
  changed type before execution`.

Re-audit fixes (branch night4fix, `AUDIT-fable.md` of night4fix: S1-S4 and the NITs). **The write protocol**
(`xs_device.cpp`, at `enum WriteRule`; continued by AUDIT-fable-3 below):
- An entry's publication word changes only by compare-exchange. Every writer of the entry's host view moves it
  first: before the host view, the alias kinds (`alias_clear`) and the ring revisions. Before S1, `host_slot` cleared
  the alias kinds before the tag, `install_cbv` wrote the host view before its bump, and copies into an entry moved it
  only in their carry. `host_slot` takes a `Begin` mode for this.
- Proof-carrying writers begin with kind 2, "being written" (`kWritingTagKind`). These are the title's buffer UAVs,
  a bind's guest copy and the API copies. Under the entry's stripes the writer checks that no later writer began
  (`write_current`); if one did, it writes nothing. Then it writes the host view, stores the title's words and ends
  (`end_write`): a compare-exchange from its begin to generation + 1 with its kind. An end fails only when another
  writer began meanwhile. If that writer is a stripe writer (kind 2), the entry is left to it. Otherwise it was a
  writer without proof whose host view may lie under ours, and the entry becomes invalid (kind 3).
- Writers without proof go straight to kind 0. These are SRVs, RTVs, DSVs, samplers, texture UAVs (`tag_self`) and
  CBVs (`install_cbv`, whose cache records the begun word).
- A bind's own writes (guest copies, nulled refusals, CBVs it materializes, legacy copies) begin only from the word
  they read (`expect`). Any other writer takes precedence, and the bind counts `buffer_sync_busy` (outcome "left to a
  write of the title's in progress").
- Readers see kind 2 as no proof: d16 bits 0, raw aliases refused as Identity, and guest copies are left to the
  writer.
- Stripes: 64 cache lines (`EntryStripe`, alignas 64), keyed by (heap slot, index >> 6). Several stripes are taken
  only together, in ascending order (`EntryLocks`). Lock order: heap registry, then stripes, then TextureCopyLock.
- S2: the title's buffer UAV end takes the generation after its begin. Before, it kept the generation it found, and a
  bind that had resolved into the entry being written could find its memo's key again.
- Memo hits write nothing. The memo now also records refusals (kind 3, "refused again"). Its word 3 is mixed with
  murmur3's finalizer of the destination's publication, a bijection: the old XOR was linear.
- S3: a 32-byte identity naming an older write of the entry itself is tagged again once with a compare-exchange and
  no lock (`sync_self_retag`). Before, a copy onto itself ran at every bind.
- NITs:
  - The ranged copy looks up the snapshot by source range index.
  - The legacy path re-checks the entry under its stripe.
  - The registry lock is released before `install_cbv`.
  - The bind outcome counts use per-thread cache lines, and their per-frame maximum is taken at present
    (`descriptor_frame`).
  - The title's 16 bytes are read once (`words_now`) in `descriptor_d16_uint_bits` and `descriptor_buffer_uav_invalid`.
- The night4 world crash (title+0x4e9b4b2 at ~70 s, right after the first "older publication of the entry itself"
  refusal): two fixes.
  - Refusals keep the entry's host view. night3fix made it null (`null_buffer_uav`), so the title's GPU work through
    a view the console still had went nowhere. night3 kept it.
    - A stale or unavailable guest copy is tagged invalid in its 16 bytes and nothing else (`refuse_entry`).
    - An older publication of the entry itself is the title storing its own bytes back after it made the same view
      again. Its 16 bytes are tagged as the current publication again; the view in place is what that proves.
    - Only a UAV copy whose source moved during the copy is still nulled.
  - The layer writes only the console's bytes of a view, the same rule as for inline CBVs. A buffer SRV (16 console
    bytes) is tagged as itself in 16 bytes: the buffer UAV words with a kind-0 publication, resolved at binds like a
    buffer UAV copy but without proof. Before, it got the 32-byte identity, over the title's bytes 16..31, and its
    16-byte copies were the "half copies". An API copy from a source without words of ours also gets the 16-byte form.
  - Fixture: `xstest --desc bytes`. Controls: `XL_TEST_SELF32=1` (32-byte identities) and `XL_TEST_REFUSAL_NULL=1`
    (refusals null the view).
- AUDIT-fable-3 (F1-F5 and the four NITs; the night4/night5 world crash at title+0x4e9b4b2 is the class F1 guards):
  - F1. A bind changes the title's bytes only by compare-exchange from the bytes it read (`words_exchange`,
    `_InterlockedCompareExchange128`; entries are 32-byte aligned). A bind writes bytes 0..15 only: a guest copy, a
    refusal, a re-tag (S3), a copied identity and a CBV it makes all take the 16-byte form; no bind ever writes bytes
    16..31 (the title keeps its list node at byte 24 after an inline CBV). The 32-byte identity is written only inside
    the title's own device calls (a texture SRV/UAV, which the console writes in 32 bytes) and its API copies. When the
    exchange fails the write ends invalid (kind 3), nothing is remembered, and the next bind resolves the title's bytes.
    Counted by site ("compare-exchange lost").
  - F2. A bind that meets kind 2 or whose begin fails takes the stripe and reads again; when the words changed another
    bind is done; it yields when the title stored new words meanwhile (they are resolved at the next bind) or kind 2
    remains under the stripe (a title write before its stripe), counted. `kBindRounds` = 8.
  - F3. A writer without proof (`tag_self`, the title's `install_cbv` when the header does not store it inline) runs
    in `plain_write`: after its words and view it fences (one `mfence`-class fence) and loads its word once; when the
    word moved or its begin replaced a kind 2, it takes the stripe and writes everything again. A bind holds the
    stripe across its write, begins only from the word read under it, and reads the title's bytes again right after
    its begin (`BindCheck`): when they changed it takes the begin back. With the title's fence one of the two always
    sees the other, so the title's view is last.
  - F4. `refuse_entry` keeps the view: begin (from the word read), ring revision, words by compare-exchange, end. No
    texture slot claim, no alias clear.
  - F5. A guest copy reads its source into a per-thread CPU scratch entry (`ScratchEntry`, a 64-entry CPU heap for the
    process; more threads share one under a lock), checks the source's publication again, and only then copies the
    scratch entry into the destination. A moved source leaves the destination's view as it was (no null view).
    The `moving` fixture checks stable publication with the writer stopped and forces a source rewrite between
    the host copy and publication check with the one-shot `XsTestAfterGuestCopy` hook. Its concurrent pass checks
    the destination bytes on every round. The race outcome counts are diagnostic.
  - NITs: a buffer SRV's own 16-byte words (kind 0) read as valid (`descriptor_buffer_uav_invalid`); an 11-bit view
    fingerprint (a hash of the host descriptor) in the high bits of word 1/5 (heaps up to 2^21 entries): an older
    publication of the entry itself is tagged again only over the same view, else refused by name
    (`buffer_sync_self_other`, `sync_self_other`); acceleration-structure SRVs and null descriptions take the 16-byte
    form; `xs_alias.cpp` reads the publication before and after the alias kind.
  - The title's inline CBVs (`D3D12XboxGetWritePointer` stores in the header, `DoInline`) never reach the layer at
    write time: only `xstest --desc store` models them.
- Fixtures (`xstest --desc stripes|memo|copies|self|bytes|gap|binds|store|moving|outside`, `build.cmd`), with controls that
  must fail. `XL_DESCRIPTOR_RULE_OFF=<rule>[,<rule>]` turns one rule of the protocol off (names and descriptions at
  `kRuleNames`; it replaces `XL_DESCRIPTOR_WRITE_UNCHECKED`, which switched four rules at once). Which fixture fails
  with which rule off (13 x 9 runs, `XL_TEST_*_STALL_US` as in build.cmd):

  | Rule off | Fails |
  | --- | --- |
  | begin_expect | stripes |
  | end_cas | stripes |
  | writing_skip + begin_expect | memo (case 4), stripes |
  | bind_stripe (F2) | binds |
  | plain_redo (F3) | gap |
  | begin_words (F3) | gap (with `XL_TEST_BIND_READ_STALL_US=20`) |
  | words_cas (F1) | store |
  | scratch (F5) | moving |
  | fingerprint (NIT) | self |
  | identity_once (AUDIT-fable-4 S1) | outside |
  | write_current, writing_skip, end_generation, title_fence alone | none (see below) |

  `write_current` guards two writers that both begin outside the stripe (two title writes of one entry, or an API
  copy against a title write): no fixture has them. `writing_skip` alone is covered by `begin_expect` (a bind never
  begins over kind 2). `end_generation` (S2) matters only when a bind resolved into an entry being written, which the
  two rules above prevent; no fixture fails with it alone now. `title_fence` guards a store-load reordering window of
  a few cycles that no fixture hits. They stay as defense in depth.
  - Other controls: `XL_DESCRIPTOR_MEMO=0` (no memo; also the cost A/B), `XL_TEST_MEMO_IGNORE_OWN=1`,
    `XL_TEST_RANGE_LOOKUP_OLD=1`, `XL_DESCRIPTOR_CARRY_UNCHECKED=1`, `XL_TEST_SELF_RETAG=0`, `XL_TEST_SELF32=1`,
    `XL_TEST_REFUSAL_NULL=1`, `XL_RAW_ALIAS_U2=0` (`xstest --raw-outputs` case 10).
  - Test stalls: `XL_TEST_COPY_STALL_US`, `XL_TEST_UAV_END_STALL_US` / `XsTestWriteStall`, `XL_TEST_BIND_BEGIN_STALL_US`
    (a bind's write between its begin and its host view), `XL_TEST_BIND_READ_STALL_US` (a bind between its read under
    the stripe and its begin), `XL_TEST_PLAIN_STALL_US` (a write without proof between its begin and its words).
  - `XL_TEST_CPU_HOST_ENTRIES=<n>` (set by `xstest --desc outside` itself): a CPU-only view heap of more entries gets a
    host heap of n; its entries beyond are never written (as a visible sampler heap beyond 2048).
- Cost (`xstest --descriptor-cost`, ns, median of 5 x 20,000; night3fix, then night4fix, then night4fix with
  `XL_DESCRIPTOR_MEMO=0`):

  | Operation | night3fix | night4fix | memo off |
  | --- | --- | --- | --- |
  | Bind of an entry that is itself | 113.9 | 116.0 | 116.6 |
  | W stored again | 146.6 | 130.4 | 358.6 |
  | A refused W stored again | 395.3 | 132.3 | 192.4 |
  | An older identity of the entry itself | 159.4 | 121.4 | 136.2 |
  | CopyDescriptorsSimple, 1 entry | 208.5 | 211.7 | 218.5 |
  | CopyDescriptorsSimple, 16 entries | 330.9 | 622.2 | 623.7 |
  | Title buffer UAV write | 340.9 | 354.4 | 447.3 |
  | Title SRV write | 251.5 | 261.0 | 287.0 |

  CopyDescriptorsSimple of 16 entries rises from 20.7 to 38.9 ns per entry: each entry pays two compare-exchanges
  (begin, end).
- Log line: `d3d12_xs descriptor writes (the write protocol): ...`. It counts ends that did not stand, writes left to
  a later writer, CBVs a bind left, and self re-tags.
- World gate line (every 600 frames and at exit): `d3d12_xs descriptor world gate (...)`: `buffer_sync_busy`, CBVs and
  identities a bind left, identity copies that could not be made (`identity_failed`: no writer in the way, e.g. a
  source or destination outside the host heap; one attempt per bind, the entry keeps its view: AUDIT-fable-4 S1; it
  was 8 rounds counted as "left" before), API descriptor copies (calls and entries per frame, most in one frame), compare-exchanges
  lost by site, writes without proof made again under the stripe, guest copies whose source moved (view kept). The
  first three must stay 0.
- AUDIT-fable-4 (`xl-scratch\claude\night4fix\AUDIT-fable-4.md`, verdict MERGE) done: S1 (above), N4 (an older
  publication of the entry itself that a bind made current while this one waited for the stripe is left alone, not
  counted), N6 (XL_FRAME_DUMP masks word 5 with `tag_entry_mask`, so it finds identity sources with the fingerprint).
  Open (follow-ups, by name in the audit):
  - N1: the plain write's redo runs the whole device call under the stripe (cbv_view's pinned-region wait up to 3 s,
    resource_realize); if the world run shows redos (`g_plain_redone`), find the view outside, write under the stripe.
  - N2: binds that read 32 bytes exchange bytes 0..15 only; a title copy of another identity with the same XOR check
    stored in the window is overwritten by the tag (needs race and collision); fix: compare bytes 16..31 after the
    exchange, exchange back and end kind 3.
  - N3: the end precedes fan_out; a title write without proof between them is not redone (needs a preemption inside the
    host call); fix: fan_out before end_write.
  - N5: plain_fingerprint's 32-byte form is two exchanges; a bind between them counts a "16-byte copy of a 32-byte
    identity" (`sync_half_copies`, a gate counter); no wrong view.
  - N7: scratch cells are never given back; past 63 threads that ever resolved a guest copy all share cell 63.
  - Cost: per-entry API copy cost is ~2x the pre-protocol cost (two locked ops per entry). In order, to measure with
    the GPU idle once the world gate line shows API entries per frame: (1) writes that keep the host view
    (sync_retag, refuse_entry) without a begin; (2) carry_view_tags stores all words first, ends all entries in a
    second pass; (3) the fingerprint from the source's words when they name the source currently.

### Scalar d16 stores through UINT views

A compute program that stores 16-bit data whose channel type its code does not show (`Binding::d16_uint_view`)
stores the register's low half through `RWBuffer<uint>`. That is exact when the view the GPU reads at execution is a
typed R16_UINT UAV: the console's `buffer_store_format_d16_*` writes the 16-bit encoding as it is, and a one-channel
format takes the first channel only. Until translator 55 the module required the title's root signature to promise
static UAV descriptors for the table. None of the title's 105 root signatures does (every range is
DESCRIPTORS_VOLATILE), so all 33 pipelines were stand-ins: 47.7 dispatches per world frame
(`codex\hang4\world14`, "scalar d16 store needs one fixed entry in a static UAV table").

Translator 59 also accepts R32_UINT, which represents the unsigned low half exactly. The R8_UINT path
requires a block-local proof that every first channel stored through the binding fits in eight bits. It
recognizes the compiler's packed constants and its 64-bit zero idiom. A new block or an intervening EXEC
expansion ends the proof. This covers the four observed R8_UINT programs, whose stores write 0, 64 or 255.
An arbitrary low half remains refused for R8_UINT because the console's out-of-range conversion is unverified.

The pipeline records up to eight table entries that require a compatible scalar UINT buffer UAV. Each dispatch checks the
binding and the descriptor identity tag. A copied table must still match the revision captured at bind time. A direct
table's entry can change before submission, so each recording saves up to 16 distinct direct entries and checks their
write generations on every execution. A compatible replacement still dispatches. If an entry changes to an
incompatible type, the runtime refuses that list's submission. Dispatches that would exceed the recording limit are
refused during recording. The title's block FIFO protects descriptors after submission until the work's fence completes.
Software-wave d16 pipelines stay refused until measured with title-sized dispatches. The translator 48 world cache
contains 31 lane and two software-wave programs with conditional d16 stores.
Measured ones are admitted by name (`kTimedD16` in xs_gfxpipe.cpp: program key AND the content key of the measured
DXIL, so a changed text is refused again with a log line naming it; `XL_D16_TIMED=0` refuses them all). Branch
lightprod: the light-cluster grid builder `2c950b8a8e4cd6c8` (paired form, Dispatch(8, 4, 32), one thread per cell of
the 32x16x64 grid; writes 0x17656d0000, 0x1765690000 and the R16F volume 0x1765730000): 0.0025 ms per dispatch with
synthetic inputs, 0.036 ms with every cell on the heavy path (xstime, RTX 5080, `xl-scratch\claude-lightprod\xstime`);
in the world (`claude-lightprod\w1\world.csv`, 217 timed dispatches, timestamps around the dispatch on the busy queue)
median 1.71 ms, p99 1.82 ms, max 2.21 ms: under the 5 ms gate. 1,740 dispatches in 300 s, 0 skipped, 0 resets; the
R16F volume, empty (0 % nonzero) before, is 98.8 % nonzero in all 176 snapshots (-1 for cells without geometry, 0
for the ~1.2 % of cells appended for the sibling below).
Its sibling `5f539db377be8391` (ExecuteIndirect over the cells it appends; the only writer of the R32_UINT grid
0x17656b0000) is a ray-tracing walk program (four `image_bvh64_intersect_ray` sites, an LDS short stack; its two
acceleration-structure SRVs are null views in the world frame): it belongs to the host ray-tracing port (`XL_RT`).

The log reports dispatch refusals, submit-time rewrites and incompatible replacements. With DRED markers enabled,
it also counts dispatches by pipeline key, observed DXGI format, view kind and proof outcome. Each successful
dispatch contributes one row for its first required entry. A refused dispatch reports the entry that failed its proof
when that entry was available.

In the 200-second translator 55 run with the prewarmed cache, every conditional d16
dispatch that reached this check bound a typed buffer UAV with a different format.
Twenty-two programs produced 87,971 R32_UINT refusals, including 81,610 for
`2aab0283b6ad1e0a`. Four programs produced 855 R8_UINT refusals. No dispatch proved
an R16_UINT view in this run.

`xstest --d16` uses the SDK's four-component d16 store in a table with volatile ranges. It checks the exact low
halves through R16_UINT, R16_FLOAT refusal at recording, a compatible R16_UINT replacement before submission,
and refusal of an R16_FLOAT replacement before submission. Both R16_FLOAT cases must leave the destination untouched.
The wider view writes full zero-extended dwords through a copied descriptor. The byte view admits the bounded
store, refuses the arbitrary low half at recording and refuses a volatile rewrite to R8_UINT for that shader.
The mutation fixture selects the source's high half and independently changes the bounded byte constant.

### UAV writes to D16 shadow maps

The lane program `bf31c295b86db955` binds an R16_UNORM array UAV on each of two 1,024×1,024×3
shadow maps and one 512×512×3 shadow map. The title later binds D16_UNORM DSVs over the same
storage. The host depth flag excludes UAVs, so the current layer creates null UAVs for these views.
Each lane writes the four gathered depth texels. The output slice is offset by a constant-buffer value, which
must be checked with the UAV view range before treating a dispatch as a full overwrite.

A same-family R16_TYPELESS UAV twin can preserve the depth encoding through full subresource
copies. A debug-layer probe with the title's R16_UNORM UAV format round-tripped all 3,145,728
texels from a 6 MiB twin with zero mismatches and zero validation errors. The float shader
stored every 16-bit UNORM code and left alternate texels alone. Omitting the return copy changed
1,572,840 texels. With barriers, median transfers took 6.56 µs from depth to UAV and 5.54 µs back.

The twin is still a design. Keep authority by mip and array slice, apply existing queue
dependencies when it changes, and copy only on a use that needs the other representation.
A proven full overwrite can skip seeding the affected slices. Enabling the title path needs
verified barrier order, view ranges and lifetime through submission, plus residency measurements.
It also needs a float-channel UAV lowering guarded by the bound R16_UNORM view. The current
translation declares an integer UAV for the gather results, whose bits are moved to the store.
(Built since: "Depth twins and the stencil home" below.)

## Depth twins and the stencil home (branch depthcls, 2026-12-02)

**What the title does** (dark3 `windows2` dump, `xl-scratch\codex\dark3`): its 2560 x 1440 G-buffer depth is a
D16_UNORM_S8_UINT texture with DSV and UAV (flags 0x80300006). Program `8b18777c200e3c7c` binds an R16_UNORM UAV (56) on
its depth plane and an R8_UINT UAV (62) on its stencil plane, `4994fa37c525c599` an R16_UNORM UAV on the depth plane;
the class pass then draws rectangles at `class * asfloat(0x37800080)` with the depth test EQUAL; later passes read the
planes through 119 and 120 views. Its barriers on that texture are enhanced ones on direct lists: -1 -> UAV with
DISCARD, UAV -> DSW, DSW -> SR, SR -> UAV, UAV -> DSW, plane 1 SR -> DSW (stencil written by draws), ... The shadow
maps (two 1024 x 1024 x 3, one 512 x 512 x 3, flags 0x80300006) take R16_UNORM array UAVs from `bf31c295b86db955`.
Before this branch every one of these UAVs and every 120 view was a null view (a host depth resource takes no UAV).

**Design (xs_twin.cpp, xs.h "Twins of depth resources").**
- A *depth twin*: a colour texture of the depth plane's typeless family (R16_TYPELESS for D16S8 and D16; R32_TYPELESS
  for D32), same size, mips and slices, ALLOW_UNORDERED_ACCESS, placed in a GPU block (vram), created in
  DIRECT_QUEUE_COMMON and never leaving it (UAV, SRV and copies without layout changes; only hazard barriers). Made at
  the first UAV view of the depth plane or the first barrier into a UAV layout; UAV views of the depth plane are views
  of it (same format, mips and slices; plane slice 0).
- *Authority follows the title's layouts, per subresource*: while the title has a subresource in a UAV layout the twin
  holds it, otherwise the host depth. A barrier into a UAV layout copies the subresources it names depth -> twin, a
  barrier out of one twin -> depth: on the recording list, at the title's barrier, as whole-subresource
  CopyTextureRegion between same-family textures (bit for bit; Sol's proof in `review/dark2-sol` 7b103f3 for the shadow
  slices; xstest --depth-twin A/D here for every 16-bit code). The host depth goes DSW -> COPY_SOURCE -> DSW (in) or
  DSW -> COPY_DEST -> the title's after-layout (out), the twin COMMON-layout hazard barriers around the copy. A side the
  title discards (DISCARD flag, UNDEFINED before; UNDEFINED after) copies nothing; UAV -> UAV orders the twin's UAV
  accesses. Zero cost for every resource that never gets a UAV view or UAV layout (one flag test, `twin_kind`).
- A *stencil home* for D16_UNORM_S8_UINT: an R8_TYPELESS texture (UAV + RT) that IS the stencil plane (the host has no
  D16 with stencil). R8 UAVs and plane-1 UAVs are views of it; a 120 view is an R8_UINT view of it whose component
  mapping is composed so that G reads the stencil, R and B read 0 and A 1 (as the host's X24_TYPELESS_G8_UINT); every
  texture barrier naming plane 1 orders it (ALL -> ALL); the stencil part of a clear of a 118 depth view clears it
  (DIRECT_QUEUE_COMMON -> RENDER_TARGET, ClearRenderTargetView R8_UINT over the view's mip and slices and rects, back).
  The DSV entry's resource and range are kept beside the stencil-less marks (xs_resource.cpp, carried by descriptor
  copies, forgotten with the heap or the resource).
- *Only on direct lists* (DIRECT_QUEUE_COMMON is the direct queue's; the host's depth layouts too): a UAV-layout barrier
  of a twinned depth on a compute list is left as before and counted (`not_direct`); legacy UAV transitions of a
  twinned depth are counted (`legacy`), not copied (the title uses enhanced barriers for these).
- Lifetime: the twins end with the title's resource (`resource_destroy` -> `twin_gone`), released behind the GPU
  through `host_object_gone` like the resource's own host object. A twin that cannot be made is logged once, its views
  stay null (`make_failed`). `XL_DEPTH_TWIN=0`: no twins (the module before); `XL_DEPTH_TWIN_COPY=0`: twins without
  copies (controls only).

**Stencil writes of depth-stencil draws stay refused (exactness).** The title has 9 pipelines with the stencil test on
DSV format 118 (the census), and its plane-1 barriers (SR -> DSW) show draws writing stencil. On the host a draw can
only write stencil through a depth-stencil view with a stencil plane: D24_UNORM_S8_UINT or D32_FLOAT_S8X24_UINT. Both
change the depth test: D24 quantises z to 24 bits (the EQUAL class test and every LESS test against 16-bit values
differ; Mandy-MacOS' `depth24.h` measures that the tie rounding even differs between vendors), D32 compares unquantised
z. A companion D24S8 driven only for stencil would be exact only for draws with the depth test off, and a stencil
test that depends on the depth result (depth-fail ops) would need the D16 result per sample. Emulating the stencil
test in the pixel stage (read the home, discard, write through a UAV) breaks early-Z, ordering between overlapping
primitives (needs rasteriser-ordered views) and the stencil ops on depth failure. None of these is exact for every
pipeline, so the 9 pipelines keep the verdict "the stencil test on D16_UNORM_S8_UINT" and their draws stay left out.
What this leaves: stencil bits written by those draws (likely the "inside" bit 0x08 the lighting reads) are missing;
bits written by the UAV of `8b18777c` and by clears are now there.

**Compared with other layers** (ideas only; both GPL-3.0, no code taken):
- El1xr (`xl-scratch\claude-el1xr\IMAGE-MEMORY.md` item 1): also a colour twin of the depth plane; theirs is a D24
  depth (a pass through SV_Depth and a proof per value), authority per whole texture and every bound DSV counted as a
  write, the stencil copied through a buffer. Ours keeps D16 bit-exact, so twin and depth copy into each other, and
  follows the title's own UAV layout changes per subresource.
- Mandy-MacOS `d3d12_vulkan` (`src\depth24.h`, `d3d12_xs_placed_depth.h`, `shims\d3d12_xs_device.cpp`): maps D16S8 to
  D24_UNORM_S8_UINT on NVIDIA (stored as D32 where D24 is missing) and measures D24 quantisation ties per vendor; its
  depth/UAV provider (Vulkan image aliasing) refuses D16S8 with UAV, so that layer has no UAV form for this texture at
  all. Ours: D16 exact, colour twins for the UAV forms, a separate stencil home.

**Test: xstest --depth-twin** (xstest_twin.cpp, the host's debug layer on): A. a 118 texture written through an R16_UINT
UAV with all 65,536 codes, out of the UAV layout: the depth copy reads back every code, and 65,536 one-texel quads at
`i * asfloat(0x37800080)` with EQUAL light each texel by its own code (one code higher lights none): the GPU's
float -> D16 conversion is exact for every class depth; B. the 1024-class fixture through an R16_UNORM UAV after a
DISCARD into the UAV layout, 1024 full-target EQUAL rectangles in rising and falling order: every texel by its own class
alone; C. the stencil clear and R8_UINT UAV writes read through a 120 view (G stencil, R/B 0, A 1; all 256 values);
D. slice 1 of a 3-slice D16 array through a UAV (Sol's shadow case): slices 0 and 2 and slice 1's unwritten texels keep
their clear, one copy each way; E. counters, 0 host messages; F. two placed 118 records of the same shape over the same
title memory: UAV writes through one, barriers on the other, the other's depth reads back every write. Controls
(build.cmd): XL_DEPTH_TWIN=0, XL_DEPTH_TWIN_COPY=0 and XL_DEPTH_TWIN_SHARE=0 must fail. xstest --d16s8 now counts a stencil-home clear or view where it counted a refusal.

**Aliases share a twin** (2026-12-03): the world run made 313 twins (278 MiB) for depth records of which the tile
arena counts most as aliasing another (the title places several records over one memory, e.g. 2048 x 2048 x 1,
1024 x 1024 x 3 and 768 x 768 x 6 at the same address, and further records of the same shape again). Records with the
same title address, size, slices, mips and format now share one twin (counted per record, released with the last):
a UAV written through one record and a barrier on another act on one memory, as on the console. Different shapes over
the same memory keep twins of their own; the title discards between them (DISCARD/UNDEFINED -> no copy).
World run of 2026-12-03 (`xl-scratch\claude-depthcls\branch3`, 200 s): 0 records shared a twin, still 313 twins
(278 MiB), so the title's aliases of those records differ in address or shape; what makes 313 twins out of 16 depth
records with UAV flags in the log is open (next: log the twin key at make).

**Depth twins: memory and the audit fixes (depthcls 4, 2026-12-03; audit `xl-scratch\claude-depthcls\AUDIT-fable.md`).**
- *Memory at the first barrier into a UAV layout (S6.2), opt-in `XL_DEPTH_TWIN_LAZY=1`.* Measured in the world run
  (`branch4`, with it on): 311 of 313 twins got their memory at the make anyway (the title's depth records start in a
  layout with unordered access; 292 MiB of twins and homes alive against 278 MiB in branch3: the 64 KiB tile
  rounding), only 11 twins ever entered a UAV layout through a barrier, and one barrier out of a UAV layout met a
  twin without memory (the 2560 x 1440 D16S8 G-buffer depth: its way in was a barrier on a record not yet realised,
  which the barrier path leaves out as `barriers_unbacked`, so the twin made afterwards missed it). No VRAM saved and
  one frame's class writes lost: the default stays a placed twin with memory at the make (as before, without the
  discard). With the switch on, a depth twin is a RESERVED texture (64 KiB tiles,
  DIRECT_QUEUE_COMMON) made at its first UAV view or barrier without memory; the title's first barrier into a UAV
  layout places its tiles in a GPU block and maps them (one UpdateTileMappings, the whole resource as one run, on the
  target-init queue that every title queue waits for before its next submission), then copies depth -> twin as before.
  A record that starts in a layout with unordered access gets the memory at the make. Views of a twin without memory
  are valid (reads 0) and no barrier of the title can use one before its way in. Fallback when the host refuses the
  reserved texture: the placed texture as before (counted `placed`). Placed depth twins (UAV-only) get no discard
  initialisation any more (nothing to initialise; the stencil home, a render target for its clears, keeps it).
  xstest --depth-twin sets `XL_DEPTH_TWIN_LAZY=1` unless given; build.cmd's control `=0` fails check G. Counter:
  depth twins *ever entered* a UAV layout. What would save the memory is S6.1 below (twins over the arena's tiles).
- *Copies (S6.3).* A range of every mip and slice is one CopyResource each way (`whole-resource`; `XL_DEPTH_TWIN_WHOLE=0`
  goes one subresource at a time, control); a barrier out of a UAV layout that carries DISCARD copies nothing, the host
  depth's barrier then discards from UNDEFINED (the host allows DISCARD only there). `twin_copies` takes the texel size
  from the registry (no GetDesc per copy). World run `branch4` (210 s): 2663 copies to the twins and 3992 back
  (1972 of them whole-resource), 290 discards without a copy; frames 2100-2400 per frame 6.6 to twin, 7.3 to depth,
  31.5 MiB (branch3, other translator and timing: 2.4 / 2.6 / 12.3 MiB over frames 2400-2583). The run's captures
  were black from 120 s on (lit at 60-100 s), unlike main's integ5 run at the same point: not explained yet (lazy
  twins were on in that run; the default is placed again).
- *Left as before, now counted and named (S1, S2).* Unordered access the twins cannot follow (a barrier into or out of
  DIRECT_QUEUE_COMMON / COMPUTE_QUEUE_COMMON, or an access-only barrier naming UNORDERED_ACCESS outside the UAV layouts)
  is counted `uav_unseen` and the first 8 are logged with the layouts by name (`d3d12_xs twin: TODO ...`); a
  COMPUTE_QUEUE_UNORDERED_ACCESS layout on a direct list is no longer taken for a UAV layout of that list: counted with
  the non-direct barriers, left as before.
- *Twins and the tile arena (S3, minimal).* A new twin for a depth target that shares tiles with another target
  (`home::target_is_aliased`) while no other record has its key is counted `aliased targets without a shared twin` and
  the first 8 are logged with the key (address, shape, format).
- *Registry (NIT).* Twins are made and bound outside the registry lock (one maker lock serialises the host calls,
  which can wait up to 2 s for a target-init list) and published under it; barriers on twinned records take the
  registry lock shared only. Also: a UAV without a description of a twinned depth is described (the resource's
  format's UAV form, mip 0, every slice) and becomes a view of the twin; a depth view with ArraySize -1 keeps the
  slice count there is (host view, stencil-clear range, its barriers).
- *Format 19.* The README's title description above comes from the dark3 dump (G-buffer depth D16_UNORM_S8_UINT,
  118). The world runs of this branch show the 2560 x 1440 G-buffer depth with UAV flags as format 19
  (R32G8X24_TYPELESS, the D32_FLOAT_S8X24_UINT family). Until branch depthfix it got no twin (`no depth twin ...
  format 19 ... 0x80070057`, two records): the host was never asked; `depth_family` had no case for the two-plane
  format and make() logged its own initial E_INVALIDARG as if the host had refused. Since depthfix (2026-12-03): the
  depth twin is R32_TYPELESS over plane 0, its copies go one plane-0 subresource at a time (CopyTextureRegion of the
  depth plane against the colour twin: no debug-layer message; CopyResource would need equal planes), an R32_FLOAT
  (or R32_FLOAT_X8X24_TYPELESS) UAV of plane 0 is a view of it (xstest --depth-twin check O, control XL_DEPTH_TWIN=0).
  The stencil plane gets no twin: an R8 / plane-1 UAV of a D32S8 depth stays a null view, now by name (`d3d12_xs twin:
  a UAV of depth ... becomes a null view: the stencil plane of a D32_FLOAT_S8X24_UINT depth (no stencil twin yet)`);
  a refused make now names its reason, and a host refusal says the twin format. A UAV format outside the twin's
  family (R16 / R32) is refused by name too (it was given to the host as an invalid view before). The home: formats
  with stencil cannot be reserved (tiled) resources (D3D11.3 spec, Tiled Resources), so such targets get memory of
  their own without asking the host (log line names the reason; the old `no reserved texture ... format 19` is gone).
- *D32S8 twins are opt-in: `XL_DEPTH_TWIN_D32S8=1` (2026-12-03, after world run f1).* The first world run with the
  two format-19 G-buffer depths as live twins (f1, `xl-scratch\claude-depthfix\HANG-f1.md`) ended in a TDR ~120 s in
  compute program 6884525cdce7926c (paired model, compute queue; 11 ms two frames before against 0.5-1.6 ms). That
  program binds no twin (its one texture is a bindless SRV, its one UAV a raw buffer) and has no loop whose trip count
  depends on depth (all are scalar counts from title records); the twin's influence, if any, is indirect. Until a run
  attributes it, the default is the module before depthfix: no D32S8 twin, their UAVs are null views, and make() says
  so by the switch's name (`... XL_DEPTH_TWIN_D32S8 is not 1 ...`); `=1` turns the twins on. xstest --depth-twin sets
  it to 1 when unset (check O); control `=0` fails check O. twin_log prints the D32S8 twins apart (made, bytes at
  the make, plane-0 copies each way and their bytes).
- *DRED twin marks (`XL_D3D_DRED=1` only).* A descriptor write that makes a view of a depth twin (UAV) or a stencil
  home (UAV or stencil SRV) records it in the DRED view mirror (`dred::View::twin` = title depth format | twin host
  format << 16; `d3d12_xs DRED view of a TWIN` beside a printed binding). Each journal op (draw or dispatch) asks its
  reflected table bindings (all of them, also past the per-op sample cap) and keeps the first twin view and the count;
  the device-loss journal prints `#n binds k view(s) of depth twins; the first: UAV, root parameter p slot s, title
  depth format f, twin host format g`, and at recording the first 32 programs that bind one are said once
  (`d3d12_xs DRED twin bound: ...`). Not covered: root views (buffers only, never twins) and the resource heap's
  bindless entries (not sampled). Without DRED nothing of this runs (one store on a twinned UAV's path). Fixture: the
  XL_D3D_DRED=1 run of xstest --depth-twin (check O counts one marked view); its control (D32S8 twins off) fails it.
- *Twins are made before a view's begin (depthfix; AUDIT-merge-fable S1/N1/N2/N3).* uav_write / srv_write first
  realise the resource and make the twin the view needs (`uav_twins_first`, `srv_twins_first`), before host_slot's
  begin and outside every entry stripe; the body after the begin, in the first pass and in plain_write's redo under
  the stripe, only looks up (`twin_find`, the registry's shared lock); no twin there gives the first pass's null view
  by name. Lock order: stripe -> twin g_lock (shared, lookup only); g_make_lock and D3D12 creation never under a
  stripe: make() counts an ask under one (`twin_under_stripe`, log `BUG`) and answers from the registry only. A redo
  counts nothing again (twin view counters, d16s8 stencil views, null views). Fixture: xstest --depth-twin redo (a
  title thread writes a D16S8 twin UAV while binds resolve a guest copy into the same entry; redone >= 1, one twin,
  one count per view, every code read back through the entry); control XL_TEST_TWIN_MAKE_IN_BODY=1 fails by
  `under_stripe` and by the double count.

**Design note S6.1: twins over the tile arena (not done).** What would make twins cost what the console's depth memory
costs: a twin as a reserved texture whose 64 KiB tiles come from the tile arena (xs_home.cpp Part 2) in a key space
of its own, keyed by the depth's HOME: twin host tile i <-> key (kTwinKey | arena tile id of the depth's host tile i)
when the depth is a target over the arena and both have the same tile count (same bits per texel: R16/D16, R32/D32),
private tiles otherwise. Two records over the same physical memory then share twin tiles exactly where their depths
share depth tiles, whatever their shapes (this also answers S3: the twin key today is the title address + shape,
the arena's is the physical page, so 309 aliased targets found no shared twin), and the twins' VRAM is at most that
of the depth targets that ever enter a UAV layout. Different shapes over one memory would then alias in the twin as
they do in the depth; the title discards between them, so nothing it keeps is lost. Why it is not in this branch: the
arena's `target_realize` is built around a title record (its address, xg's console size, the pool/paged
classification, a Target slot in `place.block = kArena`, a discard on the mapping queue with a CPU wait, release by
`gone_run` three presents later); twins need keys derived from another target's tiles (absent when that depth has
memory of its own), mapping from a recording thread at the first UAV barrier (the target-init queue does that now),
and the depth tile -> twin tile link kept while either lives (reference counts on both). That is a second client of
the arena's tile table and its release path, to be designed with its owner, not a few lines here. The reserved-twin
step of this branch (memory per twin, bound at first entry) is the part that does not need it.

**Counters**: log line `d3d12_xs depth twins:` at every counter dump and at exit: twins and homes alive (MiB of
memory), twins ever entered a UAV layout, placed twins, UAV views on twins and homes, stencil views backed (and still
null), copies each way (MiB; whole-resource), discards, UAV and stencil syncs, stencil clears, left as before
(non-direct or compute-queue layouts, legacy, unordered access outside the UAV layouts, out of a UAV layout without
memory), not made; a second line `d3d12_xs depth twins, frames a-b:` per frame over the window since the last line,
records that share an alias's twin and aliased targets without a shared twin.

## Not written (the log names each when it is called)
Title memory behind buffers and textures (placed buffers, raw views, constant buffer views at title addresses:
`xl_mem_query` exists now, the zero-copy path over the title's pools is next; then memory-value writes can be host
`WriteBufferImmediate` into those buffers instead of CPU writes at completion), page mappings (`xl_mem_alias`),
`CopyMemoryToMemoryX`, `FillMemory*X`, state and shaders of offline graphics pipelines (translator first), the
state groups of derived host pipelines, quads and fans (rectangles are done), console-only command signature kinds and formats (116-120, 189-191: their views are
null views now), descriptor planes that are the console GPU's metadata, bundles, `CreateHeap`/reserved resources, a
second present plane and scaling, `SuspendX`, deferred release of objects in flight, DMA lists, ray
tracing.

### Memory values: design and what it costs (xs_sync.cpp)
A fence's value lives in 8 bytes of ours once the title asks for its address, and every signal of it is mirrored
there when the host completes it (the title reads it with the CPU). A list's writes are recorded (40 bytes each, in
pooled chunks) and done by the CPU when the list has completed: one host signal of the queue's progress fence per
submission with writes, one `SetEventOnCompletion`, one wake of the completion thread, which writes everything due
at once; writes to a fence's address become host signals of that fence. Why not `WriteBufferImmediate`: the game's
addresses are title memory no host buffer covers yet, and the title reads them with the CPU only. Waits on a
fence's address are host queue waits; waits on title memory are checked at submission and otherwise become a
per-queue gate fence the completion thread opens when the memory satisfies them (every 1 ms while closed; only then
since branch gatefix, "Gates that do not open"). A wait after work of its own list that waits for that list's own
write is dropped; any other is moved before the list (counted: the game's one wait per frame is). Writes a list records
before any host work and before one of its unsatisfied waits are done before that wait, in the list's order (branch
gates: the compute/direct hand-off of this title deadlocked otherwise). The title's
`SetEventOnCompletion` goes through the completion thread once any write was recorded, so that a title woken by a
fence sees the writes of the lists before it. In the game: 3 writes, 4 timestamps, 1 wait per frame, all waits
satisfied at submission, 0 gates; counters `d3d12_xs memory values` in the log.

### On-screen statistics (`XL_OVERLAY`, branch overlay, 2026-11-30)
Four lines, white 5x7 upper-case text on a 62 % black box at the top left (scale 1 at 540 lines, 2 at 1080, 4 at 2160):
`FPS n  FT avg P99 p99 [GPU ms] MS` (frames presented in the last second, present-to-present times, the p99 over that second;
GPU = sum of the list durations completed per present, only with `XL_D3D_GPU_TIMING=1`), `VRAM process usage/OS budget GB
RAM process private commit WS working set`, `COMMIT system commit/limit  CPU process % (per core average of all cores) SYS system %`,
and `VRAM LIVE x / CACHE y / OTHER z GB`. Memory figures use binary units.
Cost design: per frame one QPC stamp, one `GetAsyncKeyState(F9)`, a 256-byte copy into a mapped constant slot and the
recording of one draw inside the present's own list (barriers COPY_DEST -> RENDER_TARGET -> COPY_DEST, viewport and scissor =
the box); statistics and text twice a second. Resources (root signature, pipeline, RTV heap, constant slots, query heap)
are made with the swap chain and released with it. With the overlay drawn, `XL_CAPTURE` captures the back buffer (the box is
in the picture); without it, the title's texture as before. The cost is logged as `d3d12_xs overlay cost:` every 600 frames.

Measured (2026-11-30, game run 60 s at 3840 x 2160, 30 fps start screen, RTX 5080, `XL_OVERLAY=1`): recording per frame 48 us on
average (the twice-a-second statistics included: 266 us each, max 1.25 ms; the draw itself about 30 us), GPU pass 8 us. Manual check (no
automated present test: `xstest` presents but does not read the back buffer): `XL_OVERLAY=1 XL_CAPTURE=<folder> run\xlaunch.exe --seconds 60`, open the PNG.

### Debug view: the G-buffer instead of the final picture (`XL_DEBUG_VIEW`, branch gview, 2026-12-06)
A DIAGNOSTIC view, not a translation change and not the title's picture: while the lighting chain is broken (the final
frame is colour blobs), `XL_DEBUG_VIEW=albedo` shows the live G-buffer albedo target scaled to the back buffer, so that
the world can be walked through and recognised. `rt1` / `rt2` show the other targets of the same pass (raw values, alpha
ignored). F8 toggles between the view and the title's picture (only with the switch set; F9 stays the overlay's key).
With `XL_OVERLAY=1` a fifth overlay line says `DEBUG VIEW: G-BUFFER ALBEDO (NOT THE FINAL PICTURE)` while it shows.
Code: `xs_gview.cpp` / `.h` / `.hlsl` (one full-screen triangle, root signature in the blob, bilinear clamp, stretched).
- Unset (default): `xsg::init` returns before it touches a table; no wrapper, no object, no command; present tests one
  bool (`xsg::g_on`) before each call; the overlay keeps its 48 x 4 box (the banner row exists only while the view shows).
- The pass, live: `CreateRenderTargetView` / `CopyDescriptorsSimple` (RTV) remember each RTV entry's resource, host view
  format, mip, slice (entry key = heap shadow + index, as the frame dump). A pass starts at `OMSetRenderTargets` (the same
  colour set again does not split it) and ends at another set, `Close`, or a title barrier touching rt0 / the shown
  target; its draws are the list's draw counter's delta (issued draws only; nothing per draw is wrapped). Qualifying:
  >= 3 colour targets, rt0 an 8-bit RGBA/BGRA UNORM/SRGB view, >= 1280 x 720. Per frame the draws are summed per rt0
  identity (title address, view format, size); at present the identity with most draws is chosen; the last two frames'
  choices are copied (a double-buffered G-buffer would alternate). This title: rt0 at a fixed address, 2560 x 1440,
  `R8G8B8A8_UNORM_SRGB`, 6 colour targets + depth, the pass spread over ~12 lists per frame.
- The copy (title's host list, no CPU wait, no readback; placed aliasing makes a read at present wrong): before the
  title's own barrier that moves the shown target out of render target (legacy `StateBefore` / enhanced `LayoutBefore`
  = render target), on whatever direct list it comes; every such exit is copied (the last executed one holds the whole
  pass), at most 32 per frame; this title: exactly 4.0 per frame (v4). A frame without such a barrier makes the next
  frame copy at every chosen pass end instead (v2, before this rule: 12.5 copies of 14 MiB per frame). Copy: barrier
  render target -> copy source, `CopyTextureRegion` into the layer's texture (the format's typeless group, same size,
  resting in COPY_DEST), back; in the barrier interface of the title's own barrier on it.
- Present: after the title's picture is copied into the back buffer, one triangle samples the copy into it (sRGB views
  sampled as UNORM, so the stored values reach the plain back buffer unchanged); the capture (`XL_CAPTURE`) then takes
  the back buffer. A frame in which no copy was recorded keeps the title's picture (counted).
- Counters, in the `XL_D3D_STATS` report (`d3d12_xs debug view (...)`): frames, view shown, frames without a copied pass,
  view off (F8), the chosen pass's draws (now and per frame), qualifying pass ends, copies (of them at the exit barrier),
  skips (target not a render target, list not copyable, format), RTVs not known, copy textures made.

Measured (2026-12-06, world runs 240 s, still pad, warm cache of translator 160, non-exclusive, `XL_OVERLAY=1`; logs and
frames in `xl-scratch\gview\v2..v4`): the pass is found from the first world frame on (2560 x 1440 rt0, chosen pass
~1,500 issued draws per frame in the world); in the world every frame shows the view (v4: every frame after the first world
report, which had 266 of 300 while the pass appeared); 0 state/list/format skips, 0 unknown RTVs, one
copy texture (14 MiB). Frame time with the view equals the plain run (v2/v4 p50 141-151 ms against claude-integ w1
140-142 ms, both ~7 fps; the 4 copies of 14 MiB and one 4K triangle are far below the noise). What it shows: textures,
posters, signs, faces and walls of the room are recognisable; large black areas (left-out or broken draws) and stretched
"fans" (bad vertex input, claude-integ REPORT) remain: those are in the G-buffer itself, not in the view.
One v1 run ended in a title access violation during loading (game+0x164a298, before any G-buffer pass existed; v2-v4
did not: v2 with the same build, v3 and v4 with later ones); not seen in other recent logs, not explained.

### Process VRAM target

The upload worker samples residency every 250 ms in short shared-lock slices. Live texture placement bytes cover
live slots, untracked copies and textures used within eight presents, with a one-second time fallback when presents
stop. Cache bytes cover complete, trim-eligible textures. The census breaks out tile heaps, separately placed
targets, the WC pool in VRAM, GPU heap holes, texture holds and the residual outside the owner. Descriptor capacity
is the shader-visible host heap count times its stride. Driver-managed PSO residency is part of the residual.

The default target uses occupied owner bytes plus process usage outside the owner, less eligible cache, with 384 MiB
of headroom. `XL_VRAM_TARGET_MB` sets a fixed target in MiB, and zero disables proactive trimming. Both targets
reserve 512 MiB below the DXGI budget. Explicit hard-cap probes leave proactive trimming off by default.

The worker rechecks cold candidates in oldest-use order and selects up to 256 textures or 64 MiB per frame
window. An oversized single texture gets its own window. The existing retirement fence protects placements that
the GPU could still use. The title's original tiled pages remain authoritative and restoration reuses the S6 upload
and descriptor publication path. An unpublished first image whose upload found an unmapped page gives its placement
back immediately while its pending slots remain registered. The hard-budget valve still runs independently.

`xstest --vram-target` exercises live slots above the target, physical block release, re-reading changed RAM bytes,
and a partial mapping that completes while the same view remains registered. The zero-target control exercises
the pressure-only path.

On the RTX 5080, the 1 MiB target harness passed 18 checks. Eight demotions freed a 32 MiB heap, four
surviving slots stayed exact, and one restore reflected a change to the original RAM. The pressure-only control
failed six checks. In the title, at frame 1,200, process VRAM was 7,475 MiB with 4,440 MiB streamed. The prior
S6 run used 12,458 MiB at frame 1,200 with 4,485 MiB streamed. The new run ended during world loading at
7,994 MiB, 2,690 MiB of which were live streamed textures and 183 MiB were eligible cache. Device removal at
frame 1,239 left neither a DRED page fault nor a breadcrumb. The run caused zero nvlddmkm 153 events.

The worker demoted 14,314 placements (2,409 MiB) in 69 passes. It also returned 9,788 unpublished placements
(12,020 MiB cumulatively, including retries) and restored 18 images (1.1 MiB). Restore request to publication
max was 1.35 s. Present p99/max were 116.25/143.18 ms through frame 1,200 and 115.65/115.66 ms over the last
39 frames. The sampled loading art rendered with no obvious texture defects. See `xl-scratch\codex\vramtarget\REPORT.md`.

### Texture record table reclamation and live-following commit (branch records)

Why the 131,072-entry `Texture` record table (`src\d3d12_xs\xs_texture.cpp`) filled to 131,071 records after ~100 s while
only ~16k host textures were live:
1. **Per-call key churn (`key_of`, `texture_view`, `placed_key`)**: `key_of` hashed all 56 raw bytes of
   `D3D12_RESOURCE_DESC`, including 8 bytes of uninitialised compiler padding (`[4..7]` and `[52..55]`), non-layout
   fields (`Alignment`, `SampleDesc.Quality`, non-layout `Flags`), and raw `resource->Format` instead of its format
   family (`typeless_of`). `xs_xg.cpp` also hashed raw padding into `g_layouts`.
2. **Hash tombstones (`find`, `record_free`)**: `record_free` wrote `~0u` tombstones into `g_hash` (`2 * kMax`) with no
   probe bound in `find`; after `2 * kMax` distinct churned keys, `g_hash` held zero `0` slots.
3. **Retained demotions (`demote_texture`, `gc_slice`)**: `demote_texture` dropped `t.h` and left the record in `g_tex`,
   and `gc_slice` pinned up to `kMax / 4` (`32,768`) demoted records for restore telemetry; `drop_host` also cleared
   `PageNode`s so `PAGES_WRITTEN` / `CPU_DIRTY` never freed demoted records in `mark_written`.
4. **Unmapped, waiting and failed records (`journal_entry`, `mark_written`, `worker`)**: `XL_MEM_UNMAPPED` /
   `XL_MEM_RELEASED` called `drop_host` without `record_free` and ignored `t.h == nullptr` records completely;
   `kWaiting` / `kFailed` records sat behind stale descriptors in the 1.24M ring or stayed orphaned after `mark_written`;
   `first_placement` leaked `t.h` and the record when `fill` returned `kFailedFill` / `kTooLarge`.
5. **Unnoded and remapped `supersede`, `kClsCpu` orphans, and `remember_slot_bind` starvation**: `supersede` walked only
   physical `PageNode` chains (`B.head != 0`) and ignored `XL_MEM_MAPPED` / `XL_MEM_ALIASED` remaps and unnoded pool
   records; `kClsCpu` placed textures in persistent pools were skipped by `gc_slice`, `idle_texture` and
   `reclaim_textures`; `remember_slot_bind` scanned `bound[0 .. index >> 12]` even for null views, hitting `bound[0]`
   every frame and resetting `last_view`.
6. **Peak-pinned commit (`take_index`, `xs_grow.h`)**: LIFO `g_free` never decommitted `g_tex` pages (`44 MiB` at peak).

Fix (`xs_texture.cpp`, `xs_grow.h`, `xs_xg.cpp`): canonicalised `clean_desc` + family-typed `canonical_key` with full
collision check; backward-shift deletion in `g_hash` (zero tombstones); lock-free `g_claimed_slots` ring from
`texture_slots_claim` drained under `g_lock` to reap overwritten slots and host-less records immediately; immediate
`record_free` on `demote_texture` (with a 64 KiB 4-way `g_demoted_sets` key cache preserving `texture_restored` and
`g_restore_ms`), `valve`, `XL_MEM_UNMAPPED` / `XL_MEM_RELEASED`, and unshown worker/journal paths; address-index + remap
`supersede`; `gc_slice` reclamation of orphaned unshown `kClsCpu` records; worker `3/4` watermark trim (draining claimed
slots and reaping dead host-less records before demoting cold unshown VRAM textures) plus `g_lock`-safe
host-less eviction in `evict_record_locked`; and lowest-free bitmap allocation (`g_live_bits`) with per-64-KiB-chunk
commit/decommit (`chunk_commit_at` / `chunk_decommit_at`, 2-chunk hysteresis) so committed bytes track the live count
(interior and trailing chunks). Harness: `run\xstest.exe --records`, bounded `XL_TEXTURE_RECORDS_MAX=2048`, and control
`XL_TEXTURE_RECORDS_OLD=1` (must fail). See `xl-scratch\gemini\records\REPORT.md`.

## Integer volume store fixtures

`xstest --volume-packing` reads back every channel for four integer formats
through static, volatile and ring tables. The full-width reference preserves the
32-bit VGPR word. The R8_UINT reference clamps it to 255, as specified for typed
integer conversion in the Direct3D functional specification (§3.2.3.13 and
§22.4.9) and measured on PC GFX10.3 (Radeon 1002:13c0). The Scarlett conversion
still needs a console measurement. The local GDK view documentation specifies the format and null-view
contract. The test also covers API and guest descriptor copies, a title null R32_UINT
volume (served since vol32), a layer null volume (refused),
unqualified R16_UINT, R8_SINT, RGBA8_UNORM and FP16 volumes, and rewrites
before submission. The negative suite flips each full-width channel's high bit
and wraps R8_UINT input at 256, checking the resulting mismatch counts.

The refusal log names the program, root, slot and DXGI format. An admitted
format in a refusal identifies a missing backing or Texture3D view proof (a buffer, 1D
or 2D-array view; a layer null view shows as format 252 since vol32). The format
snapshots cost one CPU byte per descriptor in the heap and ring, rounded to
whole 64-bit words. The store uses the existing DXIL and GPU bindings.

## Exact texture and d16 descriptor proofs

Chain2 (2026-12-05) adds two uses of the d16 publication bits:
- The title's own null typed buffer UAVs (CreateUnorderedAccessView with pResource null, no stride, flags or counter)
  carry the bits of their UINT format (R8 8, R16 / R16G16B16A16 16, R32 32). The console makes a null descriptor
  (reads 0, writes discarded) and the host's null typed view discards stores too, so a d16 store through it goes nowhere
  on both sides. This unblocked the light-counter clears 17d052f416146e19 and b232ff818848470a (23 dispatches per
  frame), whose second d16 entry holds such a view on the paths that never store to it. Exit log line "d16 proofs of the
  title's own null typed buffer UAVs"; control XL_D16_TITLE_NULL=0 (xstest --d16 case 8).
- Typed buffer atomics (translator 123, `D16UintR32`, src\shader\README.md "Typed buffer atomics") need exactly 32
  bits: an R32_UINT buffer UAV (`List::D16Check::need` 2; 0 is 16 bits, 1 is 8). Checked at dispatch and at
  submission like a d16 store, in any model (xstest --d16 case 9).

A backed R16G16B16A16_UINT buffer UAV uses the same d16 identity protocol as
R16_UINT. The native instruction gives zero to omitted channels and the host
store supplies all four. A list with more than 16 distinct volatile bindings
takes a 7,168-byte pooled block that supports 256 checks. Each submission
checks the descriptor publication again. The d16 fixture writes 32 distinct
views, compares 8,192 channels after a compatible rewrite and refuses an
incompatible replay. Its live overflow count returns to zero at list release.

The fixed image bindings use the existing per-view format byte and bind-ring
copy. Reserved values identify backed R32_UINT Texture2D SRVs and UAVs and
a backed R32G32_UINT Texture2D UAV with host typed-load and 64-bit atomic
support. A direct binding requires the current complete 32-byte identity.
Every submission checks it again. The immutable bind-ring copy carries its
own view evidence. Direct exact texture proofs use a 3,072-byte pooled
block only on lists that need them.

`xstest --packed-atomic`, `--mixed-view` and `--computed-view` use the real
offline pipeline, root signature, descriptor heap, command list and queue
paths. Each checks seven cases against CPU bit patterns. The cases cover
the original binding, wrong format and dimension, equivalent and incompatible
post-recording API rewrites, a stale 32-byte guest copy and an immutable ring
copy. The arithmetic and word-order controls must change the readback.

### Raw-window directory: publication without a wait (branch site4, 2026-12-04; `xs_raw_window.cpp`)
**What it replaced.** The directory (title address -> physical buffer, offset) was published into ONE table per host
heap, rewritten in place at the submission after every mapping change. In-flight lists read that table, so every
publication first waited on the CPU, inside the title's `ExecuteCommandLists` (holding `raw_window::lock`, and the
queue's `submit_lock` when the batch had recorded values), for every queue's last reader: 5 s, then `TerminateProcess`
(exit 0xd). Two world runs died there (a queue parked behind a Wait of ours); healthy runs paid 26-71 ms per frame in
it (CPU wait "creation-time work", site 4: 0.31-1.02 per frame).

**Now.** The tail of every shader-visible view heap (4,099 entries, as before) is `kHeaders` (128) table HEADERS of
three descriptors (fast pool UAV, directory SRV, fast bounds CBV) followed by 3,715 HOME SLOTS (raw UAVs of the physical
buffers) that all headers share:
- A recording takes a header at its first use of the window (`set_global_window`: the lowest free one of the heap it
  has bound) and binds its table there. The header is written at submission (`begin` -> `seal`) with the directory as
  it is then. It returns to the heap when the recording ends (the list's Reset or release, its allocator's Reset or
  end) AND every execution that read it has completed.
- A header's table runs on over the later headers into the home slots, so header i reads home slot s as its entry
  s + 3 * (127 - i). The rows a header shows carry that shift: one copy of the directory per (revision, header index),
  made at the first submission that needs it, in a pooled upload buffer (reused by size; 8 kept free; copies of the
  current revision no header shows are kept up to 32 MiB for the next recording that takes their index). The translator
  and the root signature are unchanged (the home array is unbounded; rows index it).
- A home slot keeps its buffer for as long as any directory names it. When its buffer leaves the directory (a remap,
  `forget`, a chunk view no row uses) the slot is free for another buffer only after every batch submitted so far has
  completed. A heap gets the slots assigned since it was last brought up to date at the next submission that uses it.
- Chunk views the directory opened itself are closed behind the same readers. A view that still waits for its readers
  is taken back when the directory names its chunk again (`small_chunk`): never two host heaps over one chunk.
  Measured in the fixture below before that rule: with 32 views of three chunks still open behind a held queue, the
  host's `OpenExistingHeapFromAddress` for one more view of one of them did not return (the cause inside the host is
  not known; the layer no longer does it). Isolated on the host alone (`test\heap_view_probe.cpp`, 2026-12-05, gpurun
  --exclusive, 0 resets): k + 1 views of ONE 2 MiB page-file section and of k + 1 distinct sections, with an idle queue
  and with a queue held by a GPU Wait that has copies out of every view in flight, k = 2..64: no call hung (64 views in
  78-110 ms). So neither "several heaps over one section" nor "a held queue reading them" alone is the cause; what else
  the fixture had (xmem's sections and hooks, the layer's own heaps and queues) is not separated yet. Since then the
  census thread's watch names a submission stuck inside the directory instead of a silent freeze.
- Readers are (fence, value) pairs: `Queue::raw_fence`, a fence per queue for this alone, signalled after each batch
  with a list that reads the directory. "Completed" is polled (`GetCompletedValue`), at binds, submissions, `forget`
  and once per present (`raw_window::poll`); nothing waits. After 120 presents without a header in use (or when
  everything is asked to go: the end, `XsMemSettle`) the buffers, chunk views and tables go (the rows stay for the next
  bind unless a chunk view went); not at once, so that a title that is idle between two frames does not pay for new
  buffers every frame.

**Invariants.**
1. *Who can read what.* An execution reads exactly: its recording's header in the heap it bound, the directory copy
   that header showed when the batch was submitted, and the home slots that copy's rows name.
2. *A header is written only when no execution in flight reads it*: when taken (free: its earlier readers completed),
   or at a later submission of the same recording after its earlier executions completed. Otherwise see "waits".
3. *A directory copy is written once, before any header shows it*, and returns to the pool only when no header shows
   it (a header stops showing it only under 2).
4. *A home slot's descriptor in a heap is written only when no execution in flight can read that entry*: a slot is
   assigned only when free; it became free only after every batch submitted up to the moment its former buffer left
   the directory had completed, and no batch submitted later reads it (later batches read later revisions, which do
   not name it; 5 is the one exception and is covered there).
5. *A list cut at a wait* (`xs_cut.cpp`: several host lists, given to the queue one by one within one title
   submission) reads ONE directory, that of its first part. Between its first and last part the slots and chunk views
   that leave the directory are pinned (not freed), and at the last part they also get that part's reader point.
6. *A physical buffer the directory does not own* (pool, pinned pool, page home) outlives its readers by its owner's
   doing: `forget(buffer)` takes it out of every later directory and retires its slots; the owner then drains the
   queues or releases behind a point of every queue taken AFTER `forget` (`xs_mem.cpp`, `xs_paged.cpp`, `xs_home.cpp`),
   which lies behind every batch that could name the buffer. `forget` therefore no longer waits either.
`raw_window::lock` is held from `begin` (rebuild, seal) to `submitted` (after the host's `ExecuteCommandLists` and
the `raw_fence` signal behind it), so "the batches submitted so far" and "the current revision" are one consistent
cut: no rebuild, bind or release can fall between a header's writing and its batch's place among the readers.

**Bounds.** Headers: 128 in use over all heaps (held by a live recording, or still read). When none is free, the
recording's use of the window is left out by name ("global address window: no free table header", counted,
`header_full`; a recording thread never waits for the GPU). Directory buffers: at most one per header in use, plus the
32 MiB cache and 8 pooled. Home slots: 3,715 named or still read; chunk views likewise. The log line `d3d12_xs global
window, publication without a wait` prints the peaks.

**Waits that remain** (`CpuWaitSite W_RAW`, "raw directory"; counted and named in that log line; 1 s slices, each
with a stall report, the process ends only after `XL_RAW_WAIT_LIMIT_S`, default 60): (a) the title executes the same
closed recording AGAIN (a second `ExecuteCommandLists`, not a part of a cut list) after a directory change while its
earlier execution is still in flight: the one header its host list names cannot show two directories; (b) no free home
slot. Neither is reached by a GPU that is merely slow.

**Neither wait holds a lock** (site4 fix round, 2026-12-05, audit S1). Before, both waited inside `begin` with
`raw_window::lock` held (and on the locked submit path also the queue's `submit_lock`): every raw submission on ANY
queue, every bind, every `forget` stood still behind it, so a queue parked at a gate another thread opens only after
its own raw submission froze both for 60 s and ended the process. Now `settle` (under the lock) collects, rebuilds and
finds what the batch would wait for; it copies those points, lets the lock go, waits, takes the lock again and looks
again from the start (the directory may have moved; nothing is assumed across the gap). A rebuild that finds no free
home slot stops (its rows go to `next_rows`, the current revision stays whole, `stale` makes the next call build them
again) instead of waiting inside `slot_take`; `seal` never waits. `sync_execute` calls `raw_window::prepare` before it
takes the submit lock, so on the locked path (lists with recorded values) the wait holds no lock either; only a change
falling between `prepare` and `begin` makes `begin` wait with that one queue's submit lock held (counted:
`waits_queue_locked`; it holds that queue's points and submissions, not the directory). Further fixes of that round:
`execute_host` fills its two 64-entry arrays only with parts that have a host list (S2: a chunk may hold any number of
empty parts between 64 host lists); a rebuild whose rows, fast pool, slot serial and leaves come out unchanged keeps the
revision (S4, `kept_revisions`: a dirty range that maps as before costs no copy and makes no replay wait); `poll` lets
go of passed readers' queue fences (S5, `reader_fences`); chunk views open or behind readers are capped at 4,096
(named failure, peak in the log line); the census thread's **watch** (`raw_window::watch`, S3) reports a submission
that has been inside the directory (`begin` to `submitted`, `prepare`; not its lock-free waits) for
`XL_STALL_REPORT_S` with the step it is at, and ends the process at `XL_RAW_WAIT_LIMIT_S`: a host call that does not
return under the lock (the `OpenExistingHeapFromAddress` hang above) is named instead of silent.

`XL_RAW_TRACE=1` logs every step of a submission's directory work (lock, collect, rebuild, each range refreshed,
chunk views opened and closed, slots that leave and are named, the batch's reader value): for a stall inside it.

**The diagnostic** (`stall_report`, `xs_queue.cpp`). Every host `Wait` put on a title queue is noted in a ring of 16
per queue (`host_wait_note`: kind gate / recorded fence wait / upload / ticket / title / tile-mapping / target init,
fence, value, the queue's progress value at issue). When a CPU wait of ours runs out (`cpu_wait_fence`, any site), and
at a failure of the directory, each queue with work outstanding is printed by serial: progress fence completed /
signalled, directory readers completed / asked, gate, and the first noted Wait behind its completed point whose fence
has not reached its value, with that fence's value now (`PARKED at a host Wait for ...`), or that no such Wait
exists (it is executing lists). One line gives the upload and ticket fences' asked / completed values, the tickets
forced from the CPU and the forces refused. Since nothing in the submit path waits for the GPU any more, a queue parked
for good no longer ends the process at a wait of ours; the census thread therefore looks about once a second
(`queues_stall_check`) and prints the same report for a queue with work outstanding whose fences have not moved for
`XL_STALL_REPORT_S` seconds (default 10; the first 4 of a run).

**The unlocked submit path** (`sync_execute`, a batch without recorded values): `execute_host` took a value of the
queue's progress fence (`++q->progress_value`, a plain integer) and signalled it without `submit_lock`, racing
`queues_point` / `queues_drain` / frame points on other threads: lost updates, and two threads signalling their
values in the wrong order, after which the fence's completed value went DOWN (a waiter for the higher value saw it
unreached until the queue's next signal). Now that pair (the bind ring's and the timing's point) runs under
`submit_lock`; the directory's readers have `raw_fence` (values under `raw_window::lock`); with `XL_D3D_DRED` the
whole call holds the lock (the mesh marker's fields). The lock is taken after the host's `ExecuteCommandLists`
returned, so the signal is behind the batch, and no other lock is held (no order with `raw_window::lock`).

**Tests.** `xmem_vram_test --global-window-flight` (build.cmd; head of `global_flight_test`): 36 directories published
per pass behind two queues the test holds with a GPU Wait (20 lists in flight, slowest `ExecuteCommandLists` 2-5 ms),
on a private heap per allocator and in one title heap;
every list reads the directory of its own submission; no `ExecuteCommandLists` waits; headers, slots and chunk views
go behind their readers and everything returns to zero; a timed-out drain names the title's Wait as the blocker.
200 lists cut at a wait read one directory in both parts while another thread remaps a page they read. Controls
`XL_RAW_TEST_EARLY=1` / `=2` / `=4` / `=8` (a header and its copy, a home slot reused under their readers; a later part
of a cut list on the directory as it is then, its slots not pinned) fail by lists that read another directory.
`xmem_vram_test --global-window-waits` (site4 fix round): a replay waits behind a held queue while queue B's raw
submission goes through (0.6 ms) and the release comes 1 s later from the thread that submitted to B (the deadlock
shape of S1); a dirty range that maps as before keeps the revision (S4); 100 recordings behind a held queue and 40 more:
13 binds refused by name in 29 ms, no wait, binds work after the release; 140 lists (70 empty between 70 readers) in one
call (S2); 248 presents without a recording take tables, buffers, chunk views and fence references to zero and a new
bind activates the directory again; the watch reports a submission held inside the directory (`XL_RAW_TEST_STALL_MS`).
`--global-window-waits-limit`: a replay wait that is never released ends the process by name at
`XL_RAW_WAIT_LIMIT_S=3` (exit 13). Control `XL_RAW_TEST_EARLY=16` (the wait holds the lock, as before) with
`XL_RAW_WAIT_LIMIT_S=3`: B's bind stands behind the lock, the process ends by the named failure.
World run after the fix round (xl-scratch\claude-site4\fix\w1, 300 s, cache world115, GPU timing on): normal end,
0 driver resets; raw-directory waits 0 (grow112 at main: 923 reader waits, 0.25 CPU waits/frame of 13 ms), binds
refused 0, peak headers 7 of 128, 13 directory buffers made, 0 stuck reports; gameplay 120-300 s interval p50 103.5 ms,
list GPU p50 126 ms (grow112: 101.0 / 121): GPU-bound, the CPU wait removed does not show in the frame time there. `xmem_vram_test --global-window` (the directory's cases on one queue) is now run by
build.cmd too.

**Re-audit items (2026-12-05, after Fable's re-check of the fix round: MERGE, no must-fix).**
- *S1, S4's equality test:* "no home slot given or retired" is now measured from the end of the last COMPLETED build
  (`whole_serial` / `whole_leaves`), not from the start of the call. A build that stopped for a home slot may already
  have given slots; with a reused buffer pointer and the starved mapping gone during the wait, the old test could keep
  a revision whose headers' fast-pool descriptor named the destroyed buffer. Not reachable from the fixture (it needs the
  host to hand back a destroyed buffer's pointer); the S4 case of `--global-window-waits` still keeps its revision.
- *S3, the watch arms its exit first:* at the report (limit + 2 s, only while the same submission is inside) and at
  the limit (3 s, always) a thread of its own ends the process by name before `stall_report` / `host_device_check`
  run, so diagnostics that wait for the hung call cannot hold the watchdog. Test `--global-window-watch-limit`
  (`XL_RAW_TEST_WATCH_HANG=1`: the diagnostics never return): exit 13 by "the watch's armed exit" in 5.5 s; control
  `XL_RAW_TEST_EARLY=32` (no armed exit) does not end by name.
- *S2, the queue-locked wait:* after taking the submit lock and before the batch's first host list, `sync_execute`
  asks `raw_window::ready` whether `begin` would wait; if so it lets the submit lock go, waits in `prepare` without it
  and asks again (at most 8 rounds; counter `raw_ready_refusals`). Test `--global-window-waits-locked` (GPU timing on:
  the locked path; `XsTestRawAfterPrepare` remaps a page right after the replay's `prepare`): a frame point taken
  meanwhile returns in 0.05 ms, queue-locked waits 0, the replay reads the new page; control `XL_RAW_TEST_EARLY=64`
  (no ready check) stands still under the submit lock and ends by the named failure at `XL_RAW_WAIT_LIMIT_S=3`.

**GPU cost (2026-12-05, xl-scratch\claude-site4\gpu).** A first A/B (3 site4 runs, 2 of main) showed site4 ~5 % more
list GPU time. The branch adds no GPU work: lists per frame (~204), signals per batch (one per raw batch, as before on
the progress fence), directory format and location (upload heap, as on main) and the root bindings are the same; the
directory copies are CPU writes (~2,000 copies of ~0.6 MB per 300 s). Per position in the frame, the queue-0 passes of
fixed work are equal between the arms (sum 68.5 vs 69.2 ms); the difference was in content-dependent passes (a series
of shadow-like passes varies 9-19 ms between runs of either arm, by their number of draws), and per-program median times
are equal within ±7 % noise in both directions. Two more runs per arm: site4 95.1 / 95.4 ms frame p50 (p90 104 / 104),
main 107.3 / 116.3 (p90 180 / 193: its raw-directory CPU waits, 19-25 ms per frame). Over all ten runs: site4 frame p50
102.7 ms mean, main 105.1.

Pending fixed offline pixel D16 UINT gate from d6aef30/f2db362 (picture127-pending-all.bundle): whole fixed table slot, exact native identity publication and submission-time recheck, no new automatic wave form. Old-base SDK cooked 4096/4096 exact, wrong FLOAT view and incompatible post-record rewrite refused, compatible rewrite exact. Actual slot238 is R8_UINT with 163840 elements; 27 newly compiled draws still blocked by independent typed view classes (slot246 R32G32_FLOAT UAV / slot50 SRV). New-base runtime qualification follows; retain all existing typed checks.
### Compaction: equal-fill islands and dry-source epochs (2026-12-06)

The strict fuller-only predicate can strand several equally occupied blocks:
a failed traced --blocks run held 296 MiB for 219.63 MiB; Tier2 alone had 13
blocks/138 MiB of placed bytes, six each 31.25% full, with only 4 MiB holes in
the strictly fuller partially occupied peer. The aggregate candidate test
therefore selected none. Allow equal fractions in one deterministic direction
(destination index lower), in BOTH candidate selection and place_texture.
For each move sum(used^2 / capacity) increases strictly, even at an equal
fraction, so a move cannot cycle back. No new heap or buffer copy policy.
Offline replay of the actual failed allocator trace (immediate releases in
replay) reaches 248 MiB in 36 moves/3 steps, below the unmodified 1.15 KPI.

Dry source attempts: after a complete eligible scan, ALL E_OUTOFMEMORY
placements and no topology change, skip that source until actual placement
or release changes the allocator epoch; it remains eligible as a destination.
Busy/pinned/partial scans or host resource-creation failures cannot set the
mark. No dynamic allocation: 32 KiB static epoch stamps, one increment under
existing allocator lock, 2 KiB additional fixed move scratch. No-copy steps
restore prior ready values under both texture locks; only a concurrent drop
that captured the future reservation requires a real empty fence retirement.
Publish the fence only on successful signal; never promise an unsignalled
lifetime. Counters for skips, restored reservations and empty retirements.

14/14 CPU epoch/tie checks. Deterministic XL_VRAM_TEST_EQUAL_FILL=1 xstest
--blocks: four sequentially filled 16 MiB blocks, then exactly 8 MiB live
in each. Same harness and exclusive paired GPU run: frozen old policy
64/32 MiB, 0 moves, fails unchanged consolidation check at 10,000 ms;
new policy 32/32 MiB, 24 moves, reaches target in 2,172 ms. All 32 survivors
and 8 copied descriptors bit-exact, ledger0, NVIDIA resets0 both. Randomized
--blocks paired same binary: old 248/219.6=1.129, new232/219.6=1.056;
old/new elapsed5.69/5.88s, compaction12.6/13.3ms (493/512 moves,81/82MiB).
Both 19/19 checks, 1288 survivors and 64 copies exact, audit/reset0. This is
measured memory robustness, not a claim of faster frame times; timing varies
with placement scheduling. The new tie fix is independent of shader emission.

Ported onto main c98c13f: quick shader/D3D build passed all module
controls (809.2 s gpurun, zero resets); independent focused reruns pass
SDK-cooked offline D16 4096/4096, wrong FLOAT at record refuses,
compatible rewrite exact 4096/4096, incompatible post-record rewrite
leaves both targets untouched. Equal-fill fixture again reduces 64/32
MiB to 32/32 MiB with 24 moves in 2156 ms, 32 survivors + 8 descriptor
copies bit-exact, 11/11 checks, audit and resets zero.

Actual 300 s world on the private c98 port: final 2208 MiB texture
blocks / 1955 MiB placed (11.5% holes), 6888 moves / 1274 MiB total
344.0 ms, 300 no-room, 261 reserved-ready restores, 37 unchanged
no-fit skips, zero empty retirements/pinned skips; XMem audit zero.
These counters demonstrate both new code paths on the title, not a
controlled frame-time improvement. D16 offline proof works, but 27
actual newly translated D16 draws still have other typed mismatches.
The observed CBV-index word for a614c is 8706 in all 16 recording CPU
and command-position GPU readbacks. XMem class PAGED_SHARED, kind
CPU_R/W|GPU_R/W|MAPPABLE|LOW_4G|GRAPHICS, range changes57. Keep
refused: a sampled value from mutable mapped storage does not prove
runtime descriptor identity for future binds. No frame scan or
implicit shadow introduced.

## Gates that do not open (branch gatefix, 2026-12-06; `xs_sync.cpp`, `xs_sync_diag.h`)

Design: Fable review `xl-scratch\gatefix\FABLE-REVIEW.md` (sections 3, 5, 6). Until this branch a gate (a host Wait on a
queue's `gate` fence for a value in title memory) was opened unsatisfied 500 ms (`XL_GATE_TIMEOUT_MS`) after the
gate's SUBMISSION. That was never sound: the consumer then reads unwritten or half-written data (exact-or-refused broken
silently; garbage counts can drive unbounded shader loops), the title sees false "done" values, and the timer ran from
the submission, so one expiry opened every older gate of a queue in one round and gates of queues that had not even
reached them were pre-opened (c8: the direct queue was 9 points short of its own earlier write when its gate was
declared late). A queue parked at a fence Wait executes nothing: the host's 2 s GPU timeout does not apply.

Invariants now:
- **I1** a gate is signalled only when its comparison holds. There is no other path (the legacy control below aside).
- **I2** per-queue FIFO (unchanged): a gate is looked at only when every earlier gate of its queue is open.
- **I3** (unchanged) every write a list records before a wait has its point issued before that wait's gate (early
  writes, tail waits, cuts); a violation is counted by name (`writes after work before a wait`, refused cuts).
- **I4** every gate carries `reach`: one extra Signal of the queue's progress fence immediately before the gate's Wait
  (under the submit lock: no other value lies between). Parked = the progress fence has reached `reach` (then every
  earlier host Wait of the queue has passed too: the fence completes in queue order). About 4 more signals per frame.
- **I5** a stall clock, not a submission clock: it starts when the gate is first seen parked and starts again whenever
  any fence of its producer closure moves (the progress fences of the queues with a matching pending write, followed
  through the gates those queues are parked at; mirrored title fences) or a new matching write is pushed. A gate that is
  not parked gets no decision at any age; a gate behind another of its queue inherits no age.
- **I6** no submitter blocks on a parked queue while holding its submit lock (findings below).

At a stall of `XL_GATE_STALL_MS` (default 3000) the wait-for graph is classified (`sync_diag::classify`): nodes are the
oldest closed gate of each queue; a gate depends on each producer of a matching pending write: due (its point reached),
executing (outstanding work, not at a Wait we know), parked at its own gate (a node: every not-yet-due write of it lies
behind that gate), or unknown (parked at a host Wait on a fence we cannot follow: a title fence, uploads, tickets, tile
mappings, target init; a fence mirror; the queue could not be looked at).
- **SLOW** some path reaches a running producer: keep waiting (said again every 5 s; a hung program is TDR's and DRED's).
- **STARVED** else, some path reaches nothing known (no matching write at all: only the title's CPU could write it; or an
  unknown fence): said every 5 s and kept waiting; it never ends the process by default (Fable audit M1: a writer
  outside what we see is normal, the async queues stand parked ~58 % of the time before the direct batch is submitted,
  and a pause of the title's submitting thread (debugger, PC sleep, a long load) is not a hang). Only an explicit
  `XL_GATE_STARVED_MS` arms an end once the stall reaches it (exit code 0x800705B4).
- **CYCLE** else (every path stays among parked gates): the process ends with the named reason (`ENDING THE PROCESS:
  gate CYCLE ...`, exit code 0x8007046B, ERROR_POSSIBLE_DEADLOCK) once a second classification at least 1 s later, with
  the producers looked at afresh, finds the same (audit S2), through `host_fatal` (the counters, debug messages and probe
  report as at a lost device; a 5 s watchdog ends the process if those reports hang, audit S5), after the items' lock
  is released.
- The closed-world assumption (audit S2, N7): a CYCLE is proven only against the writes pending in the layer. A title
  that would break the cycle with a write it has not submitted yet (its CPU, or a list still to come) is taken for
  stuck after 3 + 1 s of nothing moving. A real cycle is classified only once the title stops submitting anything the
  gates depend on; the per-gate clock restarts on every move of the producers, on a new matching write, and on a move of
  any queue that writes the gate's address with a value that does not match yet (audit S3).
- At the device's release (`sync_stop`) a gate still closed is retired without a signal and counted
  (`retired unsatisfied at the device's release`, `gates_abandoned`); nothing is classified on a released device (S1).

Diagnostics, per classification (the first 64 in full, then counted; an end always), written after the lock: time;
the gate (address, value now, comparison, gate fence, reach vs the queue's progress); its age since submission, parked
and stalled; pending writes to the address and how many may satisfy it; late gates of the queue in that round (legacy);
whether any fence it depends on moved in the last 100 ms; CPU waits of ours in progress by site and threads spinning on
full completion items (I6); compiles queued and running; uploads and tickets; per producer (up to 4): its earliest
matching write's point vs its fence and that write's own age, its dependency, its oldest closed gate with reach, where
it stands (`queue_where`: parked at a host Wait of which kind, fence, value, how long ago; or no unsatisfied Wait), and
with `XL_D3D_DRED=1` the DRED part in flight on it with its first four program keys (`dred_part_in_flight`). Counters:
`d3d12_xs gates: parked ...; stalls classified: SLOW, STARVED, CYCLE ...; processes ended for a gate ...`. Per queue in
the submission report: **parked at gates ms per frame** (time from first seen parked to open, added at the open).

Times: `XL_GATE_STALL_MS` and `XL_GATE_STARVED_MS` are clamped to 100 ms .. 1 h. The fences' history keeps 64 fences
per round; past that a fence counts as moving (no stall proven from it; said once). A producer whose noted host Waits
wrapped (more than 16 since its completed point) is unknown, never part of a CYCLE (audit N5). After an end was proven
(also with `XL_D3D_LOST_CONTINUE=1`) nothing more is classified (N4).

`XL_GATE_LEGACY_OPEN=1` is the negative control: exactly the old rule (open unsatisfied `XL_GATE_TIMEOUT_MS` after
submission), now with the classification of each late gate in the log (`opened UNSATISFIED by XL_GATE_LEGACY_OPEN`).
Codex Sol's `XL_GATE_STRICT` (picture127 round 5, 5430621) is gone: it refused on the submission timer (review points 1,
2) and ended with `TerminateProcess` under the items' lock (point 3).

Ported from Sol's 5430621 (this project's own code), with the review's fixes: the DRED journal's identity per HOST
PART of a title recording (`sync_diag::Part`, `range`, `matches`: a breadcrumb node of the first part of a cut list is
found; marker count and operation order must match that part), the per-part submission snapshot (progress and gate,
completed and issued), marker contexts with program keys and part number, `XL_D3D_DRED_PARTS=1` (now capped at 4096
parts). Sol's per-late-gate DRED lines under the lock are replaced by the classification diagnostics above.

Tests. CPU (`run\sync_diag_test.exe`, every build): DRED part identity; an unparked gate of any age holds (the c8 case);
a parked gate with a moving producer holds for a simulated minute; the clock starts at park, not at submission; SLOW is
re-said every 5 s and never ends; STARVED ends at 10 s; CYCLE at its first classification; 2- and 3-queue cycles and a
self-cycle are CYCLE; a cycle with a running or due way out is SLOW; an unknown fence in the chain, a gate nobody writes,
more producers than kept are never CYCLE; a second gate of a queue inherits no age; a backward clock gives no age; the
legacy rule; `parked_at`; after the audit: STARVED unarmed never ends (an hour), armed ends at its bound; a first
CYCLE does not end, a second 1 s later does, a way out or a move between them forgets it; the fences' history
(`sync_diag::History`: new / unchanged / moved, reset, past 64 fences) and the closure walk (`closure_latest`).
`--unsafe` (the submission timer, unknowns taken as cycles) must fail (29 of 74 fail).
GPU (`xstest --sync`): `slow_producer` (40 one-thread LCG dispatches of ~50 ms, one per submission, before the write;
the consumer copies the final word: exact, 0 late) and `ahead` (the consumer three frames ahead of a ~300 ms-per-frame
producer: three exact words, 0 late, no stall classified); control `XL_GATE_LEGACY_OPEN=1` must fail both (build.cmd);
the existing `handoff_mid` control `XL_SYNC_SPLIT=0` is the `cycle` case: it must end with `gate CYCLE` in its log and
never open a gate unsatisfied (build.cmd; before: "gates opened late 2"). The `XL_SYNC_IN_ORDER=0` and `XL_SYNC_TAIL=0`
controls end the same way. With `XL_GATE_STALL_MS=100` (build.cmd, audit S4): `slow_producer` (10 steps of ~150 ms) is
classified SLOW and exact; `cpu_written` (the title's CPU writes the value 1.5 s later) and `title_fence` (the producer
queue first waits for a title fence the CPU signals 1.5 s later) are STARVED, said, not ended, and open exactly when the
value is there. Control: `XL_GATE_STARVED_MS=500` must end `cpu_written` by name (`ENDING THE PROCESS: gate STARVED`).

I6 findings (who can block on a parked queue; before this branch the 500 ms open rescued each silently):
- completion items full (`item_push`, 8192 items): the submitting thread spins holding its queue's submit lock. Not
  fixed (an item cannot be dropped); now said after 1 s (`the completion items ... have been full for 1 s`) and named in
  every gate stall line (`spinning on full items`); a gate it starves ends as STARVED. Measured 0 in every run so far.
- raw directory `begin` (`xs_raw_window.cpp`): waits for earlier readers under the submit lock only in the residual case
  `waits_queue_locked` (a directory change between `ready` and `begin`); bounded by `XL_RAW_WAIT_LIMIT_S` (60 s) and
  named. Unchanged; named in the stall line (`raw`).
- `queues_drain` (2 s per queue): takes each submit lock only to signal, waits without it; bounded, counted
  (`drain_timeouts`), its callers free nothing after a timeout. A drain on the thread that would submit a gate's
  producer costs 2 s, not a deadlock. Named in the stall line (`drain`).
- the present ring (1 s, `own_list`): not under the submit lock; bounded, parks the list.
- `ring_submitted` (`xs_ring.cpp`, only when the pool has no reader record): waits 5 s for its own queue's progress
  UNDER the submit lock, then `TerminateProcess(ERROR_TIMEOUT)` without the end report. A queue parked at a gate behind
  that batch makes it a 5 s stall and an unnamed end. Not fixed here (pool exhaustion only; never seen); left for the
  ring's owner.
