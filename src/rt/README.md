# src\rt: the ray tracing bench, the console node test, and their proofs

Steps 1, 3 and 4 of `docs\raytracing-design.md` (2026-11-29, branch `rt2`). Nothing here needs the game. Words as in
the design: *proven* = checked by a tool run named here; *read* = from the SDK's documents and headers; *assumed*
= not contradicted, not proven.

    bvh_build.exe        bench scenes' bottom levels built by the SDK's own builder -> xl-scratch\rt2\bvh\*.bvh
    bvh_test.exe [--quick]  CPU proofs: node test vs the SDK's software model, validator, traversals vs reference
    bvh_gputest.exe [--quick]  GPU proofs: HLSL node test vs the C++ mirror, host DXR and the GPU exact walk vs reference
    tests\console.ps1      step 4: our trace program compiled by the console compiler (outputs outside the tree)

`build.cmd` builds all of it (`build_rt.cmd`) and runs `bvh_build` and `bvh_test --quick` (about 15 s, idle
priority, 8 threads at most). `bvh_gputest` is run by hand (it uses the GPU).

## Files

| File | What |
|---|---|
| `xl_bvh.h` | the instruction `image_bvh(64)_intersect_ray` in C++ (the "mirror"), and the facts of BVH format version 6 |
| `xl_bvh.hlsli` | the same function in HLSL for translated shaders (`xl_bvh_test`), bit-identical to the mirror |
| `rt_scene.*` | five own scenes, ray sets, trace modes, the brute-force reference (double precision, with an ambiguity band) |
| `rt_arena.*` | title-memory stand-in at a fixed address (0x40_0000_0000, below 2^40 as the format needs), saved to files |
| `rt_walk.*` | our top-level builder (format v6), the format validator, a CPU traversal with the mirror |
| `rt_sdkbuild.cpp` | the SDK's offline device (its PC driver, loaded from `gdkx-ref\sdk\devpctools`) builds bottom levels |
| `rt_sdkcpu.*` | the SDK's CPU traversal header compiled from the SDK folder, as an oracle (node test and ray query) |
| `rt_cases.h` | random node-test cases (every kind, edge-case rays) shared by both tests |
| `tests\rq_trace.hlsl` | our ray query program: host RayQuery (`-DXL_HOST`) or the SDK's ShortStack / HT header |
| `tests\node_test.hlsl`, `tests\walk.hlsl` | GPU kernels: node test cases and throughput; the exact-path walk |

## The node test: definition, sources, deviations

Inputs: node pointer (32-bit form: one dword relative to the descriptor's base; 64-bit form: two dwords), ray
extent (current t max), origin, direction, inverse direction (as the program passes them), the 128-bit descriptor
(base in 256-byte units, box growing, sort bit, size, triangle return mode). Address = base + (pointer >> 3) * 64,
kind = pointer & 7. Result: four dwords.

Defined by, in order: the SDK's hardware page (fields, node layouts, return modes, inactive lanes: read), the SDK's
own software model of the instruction in its CPU traversal header (every float operation and its order: we follow it
step by step), and assumptions where both are silent. **Proven**: the mirror equals the SDK's model bit for bit on
synthetic nodes of every kind and on every node of the SDK-built structures (bvh_test), except for the two
deliberate deviations below, which the test checks in their own form.

- Boxes (kinds 4, 5; 6 and 7 are tested as box32, as the model does; the traversal ignores those results): slab test
  per child with t from 0 to the extent; zero direction components compare the origin with the slab; a child is
  returned when its entry distance is <= extent, else 0xFFFFFFFF; stored pointers are returned verbatim (relative
  to the structure; the traversal ORs its own bits 29..31 in). Sort: compare-exchanges (0,2) (1,3) (0,1) (2,3)
  (1,2) on the entry distance, ties keep slot order. Box16: halves widened exactly, then clamped to +-FLT_MAX.
- min/max are "take the second operand if it compares smaller/larger": the model's NaN behaviour (a NaN second
  operand is dropped), reproduced with selects in HLSL.
- Triangles (kinds 0..3 = triangles (0 1 2) (1 3 2) (2 3 4) (2 4 0) of the node): the largest direction component
  becomes z; vertices relative to the origin sheared by multiplying with dz (no division); edge functions U V W;
  t_num = (U Az + V Bz) + W Cz, t_denom = (U dz + V dz) + W dz; miss when the edge functions have mixed signs, when
  t_denom is zero, when t_num * sign(t_denom) <= 0, when t_num is NaN; an edge function of exactly zero is a hit
  only on the "left/bottom" edge (the model's tie rule: watertight across shared edges, proven on the grid). Miss
  result (+inf, 1.0, 0, 0). Return mode 1: (t_num, t_denom, i_num, j_num), i/j chosen by the node's remap bits.
- **Deviation 1, barycentrics** (proven necessary): the model returns the bare edge functions as i/j, so i/t_denom is
  off by exactly dz; against the brute-force reference its barycentrics are wrong (e.g. 0.0648 for 0.8174), ours
  agree. The hardware page says i/t_denom is the barycentric, and the SDK's GPU traversal divides by t_denom. So
  i_num, j_num = the matching terms of t_denom (U dz, V dz, W dz). ASSUMPTION: the hardware rounds that product
  once.
- **Deviation 2, watertight boxes** (default; `watertight = false` / `XL_BVH_WATERTIGHT=0` gives the model): the
  model's slab distances are rounded to nearest, so a ray through the seam of two boxes can miss both. On the grid
  (rays aimed at shared vertices and edges, 20,000 rays) the model's box test leaves 2,176 cracks, ours 0. The
  hardware page says every box test is watertight. Ours moves each finite per-axis entry down and exit up by 2^-20
  of its magnitude; it never loses a child the model returns (checked on every synthetic case) and adds one rarely.
  ASSUMPTION: the hardware is at least that conservative.
- Half infinities/NaN in box16 nodes: IEEE widening (the model's CPU conversion makes them finite, about 65536). The
  SDK builder writes empty box16 slots as min = +inf, max = -inf: both miss. Not compared against the model.
- Inactive lanes (NaN in extent, origin, direction or inverse direction; infinite origin): the function returns the
  destination's old value. ASSUMPTION: like an exec-masked lane (hardware page: such lanes are "inactive").
- ASSUMPTIONS, unused by the SDK's traversal and by the title (its descriptor constants are 0, 0x80000000,
  0xFFFFFFFF, 0x890003FF): box growing = faces moved out by n representable steps; size bound = a slot above it
  is not read and reports a miss; return mode 0 = (t_num, t_denom, node dword 15 + kind, hit 0/1).
- Single precision limits that the instruction itself has (not ours): the division-free t loses about eps * R/|d|
  for triangles large against their distance (the bench's 20,000-unit triangle: 2e-4 relative); coordinates cubed
  can overflow (instances scaled by 1e-3 or 1e3 of a structure in a scaled local space gave t = 0); collinear
  (zero-area) triangles can report grazing hits when rounding makes t_denom non-zero (DXR never reports them; the
  host mirror will not). The reference marks such rays ambiguous.

How the title's code depends on it (read from the SDK's traversal header, which is the source of the title's
loops): t = t_num * rcp(t_denom); face from the sign of t_denom (front when > 0, flipped by the instance's
counter-clockwise flag; culling uses the high bits of t_denom); a hit is taken when tmin <= t < committed t (equal
t is rejected, so the traversal order decides between equal-t triangles: the sort's tie rule matters there);
barycentrics = (i_num, j_num) * rcp(t_denom); box results: the traversal sorts the four pointers again with its own
slot bits (triangles before boxes), so the box order matters only for t ties and for "accept first hit".

## The hook for the translator (src\shader is not changed here)

    #include "xl_bvh.hlsli"   // after defining:  uint4 XL_BVH_LOAD4(uint2 address)   (title GPU address, 16-aligned)
    dst = xl_bvh_test(descriptor_sgprs, uint2(vaddr0, 0)              /* image_bvh_intersect_ray */
                                     or uint2(vaddr0, vaddr1)         /* image_bvh64_intersect_ray */,
                      asfloat(v[1]), asfloat(v[2..4]), asfloat(v[5..7]), asfloat(v[8..10]), dst);

- Operand order is the instruction's: node pointer, extent, origin xyz, direction xyz, inverse direction xyz
  (the 64-bit form has one more address register before the rest); the 4 scalar registers are the descriptor.
  A16 form: direction and inverse direction come as halves: `f16tof32` them first.
- `XL_BVH_LOAD4` is the translator's raw-address load (`xl_va_load` of the design); the function reads 64 bytes for
  triangles and box16, 112 for box32. In a program whose structure memory lies in one slab, it is one buffer load.
- Pass the destination registers' old values as the last argument (inactive lanes keep them).
- Compile translated programs that contain the instruction with an explicit denorm mode: `-denorm preserve`
  (bit-identical to the mirror) or `-denorm ftz` (bit-identical to the mirror with flush-to-zero). With DXIL's
  default mode ("any") the RTX 5080's results differ from both in about 1 % of the synthetic edge cases.
- Reference for tests: `xl::rt::bvh_test` in `xl_bvh.h` (same signature, memory through `BvhMemory`).
- Material for step 6: `tests\console.ps1` gives our own trace programs as console containers and listings in
  `xl-scratch\rt2\console`, with their host twin; `bvh_gputest` shows the host twin agrees with the reference.

## The structures (format version 6)

- Bottom levels: the SDK's offline builder (its PC driver's `BuildRaytracingAccelerationStructure` on an offline
  device, CPU addresses as GPU addresses) in four variants: fast trace, fast build, minimize memory, allow update
  (+ an in-place update). **Proven valid** by our validator and by both traversals. What it produces: box32 nodes
  for fast trace / allow update, box16 for fast build / minimize memory; "minimize memory" puts the geometry into
  a scaled local space (header compression word, e.g. 0x808e8e8e: scale 2^15 per axis) and the instance must
  carry world-to-local; leaves of one triangle or a quad (two triangles, remap bits per triangle); the fast-trace
  builder splits triangles spatially: one leaf referenced by several boxes, and pointers of kind 1 that test only a
  leaf's triangle 1 (also used for leaves that hold a single triangle as triangle 1); degenerate triangles are kept.
  The parent table is indexed by node slot relative to the elements and may start before the header (negative
  offset) when box nodes follow the elements.
- The offline device stops the process (fast fail) on a top-level prebuild query (with or without instance
  descriptions, three flag sets) and on the compacting copy (the compacted-size query works). So top levels are our
  own builder (`build_tlas`): 128-byte instance nodes in input order, box32 nodes by SAH, parent table for every
  slot from the elements on, parent field in each instance, world-to-local in the bottom level's local space
  (scale, centre, quantised rotation), identity-rotation flag when the 3x3 is exactly identity.
- Validator: header (version 6, kind, sizes, offsets, not compressed or dehydrated), each node reached once
  (leaves may be shared by split references), inside the structure, boxes contain their child boxes, a leaf
  referenced once lies in its box, a split leaf overlaps each of its boxes and lies in their union, pointer bits
  29..31 clear, parent table and instance parent fields name the real parent, root has none, leaves: geometry
  index, opacity bit, primitive indices, vertices (decoded from the local space), remap (I = source vertex 1,
  J = source vertex 2), every primitive exactly once unless degenerate; instances: all fields equal the inputs and
  world-to-local inverts object-to-world. Negative controls: a shrunk box, a wrong parent entry, swapped remaps
  are found (the last by the reference: 4,673 wrong rays).

## Numbers (2026-11-29, RTX 5080, 9800X3D; tests at idle priority, 8 threads)

Logs of these runs (not in the tree): `xl-scratch\rt2\bvh_test_60k.txt`, `bvh_gputest_full.txt`, `bvh_gputest_quick.txt`.

| What | Result |
|---|---|
| mirror vs the SDK's software model, synthetic nodes (`bvh_test --nodes 2000000`) | 16,000,000 tests (2M per kind 0..7), **0 differ**; inactive lanes (~3-5 %) and box16 nodes with half inf/NaN not compared |
| mirror vs the model on every node of the SDK-built structures, random rays | 0 differ (e.g. grid: 2,456 nodes, 39,264 tests) |
| watertight default vs the model's box test | never loses a child the model returns (all synthetic box cases) |
| HLSL `xl_bvh_test` vs the mirror on the RTX 5080 (`bvh_gputest`) | 1,048,576 cases, every kind and descriptor form: **0 differ** with `-denorm preserve`, **0** with `-denorm ftz` (mirror with FTZ/DAZ), **0** with the model's box test; DXIL's default denorm mode: 8,764 differ (0.84 %) |
| structures | 20 SDK-built variants (5 scenes x fast trace / fast build / minimize memory / allow update) and 20 of our top levels: **all valid**; negative controls found (shrunk box, wrong parent, swapped remaps: 13,735 wrong rays) |
| our CPU traversal with the mirror vs the brute-force reference (`bvh_test --rays 60000`) | 5,400,630 rays over 5 scenes, 12 trace modes (flags, masks, any-hit, accept-first): **0 wrong**, 6.1 % ambiguous (edge/vertex-aimed rays, t ties, range ends, precision band) |
| the SDK's own CPU ray query on the same structures | 450,090 rays (sampled): **0 wrong** (barycentrics not compared: the model's lack dz) |
| watertightness, grid, 20,000 rays aimed at shared vertices and edges | **0 cracks** with our box test; the model's box test: 2,176 (walk) / 560 of 5,000 (SDK CPU traversal) |
| host DXR (RayQuery, `tests\rq_trace.hlsl -DXL_HOST`) vs the reference | 1,200,420 rays (60 scene x mode runs): **0 wrong**, 3.9 % ambiguous; confirms the reference's face convention (front = clockwise from the ray origin) |
| the exact path on the GPU (`tests\walk.hlsl`: xl_bvh_test on the console structures) | same 1.2M rays: **0 wrong** |
| node tests/s, C++ mirror, one thread | 49 M (box32), 66 M (triangle) |
| node tests/s, CPU walk (8 threads) | 180-190 M node tests/s = 4.2-4.5 M rays/s (42 node tests per ray) |
| node tests/s, HLSL on the RTX 5080 | 10.2 G/s (131,072-case list, cache-resident), 6.0 G/s (1M-case list, 192 MB) |
| host RayQuery rays/s on the bench scenes | about 7 G rays/s (4 x 1M rays, closest hit; tiny scenes, mostly cheap rays: an upper bound, not a world figure) |
| GPU exact walk rays/s | 1-180 M rays/s depending on the scene (10k-100k rays, a test kernel with a 96-entry stack in scratch memory; worst on the grid and mixed scenes); the GPU was shared with another agent's job during the full run, so treat these as rough |
| memory, console vs host structures | e.g. grid (2,048 triangles): console 120,704 bytes (59 per triangle, fast trace) vs host 132,736 (65); mixed: 26,752 vs 27,648; box16 variants of grid and mixed 46-55 bytes per triangle |

Step 4 (`tests\console.ps1`, outputs in `xl-scratch\rt2\console`): our trace program compiled by the console compiler

| Variant | Instructions | node tests | LDS ops | lane reads/writes | raw/scalar loads |
|---|---:|---|---:|---:|---:|
| ShortStack wave32 (candidate loop) | 638 | 1 bvh64 | 5 | 0 | 28 |
| ShortStack wave64 | 639 | 1 bvh64 | 5 | 0 | 28 |
| ShortStack wave32 / wave64 + iteration limit | 641 / 642 | 1 bvh64 | 5 | 0 | 28 |
| ShortStack wave32, no any-hit | 629 | 1 bvh64 | 5 | 0 | 29 |
| HT wave32 (candidate loop) | 1,175 | 3 bvh | 12 | 71 | 26 |
| HT wave32 + iteration limit | 1,180 | 3 bvh | 12 | 69 | 26 |
| HT wave32, no any-hit | 756 | 2 bvh | 8 | 53 | 19 |

(The HT header refuses wave 64.) Same shape as the title's programs (5 LDS operations per 64-bit node test, 4 per
32-bit one). The translator refuses all of them today with "sN read as data but it holds a table, heap or buffer
pointer": the top level's address comes from the root SRV descriptor and is used as data (raw address). That, the
raw-address loads, `image_bvh*_intersect_ray` (-> `xl_bvh_test`) and, for HT, the lane reads/writes are what step 6
must add. Reference pairs for that work (rays, reference hits with their ambiguity flag, host DXR hits per scene and
mode, and the console structures with our top level at the recorded address): `xl-scratch\rt2\pairs` (written by
`bvh_gputest`).

## What step 2 (the title's builder in a harness) needs from the memory module

The harness runs the title's `XboxBvhBuilder.dll` (loaded from the game folder at run time) against our
`d3d12_xs.dll`, then checks its output with this folder's validator, CPU traversal and reference (the arena files
become the title's own structures). What it needs underneath:

1. **GPU memory at title addresses below 2^40.** Instance nodes keep a bottom level's address >> 8 in 32 bits and the
   HT traversal's descriptor base field holds 40 bits: structures, scratch and the instance arrays must live at title
   virtual addresses below 1 TiB (the arena here uses 0x40_0000_0000). The builder's 52 programs and the trace
   programs address them raw (`global_load/store/atomic`, scalar loads), so each title range must be reachable from
   translated shaders by address: the slab mechanism (one host buffer per 4 GiB of title space, title address ->
   (slab, offset)), with the class "acceleration structure / builder scratch" homed in VRAM.
2. **`XMemVirtualQuery`** answering for those ranges (the builder DLL imports it besides the root-signature
   serialiser).
3. **Placed resources by address**: resources with the console's acceleration-structure flag 0x80 (state 0x400000,
   SRV dimension 11 with a GPU address) placed at title addresses, and the root SRV / UAV / descriptor forms the
   builder binds, resolving to slab + offset.
4. **CPU access by fault, written back on time**: dehydrated blobs arrive by DirectStorage into structure memory
   (journaled upload of the written pages); post-build size buffers are ordinary shared memory that the GPU writes
   and the CPU reads one or two frames later without a check (the size read-back must land on time: no delay
   between the title's submission and ours).
5. Graphics side (not memory, but on the same path): `DispatchX` flag 0x20 = the counts are threads, not groups
   (read in the archived layer's notes; to check on the builder's dispatches); all 52 builder pipelines present before any
   of them runs; the bench's negative-control rule (a builder pass replaced by a no-op must make the validator fail).
