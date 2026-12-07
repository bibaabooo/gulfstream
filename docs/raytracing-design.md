# Ray tracing: the design

Branch `rt`, 2026-11-29. Short, tree-safe version (no SDK text, no game data). The long version with the evidence,
tables and tools lies outside the tree in `xl-scratch\rt\RAYTRACING-DESIGN.md`.

Words: *proven* = checked by a tool run; *read* = from the console SDK's documents and headers (local folder) or a
reference project's notes; *estimate* = not measured.

## 1. How the console title traces rays

1. **The console's ray tracing is software around one hardware instruction.** The console GPU has an instruction
   (in a 32-bit and a 64-bit address form) that tests one ray against ONE node of a bounding volume hierarchy in
   memory: four boxes, or one triangle. Traversal loop, stack, instances, any-hit and the builder are ordinary
   shader code and ordinary memory. The console's DXR is a library on top (read).
2. **The title does not call the console's DXR.** It creates its device with DXR disabled (proven, run log). It
   brings a builder of its own as a DLL in its package (seven imported member functions: construct, destroy,
   batched build, copy, prebuild sizes, batched rehydrate, a sort switch) that works through the device and command
   lists it is given: 52 compute pipelines, no ray tracing call of the device (proven: imports, start-up dump).
   The arguments are the public Direct3D 12 ray tracing structures.
3. **Traversal is inline in the title's own compute programs.** 47 of them contain the node-test instruction, in
   two families: a per-lane traversal (64-bit form, 11 programs) and a "hybrid" one whose top level is walked by
   wave-wide scalar code and only the bottom levels per lane (32-bit form, 36 programs) (proven: disassembly).
   Both are the console SDK's traversal header, which ships as source: our own HLSL compiled with it by the SDK's
   compiler on this PC shows the same code shape, the same descriptor constants and the same number of stack
   instructions per traversal as the title's programs (proven; the key evidence).
4. **Static geometry arrives pre-built**, with the geometry data removed for compression; the builder completes
   it on the GPU from the title's own vertex and index buffers, given as an ordinary build description (read).
   Dynamic geometry is built and updated per frame from compute-skinned vertex buffers; the top level is built
   from an instance array; sizes of compacted structures are read back by the CPU a fixed time later (read from
   the archived layer's notes).
5. **Title code reads node memory directly.** After traversal the committed hit is two node pointers (instance
   node, leaf node) in registers; instance id, primitive index, geometry index and matrices are loaded from the
   nodes through them by raw GPU address (proven on our own compiled programs). The hybrid traversal also reads
   the child pointers of top-level nodes from memory itself.
6. At start-up (45 s, proven with the trace of this branch): one builder object, two size questions for small
   bottom-level structures (float3 vertices, 16-bit indices, updatable), no build. The rest needs the world.

## 2. Why this is hard, and where other layers fail

- No API call to map: a layer that maps "the DXR calls" sees none; every ray misses (no indirect light, no
  ray-traced shadows).
- The builder's programs use raw GPU addresses, atomics on raw addresses and wave-wide algorithms; one wrong
  pass writes structures that send traversal anywhere.
- Shaders need title memory by raw address, fast: traversal is dependent loads.
- The node test's rounding and tie order are not documented.
- The hybrid traversal is wave code (lane masks as data, lanes as array storage).
- The CPU reads GPU-written sizes on a timing contract.
- With all of that working, the hot loop is still an emulated instruction while the host's ray tracing hardware
  idles.

## 3. Options

| | (a) replace traversal by host ray queries | (b) emulate the node test on the title's structures | (c) both: title structures kept, host mirror, guided node test |
|---|---|---|---|
| Builder | host builds | the title's own, exact | the title's own + host builds in the same list |
| Title code to understand | all of it (region, live registers, any-hit, folded flags) | none | none for correctness |
| Fidelity | per program, all or nothing | the console's results up to the instruction's rounding | as (b), with (b) as fallback per call |
| Ray cost (estimate) | best | several times (a) | near (a) for the per-lane family |
| Memory | host structures + what the accessors read | console structures in VRAM | both, about 1.3 to 1.5 x (b) |

Recommended: (c), built on (b); (a) later and per program, behind a proof.

## 4. The design

**L0, truth.** The title's builder runs unmodified. Its structures exist in title memory as on the console.
Memory of acceleration-structure resources and builder scratch has its home in VRAM, shown at its title address
(the slab mechanism of `unified-memory-design.md`; a new class there, to agree with its author), and is readable
from translated shaders by title address (`slab[address >> 32].Load(low 32 bits)`; one bound buffer when a
program's addresses stay in one slab).

**The seam.** The seven imports are interposed (as `src\runtime\xlrt_rt_trace.cpp` does for logging): each call
is passed on and also seen by `xs::rt` in the graphics module. Host work is recorded into the same command list
right after the builder's own commands, so its order against the title's traces is the title's own; nothing
waits on the CPU; sizes are written by the GPU when the console's would.

**L1, floor.** The instruction becomes one function, `xl_bvh_test(node, t-max, origin, direction, reciprocal,
descriptor)`: exact software box tests (optionally sorted) and a watertight triangle test on the node read from
title memory, with a C++ mirror as reference. Correct pictures; the oracle for everything after.

**L2, fast.**
- *Mirrors.* For every bottom-level build, update, rehydrate: the host's build or update from the same build
  description (title buffers are host buffers; geometry order and opacity flags kept). For every top-level build:
  a compute pass turns the title's instance array into host instances (bottom-level address through a GPU
  directory, console-only flag bits cleared) and the host top level is built. Two small passes of ours write the
  maps back to the console structure: (geometry, primitive) -> leaf node pointer; instance index -> instance node
  pointer. Copies clone or re-key; host compaction runs on the layer's schedule. Mirrors are a cache: dropped
  under VRAM pressure, the affected instances then use L1.
- *Guided node test, per-lane family.* One hardware ray query finds the hit; the title's loop is led to it:
  the test of the top-level root answers "one child: the hit's instance node, and the root itself again"; the
  first box inside the instance answers "one child: the hit's leaf"; the leaf test is the exact software test.
  The title's own code then does masks, culling, t-min, any-hit and the commit, and stores its own node
  pointers; when it comes back to the root, a dropped t-max says "committed", an unchanged one "rejected"
  (then the host query continues, or restarts enumerating every triangle, which is exact for any filter).
  No title register is interpreted; a call the protocol does not expect takes the exact path and is counted.
  The traversal's stack (per-lane slots in group-shared memory, recognisable by its addressing) becomes a
  thread-local array, so these programs run one host thread per ray.
- *Hybrid family.* Open; three ways in the order to try, each against the exact wave-model translation:
  (1) every lane as a wave of its own (legal when the program has no other cross-lane data flow; checked per
  program), top level exact in software and pruned by the host query, bottom levels guided from a small
  candidate list; (2) the title's 32-lane programs on the host's 32-lane waves, if a probe proves the driver's
  lane order; (3) whole-traversal replacement for programs without any-hit. Otherwise the wave model with the
  exact test: correct, slow, counted.

**L3, lean** (by numbers only). Whole-traversal replacement by a ray query for programs whose six live-out
registers and inputs are identified by data flow AND whose two translations agree in the differential test;
no console box nodes for structures nothing reads.

Any-hit and alpha tests stay the title's code; opaque geometry is opaque on the host. Instance masks are applied
by the title's code (host mask 0xFF unless a proven hint narrows it). Instance splitting and partitions stay
inside the console structure; the host top level has one instance per input instance. Per-frame refits are one
host update per title update.

## 5. Who provides what

- **Graphics module**: acceleration-structure resources and views; the seam; `xs::rt` (registry, directory, map
  passes, host builds, compaction, eviction); slab binding and per-dispatch constants; all 52 builder pipelines
  present before any builder dispatch runs, else none.
- **Memory module**: the VRAM-homed class for acceleration-structure memory (CPU access by fault, storage writes
  journaled).
- **Translator**: raw-address loads, stores and atomics; the builder's wave operations, exact; `xl_bvh_test` and
  its reference; the guided protocol; lane-private group-shared memory; structure addresses taken from
  descriptors; trace-begin marks; the one-lane-wave model with its legality check; reflection flags.

## 6. Build plan and tests

1. Bench scene of our own, a brute-force C++ reference, the same rays through host ray queries.
2. The title's builder (loaded from the game folder at run time, never copied) on our device in a harness:
   build, update, compact; our own validator of the format and a CPU traversal against the reference; a no-op
   pass as negative control.
3. `xl_bvh_test` in HLSL against its C++ mirror, bit for bit.
4. Own trace programs (both families, both wave sizes, flag sets, a candidate loop), console-compiled and
   translated with the exact path, against the host-compiled ray query version of the same source: ids, indices
   and face identical, t and barycentrics within 1 ulp, edge ties reported; negative controls.
5. Mirrors and maps against a CPU walk.
6. Guided against exact on the own programs, then on the title's per-lane programs with synthetic inputs
   (differential test of every output buffer).
7. Hybrid family: legality check, one-lane-wave model, the host-wave probe; decide by measurement.
8. In the game: exact first, then guided; frame captures of both.
9. Measure GPU time and VRAM per pass and class; only then hints, L3, lean structures.

Switch: `XL_RT=off|exact|guided`. Counters: structures and bytes by kind, builds / updates / copies per frame,
host build time, directory misses, mirrors dropped, read-back age, node tests by path, restarts, rays turned to
the exact path, raw loads outside mapped memory, programs by model.

## 7. Risks and open questions

Risks: a builder pass that is not exact (all-or-none rule, validator); node-test rounding (noise-level
differences); a stack case of the guided protocol not read from the header (exact fallback, differential test);
hybrid programs that stay in the wave model; VRAM for two sets of structures (mirrors are droppable); the memory
design's classes (to agree).

Needs the world: which trace programs run per frame and how many rays; builds, updates, rehydrations and
compactions per frame; where structure memory lies and how much; whether instance arrays are GPU-written; vertex
and index formats, transforms, procedural geometry, share of non-opaque geometry; other readers of node memory;
structures moved without a builder call; the size read-back timing; ray flags and masks in use.

## 8. On this branch

`src\runtime\xlrt_rt_trace.cpp`: with `XL_RT_TRACE=1` the title's seven calls into its builder are logged
(`rt-trace:` lines in `run\gulfstream.log`) and passed on unchanged. Diagnostic only; it stays on this branch.
