# gulfstream

A new compatibility layer for running the user's own console dump of the title on this PC
(RTX 5080, Ryzen 7 9800X3D, 64 GB), written from scratch in C++ (Rust where it fits).
Started 2026-11-29. No code of earlier layers is used; their sources may be READ to learn
how a problem was approached (they lie in `<reference-archive>`), and then done differently and better.

## Picture investigation (picture127, 2026-12-05)

Round 2 visibility: a native copied Texture2D descriptor is deliberately
published by the bind resolver in its 16-byte self-identity form. The exact
2D view check had required the 32-byte form instead. It now checks the
current kind-0 publication, heap incarnation, entry, fingerprint and exact
format in either form, at recording and submission. Stale source copies and
older self identities cannot regain the exact-format proof. No descriptor
memory, texture copy or new GPU view was added. The exact-texture GPU suite
passes 36 cases across packed atomic, mixed R32 and computed R32 views; the
old 32-byte-only control misses both newly tested copies. A 300 s world
run ends without a driver reset (3,360 presents): packed-atomic omissions
drop from 37.28 to zero per present, and all 116 c72080b6 dispatches in the
captured frame run on the host. Its existing lane-model shader has 1,076
timing samples, p50 38.35 us, p99 239.8 us, max 3.11 ms. The existing
binary32 reciprocal conversion gap remains counted. The world is STILL
not recognisable, despite this repaired visibility input.

Translator 131 preserves a corroborated offline heap base through a
numerical 64-bit SGPR copy in the wave model, only with a proven zero
high dword. The existing indexed-image addressing rule then selects
the correct view. It also recognizes a wave32 join whose first
instruction ORs a stale descriptor register with the complement of
EXEC: the stale path must have taken an EXECZ edge with no subsequent
EXEC write, so all unknown bits and SCC are determined by the ORN.
Both features have GPU bit-exact fixtures (64 and 128 words), positive
and wrong-slot / wrong-logic controls (64 mismatches each), plus
negative CPU proofs. The 28,139-call census advances 46 refusals
(41 image descriptors, 5 scalar paths), loses none and gains no
complete pipeline. All accepted fingerprints and typed views match
128. No newly admitted software-wave job can reach the GPU from
these changes.

The post-visibility dump identifies a geometry dependency upstream of
the material EIs: 295 indirect draws in two G-buffer lists are omitted
for partially defined image offsets, and another list has 72 computed
image omissions and 40 unmodelled pixel-register reads. One six-MRT
pipeline's mesh stage translates; its pixel program does not. Recovery
requires the missing scalar-path / entry-bit proofs, not a guessed
descriptor or a new tonemapper.

The archived translator 123 three-frame dump shows that the light-cluster
consumers read two R32_UINT buffers of 32,768 and 98,304 elements. There is
no accepted writer in that dump; the R16F light volume is zero in all 162
snapshots. The material ExecuteIndirect passes are candidates, not yet
proven producers. The HDR producer and tonemapper already execute, so
their acceptance is insufficient to recover the world picture.

Translator 128 permits scalar address loads through VCC only when both
dwords have the numerical view, neither is partially defined or a uniform
mask, and metadata does not identify a descriptor load. It reuses the
existing checked scalar-address lowering, rather than introducing another
memory path. The offline census versus train127 advances 45 material
pipeline refusals: 40 stop at dynamic sampler words, five at computed
image descriptors. Zero additional pipelines translate, zero are lost.
This is groundwork, not a picture repair. The GPU timing gates and
`b7d3fdc27846c8ae` indirect-record refusal stay in force.

With `XL_FRAME_DUMP_VERBOSE`, refused compute translations without
reflection now print bounded candidate table entries and root views.
These are descriptor identities, not evidence of reads or writes by the
refused program. An unbounded table is explicitly not enumerated. The
diagnostic adds no GPU copy or snapshot.

## Translator 117 integration (train117, 2026-12-05)

Translator 117 is main 115 with gbcull (109: gathers at a level, s_flbit_i32_b64, guarded scalar reads in the wave
model; its audit fixes), gifilter (113: the GI / lighting filter c1e17366 and 1764c76c in the hybrid form) and vol32
(114 with f16vol: RGBA16F volumes, the title's own null Texture3D UAVs, RGBA8_UNORM volumes through an 8-bit UNORM
selector, the exact d16 float arm), plus two audit follow-ups: gifilter's S1 (the GI g-loop is admitted only for the
measured text structure, 1 g-loop and 71 / 27 sites; src\shader\README.md 11.25) and vol32's should-fixes S1-S3 (the
second typed-view pass keeps a selected slot's packing check, ExactStore read before Unorm8, selectors all-or-none per
binding; tests `xstest --volume-race` and `XL_TEST_VOLUME_FORMAT_BIT=2`; src\d3d12_xs\README.md). The merged GI texts
differ from the measured ones only by vol32's d16 float arm (`xl_half_to_float` instead of `f16tof32`); gffix on the
merged tree: 0 differing words in all ten comparisons, output equal to 113's. Census against train112's census112:
+29 programs / pipelines translated (gbcull 23: 12 gathers at a level, 5 s_flbit_i32_b64, 6 path proofs; grow112's 4
d16 width programs; the 2 GI programs), 0 lost; models lane 1,243, paired 382, wave 50, hybrid 2. Full `build.cmd`
passed (test phase 1,140 s, xshader_test 3,227 checks), bench all 955 runs, negative suite 342 of 342 sections with
gbcull's outcomes (325 of 325 with gifilter's); 0 driver resets. Open: the 300 s world runs (w1, w2, and c1 with XS_GI_HYBRID=0)
all stop presenting 150-167 s after the first present, about 40 s into the world (w1: the site-4 wait times out, exit
0xd; w2 and c1: 30 s later the title's heartbeat watchdog writes to 0 at +0x23cf683, see
xl-scratch\claude-imgchain\ROOTCAUSE.md), while five runs of main 115 / site4 the same night reach 293 s. The GI
admission is ruled out; gbcull (never run 300 s in the world) or vol32 remain. Until that is bisected 117 is not ready
for main. Before the freeze: interval p50 119 ms, list GPU p50 150 ms (main c3: 98 / 122).

## Translator 112 integration (train112, 2026-12-04)

Translator 112 is main 106 with fix106 (audit follow-ups N1-N3), aliasfix (raw UAV aliases in volatile direct tables,
expo diagnostics, rule `cbv_same`, audit fixes A1/A2/C1), black107 (ctwins' compute channel-class twins 107, the
tonemap diagnostics and the volume-evidence fix 111) and wave45 (45b32d6f as a paired single-wave program, 108).
107-111 are the branches' numbers; 112 is their union. Census against 106 (`recount_incremental.py`, qualified
target, typed views): +41 pipelines and +37 programs translated (exactly ctwins' gains), 0 lost, and one model change:
45b32d6f wave -> paired (17 sites, 0 g-loops). Its Texture3D reads are channel-class twins now, so its stage
fingerprint differs from 108's; the wave45 fixture (`xl-scratch\claude-train112\fix`, the class dword set from the
bound views) gives 0 of 2,097,152 differing words against the wave model for all four input sets, 0.067-0.077 ms
against 4.33-4.63 ms per dispatch of 8 x 4 x 16 groups, and the three mutations still differ (206,747 / 242,384 /
216,813 words). Full `build.cmd` passed (test phase 995 s), bench all 918 runs, negative suite 325 of 325 outcomes as
on 106; 0 driver resets.

World run (exclusive, 300 s, cache warmed with `xswarm --changed-only`: 1 built, 24,630 reused; 0 driver resets):
45b32d6f runs paired (model 2), 120 us per dispatch median (106: 10.35 ms in the wave model); raw UAV refusals for
volatile direct tables 0 (106: 199,188); 18 lists refused after a rewrite, none with the copy's guest words unchanged;
RGBA16F / R8_UNORM volume packing refusals 0; R32_UINT volume packing refusals 86,656 (as in tonemap's and black107's
runs, from the aliased dispatches that now run). Title card as on 106; gameplay shows the cyan / magenta picture of
black107's run b2. OPEN, inherited from black107 (its runs b1/b2 show it; ctwins alone and tonemap alone do not):
gameplay is GPU-bound at ~3 fps (frames 2000-2200: 300 ms GPU per frame against 127 ms on 106) because one draw
(vertex program c1b1e88703aee975, pixel 5a3b7a7802ae3eef; ~1 us on 106 and 107) grows linearly by ~0.5 ms per frame
(1.7 ms -> 110 ms within 230 frames): something it reads accumulates once ctwins' twins and aliasring's aliased
dispatches run together. At that rate a long session reaches the 2 s TDR bound.
FOUND AND FIXED (branch grow112, translator 115): the draw is the ExecuteIndirect tile draw `36652096a24441a0`
(DrawInstanced arguments at 0x1200001c30, 4 vertices per tile, the instance count appended by the tile classifiers
`2d787386a6ea0025` / `4f4b696be69a2b5e` with InterlockedAdd). Their raw UAV aliases run since aliasring; the title's
reset `83fd257ba394ced7` (Dispatch 1x1x1 before them, constant d16 stores) stayed refused as "d16 stores of different
widths through one typed buffer view", so the count grew every frame. 115 translates d16 stores of both widths through
one view (src\shader\README.md "Translator 115"); 83fd runs (d16 proof: all dispatches accepted, 0 skipped). World run
g1 (exclusive, killed by the lead at 222 s, 0 resets): the draw is flat at 198-200 us over 236 profiled frames
(train112: 1.7 -> 110 ms); gameplay 140-220 s: present interval p50 141-161 ms, list GPU 155-172 ms per frame, steady
(train112 at the same times 256-347 ms and growing; 106: 103-106 / 120-122; ctwins 107 alone 107-113 / 138-145;
aliasfix alone 103-114 / 129-138): what remains above 106 is the work 107 and aliasring run, not an accumulation.

## Translator 103 integration (train103, 2026-12-04)

Translator 103 is integ98 (main 97 + shader18 80 + syncsplit) with pathsens (99), descproof (100) and the runtime-only
branches memguard and capfix. 101 and 102 are reserved by parallel branches. The census against v98 completes 24,754
of 28,139 recorded calls (v98: 24,743): 11 pipeline and 11 program gains, 22 changed refusal texts, 0 losses. That is
exactly the union of both translator branches. Pathsens' 15 graphics pipelines and 18 pixel programs were already
translated in v98 by shader18's pending-edge liveness, so pathsens adds its six lane compute programs and the two
immediate-sampler pipelines; descproof adds its three lane pipelines. Bench 918 runs and the negative suite's 325
outcomes are the union of the three branches' outcomes.

Typed view checks (`xs_list.cpp`): capfix chains 512-word `TypedChecks` blocks per recording; descproof's exact
Texture2D proofs take one pooled 3,072-byte `ExactWords` block (128 entries) that hangs on the FIRST block only, and
a word in any block indexes it. Room for both is reserved before anything is added, so a refused command leaves
nothing in either table; more than 128 exact words is its own refusal ("recording has more than 128 exact Texture2D
view check words"). Reset empties every block and the exact count and keeps the blocks; list_forget returns all of
them. descproof's d16 overflow block (`D16Checks`, 256 entries) is a separate table beside the 16 inline checks. A
cut (syncsplit) touches neither table, so every submission check runs once per title list over all its parts.
Fable's audit of the merge (`xl-scratch\claude-train103\AUDIT-fable.md`): `host_refuses` now refuses on the title's
own open mark first (I1), xlaunch returns 6 only for a run it ended itself (M1).

## Translator 99 path-sensitive scalar reads

The lane translator can match a repeated scalar comparison after SCC is
overwritten if neither comparison operand changed. It uses the original
branch outcome to prove which path can observe a scalar definition and
can recover a different register view on each outgoing edge of that
comparison. If both paths need a shared read with different views, the
translator can duplicate a short forward join and lower each copy with its
own predecessor. Program-relative loads keep their original byte addresses.
The proof runs during translation and keeps named refusals for reachable
undefined reads.

Two wave32 pixel programs reuse the same immediate sampler registers with
different meanings before a sample. Duplicating the join gives each sample
its predecessor's sampler. The v99 census completes 24,751 of 28,139
recorded pipeline calls, up from 24,728 on v97. The gains include six
compute programs with scalar-data conflicts and two pixel programs with
conditionally defined scalar load offsets. All six compute programs use
the lane model. [Scalar proof and fixtures](src/shader/README.md#translator-99-path-sensitive-scalar-reads)

## Translator 96 wave32 scalar moves

On the qualified RTX 5080 target, translator 96 completes 24,728 of 28,139
recorded pipeline calls, up from 24,713 on translator 94. It restores the
compute pipeline and 13 graphics pipelines refused after stale high-word reads
were detected. One additional compute pipeline regains a saved EXEC predicate.
Both compute programs use native console wave32 and lower to the lane model.

A 64-bit scalar move in a wave32 shader copies two dwords. The second register
can hold another predicate for the same 32 lanes or carry a number such as a
saved SCC value. The translator carries each word and its validity independently.

[Instruction semantics and GPU fixtures](src/shader/README.md#translator-96-wave32-scalar-moves).

## Translator 92 and the gameplay volume writers

On the RTX 5080 target, v92 translates 24,726 of 28,139 pipeline records.
It retains every v90 success and gains the same 63 compute forms as colorchain
v83. Of these, 26 run in the lane model and 37 in the paired model. The 51
software-wave programs retain their existing model. All 321 previously served
forms whose DXIL changed now contain the volume quantizer.

The v83 capture contained 36 skipped volume dispatches. Thirty-five stopped at the
volatile descriptor-table gate. One reached a separate integer-versus-float guard.
A captured writer used two volume UAVs at root parameter 1, slots 11 and 12, with
RGB10A2_UNORM and R11G11B10_FLOAT views. These formats need different stores even
though both have float channels. The device now checks the recorded format selection
again at submission for both static and volatile direct tables. The GPU fixture
exercises both formats and both table types, plus immutable ring copies.

Binary32 log2, exp2 and reciprocal, float UAV stores to UNORM, and converted RTV
outputs still lack console bit references. RGB10A2 volume rounding uses thresholds
measured on PC Radeon 1002:13c0. Each run counts the affected draws and dispatches
by conversion. Set `XL_UNEMULATED_CONVERT=refuse` to leave them out by name.

[Volume translation and packing](src/shader/README.md#volume-packing-and-compute-lowerings-translator-92)
and [descriptor evidence at submission](src/d3d12_xs/README.md#volume-uav-format-selection-and-conversion-counters).

## Translator 74 paired tile fills (hot4, merged as 87)

Compute programs `aa12c4f753b1d89c` and `ef012c7e511ff01f` each fill a
100-element tile with one console wave. Both read neighbors written by
lanes in the other half of the wave. Their paired translation keeps the
two halves together on the qualified RTX 5080 driver. The halfword stores
in `ef01` preserve the other writer's half of the same dword.

Across 28,139 recorded pipeline calls, all 27,888 distinct verdicts and
their call counts matched translator 73. Only the two named compute
stage fingerprints changed. The dump now has 905 lane, 302 paired and
51 software-wave compute programs.

At 320 Ã 180 groups in gameplay, median GPU dispatch time fell from
26.674 to 0.166 ms for `aa12` and from 10.445 to 0.065 ms for `ef01`.
Across 48 pairs of neighboring frames in the same run, mean direct-queue
list time fell from 227.25 to 199.71 ms. The highest remaining software-wave
program averaged 0.554 ms per frame and reached 24.32 ms on its slowest frame.
Replaying the inputs recorded at frame 1450 reproduced all 117,964,800
full-precision output bytes for each program against its cached v73 shader.
The v73 and v74 shaders both declare the first `ef01` output as UINT while
the title bound R8G8B8A8_UNORM. The full-precision comparison covers the
register values supplied to the store. Its format conversion remains a
separate compatibility issue.
[Tile ownership and ordering](src/shader/README.md#1121-single-wave-10-by-10-tile-fills-translator-74)

## Translator 82 descriptor queries (vecbuf2, merged as 90)

Against translator 81, translator 82 completes 24,661 of 28,139 pipeline calls, up from 24,389.
The 270 added compute programs all use the lane model. Of these,
268 query the mip-relative width of a directly indexed 1D texture through a four-dword descriptor
prefix. The other two use the wave32 numeric VCC pair. All previously translated stage fingerprints match. The 35 newly exposed formatted
stores select their heap entry from a GPU-loaded record. A fixed table slot can carry a dispatch-time
format proof. These dynamic indices still lack one. See the translator README for the conditions.

The v74 world run's 462.11 ms per compile measured host pipeline creation. All 41 slow mesh
records logged during that run have the same stage fingerprints at 73 and 74. At 74 the host
rejected 1,919 cached blobs and compiled 2,005 pipelines during the run.
In a seven-record replay, all seven mesh blobs loaded when the PSO stream explicitly
specified the output topology declared by the shader. Omitting the topology rejected
all seven again in the same process. Translator 82's host path supplies the mesh
packet's line or triangle output and retains the existing content keys.

## Translator 85 pixel depth audit (earlyz, merged as 91)

Pixel programs with memory writes require `EXEC_ON_NOOP`. Control bits outside the supported
`DB_SHADER_CONTROL` mask now receive a named refusal. A fresh census of 28,139 calls preserved all
27,888 pipeline verdicts, 21,509 program verdicts, and 47,817 stage fingerprints from earlyz.
The translator stays at version 85. Runtime pixel-option stand-ins have named pipeline and skipped-draw
counts for world validation.
[Pixel depth contract and fixtures](src/shader/README.md#translator-85-pixel-depth)

## Address-based frame dumps

`XL_FRAME_DUMP_ADDRS` can read the GPU backing of named inputs and outputs,
including raw texture views that have no title resource object. The dump
records texture values before PNG clamping, with separate counts for positive
infinity, negative infinity and NaN. The CPU test checks all packed RGB9E5 and
R11G11B10 words against independent formulas.

A debug-layer world dump at present 1582 wrote 29 target PNGs with all-row
statistics. Three archived addresses had no matching backing in that frame.
The fourth matched a live resource whose state could not be verified for a
copy. The world dump therefore leaves the exposure values unresolved.
[Frame dump switches and output](src/d3d12_xs/README.md#xl_frame_dump-one-frame-taken-apart-xs_framedumpcpp-off-by-default)

On main 97, the title's watchdog fired when the old full-target dump held
the frame open for 30 seconds. The faulting GPU Loc Sig callback deliberately
writes to address zero. The dump now copies four rows by default and streams
readbacks once their submission fences complete. For the exposure series,
compute program `44697084809b53c5` writes the 5Ã1 RGBA32F texture through root
1, table slot 8. Program `2c998269546ea00a` names the 16-byte lux input in root
0, table slot 4. Use those bindings to find the current addresses across runs.
The warm translator 97 run captured both bindings for 30 consecutive frames
and reached the 240-second launcher limit with zero driver resets. The lux
words stayed at `(1, 1, 8, 0.125)` across two alternating buffer addresses.
The five exposure texels also stayed constant. The 128 MiB test
limit preserved 1,792 four-row results and refused 3,282 later snapshot
requests. The shipped default is 512 MiB.

## Translator 76 HDR and scene color

The HDR producer runs in the lane model at 320 x 180 groups. Its RGBA16F output at UAV 20
is the tone mapper's SRV 38. The R8_UNORM store at UAV 18 and the RGBA16F store both
require float channels. The packed store at UAV 19 requires an integer channel.
A wave32 pixel shader can also save a defined SCC as the number 0 or 1 in VCC_HI.
On the 28,139-call dump these changes add 199 completed pipelines, including 198 graphics
pipelines. Every previously complete pipeline retains its stage fingerprints.
In a settled debug-layer world capture all 42 previously refused scene draws ran.
The producer took 1.511 ms median at title size. The RGBA16F input was sparse
(0.605% nonzero across four full-width rows) and its HDR output held finite color
(0.674% nonzero). The tone mapper and upscale preserved localized variation.
The same present was still pale across 97.295% of pixels within two 8-bit codes of
median RGB (238, 250, 254). Full-frame scene detail remains unresolved.
[Translation and binding evidence](src/shader/README.md#translator-76-hdr-stores-and-wave32-pixel-condition-saves)

## Translator 73 hot3 audit

On the probed RTX 5080 driver (32.0.16.2114), translator 73 orders accesses
to each UAV binding a single-wave paired program both reads and writes.
The width-30 packed-row case needs this order when an odd row begins in
the same texel as the preceding even row ends. The v72 and v73 pipeline
verdicts and model choices match throughout the 28,139-call dump.
Two stage fingerprints changed, both compute. The histogram retained its DXIL.

On matched GPU fixtures, median dispatch times changed from 0.3157 to
0.3214 ms for d329 and from 0.3217 to 0.3258 ms for c660 (5 x 1 x 1).
The histogram took 0.1446 and 0.1452 ms (40 x 23 x 1). All UAV bytes
matched in each v72/v73 pair. At width 30 the single-group c660 output
matched the software-wave oracle across 12,582,912 bytes. Removing the
order site in the delayed-store fixture changed all four consumer words.
The 807 shader bench runs and 250 negative-suite outcomes passed.
On the first cold host PSO build, c660 reached the 1 GiB compiler limit.
A serial offline retry with a 2 GiB limit built both changed compute PSOs.
A fresh warm-up at defaults reused all 23,643 real PSOs, with zero host compiles.
[Ordering, adapter qualification and controls](src/shader/README.md#1120-translator-73-paired-uav-order-and-target-qualification)

## Translator 72 graphics coverage and paired compute

On the 28,139-call shader dump, translator 72 completes 23,827 calls across
23,600 distinct pipelines. It retains every v65 success and adds 108 complete
pipelines and 185 graphics blobs (101 pixel, 84 mesh). The three compute
pipelines measured by hot3 switch from software wave to paired execution.
The dump now uses 905 lane, 300 paired and 53 software-wave compute programs.

Four of the 46,969 existing stage fingerprints changed. Three belong to
those compute pipelines. In the fourth, mesh stage `c379126c02523d71`
exports the per-primitive key consumed by newly translated pixel stage
`a0348c04205fedd9`. This fingerprint matches translator 71.

All 803 shader-bench runs and 247 negative-suite outcomes passed on the
RTX 5080, with zero driver resets. Both guarded pixel-shader paths matched
all six render targets and depth. The three half-median mutations changed
2,432, 384 and 1,792 output elements respectively. Inverting the guarded
else arm changed 128 elements and reversing the guard changed 256.

## Translator 70 single-wave compute loops

Three 8 Ã 8 compute groups use shared LDS across lanes. Each group comprises
one console wave, so its paired translation can make a group-uniform loop
decision from the reconstructed scalar PC. It retains the memory barriers at
tile reuse and histogram publication. The world profiler records the direct
dispatch dimensions alongside each program timestamp so a fixture can replay
the observed group count. A cold v65/v70 recount kept all 27,888 pipeline
verdicts and all 28,139 call counts. Of 22,139 matched stage-cache entries,
only these three changed DXIL or reflection. Compute coverage is now 905 lane,
300 paired and 53 software-wave programs.

In two 250-second warm world runs on the RTX 5080, the first 60 common world
presents (1762â1821) had p50/p90/p99 intervals of 598.0/1512.3/1809.5 ms on
v65 and 130.5/232.8/528.3 ms on v70. Both runs recorded zero driver resets.
Across 103 pairs of frames with equal dispatch counts for all three programs,
their combined GPU time per frame fell from 736.48 to 20.27 ms.
[Conflict analysis and loop proof](src/shader/README.md#1119-translator-70-single-wave-loop-exits)
## Buffer UAV identities and world refusals

Buffer UAVs carry their host publication identity in the four words of a
native buffer descriptor. A backed scalar UINT buffer view keeps its d16
proof through descriptor copies, heap windows and the bind ring. A guest
copy of an expired publication or a recycled heap slot refuses the command.

Archived direct and ring samples of `2aab0283b6ad1e0a` bound a null
R32_UINT UAV. The ring sample traced back to a 24 MiB PAGED_MIRRORED
placement without a single host backing span. DXGI format 42 alone cannot
identify a recovered command. Raw UAV refusals now count each first failing
slot by cause. [Buffer UAV publication and diagnostics](src/d3d12_xs/README.md#buffer-uav-publication-and-raw-alias-refusals)

## Translator 59 descriptor provenance and scalar d16 stores

The device accepts a backed R16_UINT or R32_UINT buffer UAV for a conditional
d16 store. MUBUF conversion uses the descriptor format and takes channel zero
from the low half of the first VGPR. The host stores that half directly for
R16_UINT and zero-extends it for R32_UINT. An R8_UINT view also needs proof
that channel zero is at most 255 at every store to that binding. The translator
establishes this from constant writes in the same block, without an intervening
EXEC expansion. The four observed R8_UINT programs write 0, 64, or 255.

The highest-count R32_UINT program, `2aab0283b6ad1e0a`, uses the lane model.
It zeros a range of 32-bit elements, starting at twice the first root constant
and writing at most the second root constant's element count. The descriptor
proof checks the type at record time and after a direct descriptor rewrite.
The RTX 5080 replay matched all 4,096 output words, including 125 zeros
written into a canary-filled buffer. Changing the stored bits changed all
125 writes. Both typed-format fixtures matched every byte they wrote.
[Device checks and GPU fixtures](src/d3d12_xs/README.md#scalar-d16-stores-through-uint-views)

The cold recount translated 23,706 of 28,139 calls, an increase of 1,393
over translator 58 with zero losses. The 1,229 previously translating compute
stages retained their execution models. Six newly translating compute cases
use lanes. Six d16 software-wave cases and four named provenance software
waves remain gated pending title-sized GPU timings. The shader bench passed
396 runs, and the negative suite matched all 221 expected outcomes.

## Translator 55 descriptor provenance

A register exchange preserves both words of a descriptor pair, including VCC,
when the intermediate instructions cannot read the exchange or its condition
result. Independent loads of the same kind from the descriptor heap can share
the index selected by the control-flow path. [Shader proof details](src/shader/README.md#descriptor-provenance-translator-55)

The title uses volatile descriptor ranges in all 105 recorded root signatures.
Translator 55 required an R16_UINT buffer UAV at the dispatch's table
entry. The runtime checks direct views again at submission and refuses the
list if a view changed to an incompatible type. Software-wave d16 programs
remain gated on measurements at title dispatch size.
[Device checks and diagnostics](src/d3d12_xs/README.md#scalar-d16-stores-through-uint-views)

The cold recount translated 22,225 of 28,139 pipeline calls, 865 more than
the previous recount and zero losses. Of the gains, 845 clear the sampler
provenance refusal and 12 clear the four-component d16 refusal. Six of the
16 compute gains use the lane model. The other ten stay gated on title
dispatch timing. The RTX 5080 passed all 341 shader comparisons and all
17 d16 binding checks. The negative controls changed both swap outputs and
the post-join sampler output; the two unsafe intermediate reads were refused.

A 200-second prewarmed world run verified the runtime binding decisions with
zero NVIDIA driver resets. The title bound R32_UINT for 87,971 conditional d16
dispatches and R8_UINT for 855. The runtime refused all 88,826. Program
`2aab0283b6ad1e0a` accounted for 81,610 of the R32_UINT refusals. A separate
timestamped run observed 17 completed draws in 60 world frames using pixel
shaders from the previously refused sampler provenance class.

## Warm-cache dispatch in frame 1131

The translator 48 DRED run stopped at compute program `29373bee3ab9f068` on queue 1.
All 16 branches before the native program ends go forward. Its 22,532-byte DXIL
matches the warm-cache entry byte for byte. Each of its 97 backward or self edges
increments a lane index from zero and exits at 64, independently of the bound data.

Root table 0 held a 64-byte raw input, six R16_UNORM Texture2D inputs and a
512-byte raw output. The first input starts at element 8,586,976 of its backing
buffer. All eight descriptor revisions were stable from recording through device
removal. The six texture declarations in the cached DXIL expect unsigned integers.
The breadcrumb records a dispatch in flight. It does not identify a shader instruction.

Translator 49 specializes these six conditional loads for float channels. Each
recorded ring table carries the type evidence from its immutable descriptor
copy. A direct table must promise static descriptors. An unproven slot
suppresses the dispatch and has a named verdict. With six known R16_UNORM
depths, all 128 GPU occupancy words matched the scalar reference. The UINT
control with the same texel bits changed all 128 words.

A later diagnostic froze the seven input descriptors in a private range and
read back the actual constant block and six depth faces on the title queue.
The 1,792 R16_UNORM texels covered two 32Ã16, two 32Ã8 and two 16Ã8 faces.
Replaying the full 64-group dispatch with those inputs reproduced all 128
scalar-reference words in 0.440 ms. A load interpretation mutation with the
same UNORM views changed 128/128 words. Replaying the original integer
program with compatible UINT views of those texels also changed 128/128.

A second warm trace stopped on program `bf239388ca4fc8cf` with 57,600 groups.
In wave32 its reversed scalar constant in VCC_HI supplies carry bits to lanes
26 through 31. Reading those bits directly allows one host thread per native
lane. At 128 groups both implementations matched all 4,608 histogram and
scatter words. GPU timestamps were 0.2720 ms for the software wave and
0.0034 ms for the lane translation on the RTX 5080. The cold recount retained
every verdict across 27,888 distinct pipelines and 21,360 successful creations.

The warmed title later completed this 57,600-group dispatch in 0.218â0.221 ms.
A subsequent DRED trace stopped at compute program `670179dee476d72c` in frame
1706. Eight earlier executions had completed in 49â223 ms. Its first depth
load and its replicated volume store used unsigned declarations with an
R32_FLOAT SRV and an R16_UNORM UAV. Translator 50 pairs the LDS-staged load
and the replicated store in one table. It checks independently for a backed
float Texture2D SRV and a backed float Texture3D UAV. The four R32_UINT atomic
UAVs retain their integer declarations. A synthetic dispatch through the
translated load, LDS and store reproduced all 32 expected halfwords across
eight slices. Version 50 retained every version 48 cold translation verdict.
For DRED investigations, `XL_D3D_DRED_CHANNELS=1` records up to 64 distinct
program, slot and format mismatches.

An indirect dispatch of `c68744cb4d898807` stopped at breadcrumb 103/159 in
frame 1279. Its signature executes one 12-byte dispatch record. A subsequent
pre-submission inspection retained all 60 bindings. Its integer Texture2D
input used R32_FLOAT and its two integer volume outputs used R10G10B10A2_UNORM
and R11G11B10_FLOAT. The runtime now checks reflected integer 2D reads and
volume writes for known float descriptors. Requirements are grouped once per
program in 64-slot words. A direct-table and ring-table GPU test wrote the
expected witness through each compatible dispatch and preserved the canary
when only the output format changed. For offline inspection,
`XL_D3D_DRED_STOP_PROGRAM=1` ends the run before submitting the program
selected by `XL_D3D_DRED_PROGRAM`. CPU-visible indirect words sampled then
precede queued GPU writes.

With the channel checks active, queue 1 again stopped in `670179dee476d72c`,
in frame 1229. Its 28 recorded bindings included a backed R32_FLOAT depth
input and R16_UNORM volume output. Seven earlier executions finished in
51.38â190.94 ms. Five native loops control this pass. The outer counter runs
four times. A scan uses two R16G16_UINT endpoints shifted right by five,
giving at most 2,048 iterations. The fractional step starts at zero and
exceeds one on the tenth addition of binary32 0.1. The other loops traverse
a bit interval and remove set bits from nonzero 32-bit masks. The breadcrumb
alone cannot identify which work occupied the device at removal.

A fenced snapshot immediately before one completed execution contained
1,025 scan ranges, each admitting at most one step, and 1,497,600 zero scan
words. Of 691,200 volume-mask texels, 13,120 contained 31 set bits and the
rest were zero. The populated texels occupied four slices. This records
the inputs of a completed invocation. The stalled invocation's inputs
remain unknown. The last production DRED run also exhausted the default
196,608-entry descriptor ring 11,030 times.

The last capture in that run showed the white âNINE MONTHS AGOâ prologue
card at frame 1226. A separate 45-second warm run without DRED reached
1,181 frames and its launcher limit with zero driver resets. Frames 901â1181
had a 33.35 ms median and 110.75 ms p99, with 68.92 stand-in omissions and
29.03 pending-pipeline omissions per frame. Those timings cover loading.

A no-DRED control doubled the descriptor ring to 393,216. One recording held
311,552 entries, the ring failed 15,976 requests, and the device was lost at
frame 1287. The NVIDIA System event immediately preceding event 153 reported
`SKEDCHECK05_LOCAL_MEMORY_TOTAL_SIZE failed`. The same exception occurred
during the original testing period. The event carries no program address.

Translator 52 places a compute software wave's register rows and cross-lane
snapshot in group memory when one host invocation owns the entire group,
the rows need at least 4 KiB, and the total including native LDS fits 32 KiB.
The original depth program, the LDS volume program and the indirect program
went from 6,400, 12,416 and 16,384 bytes of private DXIL arrays to zero.
Their group allocations are 6,400, 12,928 and 16,384 bytes respectively.
The original depth program still matched all 128 words with the captured
inputs. Changing the load interpretation corrupted all 128.

In 17 warmed GPU dispatches of the captured depth shader, the median fell
from 0.274112 to 0.157824 ms. The version 52 bench passed 335 comparisons
and the negative suite matched all 171 expected outcomes. The cold census
retained all 21,360 successes and every verdict across 27,888 pipeline keys.
195 of the 1,160 successful paired compute stages changed DXIL. Every one
retained its execution model.

The process running `xswarm` used to save when its shader builders ran out of
jobs. One version 52 replay returned success with 5,347 jobs still queued
for host compilation. Warm-up now waits for a verdict on every submitted
pipeline before saving. A compiler that exceeds the existing memory budget
is recorded by key. The current warm-up reports incomplete, and a subsequent
warm-up can apply the saved stand-in verdict.

With the host queue included, `xswarm` read 98,164 journal records and
finished all 27,980 submitted pipelines in 740.2 s. It reported 20,487 real
verdicts and 7,493 stand-ins, with zero missing stage blobs or queued
host compiles. Two keys for program `8c861c8f2a6a8b71` hit the existing
named compiler-memory refusal from prior runs. No new compile parked.
The full build, shader suites and warm-up recorded zero driver resets
after the switch to the main tree's `gpurun`.

In the exclusive version 52 DRED run, the original depth dispatch retired in
0.1977 ms. Frame 1128 showed severely corrupted fragments of the 3D prologue.
The device was lost again in `670179dee476d72c` at frame 1130, with no page
fault, backed float views and no private DXIL arrays in that program. The four
earlier retirements of this 8,160-group pass took 12.65â174.75 ms. Nine
dispatches of `f08d0079ef441f30` took 473.25â549.23 ms. Forced lane lowering
of both programs refuses whole-wave EXEC changes. They now produce separate
named stand-in verdicts when the runtime would use the software-wave model.
The shader census still includes their translated code.

With both refusals active, the exclusive no-DRED run presented through
frame 1625 at 204 s with zero driver resets. The prologue remained severely
corrupted. The sampled late cadence was about 2 fps. Frames 1201â1500 had
p50, p90 and p99 in the histogram's 200 ms overflow bin and a 1,222.84 ms
maximum, with 2,513.11 stand-in and 164.93 pending omissions per frame.
The descriptor ring reached 196,608 entries and failed 257,604 requests
by frame 1500. The title exited at 207.7 s with CPU breakpoint status
`0x80000003`.

An exclusive debugger run with the same refusals reached its 340-second
launcher limit with zero resets and no breakpoint. At 334 s, frame 2582
still showed movement and camera controls over black. By frame 2400 the
ring had failed 843,866 requests, and the preceding 300 frames omitted
6,520.34 operations per frame while pipelines were pending. The breakpoint
from the normal-priority run remains intermittent.

## Translator 48 bounded buffer reads (2026-12-01)

Shaders can read bounded scalar tables embedded in their program bytes. A
symbolic PC pair can pass through separate SGPR copies and use numeric VCC
words for the vector descriptor. Scalar loads keep the in-bounds dwords when
a read reaches the end of a table.

Proven computed raw buffers use the existing title address directory. A
scalar descriptor supplies its runtime address and byte count after the
shader proves zero stride. Vector reads require raw controls and alignment,
and check the complete payload. The raw window continues to count bindings,
refusals and publications. [Shader lowering and proof details](src/shader/README.md#embedded-and-computed-buffer-reads-translator-48)

The cold recount translated 21,360 of 28,139 recorded calls. All 21,292
previous successes held. Embedded tables account for the 68 gains, including
39 compute and 29 graphics calls. Computed buffer and image consumers now
name the layout proof they need.

All 332 shader comparisons passed on the RTX 5080. The title reached loading
art, then lost the device at frame 1,562. The only partially completed DRED
list stopped at a 92-group mesh dispatch. Its mesh and pixel DXIL are both
byte-identical to binaries in the translator 46 cache. The run recorded zero
raw-window bindings and one NVIDIA event 153.

## Warm-cache compute dispatches (translator 46)

In a translator 44 world run the descriptor bind ring exhausted its available
entries in frame 1129. In frame 1130 both queues with a dispatch in flight had
bound the layer's null block at root parameter 1. Program `466162272fb3de11`
reads dimensions from the first raw buffer in that table. A zero divisor and a
positive numerator can produce infinity. Converting that upper bound to uint
yields `UINT_MAX`, which the shader's incrementing uint must exceed to exit.
Thirteen recorded compute programs contain the same unsigned inner-loop test.

Translated compute pipelines now record which view tables they use. A direct
or indirect dispatch runs only when those tables were served from the current
heap or its bind ring. Skips have a separate verdict. The binding check uses
two 64-bit masks and reads no resource contents. A separate correction advances
the translated branch target on ordinary nested-loop fallthrough so a one-trip
inner loop reaches its outer latch.

In the second 200-second test the warmed program passed DRED's descriptor
checks in frames 1129 and 1130. The list refused its missing table beginning
in frame 1131. A different wave32 dispatch, `bf239388ca4fc8cf`, was in flight
at the next device hang in frame 1177. Its shader uses a raw buffer atomic,
while its bound UAV was a typed R32_UINT buffer. The DRED snapshot establishes
that incompatibility. Its contribution to the later hang still needs a test.

## Translator 45 immediate samplers (2026-12-01)

Translated graphics and compute pipelines share immutable sampler slots within
their existing descriptor table. Pixel and pre-raster stages can use different
states at the same native ordinal. The command recorder compares one table
base and the GPU uses fixed sampler registers. Recorded lists keep their
descriptors across any number of submissions.

The cold census preserved every translator 44 verdict, with 21,292 of 28,139
calls translated. Among the complete records, 6,439 request an immediate sampler.
They contain 22 raw sampler states, 98 sets and 150 register layouts, with
one to eight states per pipeline. Replaying all 150 layouts used 269â323 of
the 1,920 private slots across three orders. The RTX 5080 bench passed 317
comparisons. Wrong-table and wrong-border controls both changed the readback.

The initial 200-second run wrote 160 slots for 17 host states and counted
zero allocation failures. It requested 22 states across 150 layouts. The
startup composite stayed black because its implicit anisotropic sample was
refused.

The follow-up admits the title's anisotropic filter through the corresponding
D3D12 sampler and admits the SDK-cooked zero Z-filter forms for ordinary
linear volume sampling. The RTX 5080 bench passed 318 comparisons. The
follow-up run drew the startup composite and reached the copyright screen,
where the input script left Copyright selected. The last 300 complete frames
there issued 43 draws and one dispatch per frame with zero stand-in or pending
draw skips. It used 140 of 1,920 slots without exhaustion. Prologue rates
remain unmeasured with this change.

[Sampler state and binding details](src/d3d12_xs/README.md#immediate-sampler-tables-translator-45)

## Translator 41 (2026-12-01)

The software wave handles LDS byte and halfword stores and loads, including packed
destination halves and signed byte reads. A single software wave merges the selected
bytes directly. Multiple waves use an atomic masked update so independent writes to
two halves of a dword survive. The lane loop stays rolled when static expansion
would duplicate at least 2,048 lane-register entries.

The two former sampler pipeline runaways completed in the 16-pipeline replay.
The host compiler used 163 and 195 MiB for them under the 1 GiB cutoff.
The cold census translated 21,210 of 28,139 calls. All 21,172 previous successes
held. The 38 gains include 33 scalar formatted stores that still need the bound
view check and five LDS programs.

An otherwise ambiguous scalar d16 buffer store can specialize to `R16_UINT` for
one fixed compute UAV table entry. A dispatch requires a descriptor written or
copied through the module, a direct table bind, and an original root signature
that promises static descriptors. Other view types or bindings keep named
refusals. A scalar left shift propagates the operands' validity windows to the
destination and SCC, preserving the check at later consumers.

In 50 recorded graphics probes, 44 passed the shift check and reached a partial
scalar offset at `s_load_dwordx8`. Those loads still require a proof for the
address on every path that uses it. Cube samples still require proof of face
selection, seam filtering, wrap and array shape.

In the title run, all 40 immediate-sampler blocks filled. The graphics path
reports block allocation failures under its missing-static-sampler verdict.
The last 300 reported frames had no skips for the newly supported LDS opcodes.
The scalar d16 workloads still produced 366 skips per frame because the title
tables did not satisfy the static UAV contract. The Prologue title card
appeared, and the last capture was black apart from the overlay.

## Translator 37 (2026-12-01)

Two recorded world compute shaders use ordered FP16 three-input minimum and
maximum. The translator selects the original half bits so signed zero and NaN
payloads survive. Both shaders clear the minimum and maximum checks. One now
compiles through DXC and the other reaches a named `ds_write_b16` refusal.
The cold DXC census preserved all 21,172 successes out of 28,139 pipeline calls.

Two wave32 PSOs with eight root UAVs and three DWORD constants crossed the
1 GiB host compiler budget in bounded offline replays. The large software-wave
lowering now keeps its lane loops rolled. Both PSOs compiled with the same root
layout and dispatch dimensions. The final DXIL replays took 1.08 and 1.30 s
inside host PSO creation, with peak process commit of 240 and 313 MiB.

Translated compute pipelines can bind immutable samplers made from reflected
constant words. The sampler block stays in the visible heap and command lists
rebind it after root or heap changes. See the device notes for scope and the
separate numerical sampler lookup contract.

## Translator 36 (2026-12-01)

Translator 36 merges the packed light sections from main's translator 33 with
shader12's sampler and wave32 fixes. Packed light sections retain their
`packing_dependent` class and `XS_LIGHT_PACKING=0` control. See the
[shader notes](src/shader/README.md#8b-shader12-immediate-samplers-and-scalar-pairs-2026-11-30)
for the sampler lookup binding contract and the shader12 verification.

- A positive 64-bit literal moved into VCC can supply an immediate sampler.
  The wave model preserves both constant words and uses the static binding path.
- A recorded wave32 compute shader clears a scalar pair before using its high
  dword as a loop counter. Moves of 0 or -1 into an ordinary SGPR pair now
  write both dwords in the lane model.
- Explicit-level compute samples can opt into a GPU lookup for four numerical
  sampler words. The device module still needs to supply the lookup table,
  sampler heap slots and miss counter.

The cold DXC census compiled **21,172 of 28,139** recorded pipeline calls.
That includes the packed pipeline with three light sections and all 24 shader12
gains (16 from sampler literals and eight from scalar pair resets). All successes
in the translator 32 and shader12 censuses were preserved.

## Translator 32 (2026-11-30)

Shader11 handles computed descriptor heap addresses, descriptor words parked in VCC,
three-XOR descriptor swaps, and scalar spills of SCC. The cold census compiled 21,147
of 28,139 recorded calls, 94 more than translator 29, with zero losses. All 23 SCC spill
calls advanced to later refusals. The title's offline metadata can
include a heap base in a synthesized root-constant range. A preceding register-offset
heap load corroborates that base before the translator lowers the computed address.
See `src/shader/README.md`, section 8a, for the lowering and proof fixtures.

## Translator 30 (2026-11-30)

Offline pixel stages can now run the recorded light selectors on a stable packing of one or
two same-primitive quads. The cold count is **21,054 of 28,139** pipeline creations, one gain
and zero losses against translator 29. Pixel stage `02837df6197239b5` uses three packed
wave64 sections. Another 1,115 calls reach the explicit-LOD cube sampler check and 362 reach
scalar-number or lane-mask checks. The ranged and OR-only raster replays match an independent
enumeration of the selected membership. `XS_LIGHT_PACKING=0` restores the whole-wave refusal.
See [the shader packing and replay notes](src/shader/README.md#translator-30-raster-packing-for-pixel-light-selectors).

## Translator 29 (2026-11-30)

The light-loop GPU replay found a covered pixel that visits light 2 when its quad is alone
and lights 2 and 5 with another quad. Both tested ranged selectors (wave32 and wave64)
gave this result. The OR-only selector preserves a contributing pixel's own light IDs in
order, but a noncontributing helper's visits can change. The translator still refuses
these programs. The cold census reproduced all 21,053 successes and every baseline refusal.
Section 10.2 of `src/shader/README.md` gives the input values and the remaining proof obligations.

The cold census compiled 21,053 of 28,139 recorded pipeline calls. All translator 28 successes
still compile. Packed 16-bit image-load coordinates added 170 graphics calls, the independent
wave32 `VCC_HI` mask added seven compute calls, and typed d16 stores added two compute calls.
The wave32 sampler literal and compact mesh output declarations expose later refusals in 42
compute and 24 graphics calls. All existing wave-packing and cube-sampling refusals held.
The warm census reused all 51,779 stage results in 5.2 s with identical verdicts. The full
shader bench passed all 255 GPU comparisons bit for bit.

Another 505 graphics calls and 65 compute calls need d16 view-type evidence. The translator
reflects the required channel type and store width for the device module to validate. Mesh
signature component masks now contribute to the keys of both linked stages. See the cshader1
recounts and cache notes in `src/shader/README.md`.

## World-load device-loss journal (hang)

With `XL_D3D_DRED=1`, the journal keeps the host descriptor fields, resource identity and
destruction sequence for reflected table bindings in recorded draws and dispatches. It compares
descriptor revisions at recording, host submission and loss. A changed revision leaves the exact
execution-time descriptor uncertain. The log identifies bounded history misses and lists with
multiple retained recordings of the same command shape. A late memory gate lists pending writes
to its address and the producer fence points.

`XL_D3D_DRED_PROGRAM=<hex compute key>` logs the first submissions of that program. A known
SRV/UAV class, raw-buffer or Texture2D dimension mismatch stops that diagnostic run before the
batch reaches the host. The bounds and DRED-view harnesses exercise adjacent title allocations,
descriptor copies and actual host resource destruction.

The direct-queue world-load failures have included a 16x16 compute dispatch and a
52-group mesh dispatch. The latter's two native wave64s reached different static host
group barriers. The mesh translator now merges complementary barrier sites when every
path goes through one, publishes mesh counts at a common join, and culls primitive
indices outside the vertex range. On the captured mesh program all four resulting host
barriers dominate the only return. The previous translation had five barriers, of which
only one dominated the return.

The compute shader's inline constant-buffer binding requires a raw view spanning
240 bytes. A guarded run found a BC3 texture in that slot. The compute inputs in a later
run were float32 textures and the output required typed UAV-store support. Diagnostic
float input variants can be prepared offline with the shader CLI. For compute, set
XL_D3D_DRED_FLOAT_TABLE to root:hex-mask alongside the compute watch key. For mesh, set
XL_D3D_DRED_MESH_TABLE to original-signed-program:root:hex-mask. Both require DRED and
a cached translation. The submission journal checks the observed descriptors before use.
The guarded run submitted the measured compute program twice with matching descriptors.
It then exited with a CPU access violation in a title list traversal at +0x4e9b4b2.
There was no driver reset in that run. The last captures showed loading art and dark frames.

### Deferred writes during world load

The memory named by a submitted queue value or timestamp can be remapped before its fence
completes. Queue writes now hold the physical destination at submission and release it after
the store. DirectStorage address requests already held the bytes. They now report remapped
writes by the original physical page and journal only the byte count the decoder produced.
The remap controls are in the XMem queue_word and DirectStorage harnesses.

XL_MEM_TRACE records file-read calls, first and last watched pages, completed storage writes
and the physical owners of deferred queue words. XL_D3D_RESOURCE_HISTORY with DRED records
graphics object lifetimes, console footprints and first-page homes. A footprint of zero is
unknown. XL_D3D_DRED_MESH_GROUPS selects a measured mesh dispatch by its X count with Y and
Z equal to one. A completion line records the queue progress fence after that submission.
The launcher can print only fatal AVs with XL_DEBUG_FAULT_SUMMARY=1. For an RDI-owned list
traversed in R15, XL_DEBUG_FAULT_LIST=<fault RVA>,<head offset> (hex) reads the stopped
process at second chance and reports whether it could follow the head to the current node.
A zero fault RVA allows the same snapshot at any fatal title AV, including duplicate traversal sites.

A second traversal at title+0x50b89a2 uses the same list layout and helper. One fatal
cursor there was 0x5841026a0000001c. Its owner's head slot belonged to a committed
SHARED_CACHED range. The captured queue-word and file/storage traces contained no write
to that slot. The list nodes can reside elsewhere.

At the original +0x4e9b4b2 stop, walking the frozen list found one valid predecessor.
Its link at 0x81fdff98 was byte 24 of an inline CBV slot in the paged shared buffer.
The high dword 0x5841026a matches the layer's old CBV cache stamp exactly. Binding an
inline view wrote the stamp into the title's node. Other title slots showed the same
signature. CBV binding now reads 16 bytes. Explicit creates and copies publish 16 bytes
and cache full values, slot indices and generations in a private per-heap array capped
at 48 KiB. The harness reconstructs the old bad pointer and checks a live link through
creation, copying and drawing.

A separate startup fault dereferenced the tile-mapping queue's null command list in
home::target_realize. Initializing the queue now holds the tile lock and publishes the
queue, allocator, closed list, fence and event together. The tile-queue-retry mode of
xmem_vram_test injects a failure after allocating the queue and allocator. It checks
that no partial state is published and that a fresh attempt succeeds.

## World-load queue scheduling (removal3)

The title creates a direct queue, four compute queues, and a copy queue. D3D12 may put direct and
compute queues with the default creator ID into the same hardware scheduling group. The layer now
supplies a distinct creator ID for each title direct or compute queue at creation. Their existing
fences continue to order dependent work. The host-call test checks creator IDs, copy queues, and
error propagation. The runtime logs the adapter's grouping capability and each queue's creator.

On the RTX 5080, one scripted run with five distinct creators reached a logo at 100 seconds and
then lost the device with `DXGI_ERROR_DEVICE_HUNG`. No world frame was confirmed. Windows logged
three nvlddmkm 153 events. DRED's only partially completed list was on the direct queue at
command 21 of 69. The journal identified a single 16 by 16 compute group. Its cached DXIL has
an acyclic entry point, and all nine group barriers dominate its sole return. DRED captured the
table indices but no descriptor contents or resource lifetimes at execution. The cause of this
hang and the recording call behind removal2's synchronous pipe-3 failure remain open.

## Translator 28 (2026-11-30)

The cold census compiled 20,874 of 28,139 recorded pipeline calls (19,897 graphics and 977 compute).
Compared with fix22, 95 more calls compiled and every previous success remained a success. Descriptor
fields account for 64 gains, image atomics for 28, and condition-code handling for three. Another
502 graphics calls moved from an image atomic refusal to a 16-bit typed buffer store refusal. Of
shader10's 147 lowering-only gains, fix22 already compiled 48 and its wave-packing check still
refuses four. Translator 28 compiles the other 95.

The translation cache combines the content and compiler keys from verify24 with fix22's XSC4
reflection and full arithmetic-mode inputs. The warm census reused all 51,779 stage results in
4.2 s with identical pipeline verdicts. Both recorded pixel light-loop programs still refuse
unproven wave packing, and explicit cube sampling still refuses. See sections 0, 10.2, 10.6 and
10.7 in `src/shader/README.md`.

## Newest state (2026-11-30, morning)

Translator 24 merge verification (`verify24`, 2026-11-30): 21,572 of 28,139 recorded pipeline calls
translated from an empty stage-cache directory. Compared with shader9, 66 more calls translated and
every previous success remained a success under the legacy key. All 2,921 unit checks and 234 GPU
comparisons passed, with 101 numerical mismatches, seven refusals and six matches in the 114 mutation
controls. The GPU tests caused zero NVIDIA event 153 resets. Artifacts are in `xl-scratch\codex\verify24`.

Translator 25 keys the shader cache by translation input bytes and effective options. All 17 previously
identified cache-dependent graphics rows refuse under v24 with caching disabled and under v25 with
both cold and warm caches. The corrected census compiles 21,551 of 28,139 calls. Cache-disabled replay
confirmed that 35 v24 successes and 14 v24 refusals came from the legacy key. Warm v25 reused all
51,779 stage results in 7.1 s with identical verdicts. See `src\shader\README.md`, section 0, for the
cache identity rules.

The start screen ("KONTOAUSWAHL (Y)  PLAYER (A)") is lit without any switch: table constant buffers and structured
buffers are read raw (translator v13, merged from rawcb; no per-bind copies, the stopgap XL_CBV_COPY is gone). Shader
translator: 18,331 of 28,139 recorded pipelines. Next, in order: (1) green frames during the intro video: NOT a shader
bug, the video's CPU-filled placed planes are never uploaded; needs placed textures through the texture path plus xmem
X4's CPU write watch (design on branch x4, docs\unified-memory-design.md; d3d12_xs README, Open); (2) one Fable audit
bundling pic (identity writes into title descriptor bytes, sync at bind, sampler block registry), tex2's lock changes,
gfxpipe and rawcb; (3) fewer programs in the shader wave model (DXIL size, 17-65 s driver compiles); (4) AOT warm-up
measured end to end; (5) GPU cost of raw loads vs. constant-buffer loads not measured; xmem_vram_test step B hung the
GPU once while other GPU tests ran in parallel (rerun alone passed). Usage budget: 250 USD until 2026-12-04, 2-3 agents
at a time. Overnight results: xl-scratch\nightly\summary.txt (tools\nightly.ps1).

Branch `lost` (2026-11-30): the device loss after the legal screens was our host-texture leak (16.5 GiB of textures no descriptor showed, eviction off); now swept, budget-capped, and AllocateFromCommandAllocatorX / DispatchX / raw UAVs are written. A TDR remains at ~220 s under system-commit exhaustion: src\d3d12_xs\README.md, "The device loss after the legal screens".

Branch `onehome3` (2026-11-30): P1 opened 8,192 section subview heaps with exact aliasing on the RTX 5080.
The 59.45 ms open p99 and a device loss during remap churn require whole-group pinning. The texture valve
read back 8,724 slot-less images and restored six in the game, with zero budget refusals. The world load lost
the device at frame 1,353, with 13,250 MiB of a 14,390 MiB VRAM budget in use. DRED stopped on the same compute
program identified in branch `fault`. See unified-memory design 16.11â16.13.

Branch `vramtarget` (2026-11-30): the world-load sample at frame 1,200 used 7,475 MiB of local VRAM
with 4,440 MiB streamed, down from 12,458 MiB with 4,485 MiB streamed on onehome3. The last sample, at
device removal on frame 1,239, used 7,994 MiB against a 7,993 MiB target and a 15,209 MiB budget. The
worker demoted 2,409 MiB of cold host textures and immediately returned 9,788 placements whose first
upload found an unmapped title page. Repeated attempts count in that total. The run logged zero VRAM
budget refusals and zero driver event 153s. Eighteen restores completed, the slowest in 1.35 s.
Gameplay and restore timing beyond world loading remain open. See `src\d3d12_xs\README.md` and
`xl-scratch\codex\vramtarget\REPORT.md`.

## State and hand-off (2026-11-29, before a reboot of the PC)

User priorities (in order): clean memory management, VRAM management, efficient frame times (short, even), a clean
build; no shortcuts for an early picture; an earlier layer facts only as facts. Rules for every agent: `CONTRIBUTING.md`.

Main runs the title through start-up to its frame loop: memory, DirectStorage, audio, offline runtime (no host UI),
input (own GameInput, pad scripts), presentation into the title's window at a paced 30 fps, no GPU resets; the picture
is still black (most draws are stand-ins: the translator's offline-pipeline work is in progress; page-mapped memory is
not GPU-visible yet). Shader translation: 15,979 of the 28,139 pipelines of a recorded start-up translate and compile (shader4 branch).

Branches in flight when the PC was rebooted (each has a hand-off note in its own README/doc; merge after a review):
| branch (worktree `<workspace>\xl-<name>`) | task | notes |
|---|---|---|
| `shader4` | translator: offline graphics/mesh pipelines, refusal classes by count | merged up to 98180a9; merged up to 37e02ac; 15,979 pipelines on the branch; next by count: the null test of descriptor words (gs 1,815), heap descriptor reload (cs 923, ps 718) |
| `pagemap` | PAGED_SHARED / PAGED_MIRRORED GPU-visible (xmem X3, D7) | also audit findings 4, 9, 11, 13 of `xl-scratch\audit-gpumem\FINDINGS.md` |
| `vramhome` | GPU-written memory homed in VRAM (step B), aliased render targets (4.1 GiB today), VRAM owner, D3D12MA evaluation | |
| `detile` | texture de-tiling at memory speed, texture creation off title threads | also audit findings 1 (critical), 2, 3, 5-8, 10, 12, 14 |
| `dstor` | DirectStorage: batching, direct reads, GPU decompression / GDeflate cache evaluation | the cache's disk size is the user's decision |
| `pcache` | pipeline library versioning, ShaderCacheSession, dedup, AOT warm-up | |
| `cache2` | audit 3, 4 (storage, pcache saver), 6, 13, 15; pipeline journal + xswarm warm-up | full warm-up time and the start after it not measured yet (d3d12_xs README, Persistent caches) |
| `sync` | queues, allocator pools, enhanced barriers, retirement, GPU timing CSV | |
Also open: a Fable audit of each of these after they land (concurrency/memory/ABI), and input audit finding 15 (minor).

Where each branch stopped (all committed, none merged except shader4 up to 98180a9; read the branch's own note first):
- `pic` (2026-11-30): the start screen reaches the presented frame (then with the stopgap `XL_CBV_COPY=1`, removed by rawcb):
  `XL_FRAME_DUMP` (one frame taken apart), descriptors the title copies itself, tables read beyond their declared
  length (also the windows), immediate samplers as a sampler table, typeless buffer views raw, capture in the present
  list. Translator need: table constant buffers and structured buffers as raw reads. src\d3d12_xs\README.md,
  "The first picture".
- `gfxpipe`: offline graphics and mesh pipelines are host pipelines (`src/d3d12_xs/xs_gfxpipe.cpp`, README there):
  13,666 of 25,450 real, 31 draws per frame on the host (was 1), derived pipelines built at first bind, compiles on
  4 compile threads gated by the system's free commit; xstest --offline bit-exact (vertex and mesh). Picture still
  black: 1.3 draws/frame need immediate/static samplers, D16_UNORM_S8_UINT has no host format.
- `shader4` acb7975 (merged): omod fixed and proven; 16-bit interpolation proven (packed high halves included); f16
  rounding modes; s_bfm as numbers; descriptor words read as data; 15,979 of 28,139 pipelines translate. Next by
  count: the null test of descriptor word 1 (mesh 1,815), heap descriptor reload (cs 923, ps 718), dim-3 sampling on
  Texture2D (ps ~1,800): src\shader\README.md Â§9.
- `pagemap` (main merged in): page-mapped memory GPU-visible with zero copies (`src\d3d12_xs\xs_paged.cpp`: xmem's
  homes opened as host heaps, runs of slots as regions); the game: 0 unresolved binds (was 3.0 per frame), 0 CBVs and
  raw SRVs without a host buffer (were 23,612 / 3,579 in 1,800 frames), placed buffers 20 left (were 129); audit 4, 9,
  11, 13 fixed with tests. Note: docs\unified-memory-design.md Â§14.6, src\d3d12_xs\README.md "Page-mapped memory".
- `vramhome` (main 7ea65c7 merged), run in the game: the 2.2 GiB WC pool in VRAM, placed in 44-58 ms (bottom-up ASLR
  off for the title, xmem holds 2..4 GiB); targets on the pool's own tiles and keyed by physical page (GPU blocks
  4,232 -> 592 MiB, 2,586 MiB saved; process VRAM 4,533 -> 4,182 MiB with the pool in VRAM; spill 0); xcrdapi decodes
  BAR destinations in scratch; BAR reads through the GPU; M1 census: the title never reads the WC pool (step B stays
  on); D3D12MA not needed. Note: docs\unified-memory-design.md 14.7.1 (open: process commit 11-24 GiB per run).
- `detile` f79c7e0: own de-tiler, proven byte-exact against xg_xs (3,380 descriptions), start-up set 905 ms -> 8-12 ms;
  host textures made on the worker; audit 3, 5, 7 fixed, 1 and 2 partly, 6, 8, 10, 12, 14 open; main not merged.
- `tex2` (2026-11-30): audit gpumem 1, 2, 6, 8, 10, 12, 14 and audit2 2, 4, 5, 7, 16 of the texture path done, each
  with a harness test (src\d3d12_xs\README.md, texture section); main 7ea65c7 merged; game at main's level.
- `dstor` e18d971: counters, polite polling, worker priority (synthetic frame p99 27-44 -> 12-13 ms); GDeflate verdict:
  only for GPU destinations; full cache ~128 GiB disk + 6 CPU-hours: the user decides after a GPU zlib decoder is
  measured. Doc: docs\directstorage-design.md.
- `pcache` 54e1acd: versioned crash-safe memory-mapped pipeline cache; static-sampler slot finding confirmed on driver
  621.14 and keyed; ShaderCacheSession evaluated and not used; AOT warm-up not built; main not merged.
- `sync` 8f24386: present ring (no CPU wait), queue fences, retirement, barrier batching and the barrier table, GPU
  timeline (XL_D3D_GPU_TIMING); merged with main but not built since; next: build, debug layer, ab.ps1.
- `input3`: `input_test` no longer depends on scheduling (it failed 6-17 checks under load and stopped build.cmd):
  20 of 20 runs pass under 16 busy threads at normal priority, 20 of 20 idle (see "Input", Tests).
- `sync2`: audit merge4 findings 1, 2, 8-12, 17, 18 fixed, each with a test that fails before and passes after
  (`xstest --barriers`, `xstest --sync`, `xlaunch_test`); every translated barrier shape valid on direct, compute and
  copy lists (debug layer silent); timed-out waits never reuse lists in flight; xlaunch keeps the run lock until the
  game has ended and returned its memory; build.cmd runs the deterministic module tests (about 8-9 min for build and
  tests at Idle priority on a busy PC). See src\d3d12_xs\README.md, "Queues, submission and synchronisation".

Known machine state: about 125-130 GiB of system commit were held by no process before the reboot, leaked by
`OpenExistingHeapFromFileMapping` probes (now forbidden); after the reboot measure CommittedBytes once with nothing
running, so later runs can be compared.

## Idea
The title's executable is an ordinary x64 Windows image. It is started by the HOST's own loader, and the seven
console modules it imports are ours, built against the console SDK's own headers:

| Module | Calls | State |
|---|---:|---|
| `xmem.dll` | 13 | heap + virtual memory work; physical pages and mappings: to write (the core of RAM use) |
| `d3d12_xs.dll` | 4 | started (`src\d3d12_xs\README.md`): device, queue, lists, fences, heaps, committed resources, pipelines, `PresentX`, frame events on host D3D12; a test title draws through it. Title memory, page mappings, shaders: to write |

| `xmem.dll` | 13 | written and measured: see "Memory" below (physical pages, mappings, pools, heaps, what other modules ask) |
| `d3d12_xs.dll` | 4 | placeholder; the D3D12.X device, lists, queue on host D3D12 (Agility SDK): to write |
| `xcrdapi.dll` | 1 | written: DirectStorage with zlib (ours), BCPack (the SDK's PC library), swizzle, fences, a shared worker pool; see "DirectStorage" below. Page lists wait for an export of the memory module |
| `xg_xs.dll` | 2 | the console SDK's PC build, loaded from the installed SDK |
| `acphal.dll`, `chad.dll`, `xapu.dll` | 19 | written: APU heaps, SHAPE contexts, IAcpHal; Opus decode (XApu); XDSP convolution/FFT; see "Audio" below. XMA decoding is a TODO |
| `xlrt.dll` | - | ours, not imported by the title: its drives, which console it is, the lead to our runtime front |
| `xgameruntime.dll` | 7 | ours in front of the host's game runtime: users, saves, package, store, UI, network ours and offline (deny-UI); XAsync and queues the host's |

Everything else the title imports (CRT, kernel32 API sets, winhttp, ws2_32, mfplat, gameinput) the host has.
More is asked for at run time by name (the game runtime's interfaces); the log shows each as it comes.

## Layout
- `src\common\xl.h` logging and `XL_STUB` (a call not written yet says so and answers 0)
- `src\xmem`, `src\stubs`, `src\launch` (xlaunch: copies the exe beside our modules, starts it with the game folder
  as working directory, never writes the game folder)
- `src\shader` the shader translator (`xshader.exe`: dump, disasm, translate, census); its own `README.md` holds the
  container format, the entry ABI, the design and the proof of each
- `src\input` `gameinput.dll` (the console's GameInput: one pad fed by real controllers, keyboard+mouse, a pad
  script), `input_map.txt` (keyboard/mouse table), `scripts\*.pad` (pad scripts); see "Input"
- `tools\pe.py`, `imports.py`, `census.py` development helpers (what an image imports; what is the console's)
- `build.cmd` builds into `run\` with the VS 2022 build tools; `GDKX_INC` names the console SDK's include folder
  (default `<workspace>\gdkx-ref\sdk\include`). The SDK's files are never copied into this tree.
  It then runs the deterministic module tests (xstest picture / --barriers / --sync, xcrdapi_test, detile_test quick,
  xmem_vram_test --cycles 3, xlaunch_test and the audio/input/shader ones); their checks wait for states,
  bounded, so that an Idle-priority build on a busy PC passes.
- `..\sdk\` downloaded public SDKs: Agility SDK 1.620.2, DirectStorage 1.3.0, DirectX-Headers, NVAPI;
  `..\thirdparty\streamline-2.14.16` (DLSS, frame generation).

## What the console SDK already gives us on a PC (found 2026-11-29; extracted to `gdkx-ref\sdk\devpctools`)
The SDK's "devpctools" are PC builds of console libraries, meant for content tools. Loaded from the user's local SDK
folder at run time (never copied into this tree or shipped):
- `xg_xs.dll`: the complete texture layout library (27 exports, incl. the two the title imports and
  `XGShuffleTextureBufferForDirectStorage`): exact layouts without code of ours.
- `BCPack.dll`: `BCPackDecompress`, the decoder for DirectStorage's BCPack option. `XBTC.dll`: texture compression.
- `d3d12_xs.dll` + `xgs12_pc_xs.dll` (+ pdb): the console's user-mode D3D12 driver built for the PC, with a
  null-GPU mode. The vendor's whole object model without hardware: the oracle for our device's layouts and
  answers, the root-signature (de)serialiser, and possibly a seam for another architecture (being investigated).
- `aco_xbox.dll`, `xdxc.exe`, `dxcompiler_xs.dll`, `xbsc_xs.dll`, `PhSO_pc_xs.dll`: the console's shader compiler
  and pipeline cooker (HLSL -> native console code) and, in `aco_xbox.dll`, a DISASSEMBLER of cooked payloads and
  functions that enumerate a container's parts: ground truth and a test bench for the shader translator.

## Design rules (what "faster" has to come from)
1. No serial translation thread: a console command list is recorded straight into a host command list on the thread
   that records it; submission is the host's.
2. Title memory that the GPU reads is not watched and copied page by page: buffers live in memory both sides see
   (host heaps the CPU can write; one copy at most, at a known point), decided per allocation from the protection
   and XMEM flags the title passes.
3. Physical pages are sections; a mapping is a view. Page-mapping copies of the GPU touch no CPU view.
4. Shaders are translated once, ahead, and cached by hash; nothing is compiled in a frame.
5. Every mechanism has a counter; nothing is "optimised" without a measurement.

## Memory (`xmem.dll`, `src\xmem`, interface `src\common\xl_mem.h`)
Physical allocations of 16 MiB and more use one page group per 1 GiB when the
allocator can reserve a contiguous run of chunk indices (a refused group is
tried again at half the size down to 256 MiB, counted as splits, then single
chunks). The paged worker starts opening the heap as soon as xmem creates the
home and serves homes a title thread waits for first. Archived traces
show three placements that crossed the previous 256 MiB split, including
the 24 MiB d16 UAV. A failed placement now logs its physical run count and
first break once at creation. D3D12 Address1 refused an assembled heap
over adjacent section views because the views span multiple virtual
allocations. Tile mappings onto address-opened cross-adapter RAM heaps
were also rejected. [Memory design](docs/unified-memory-design.md#18-physical-allocation-order-and-placed-buffers)

X4 (branch `x4b`, design 15.8-15.9): the reverse map of title views and the CPU write watch (`xl_mem_watch_add` /
`_end`, journal kind `XL_MEM_CPU_DIRTY`) in xmem; steps C1/C2 in `src\d3d12_xs\xs_texture.cpp`: every texture read arms
its pages, a CPU write re-uploads the texture at the title's next submission (sync thread, tickets the queues wait for
on the GPU, bounded by `XL_SYNC_WAIT_MS`). With the title's texture layout kept (it was dropped) the intro video, the
legal screens and the loading art show real pictures. Open: a device hang in the world load (DRED next run), dirty
textures the title no longer uses are re-uploaded too (10 GiB in the world load). See `src\xmem\README.md` and the
d3d12_xs README "X4 C1 / C2".
Harness: `run\xmem_test.exe test [name] | stress [s] | bench [s] | bench1 | probe` (293,508 checks against a model,
both reviews' cases and design steps 0/1, 0 failed; 10 s of stress from 9 threads: 0 bad reads, 0 leaks; both also with
`GULFSTREAM_XMEM_LAZY=1`). `test <name>` runs one test: the first review's (alias_refs reuse deadlock fault hold pin
placeholders rollback bounds tables lockcalls journal_runs unload edges), the second audit's (stale_alias stale_map
stale_map_gpu holdrace arrays lost journal_race ensure writer_exit commit_race unhold zombie_counter lazyfail exit_stuck
version_spin contracts query_reuse), steps 0/1 (classes sections events limit trace budget ledger). The stale_* tests
fail against a module without the table barrier in release_range (the audit's mutation).

**Second audit of 2026-11-29 (10 findings), what changed** (branch `mem2`): DirectStorage holds every page of a request
from its start to its end (see DirectStorage); an unhold without a hold is refused (compare-and-swap, logged) instead
of wrapping the reference count (#3); commits and decommits measure under the range's lock, so two threads committing
one page count it once (#4: 128 MiB counted for 64 MiB before); the zombie counter is signed and counted inside the
free loop (#5); a lazy view the host refuses on first touch is retried 8 times, then logged (#6); process exit logs
first and takes no lock of ours (#7: it hung on the writers' lock a killed thread held); directory readers check a
pointer against the structs before reading through it and wait on the directory lock after 64 pauses (#8: a
high-priority reader waited 2.6 s for a low-priority writer, now under 0.3 ms); contracts in `xl_mem.h` corrected, a
failed `xl_mem_hold` gives no pointer, `xl_mem_test_inject` works only with `GULFSTREAM_XMEM_TEST=1` (#9); range changes
are counted under the stripe, aliases that change nothing are not journaled, `XMemVirtualQuery` checks the
generation, `phys_ref` cannot overflow (#10).

**Unified-memory design, steps 0 and 1** (`docs\unified-memory-design.md`, section 14 says what was built and decided):
every range has its class (D1) in `xl_mem_info.cls`; committed `SHARED_*` pools are one section and one view
(`range_section`; the title's decommits there are book-keeping); graphics ranges never straddle a multiple of 4 GiB;
range events (`xl_mem_on_range`, `xl_mem_ranges`), `xl_mem_set_pinned`; the title's partition (13,312 MiB, 8,572
with `GULFSTREAM_CONSOLE=series-s`, `GULFSTREAM_TITLE_MB`) is enforced; a governor thread reads the system's commit and the
video memory budget 4 times a second (`xl_mem_get_budget`, pressure levels); the ledger (`src\common\xl_ledger.h`,
`xl_mem_ledger`), the audit (`xl_mem_audit`), the census of the title's ranges and the budget are logged every 30 s and
at the end (`xlaunch` asks for them before it ends a run); `XL_MEM_TRACE=<file>` writes every memory call. Switches
back: `GULFSTREAM_XMEM_SECTIONS=0`, `GULFSTREAM_XMEM_PLACE_4G=0`, `GULFSTREAM_XMEM_VRAM=0`. In the game after 45 s: 36 ranges,
22 of them sections (4,652 MiB), 114,096 pages (7,131 MiB), 161,364 views; the title holds 11.57 of its 13 GiB.

**Review of 2026-11-29 (15 findings), what changed** (branch `xmemfix`): aliases own no page reference (#1); a
range is found as a copy taken under the directory's version plus a generation, mapping calls check the generation
under their stripe, a release passes every stripe (or, for an alias-only table, the alias writers' slots after
`FlushProcessWriteBuffers`) before the range is taken apart (#4); the title's page arrays are copied before and after
`g_phys.lock`, so a fault on them cannot deadlock (#5); the fault handler asks the host whether an accessible view is
there instead of counting faults (#2); `xl_mem_hold`/`xl_mem_unhold` and `xl_mem_page_hold`/`xl_mem_page_unhold`
(by page number, for DirectStorage page lists) keep a page and its chunk; `xl_mem_query`/`xl_mem_resolve`/
`xl_mem_page_here` answers are snapshots (#3); `xl_mem_pin` is true only where the title's CPU can read (#10); the
title's placeholder pieces go back with `MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER`, inexact or misplaced replaces are
refused, placeholders are 2 MiB aligned (#6); a failed exchange puts the old page back, the journal says only what
changed (#7); sizes are checked before arithmetic (#8); FREED entries per run of consecutive pages, the journal's
promise is in `xl_mem.h` (#9); tables of released ranges are kept for reuse (bounded by the most alive at once), the
directory grows to 1 M ranges, an allocation that cannot be recorded is refused (#11); sections are made and closed
outside `g_phys.lock` (#13); unloading puts the title's import and the exception handler back, a failed page-space
set-up refuses page calls cleanly (#12); commits inside a range are whole pages of its size, a decommit with size 0
inside a range is refused as by the host, GPU-only committed memory is host read-write, a provider's memory is not
committed again, the limit cannot go below zero (#14).

**Model.** A physical page (64 KiB, named by number: index + 0x1000, shifted left 4; the title keeps number >> 4 in
21 bits) lives in a 2 MiB section ("chunk", `SEC_COMMIT`). A chunk is made when its first page is allocated and
closed when its last is freed: that is the only commit pages cause, and closing gives commit and RAM back (measured:
1 GiB of pages = +1028 MiB system commit, +0 working set until touched; all freed = back to +7 MiB). Pages are handed
out lowest first so that high chunks run empty; free pages of a live chunk stay committed (counter
`physical_pages_held`). The host cannot give back single pages of a section (decommit on a view is refused), and
the module gives fewer pages than asked when commit runs out, which the call allows. A mappable reservation is a host
placeholder; showing a page is ONE view of 64 KiB (one of 2 MiB in a 2 MiB-page reservation), taking it away one
unmap that leaves the placeholder. What is where is a table of 4 bytes per 64 KiB, read without locks, written under
one of 256 lock stripes (2 MiB of addresses each). The layer has its own view of every chunk (the "window"), so
modules read and write pages without the title's views. `xl_mem_alias` (the GPU's CopyPageMappings and
ClearPageMappings) writes only the table: 0 system calls, 0.002 us a page.

**Why 64 KiB views and not runs** (probe): a view costs 1.1 us to map, 2.2-3.0 us to unmap, 211 bytes of kernel
nonpaged memory and 128 bytes of page table; a 2 MiB view costs the same per call, but each first touch of a host
page of ANY new view is a soft fault of 0.61-0.65 us = 10 us per 64 KiB page. So faults, not calls, are the cost of
a mapping the CPU touches, and a view per run would make every partial unmap re-fault its neighbours (up to 31
pages = 320 us) to save 2 us a page. AWE pages (what the console's own `xmem.dll` uses: it imports
`NtMapUserPhysicalPages[Scatter]`) and large pages would have no faults, but need the "lock pages in memory" right,
which this account does not have (error 1314); AWE also cannot show one page at two addresses.

**Numbers** (9800X3D, 2026-11-29; other agents' work was running on the machine: about +-30 % between runs).

| | us |
|---|---:|
| map one page, first time at its address (cut placeholder + view) | 2.2-2.4 |
| unmap one page (not touched) | 2.9-3.0 |
| map over a mapped page (exchange) | 2.4-2.6 |
| map what is already there | 0.033 |
| run or scatter of 32 pages, map + unmap, per page | 5.6-6.6 |
| `xl_mem_alias` one page / per page in calls of 32 | 0.020 / 0.002 |
| `xl_mem_query` / `xl_mem_resolve` per page | 0.004 / 0.002 |
| allocate 2 GiB of pages in one call (1024 chunks) | 4.2 ms |
| free 2 GiB of pages in one call | 120 ms (see "Open"; since #13 no longer under the lock other allocators need) |

The title's pattern (24 GiB reservation, single pages at random addresses, 2048 kept per thread, 4 threads reading
256 MiB of mapped memory meanwhile):

| | map mean / p50 / p99 (us) | unmap mean / p50 / p99 (us) |
|---|---|---|
| 3 threads, 5,700 maps/s, pages not touched by the CPU | 5.9-8.2 / 3.7-6.8 / 29-33 | 2.4-5.2 / 2.1-5.5 / 9-12 |
| same, CPU touches all 16 host pages of each | 5.1-8.5 / 4.0-7.4 / 19-33 | 13-20 / 13-19 / 25-35 |
| 3 threads flat out (66-125 k maps/s) | 19-38 / 6-35 / 126-152 | 4.7-8.1 / 3.3-5.7 / 26-36 |
| 1 thread flat out (129 k maps/s) | 3.0 / 3.2 / 6.1 | 4.8 / 3.7 / 16.5 |
| lazy views, 3 threads, 5,700 maps/s, not touched | 0.36 / 0.2 / 1.3 | 0.40 / 0.4 / 1.0 |
| lazy views, 3 threads flat out, not touched (6.7 M maps/s) | 0.20 / 0.2 / 0.4 | 0.17 / 0.2 / 0.3 |

Three threads map no faster than one: the host has one address-space lock per process. The readers' rate did not
change beyond its own noise (270-380 M reads/s with and without mappers). A reader that faults in the moment a
view under it is exchanged (the host unmaps and maps; the console exchanges in one step) is caught by the module's
exception handler, waits for the mapping call (its stripe) and continues if the host then shows a view that allows
the access; anything else goes to the title's handlers at once (stress: about 300 such faults in 15 s, none reached
the test). The handler is the first vectored handler only until another one registers as first (review #15, not
changed: there is no clean way to stay first); under `xlaunch --debug` every such fault is also a debug event.

**Lazy views** (`GULFSTREAM_XMEM_LAZY=1`, off by default): the map call only writes the table; the view is made on the
CPU's first touch (exception handler). A page that is only filled by the layer (through the window) and read by the
GPU side never gets a view, a page-table entry or a TLB flush. NOT the default because a HOST KERNEL call that is
handed an address without a view fails instead of faulting (the title's own `ReadFile` into fresh memory): modules
of ours call `xl_mem_pin` first; the title's own kernel calls would need their imports wrapped. Decide after the
title streams: if its mapped pages are mostly GPU data, this removes nearly the whole cost.

**RAM accounting** (16 GiB page space, `GULFSTREAM_XMEM_PHYS_GIB`; nothing is copied anywhere):

| structure | commit | resident |
|---|---|---|
| chunks | 2 MiB each while a page of it is allocated | as touched |
| window (16 GiB placeholder + a 2 MiB view per live chunk) | 4 KiB page table per chunk | 211 B kernel per chunk |
| the page tables of the module (4 B a page, 16 B a chunk, bitmaps) | 1.13 MiB | 4 KiB per 64 MiB of pages ever used |
| table of a mappable or aliased range (4 B per 64 KiB) | 1.5 MiB per 24 GiB | 4 KiB per 64 MiB ever mapped |
| a title view of 64 KiB | 0 | 211 B kernel + 128 B page table (13.5 GiB mapped: 46 + 27 MiB) |
| ranges + directory (up to 1 M; 152 MiB address space) / journal (32768 entries) | 64 KiB steps, high-water mark / 1 MiB (module data) | as used |
| tables of released ranges (kept for reuse, `table_bytes_cached`) | at most the most tables of each size class alive at once | as used |
| pools (`MEM_COMMIT` of the title) | their size, as the title asked | as touched (host zero pages) |

At the title's start: 24 + 24 GiB reserved (no commit), pools 4.6 GiB committed, tables 2.7 MiB.

**How each kind of title memory is backed** (decided when it is allocated, from flags and protection; `xl_mem_info.kind`):

| what the title asks | in this title | backing here | for the GPU side |
|---|---|---|---|
| `XMEM_CPU` pool | flags 0x181, prot 0x4, 20 MiB | private host pages below 2^40 | not GPU memory |
| mappable reservation (`XMEM_MAPPABLE`) | 24 GiB flags 0x21 prot 0x4; the 32-bit graphics range below 4 GiB | placeholder; pages are views of 2 MiB sections | `section` + offset of every page (a heap opened from the section, or tile mappings: a D3D12 tile is 64 KiB like a console page); else read through `here` |
| graphics reservation without access | 24 GiB flags 0x3 prot 0x801 | address space only; aliases are table entries | `xl_mem_alias` / `xl_mem_resolve`; never a CPU view |
| graphics pool, cached + coherent ("onion") | flags 0x183 prot 0x22004: 1.2, 0.6, 0.6 GiB | one page-file section and one view each (design X1; `range_section`), decommits there are book-keeping; `GULFSTREAM_XMEM_WATCH=1` or `GULFSTREAM_XMEM_SECTIONS=0`: private host pages | the graphics module opens the section as a heap (design step 2) |
| graphics pool, write-combined ("garlic"), GPU-optimal | flags 0x283 prot 0x2404 / 0x42404: 2.2 GiB | offered first to the backing provider (`xl_mem_set_backing`: e.g. a mapped GPU-upload heap, so that the title writes what the host GPU reads); else one section and one view as above, NEVER host write-combined (our own reads would crawl) | the provider's address must obey the title's limit (below 2^40 unless it names more bits): a mapped upload heap may lie above it, then open ours instead |
| GPU not cached (0x40000), execute (0x4000-0x10000) | fences, command buffers | private host pages | the layer itself reads and writes these |
| 2 MiB pages | all pools | 4 KiB host pages; `GULFSTREAM_XMEM_LARGE=1` uses host large pages where the account has the right (it has not; and large pages cannot be decommitted in part, which the title does) | |

**Third audit (branch `mem3`, design 14.4)**: the system's commit pressure never refuses the title (only its
partition does; the title stops at its `int 3` on a refused allocation); RELEASING of a replaced placeholder piece
while its memory is there; commits of committed memory charged only for what is new; the audit counts only passes
without a call in flight (per-thread entered/left counts) and finds an injected mismatch under churn; pins cannot
outlive their range; no DXGI before `xl_mem_set_adapter`; bounded log lines for short and failed calls; callback and
context as one pair, unregistering waits for calls in flight; the trace written by the governor only; the title's
protection changes inside pinned pools are book-keeping (the host refuses `VirtualProtect` in an address-opened
heap's view). Tests: `xmem_test test` (group "audit 3", each failed before the fix).

**What other modules use**: `xl_mem_query` (range, flags, protection, kind, page, section, the layer's pointer),
`xl_mem_resolve` (a stretch as spans), `xl_mem_alias`, `xl_mem_pin`, the journal (`xl_mem_epoch`, `xl_mem_changes`:
mapped, unmapped, aliased, written by the layer via `xl_mem_wrote`, committed, released, freed; per range
`range_changes`), `xl_mem_set_backing`, `xl_mem_get_stats`, `xl_mem_hold`/`xl_mem_unhold`,
`xl_mem_page_hold`/`xl_mem_page_unhold`/`xl_mem_page_here`, `xl_mem_pages_wrote`; since steps 0/1 also the class and
`range_section` in `xl_mem_info`, `xl_mem_on_range`/`xl_mem_ranges`, `xl_mem_set_pinned`, `xl_mem_get_budget`,
`xl_mem_report_commit`, `xl_mem_on_pressure`, `xl_mem_set_adapter`, `xl_mem_ledger`/`xl_mem_ledger_baseline`,
`xl_mem_audit`, `xl_mem_report`. `xcrdapi` holds the pages of every request (`xl_mem_hold` per 64 KiB of a title
address, `xl_mem_page_hold` per page of a page list) from its start until its last write and the read's completion,
writes through the window pointers the holds gave, and reports with `xl_mem_wrote` / `xl_mem_pages_wrote`.

**Facts from the SDK and the title.** The console's `xmem.dll` (SDK `GXDK\gameKit\symbols`, with pdb) exports 36
functions; the title imports 12, its DLLs `XMemVirtualQuery`, `XMemAlloc/Free`, `XMemGetWorkingSetStatistics`. The
SDK's samples unmap with the host's `VirtualFree(MEM_DECOMMIT)` and release reservations with `MEM_RELEASE`, pass
`MEM_64K_PAGES` as the flags of `XMemAllocatePhysicalPages` (only the bare 2 MiB bit means clusters), and swap pages
between addresses by mapping over mapped ones; the title imports `VirtualFree` too, so the module points that import
at itself (`GULFSTREAM_XMEM_HOOK_FREE=0` turns it off). The default allocator's source is in the SDK
(`GXDK\gameKit\Source\amd64\heap.c`); its routing is followed here, its page heaps are not (blocks up to 128 KiB of
graphics types live in plain host heaps: a TODO line in the log says so when one is made). The title exports
`__XMemAllocationHooks__`: `XMemAlloc`/`XMemFree` call its routines. Title memory must lie below 2^40: the first
version of this module let the host choose (0x185...), which the archived layer's notes say the title's ray-tracing
builder refuses.

**Open.** (1) Mapping a view and unmapping it right away costs 4 to 120 us in the HOST calls themselves, changing
from run to run and pass to pass (the probe shows it with bare `MapViewOfFile3`/`UnmapViewOfFile2`; bulk passes and
the pattern above do not show it); closing 1024 chunks shows the same 118 us each. Cause not found. (2) The
default allocator's page heaps. (3) Whether D3D12 on this driver opens heaps from our sections and pools.
(4) `XMemGetWriteWatch` and the other exports the title does not import. (5) The title has not reached its
streaming yet (it stops at a check of its own before), so the mapping calls have only been driven by the harness.

## DirectStorage (`xcrdapi.dll`, `src\xcrdapi`)
Harness: `run\xcrdapi_test.exe [vectors]` (3,623 checks). A private archive and logs isolate each run from concurrent
readers and writers. The unbuffered child reads its parent's archive. `src\xcrdapi\make_vectors.py` publishes the read-only corpus in a fresh directory (default `xl-scratch\dstorage\vectors`).

**Design.** `EnqueueRequest` copies the request into the queue's ring (fixed at the queue's capacity); `Submit`
links the requests into one of four ready lists (by priority) and wakes a worker; the title's thread makes no system
call per request. 4 workers (`GULFSTREAM_DSTORAGE_WORKERS`) share one I/O completion port to which every file is bound;
a worker takes ready requests while there are flights (256) and staging room (one buffer of the size the title
sets with `SetStagingBufferSize`, 32 MiB, in 16 KiB blocks), issues overlapped `ReadFile`s (into the destination
itself when nothing is to be done to the bytes, else into staging), and decodes whatever completion comes next:
zlib (our inflate, `inflate.cpp`, Adler-32 checked) -> BCPack (`BCPack.dll` of the SDK, loaded at run time; the
launcher copies it into `run\`) -> swizzle (`swizzle.cpp`), each stage into a scratch buffer of the worker
(reserved once) or, the last one, into the destination. Each queue retires its ring in order: a status entry,
fence signal or event only when every request before it is done. Cancelled requests complete as successes (the
API's rule). Destinations in XMem memory are written through the memory module's window and journaled
(`xl_mem_wrote`). Fences are the graphics module's console objects, signalled through their own table (our
d3d12_xs signals the host fence it wraps, on the CPU). Nothing is allocated per request. Counters every 10 s, at the
end of each burst and at exit.

**The swizzle stage** is not `XGShuffleTextureBufferForDirectStorage`: that is the content side (whole buffer grouped
by stream). The stage is a block transpose into groups of 16/32 KiB (one share of every stream per group) that the
title's own compute shader then turns back into BCn blocks. Proof: for the SDK sample's four vectors,
`XGShuffle(fixup(swizzle(inflate(file))))` equals `inflate(file)` and XG names the same mode.

**What the title asks** (start-up; `GULFSTREAM_DSTORAGE_TRACE=1` logs every request): 17 file queues
'fiDeviceDirectStorage' (capacity 4159, realtime, auto-submit on) with one status array each; 4235 requests in the
first 7 s, 4213 zlib (4199 from `shaders.pak`, 18-23 KiB -> 64 KiB pages, 2:1 overall) and 22 plain reads, all into
title memory that is one piece in the window. No BCPack, swizzle, page lists, fences or events yet. All succeed
(0 failed, 0 short outputs, every Adler-32 right). The title then stops in its audio start-up (acphal placeholders).

| measured on the title's start-up | |
|---|---|
| our inflate on the title's streams, one thread | 570 MB/s out (1.76 ms/MB); on mixed test data 1.4 GB/s |
| first to last request, 263 MiB out, 1 / 2 / 4 / 8 workers | 2092 / 1321 / 432 / 365 ms |
| zlib CPU time per MB out, 4 workers | 2.0-2.4 ms (the game's other threads run meanwhile) |
| BCPack.dll decode (SDK reference code, test tiles) | 35-75 MB/s: if the title streams BCPack textures this is the next cost |
| memory of the module | staging 32 MiB, rings 6.5 MiB (17 x 4159 entries), scratch 0 (title destinations are one piece) |

**Holds** (second memory audit, finding 1): a request holds the pages of its destination and source when it starts
(`xl_mem_hold` per 64 KiB of a title address, `xl_mem_page_hold` per page of a page list) and lets them go after its
last write and the read's completion; a page the title frees meanwhile stays (a zombie) until then, so a late write
never lands in a page with a new owner. Test (a pipe as the file, pages freed and allocated again while the read is
pending): main's module overwrote 65,536 / 196,600 / 131,056 bytes of the new owner's pages, now 0. Cost 0.06-0.14 us
per request (counter `holds`). Page-list writes are journaled by number (`xl_mem_pages_wrote`).

**Open.** (1) BCPack, swizzle and page lists are still not used by the title in its first 45 s. (2) The
title's `title+0x9DFC18` stop of earlier runs is its own `int 3` after a call (title+0x9DFC30) returned null, in the
function at title+0x9DF9D0, while its data loads failed; with every request succeeding it is never reached (0 hits).

## Audio (`acphal.dll`, `xapu.dll`, `chad.dll`; `src\acphal`, `src\xapu`, `src\chad`)
Harnesses (run by `build.cmd`, log into `run\audio_tests.log`): `acphal_test.exe` (74 checks), `xapu_test.exe` (63
checks; decodes the RFC 8251 Opus test vectors when they lie in `xl-scratch\audio\opusvec\opus_newvectors`, nothing
of the game), `chad_test.exe` (149 checks). Every test ends with all objects and bytes of its module back at zero.
Headers: the SDK's audio headers extracted to `gdkx-ref\sdk\include-audio` (`GDKX_AUDIO_INC`).

**What the title does** (from its code and the log): `ApuCreateHeap(0x1C700000 cached, 0x226E00 non-cached)`;
`AcpHalAllocateShapeContexts` with 350 XMA contexts and NO other SHAPE kind (no flowgraph, SRC, filters, DMA);
`ApuAlloc` 0x222E00 non-cached (350 x 0x1700 output rings + 0x200 overlap buffers, one per XMA context) and
0x1913AFA0 cached; `AcpHalCreate`, `Connect(4096, 4096)`, one command `REGISTER_MESSAGE` 0xC0 (error,
disconnected) with id 0xF0F0F0F0. Per XMA voice it writes the context fields itself, sends `ENABLE_XMA_CONTEXT`
(id 0xF6F6F6F6) and, after reading decoded PCM from the ring, `INCREMENT_XMA_WRITE_BUFFER_OFFSET_READ` (id
0xF1F1F1F1); it polls `offsetWrite` / `validWrite` / `validBuffer` in the context (XMA voice code title+0x78180..
+0x78C40, set-up title+0x43AEC40). `XApuConnect(DecodeOpus, 256 streams, 2 queued commands each, 0x104000 bytes of
workspace = 320 B in + 3840 B out per stream, options 1)`. `XDspConnectWithMaximumStreamLimit(own buffer, 0x60000,
30 s, 128 streams, 1 channel)`. Output goes through WASAPI of the host (the title creates the MMDeviceEnumerator
itself, title+0x43AEA6A): our modules play nothing, they decode into the title's buffers.

**Design.** APU memory is one reservation (cached heap, non-cached heap, context arrays), APU address = 0x10000000 +
offset: conversions are an add; pages are committed per block and decommitted with the free range. The context
arrays are not in the title's non-cached heap (it is sized for the title's own 0x222E00 only). One `acp` engine
thread runs commands at their audio frame (128 samples at 48 kHz) and the enabled XMA contexts; it sleeps on an
address while nothing needs the frame clock (0 wake-ups when idle) and on a high-resolution timer otherwise.
XApu: one worker per connection decodes with Windows' own Opus decoder (`MSOpusDecoder.dll`, a Media Foundation
transform), pooled by channel count; XDSP: one worker per connection, uniform partitioned FFT convolution. No game
thread ever decodes or waits for a worker; every queue is bounded and answers "full" as the console does.

| measured (9800X3D) | |
|---|---:|
| acp engine, one audio frame with nothing enabled | 0.6-0.7 us |
| Opus packet (20 ms) decode on the xapu worker | 22-26 us (0.1 % of one core per active stream) |
| memory per active stereo Opus stream | 48 KiB |
| XDSP convolution, 2 s impulse response, block of 1024 (21.3 ms) | 170 us |

**Test runs are silent for the user** (`src\runtime\xlrt_audio.cpp`, `sound_test.exe`): the title renders through
the host's `ISpatialAudioClient` (one stream, static objects FrontLeft + FrontRight, mono 32-bit float objects at
48 kHz, 480 frames = 10 ms per pass, event-driven). xlrt watches the host's WASAPI and spatial method tables (from the
title's `CoCreateInstance` of the device enumerator); at `EndUpdatingAudioObjects` (spatial) or `ReleaseBuffer`
(WASAPI) each buffer is copied into a ring of ours and then muted (object buffers zeroed, WASAPI buffers passed with
`AUDCLNT_BUFFERFLAGS_SILENT`): the device takes the data at the same pace, nothing persistent (session volume/mute)
is changed. A writer thread writes `<data>\sound\<tree>.s<N>.wav` (float, one channel per static object type, plus
one channel with the dynamic objects summed if the stream has any) and `.csv` (one row per pass: times of Begin and
End, frames, objects). The log prints passes, late passes (> 1.5 periods after the previous one) and the longest gap
every 10 s. `xlaunch --sound` (GULFSTREAM_SOUND=1) plays; `GULFSTREAM_SOUND_CAPTURE=0|<path>` turns the recording off or
moves it. `sound_test.exe` (run by build.cmd) checks that the recording is byte-identical to what was submitted and
that the session's peak meter stays at 0, for a WASAPI and a spatial stream (`sound_test --control`: played at
session volume 0, the meter sees the tones).

**The "glitchy" sound (2026-11-29, branch `sound`): the title's Sleep, not our decoders.** Measured on menu runs (pad
script: A every 2 s for 50 s, quit at 56 s; recordings and tools in `xl-scratch\sound`):
- How the title plays: a mixer thread (priority 15, affinity 0x3F00) mixes 256 frames, then `Sleep(2)`
  (title+0x43AE2A8) and loops; it fills a ring. The spatial render thread (priority 15, title+0x43ADF30, woken by the
  stream's event every 10 ms) copies 480 frames from that ring into each object buffer when the ring holds them, and
  leaves the buffer silent when it does not; before each wait it trims the ring to one pass (title+0x43AE0F0).
- Cause: this process ran with the host's default timer resolution, 15.6 ms. `GULFSTREAM_SLEEP_TRACE=1` (per call site):
  title+0x43AE2AD asked 2.00 ms, slept **15.61 ms** on average (3464 calls in 54 s = 64/s; it needs 48000/256 = 187.5/s).
  The mixer made about a third of the audio; the recording shows the pattern: one 10 ms pass with sound, one or two
  exactly zero (in the first long run 33 of every 50 passes were zero while sound played; the non-zero passes join
  without a jump: the title's audio is continuous, only played at a third of the rate with holes).
- Not the cause: the host side (0 late passes, longest gap between passes 11-13 ms in every run; no Begin failures);
  Opus (xapu's output for all 138 packets of a run, dumped with `GULFSTREAM_XAPU_DUMP=<file>`, against FFmpeg's Opus
  decoder through PyAV: 131 dB SNR; against libopus 72 dB = its 16-bit output; no jumps at packet boundaries, decoder
  state is fresh per Activate as the title wants); XMA (the title enabled no XMA context in any run so far: acphal
  ran 1 command, REGISTER_MESSAGE); CPU (`threadtop`: the whole process used 4-27 % of one core in menus, the audio
  threads < 2 %).
- Fix: xlrt replaces the title's `Sleep` (`src\runtime\xlrt_sleep.cpp`): Sleep(n > 0) waits on a high-resolution
  waitable timer of the calling thread, the console's semantics, for this process only (`GULFSTREAM_SLEEP=host` = before).
- Numbers, same script, before -> after: mixer sleep 15.61 -> 2.29 ms (10170 calls = 188/s); passes that are exactly
  zero inside sound 37.3 % (runs of 1-2 passes: 543 + 81) -> 0 (the remaining "holes" are the silences between the UI
  sounds, runs of 11 and 23 passes at their edges); the menu sound (one Opus sound, 23 packets, 460 ms) found in the
  recording: correlation 0.26-0.42 with the decoded sound, -7 to -11 dB SNR -> **1.000 and 68.3 dB SNR** in all
  occurrences. Other sleeps of the title that were 15.6 ms instead of 1 ms (title+0x23CF729 32461 calls, +0x1E10287)
  and a 33 ms frame limiter that slept 46.6 ms (title+0x21B70A5) now take 1.46 ms and 33.2 ms.
- Longer run after the fix (124 s, `xl-scratch\sound\final_after_fix.wav`): the start-up music/video sound 3.5-17.5 s
  without a single zero pass (before: 33 of every 50 passes zero), the UI sound 6 x at 1.000 / 68.3 dB, 1 late pass
  (16.9 ms gap) in 12363, mixer sleep 2.24 ms average, 3.67 ms longest.
- Tools: `run\threadtop.exe <name|pid> [s] [n] [top] [stacks]` (CPU %, switches/s, priority, affinity, state, start
  address, and with `stacks` the return addresses where each thread waits); `GULFSTREAM_SLEEP_TRACE=1`;
  `GULFSTREAM_XAPU_DUMP=<file>` (every xapu command with its packet and output).

**Not done.** XMA decoding (the contexts are allocated and their rings kept consistent, but no frame is decoded; no
run so far reached a point where the title enables one, so its effect on the sound is not measured yet; Windows has no XMA decoder, so this needs a decoder of ours, tested against
`xma2encode /DecodeToPCM`); SHAPE flowgraphs and the other context kinds (answered with `ACP_E_INVALID_COMMAND_TYPE`,
not success); XApu `DecodeConvertOpus` / `ConvertPCM` (E_NOTIMPL); XDSP envelopes (E_NOTIMPL). The SDK's reference
page calls the XDSP impulse response "complex values"; the SDK's convolution sample passes time-domain WAV samples,
which is what chad takes.

## Ray tracing bench (`src\rt`)
Steps 1, 3 and 4 of `docs\raytracing-design.md`, no game needed (`src\rt\README.md` has the details): own bench
scenes with a brute-force reference; bottom levels in the console's format version 6 built by the SDK's own offline
builder (its PC driver), top levels by our builder, both passing our format validator; the node-test instruction
`image_bvh(64)_intersect_ray` as `xl_bvh_test` in HLSL (`src\rt\xl_bvh.hlsli`, the hook for the translator) with a
bit-identical C++ mirror (`xl_bvh.h`), checked against the SDK's own software model and on the RTX 5080; host DXR on
the same scenes against the reference; our trace program compiled by the console compiler as test material
(`src\rt\tests\console.ps1`). Findings others need: the SDK's software model of the instruction returns barycentric
numerators without the factor dz (our function corrects it) and its box test is not watertight at box seams (ours
is); the SDK's offline device builds bottom levels but stops on top-level prebuild and on compacting copies.

## Input (`gameinput.dll`, `src\input`)
How the title reads input (found 2026-11-29): it imports `gameinput.dll` by ordinal 1 (`GameInputCreate`) and
nothing else of the kind (no XInput, no raw input, no window messages); the interface is GameInput v0 of the SDK's
`GameInput.h` (`include-gameruntime`, the same file in `xbox\include` and `windows\include`). A tracer in front of
the host's GameInput (scratch, `xl-scratch\input\trace_gi.cpp`) showed every call: at 0.03 s
`RegisterDeviceCallback(any, Gamepad, Connected, blocking)`, at 2.3 s the same for `Keyboard`; then per input update
(about once per frame) `GetCurrentReading(Gamepad, <its pad>)` + `GetGamepadState`, per keyboard
`GetCurrentReading(Keyboard, <kb>)` + `GetNextReading` (answered `REFERENCE_READING_TOO_OLD` by the host when idle)
+ `GetKeyCount`; `GetDeviceInfo` when input arrives; `SetRumbleState` (it rumbles). Never: reading callbacks,
dispatcher, focus policy, raw reports, haptics, the guide button. The host's GameInput (System32, GameInput
redist) also exports `GameInputCreate` at ordinal 1, so before this module the title took the host's directly: it
saw this PC's DualSense (054c:0ce6, HID family) as a gamepad and three keyboards, and the host's blocking listing
cost the title 1 s twice at start.

Ours (`run\gameinput.dll`, found before the system's because the title's folder comes first) shows the title ONE pad,
always connected, as a console's own controller (Microsoft 045e:0b12, Xbox family, Xbox labels, a fixed device id),
and no keyboard (`GULFSTREAM_KEYBOARD=1` adds one, fed by the host's keyboards). The pad is fed by:
- the pad script, alone, when `GULFSTREAM_PAD_SCRIPT=<file>` is set (repeatable unattended runs; `GULFSTREAM_INPUT_HOST=1`
  adds the real devices: script and host merged like two controllers, in every reading whoever makes it);
- otherwise every real controller the host's GameInput knows (Xbox and PlayStation pads alike), merged: buttons
  or-ed, each axis and trigger the one pushed further; rumble goes to all of them;
- and keyboard + mouse through `run\input_map.txt` (copied from `src\input\input_map.txt` when missing;
  `GULFSTREAM_INPUT_MAP` names another; `GULFSTREAM_KBM=0` turns it off), only while a window of the game has the focus
  (checked per sample, so no key sticks after Alt+Tab, and the smoothed mouse and every mouse's last position are
  forgotten when the focus goes; `mouse_capture = 1` holds the cursor in the window while it has the focus, off by
  default: a title that hangs with the focus would keep the cursor in). Every host keyboard and every mouse is read
  on its own (this PC lists 3 keyboards and 3 mice; the host's unfiltered `GetCurrentReading(kind, nullptr)` answers
  with the newest report of ANY of them, which lost a key held on one keyboard whenever another reported): keys
  or-ed, each mouse's motion against its own last position, summed.
  WASD left stick, mouse right stick (velocity: `mouse_sensitivity` per 1000 counts/s, smoothed, at least
  `mouse_min` so slow movement passes the title's dead zone, `mouse_exponent`, `mouse_invert_y`), Shift A, Space X,
  R B, F Y, Q RB, Tab LB, Ctrl L3, C R3, left/right mouse button RT/LT, Escape Menu, V View, arrows d-pad, Alt walk.
One device on purpose: the title keeps to the pad it saw first (the an earlier layer project found that a pad appearing later
brings up its "controller disconnected" screen), so a keyboard pad or a controller switched on later must feed the
pad the title already has.

Readings follow the console's rules: immutable objects in a fixed ring of 64 per device (nothing allocated per
call; a reading the title holds is never reused), timestamps in microseconds of the QueryPerformance clock,
sequence numbers, `GetNext/Previous/TemporalReading` over half a second of history (`REFERENCE_READING_TOO_OLD`
beyond, as the host answers). A reading is made when the title asks and a source changed (pull: no polling of the
host while the title does not ask); a script event's reading carries the event's exact time; timestamps never go
backwards along the sequence (a reading that would is raised to the newest one's time, counted). Device callbacks
run at once on the caller's thread (our devices never come or go); 64 registrations are kept, and a 65th still
gets its listing (its token is marked, untracked, logged once).

Threads (since the second audit, branch `input2`): the title's call takes the newest reading without a lock (a
reference, then a check that it is still the newest); `ring_lock` is held only around making a reading and while
`GetNext/Previous/TemporalReading` walk the ring (shared); the sources (script player, host state, mouse) are under
`source_lock`, which the title's threads only TRY: a thread that finds another one sampling takes the newest reading
as it is, so no title thread waits for a host call, for another title thread's sampling or for the module's thread.
Nothing on the title's sampling path writes the log. The module's own thread ("gulfstream input", always there) times
the script (it wakes at the next event, a quit included: no scan of the events), watches the log for `after`,
writes the script's `log` lines, the 10 s summary (`GULFSTREAM_INPUT_SUMMARY=<s>`, 0 off) and one-time notes (a reading
dropped because the title holds all 64, a reading released too often: then ignored, never below zero; since
`input3` a reading's count keeps the title's references and the module's own short-lived "pins" apart in one 64-bit
word, so such a release cannot take a pin and drive the count to -1, audit 15), drops the
host's device objects of slots that were reused, and answers the launcher's request for exit reports (rumble off,
our report; since `input3` on its own event `gulfstream-reported-input-<pid>`, which xlaunch waits for beside xmem's
`gulfstream-reported-<pid>`, and nobody resets the request `gulfstream-report-<pid>` any more: before, xmem reset it at once
and the launcher terminated on xmem's answer alone, so our report and the rumble stop could be lost, audit 15). A full ring no longer freezes the pad: every sample compares the pad with the newest reading and makes
a new one when they differ. The module pins itself at load (a FreeLibrary used to crash the process when its
thread woke). The host's device tables (8 slots per kind): the host keeps one object per physical device and
resurrects it when the same device (same id; a wired one in the same port) comes back, so a slot is reused only for
a device that went away; its old object is released after every reader is done; all 8 connected: logged once.

Cost (measured): the title's per-frame call `GetCurrentReading(pad)` + `GetGamepadState` + `Release` 0.06 us when
the sources were sampled within 0.5 ms, 0.7-1.1 us in the game with the script (0.25-0.45 us of it the script),
3.3-4.5 us with the host's controller sampled (the host's call is 0.24 us hot, about 3 us cold once a frame);
`GetDeviceInfo` 0.01 us; one keyboard+mouse sample to pad 0.013 us. In the game: `GetCurrentReading` about 0.92 per
frame (821 calls over 895 frames of a 33 s run), `GetGamepadState` once per reading, `GetDeviceInfo` about 2.5 per
frame while input changes (once in a run without input).
After the second audit (branch `input2`, A/B against the module before, same tree, 2026-11-29): hot single call
0.050 us (before 0.061); with threads polling at once (spinning, host controller sampled, Idle priority) 1 thread
0.086 us (0.105), 2 threads 0.117 (0.138), 8 threads 0.326 us (0.807), calls >= 2 us with 8 threads 0.03 % (6.3 %),
slowest 0.4 ms (2.1 ms), samples in 2 s 4007 (15820: the clock was read before the lock); one call at 60 Hz:
slowest 61 us (6.7 ms, the 10 s summary was written inside a call). In the game (smoke.pad, cold once a frame) both
are within the runs' scatter: `GetCurrentReading` 0.96-1.67 us (before 0.99-1.42), with the host's controller
4.7-6.6 us (4.0-4.1; the host's own call dominates and scatters).

Evidence that the title acts on the pad (it draws black so far): with `scripts\smoke.pad` (A every 2 s) the title
rumbles 0.46 s after the A presses at 6, 22, 24, 26 and 30 s and plays a longer rumble pattern at 28 s; a control
run with a script that presses nothing: no rumble at all, and `GetDeviceInfo` once instead of 2432 times. With
`scripts\start.pad` the rumbles come at other times (the screens differ); after about 33 s the title rumbles no more.

Pad scripts (`GULFSTREAM_PAD_SCRIPT=<file>`; format in the head of `src\input\scripts\start.pad`): `at <t> <action>`,
`every <period> from <t0> to <t1> <action>`, `after "<text in the log>" [timeout <s> [quit]]` (the following lines
count from when the text appeared; the log is read 10 times a second from where the last match ended; the module's
line about the match does not repeat the text, so a second `after` with the same text waits for a new line),
actions `press`/`release <buttons>`, `release all`, `tap <button> [<s>]`, `hold <button> <s>`, `stick left|right
<x> <y> [for <s>]`, `trigger left|right <v> [for <s>]`, `log <text>`, `quit [hard]` (rumble off, our exit report,
the other modules' reports through the launcher's request events, then ExitProcess: about 1 % of soft quits with
the host's GameInput loaded never ran the modules' detach code; hard: TerminateProcess after our report). Times
count from the creation of the process. Scripts: `start.pad` (A every
2 s for 90 s, Menu once, then the camera turns slowly for 10 minutes, quit at 702 s), `turn.pad` (the same start,
then 5 minutes of a slow camera turn between the log lines "measurement starts" and "measurement ends", quit at
425 s), `smoke.pad` (33 s: A presses, both sticks, a trigger). `firstrun.pad`: a FRESH data folder through the title's
first-run pages into the world (then as ingame.pad). A new profile shows, after the start screen: UI text size, brightness,
"finish presets?" (A each), then legal notices (each entry must stay focused a few seconds before "Weiter" can be
focused; A on an entry only opens it) and legal terms (two check boxes, "Bestaetigen" greyed out until both are ticked).
An A-only script stops on the legal pages: that, not the layer, is why fresh data folders "stopped at the copyright
screen" (branch freshsave, 2026-12-01: with firstrun.pad a fresh folder reached the world load at 62.5 s; the profile
is saved then, as containers SettingsProfileSettings and Player). The host's controllers reach the title only while
its window has the focus (the host's GameInput default; the window is shown without activation): click it first.

Tests: `run\input_test.exe` (built and run by `build.cmd`, 163 checks, about 9 s): the table (the shipped file equals the
built-in default, every mapping rule, errors per line; several keyboards and mice as one sample, the mouse after a
focus loss; the host's device table with its grace period), the script (expansion, ordering, timing to the
microsecond, segments, errors per line; the shipped scripts parse), and the module as the title calls it with a
script of its own: listing, device info, readings with the events' exact timestamps, a walk with
`GetNextReading`/`GetPreviousReading`/`GetTemporalReading`, `TOO_OLD` after half a second, a segment started by a
line the test writes into the log (111 ms after it), the cost loop, every counter (readings and references held,
callbacks, interface references) back to zero, and 12 child processes, one per finding of the second audit
(`xl-scratch\input-audit`; 11 of them fail against the module before it): `hostscript` (script + host: A in 17 of 17
polls, before 0), `hostmerge` (a host button the test holds stays in the readings the module's thread makes),
`ring` (the pad catches up after the title held all 64 readings; a double release stays at 0), `segorder` (8 MB of
log before the marker: no step back in time), `selfmatch`, `regs` (70 registrations), `unload` (FreeLibrary, before:
access violation), `summary` (written by the module's thread), `quit` and `quit_hard` (ended after 0.26 s, our exit
report written before the end), `multisample` (8 threads: at most one sample per 0.5 ms; before 4x as many) and
`bigscript` (900 000 events: the module's thread works at most ~15 us under the pad's lock).
The test assumes nothing about scheduling (branch `input3`; before, it failed 6-17 checks on a busy PC): each step
waits for the state it needs (3 s at most, then a FAILED line naming it); timed events count from a segment that
starts on a log line the test writes when it is ready (`after "input_test: go"`), whose exact start the module
exports (`XlInputSegmentStart`), so every reading is still checked against its event's exact time; checks that need
the last half second of history are judged only when the test ran in time (else the scenario is played again, at
most 3 times; a child says so with exit code 2); the module counts its looks at the log (counter 14), which the
`selfmatch` child waits for. It runs at normal priority: at below normal, 16 busy threads at normal priority
starved it for as long as they ran (a run took 92 s and failed 17 checks); multisample's 8 callers spin below
normal. Proof: 20 runs under `xl-scratch\input3\hog.exe 16` (16 busy threads, normal priority) and 20 idle, no
failure. `input_test --host`
measures a call with the host's devices sampled. The module prints its counters every 10 s, at a script's quit and
at exit (`input (...)` lines).

Not done: the keyboard/mouse path and a real controller were not driven by a person (our windows never get the
focus; the mapping is tested, the host's sampling of the controller is exercised in every run without a script);
intermediate host readings between two of the title's calls are not copied (the title only asks for the current
one); haptics (`SetHapticMotorState`), reading callbacks and raw reports say TODO in the log if ever called.

## Log of milestones
- 2026-11-29: census (68 imported modules, 7 the console's, 39 functions). First start under the host's loader:
  the image loads, its start-up code runs and calls `D3D12ConfigureVirtualMemoryX`, seven `XMemVirtualAlloc`
  (two reservations of 24 GiB, pools of 1.2, 2.2, 0.6, 0.6 GiB), then `DStorageGetFactory` (placeholder) and stops
  at a breakpoint of its own (exit 0x80000003).

- 2026-11-29, later: `xcrdapi.dll` written (factory, queue with one thread, file, status array; plain reads;
  zlib/BCPack/swizzle/page lists are TODO lines in the log). `xlaunch --debug` is a small debugger (modules loaded,
  the title's OutputDebugString, exceptions with callers). With `MicrosoftGame.config` copied beside the copied exe
  the title loads the HOST's own game runtime (the PC GDK's, installed with Windows' Gaming Services), which
  creates its services without the earlier "module identity" error. All title DLLs load from the game folder.
  The start-up now stops at a check of the title's own: `int 3` at title+0x2237178, in the function at
  title+0x2236E00, because the dword at +0xC of a 0x28-byte object it has just made is 0 (the whole object is
  zeros). Which call should have filled it is the next thing to find (suspect: a platform/device query that the
  PC runtime answers as "PC", so that the title's switch over console types sets nothing).

## Start-up, obstacle by obstacle (branch `bringup`)
State: the title runs its start-up up to `D3D12XboxCreateDevice` (about 1.5 s after the start) and waits there for
a device. Reproduce: `build.cmd`, `run\xlaunch.exe --seconds 15 --debug`, then `run\gulfstream.log`.

| # | What the title wanted | What was wrong | What was done |
|---|---|---|---|
| 1 | `appdata0.pak` and the other archives, by the names `G:\<file>` (found with `--files`: the kernel was asked for `\??\G:\appdata0.pak`; the check at title+0x2236E00 is the title's "is my package there") | a console title sees its package as drive `G:\`; here there is no such drive | `xlrt.dll`: the 13 calls the title uses on paths are replaced in its import table at load; `G:\` is the game folder and read-only (a write, create, delete or rename there is refused with access denied and counted), `T:\` and `D:\` are folders under the data folder. `xcrdapi.dll` opens files through the same mapping (`XlrtHostPath`). Host paths of our own folders pass unchanged |
| 2 | 11360 physical pages (710 MiB, `XMemAllocatePhysicalPages`, flags 0x280) on its render thread, right before the device | `xmem.dll` had no physical pages; the title stops at an `int 3` of its own (title+0x5EB27BE) | PLACEHOLDER in `src\xmem\xmem.cpp` (page numbers from a counter, mapping commits private memory): enough to go on, wrong for aliasing; to be replaced by the xmem work |
| 3 | `D3D12XboxCreateDevice` (version 131076, command ring 1 MiB, no scratch memory, no GS / tessellation / DXR, create flags 0x20 = no runtime compilation; interface 5405c344-d457-444e-...) | no device yet; "done" with a null device makes the title read through null at title+0x247870A | the placeholder logs the parameters and holds the calling thread. After 30 s the title's own watchdog (title+0x2215C35, a table of 64 thread heartbeats) ends the process on purpose: that is the title, not a fault of ours. Nothing else of the start-up moves while this thread waits |
| 4 | what it runs on (`XSystemGetDeviceType`) | the runtime library in a console title answers this from the registry (`ConsoleMode` under HKLM `Software\Microsoft\Windows NT\CurrentVersion\OEM`) and says "PC" when the key is missing | `xlrt.dll` answers the title's three registry calls for that one key: 0x64 = Series X (0x60 = Series S with `GULFSTREAM_CONSOLE=series-s`). The host's registry is not written |
| 5 | the game runtime (`xgameruntime.dll`) | the title takes the host's from the system folder; a copy beside the executable is only used on a machine without Gaming Services | the title's `LoadLibraryExW` of that one name is led to OUR `xgameruntime.dll`, which loads the host's and decides per interface who answers |
| 6 | its persistent local storage path | the host's runtime answers with a folder in the user's profile | ours answers: `<data>\local-storage`, 2048 MB as the title's config asks (`GULFSTREAM_PLS_MB`) |
| 7 | `xg_xs.dll` (texture layout) | was a placeholder | the launcher copies the console SDK's own PC build from `GULFSTREAM_SDK_BIN` (default `gdkx-ref\sdk\devpctools`) into `run\`; nothing of ours in that path |

### Past the device on the SDK's own driver in null-GPU mode (`xlaunch --device sdk-null`)
The console SDK ships PC builds of the device library and of the console's user-mode driver. With
`--device sdk-null` (or `GULFSTREAM_DEVICE=sdk-null`) the launcher copies them into `run\` (`d3d12_xs.dll` as
`d3d12_xs_sdk.dll`, `xgs12_pc_xs.dll`, `xbsc_xs.dll`), `xlrt.dll` leads the title's device imports to
`xl_sdk_null.dll` (`src\stubs\sdk_null.cpp`), and that hands them on, with one change: the create parameters get
the documented debug flag "null GPU" (0x00400000). This is a DIAGNOSTIC: our own `d3d12_xs.dll` is the layer's
device and is what a normal start uses; the null driver answers "how far does the title get when nothing is
rendered, and what does it ask of the other modules". The driver then says
"Xbox User Mode Driver for Direct3D 12.XS / [VALIDATED] Offline Scarlett-Anaconda ... NULL GPU is enabled" and
the title GETS A DEVICE (S_OK). How far it goes from there, obstacle by obstacle:

| # | What the title wanted | What was wrong | What was done |
|---|---|---|---|
| 8 | 185 MiB of address space below 4 GiB for its descriptor heaps: `XMemVirtualAlloc(type 0x42000 = reserve + placeholder, flags 7, no access)` | main's `xmem.dll` gives the type to `VirtualAlloc`, which refuses placeholders; the title's device set-up (title+0x2478440) then reports failure and the title stops at title+0x19F4F58 | works with the memory branch's `xmem.dll` (built from branch `xmem` into scratch for this; main's placeholder cannot fake it) |
| 9 | the pieces of that reservation: the title splits it itself (`VirtualFree(MEM_RELEASE or MEM_PRESERVE_PLACEHOLDER)`) and asks for each piece with `XMemVirtualAlloc(piece, size, type 0x20406000 = 64K pages + replace placeholder + reserve, flags 0x27 mappable, 32-bit)`, five pieces of 10, 1, 27, 47 and 100 MiB with different protections, then allocates 2960 pages and maps them | the memory branch reserves a NEW placeholder for a mappable range, which fails on a piece that already is one | a SMALL FIX in `src\xmem\xmem.cpp` (`XMemVirtualAlloc`, marked as the bring-up branch's, for the memory work to review): a piece the title asks for with replace-placeholder is taken as it is for mappings, or replaced for memory; the range of the whole reservation leaves the directory at the first piece. `xmem_test.exe` still passes (275129 checks). This stopped the DEFAULT path too: with our own device the title's set-up failed at the same call |
| 10 | its descriptor heaps at ITS addresses: before `CreateDescriptorHeap` it registers a callback with its allocator ("a request of usage 4 and exactly this size gets this address") and afterwards checks that the heap starts there (title+0x1CF336C) | the title exports its allocator as `__XMemAllocationHooks__` (the only export of the executable); on the console the driver takes ALL its memory through `XMemAlloc`, i.e. through that. The PC build of the driver takes object memory through hooks only if given some (`GMemSetAllocationHooks`), and graphics memory from a built-in routine that hands out addresses downwards from 4 GiB by itself | our `d3d12_xs.dll` gives the driver xmem.dll's `XMemAlloc`/`XMemFree` as hooks and leads the driver's two built-in routines there too (in the loaded copy, after a byte check; another build of the driver is left alone and the log says so) |
| 11 | (device set-up goes on: about 2780 allocations by the driver through the title's allocator) | an access violation inside the host's heap code, called from the title's allocator (title+0x4DEB4EF) into the memory module's default allocator; the driver catches it, the device set-up reports failure, the title stops at title+0x19F4F58 again | OPEN, and only on the diagnostic path. Narrowed to the memory module's default-allocator heap for memory type 6 (usage 1, the driver's command memory; blocks of 0x850 bytes at 2^8 and 0.5-1 MiB at 2^12): after the fault the driver's next request there (0x1008 bytes) comes back null. Either that heap's handling of aligned blocks, or the driver writing past a block it got (on the console such memory is whole 64 KiB pages). The memory module's own log calls these heaps a TODO. This is where the run on the SDK driver stands |
| 12 | DEFAULT path (our own `d3d12_xs.dll`, after the fix of row 9): the same set-up goes through the reservation, the five pieces, 2960 pages (752 mapped at once) and then calls `CreatePlacedResourceX1(device, 0x80B00000, ...)`: a resource at an address of the title's own, inside the third piece | not written yet in the device module; the set-up reports failure, the title stops at title+0x19F4F58 | the graphics work's next call. Nothing of the non-graphics modules is asked before it |

Facts for the graphics work (seen on the null-GPU device, by breakpoints in the title; slots are positions in the
device's method table):
- The device set-up function is title+0x2478440. Before the device it registers a window class and creates a
  window. After `D3D12XboxCreateDevice`: device slot 49 (0x188) once with (0x11F, 1) if the driver's version is at
  least a certain build; `XMemVirtualAlloc` of 64 KiB (type 0x20401000, flags 0x283, protect 0x42404);
  slot 26 (0xD0) three times with heap types 1, 2, 3 (heap properties); slot 8 (0x40) `CreateCommandQueue`
  with a description whose only non-zero field is the node mask 1 (interface 0ec870a6-5d7e-4c22-...); slot 48
  (0x180) four times; slot 9 (0x48) eleven times in a loop with slots 73 (0x248), 132 (0x420), 131 (0x418)
  between; slot 79 (0x278) with (2, 0, 0, 0); slot 15 (0x78) `GetDescriptorHandleIncrementSize` several times;
  slot 14 (0x70) `CreateDescriptorHeap`; on the heap, slot 9 (0x48) for its start.
- The driver's memory requests carry XALLOC attributes: allocator 128 (D3D); object type = the driver's usage
  number (4 = graphics memory of heaps and resources, 1, 75, 172, 173 seen with memory types; 65..167 for plain
  objects); memory type 1, 3, 6, 10, 12 for graphics memory, 0 for objects; alignment up to 2^16; page size 1
  (64 KiB) for graphics memory. The log of `--device sdk-null` lists the first 96 and every large one.
- A list of the first 200 device/list/queue calls was NOT made: the run does not get out of the device set-up.

To reproduce: `build.cmd`, then `run\xlaunch.exe --seconds 30 --debug --device sdk-null` for row 11, and without
`--device` for row 12.

### The game runtime: who answers what
Every runtime function is "ask `QueryApiImpl(provider, interface)` for an object, call one method by its slot,
release" (the title's linked-in runtime library does that; `tools\rtslots.py` gives function -> interface, slot).
Our `xgameruntime.dll` (`src\runtime`) decides per interface: ours, refused, or the host's (Windows' Gaming
Services). The rule is DENY-UI: nothing the title calls may show a window of the host's, take the focus, touch
the PC's Xbox/Microsoft account or contact an online service. Found 2026-11-29 with `run\winwatch.exe`: with the
host answering, runs brought up gamingservicestcui "Xbox", explorer "Anmelden" and AccountsControlHost
("Email & accounts") on the user's desktop (the account broker became active right after the host's
`XPackageEnumeratePackages` / `XUserAddAsync`). Since branch `runtime` no run has shown one.

| Interface (provider/interface) | Functions the title called (trace) | Answered by | What, and why |
|---|---|---|---|
| XAsync, XTaskQueue, XThread (073b7dcb) | slots 12-17, 25, 29 (queues, process queue, time-sensitive asserts) | host | in-process machinery, no account, no UI. Our own async calls are providers on the HOST's `XAsyncBegin`/`XAsyncComplete` (the documented provider ABI, `XAsyncProvider.h`), so the title's queues, waits and callbacks behave exactly as with the host's own providers and there is one async machinery, not two. `rt_test` proves completion, callbacks, identities and clean-up on it |
| XUser (01acd177 + extensions eb9bf948, 079415e3, 26f3c674, 5131d685; gamertag cef4fac0; devices 7d824997/0cc6a956) | RegisterForChangeEvent, AddAsync(silent), AddResult, GetId, GetLocalId, DuplicateHandle, CloseHandle | OURS (`rt_user.cpp`) | one local offline user: XUID stable (`GULFSTREAM_USER_ID`, else from the gamertag), local id 1, gamertag `GULFSTREAM_GAMERTAG` (default "Player"), adult, signed in; every AddAsync option gives it at once; online privileges "not allowed, restricted", local ones granted; tokens "network unreachable"; every *WithUi completes without UI; no sign-out deferral (none in progress). An unknown interface of the family is refused, never the host's (it would get our handle) |
| XPackage (af406016/0b9d556e) | IsPackagedProcess, GetCurrentProcessPackageIdentifier, CreateInstallationMonitor, RegisterInstallationProgressChanged, EnumeratePackages(Content) | OURS (`rt_package.cpp`) | a console title is packaged; one Game package from MicrosoftGame.config (Identity Name, version, title and store id); no content packages; every chunk Ready, installs complete at once |
| XPersistentLocalStorage (f4faf4d4/41a4e10c) | GetPath | OURS | `<data>\local-storage`, 2048 MB (`GULFSTREAM_PLS_MB`) |
| XGame (973a344e/2549f142), XSystem (e349bd1a/1861cf2e) | GetXboxTitleId, GetXboxLiveSandboxId (the title's crash-dump path) | OURS (`rt_system.cpp`) | title id from MicrosoftGame.config; sandbox RETAIL; console and app-specific device ids per PC; XLaunchNewGame ends the title, nothing is started |
| XLauncher / display deferral (1b339674) | - | OURS | `XLaunchUri` refused (nothing opens on the user's desktop); timeout deferral accepted |
| XDisplay (03f0fe74/35f07670) | TryEnableHdrMode | OURS | SDR ("disabled"): the user's display mode is never changed |
| XNetworking (37e56907/bf2346b2) | GetConnectivityHint | OURS (`rt_offline.cpp`) | initialised, no connectivity (an offline console): told "internet", the title would go to its online services with a user that has no token. `GULFSTREAM_NETWORK=host` gives the host's |
| XGameSave, XGameSaveFiles (704c3f58/1bfff3af) | not yet (behind the device) | OURS (`rt_save.cpp`) | files under `<data>\saves`, atomic updates, quota 256 MB (`GULFSTREAM_SAVE_MB`), *WithUi without UI: see "Game saves" below. PFXGameSave (ab4ae4fb, PlayFab cloud saves) refused |
| XStore (0dd112ac/b09d803c + 60b09f4e, 2d42fea5, 5c48dedf) | not yet | OURS | licence active and full; the game its one owned product; no add-ons or updates; service calls `E_GAMESTORE_NETWORK_ERROR`; *UI calls complete `E_ABORT` without UI |
| XGameUi (dfcd4649/eaf669df) | not yet | OURS | nothing is shown: a message dialog answers its cancel button, every other dialog `E_ABORT`, the text is logged; no on-screen keyboard |
| XGameEvent (bbfbdcc7), XGameInvite (0651aae2/014d1cc3), XGameActivation (7f0fe8b8/2e4f76fe), XAppBroadcast + capture metadata (186d5592) | not yet | OURS | events counted and dropped; registrations only, no invite ever comes; not broadcasting |
| XAppCapture (a4f1aee2), XGameStreaming (0a2192aa) | not yet | refused (E_NOINTERFACE) | the host's Game Bar capture UI; no stream here |
| Accessibility / speech (3e241977/d722b373) | SpeechSynthesizerCreate, EnumerateInstalledVoices | host | Windows' local text-to-speech: no account, no window |
| XGameRuntimeIsFeatureAvailable (8836fe87), XSystemGetAnalyticsInfo (b884675d), XGameProtocol (95fd18d2), XErrorReport | not yet / export | host | local answers about this runtime and OS; no UI |
| `XSystemGetDeviceType` | - | OURS (xlrt registry, see 4) | does not go through the game runtime |

Tests: `run\rt_test.exe` (built and run by `build.cmd`, 111 checks) calls our module exactly as the title's library
does, on the host's real XAsync: every sign-in form, ids, gamertag components, privileges, events, async result
identities, packages, system ids, saves (below), store, UI, networking; at the end every counter of handles,
registrations and async operations is back at zero. `run\winwatch.exe <seconds> <command>` runs the game and
prints every window of another process that appears or becomes visible and every focus change to an account UI
host (exit 1 if any). `GULFSTREAM_RT_TRACE=1` puts a counting proxy in front of every interface, host's and ours: the
log names each first call (with seconds since load) and prints totals at the end.

#### Game saves (`rt_save.cpp`)
`<data>\saves\<XUID hex | machine>\<configuration id>\c.<container>.<hash>\` holds `manifest` (name, display
name, time, blob list) and the blob files of the current generation; `files\` is XGameSaveFiles' folder. A
container exists from its first submitted update. An update writes every new blob to a new file of the next
generation (flushed), the new manifest to `manifest.tmp` (flushed), and commits with ONE `MoveFileEx(replace,
write-through)`; a crash before it leaves the old save, and reopening the provider removes the leftovers. `rt_test`
checks recovery inside the affected container. The sibling `files\` can retain data independently. Run
`rt_test --save-stress` to repeat the save section 200 times in one process with that sibling data present after
the first pass. Updates allow one change per blob and up to 16 MB total, with a quota per provider. Reads use the
SDK sample layout (array, data, names; pointers into the title's buffer) and return `E_GS_BLOB_NOT_FOUND` or
`E_GS_PROVIDED_BUFFER_TOO_SMALL` as applicable. Async calls run on the title's queue worker. Container names are
validated, folder names are cut to 200 characters plus a hash (NTFS limit), and paths use the long-path form.

How far the title gets (2026-11-29, main's graphics module, traced): our user, package, local storage, HDR and
network answers in the first 1.1 s; the device; at about 2.3-3.6 s the host's GPU device is removed (nvlddmkm 153,
main's graphics module) and the title writes its crash dump to `T:\` (asking title id and sandbox) and stops at its
own `int 3`. In one run the title got further first: `XUserAddAsync(AddDefaultUserSilently)`, `XUserAddResult`,
`XUserGetId`, `XUserGetLocalId`, `XUserDuplicateHandle`, `XUserCloseHandle`, all ours. Saves, store and UI are
behind that.

### The launcher's debugger
`xlaunch --debug` plus: `--break <offset>[r][:n],...` (title offsets; registers, text arguments, callers; `r` also
prints the result on return), `--files` / `--files-all` (every file the process opens or asks about, with the
status), runtime errors of Windows components with their text. `tools\peek.py <exe> <address>` shows the string or
bytes at an address of the image file, `--find <text>` where a text lies.

### The launcher's memory guard (`src\launch\memguard.h`, 2026-12-04)
On 2026-12-03 a world run started on a full machine (system commit 65.8 of 66.7 GiB): the GPU paged and the driver reset
17 times. GPU slots bound the number of jobs, not memory. So `xlaunch`, after its GPU slot and the game-run lock, starts
the title only with commit headroom (CommitLimit - CommitTotal) >= `XL_MIN_COMMIT_HEADROOM_GB` (default 14) and a DXGI
local video memory budget (high-performance adapter) >= `XL_MIN_VRAM_BUDGET_GB` (default 12); otherwise it reads again
every 10 s (each reading printed with its reason) for up to `XL_MEM_WAIT_SECONDS` (default 900) and then exits with
code 5 without starting the title. A limit of 0 turns its check off; a value that cannot be read counts as short. Under
`gpurun --max-seconds` the wait is registered like a game-run lock wait (the kill clock stands still). During the run a
thread of xlaunch (nothing in the title's process) reads commit once a second: headroom below 2 GiB for 10 s in a row
is printed as `!!! MEMORY CRITICAL` (again every minute while it lasts); with `XL_MEM_ABORT=1` the run is then ended as
at the `--seconds` limit (exit reports first), exit code 6. `run\xlaunch.exe --mem-check` prints the reading and the
decision and exits (0 or 5) without a slot or a title. Tests: `memguard_test` (the decisions with given numbers) and
`xlaunch_test` (a refused run exits 5 and never starts its title).

### Not reached yet
The audio set-up now passes (see "Audio"); the title's sounds have not been reached yet. DirectStorage requests
with BCPack / swizzle / page lists,
game saves and the store were not called before the device; they wait behind it (both are ours now: see above).

- 2026-11-29, shaders (branch `shader`): the console SDK's shader compiler runs on this PC, so we compile HLSL of
  our own to console containers and dump any container (the title's too) with the vendor's disassembler. Our
  container reader and GFX10 decoder agree with it on all 36,610 instructions of 204 containers (0 unknown
  opcodes). The title's containers are stripped (no root signature, no reflection, bitcode stub); the native
  program is in the DXIL part behind an `XDAT` index, zlib-packed. First translation path (compute, no loops, no
  cross-lane instructions) runs three programs of ours bit-identical to the host-compiled originals on the
  RTX 5080. No title program translates yet: see `src\shader\README.md`, sections 7 and 8.

- 2026-11-29, shaders phase 2 (branch `shader`): the translator is a library (`src\shader\xshader.h`:
  `xs::translate(container, stage, options)` -> host DXIL + reflection, on-disk cache by shader hash, DXC
  in-process; `xshader batch` translates a folder of dumped containers on all cores). Resources are bound by
  root parameter and table offset (`src\shader\xs_rootsig.h` derives the host root signature from the title's;
  root arguments pass through unchanged). All six compute programs of the title translate and match the
  vendor's listing instruction for instruction; eight compute programs of ours and a vertex+pixel pair run
  or render bit-identical to the host-compiled originals. Programs that look across lanes run one host thread
  per native 64-lane wave. `src\shader\README.md` section 0 is written for the device module.

## Next
0. (done on `bringup`, see the table above.) Find what fills that object (disassemble title+0x2236E00..0x22370F5 call by call: `build\disasm.cmd <exe>
   <from> <to>`); if it is the device type, put a module of ours in front of the host's game runtime that answers
   as a Series X and forwards the rest.
1. `xcrdapi.dll`: done (see "DirectStorage"); left: page lists (an export of xmem.dll), BCPack speed once the title uses it.
2. `xmem.dll`: done (see "Memory"); next there: decide lazy views once the title streams, the host's slow map-then-unmap, the default allocator's page heaps.
3. `d3d12_xs.dll`: device creation, then the objects in the order the log asks for them.
4. The shader problem: the title's shaders are native code for the console's GPU. A translator to host shaders is
   the largest single piece of work in this project and decides when the first picture appears.

**Small UI text (branch `glyph`).** The setup screen's body text samples a linear 2048 Ã 2048 A8_UNORM texture with
one mip and one slice in the title's SHARED_WC pool. The vertex and pixel programs translate and run on the host.
The first upload held zero alpha. The title added 18,552 nonzero texels through later Map/Unmap calls while the
original view stayed bound. Both homes of the committed pool lack the physical page indices used by the write watch.
Unmap now schedules an ordered refresh of the existing host texture for unwatched placed CPU textures. It keeps
the pool in its chosen home and coalesces writes before submission. `xstest --cpu-pool-unmap` reads back the first
submission after a mapped write. See `xl-scratch\codex\glyph\REPORT.md` for the captures and texel measurements.

## Translator 38 and raw GPU addresses (2026-12-01)

A translated GLOBAL instruction can read or write the title's contiguous GPU-writable, write-combined pool in VRAM. The module binds the pool's existing byte-address buffer and its 64-bit title base. The shader checks the whole access before narrowing to a host offset. Byte and halfword loads support sign extension. Dword loads and stores cover one through four words. Both forms of 32-bit atomic add use the same window. Pinned RAM pools and remappable physical pages currently fall outside it and give zero on read or discard a write. [Binding and remap design](docs/unified-memory-design.md#17-raw-addresses-in-translated-shaders)

All 291 GPU comparisons passed on the RTX 5080, including eight new lane and software-wave fixtures. Four mutations independently broke the high-word check, vector bounds, sign extension and atomic memory effects. The module harness copied between real BAR addresses and confirmed that two successive physical pages at the same excluded VA received no stray store. Run it from the worktree root with `run\xmem_vram_test.exe --global-window build\obj\xs\global_window.cdxil`. The graphics module build generates the fixture with the local console compiler.

The cold census matched translator 36 on every recorded pipeline key and verdict, with 21,172 of 28,139 creations translated. One 200-second ingame.pad run reached the prologue and movement HUD. The scene remained black. The 2,200 MiB BAR pool existed, yet the title recorded zero raw-window bindings and zero window-binding refusals through frame 3,600. The three GLOBAL opcode refusal categories disappeared. The incomplete BVH job still skipped 155.1 commands per world frame in the final 300-frame interval, and only 14 of its 53 pipelines were real. The next memory work is tracing the first affected title pipeline through its next refusal and publishing paged homes at submission.

Cache reflection from the title run identified five successfully translated compute stages requiring the window. The cold offline corpus produced zero successful stages with that flag. The run recorded no window bindings. These five cache keys give a starting point for tracing pipeline creation, all-or-none middleware gating and actual dispatch.

## Translator 42, program tables and physical address lookup (2026-12-01)

Three recorded stages, two geometry programs and one compute program, use the next instruction address to build
a raw buffer descriptor over constants inside their own shader images. Translator 42 embeds those words into the
host shader. Scalar loads through numeric register pairs use a title address, while recognized spilled root
arguments retain their existing bindings. One recorded pixel shader constructs its address from a low dword and
zero high dword, reads four words at a constant offset, then uses them to construct a sampler. Passing the load
exposes a separate sampler refusal.

The five compute programs that requested the old window all come from the title's BVH middleware. Two take the
first GLOBAL store address from a 64-bit field at the beginning of a 40-byte input record. Pipeline creation alone
does not establish which physical pages a dispatch used. With DRED enabled, XL_D3D_RAW_TRACE=1 samples root values
and a few record fields during recording, including commands gated by an incomplete middleware job.

The space-96 descriptor table resolves WC/BAR, pinned RAM, page-group, range-home and ordinary chunk mappings before
submission. Only address and descriptor metadata moves. The module test resubmits the same closed list after
remapping two nonadjacent pages and after removing a mapping. Its vector also crosses from a physical group into an
ordinary chunk and through a GPU-only reservation that inherited its source permissions. A partial store leaves
both canaries in the mapped page intact. [Address model and publication order](docs/unified-memory-design.md#17-raw-addresses-in-translated-shaders)

One recorded compute program loads eight words into s100 through s107. The last two words remain numeric in VCC
until a later mask write. The GPU tests cover that overlap, a sixteen-word load across two directory rows and a
partial load at the end of a mapping. GLOBAL atomic subtract and floating maximum preserve returning and
nonreturning behavior. Contended returns, NaN payloads, signed zeros and subnormal order have GPU controls.

On the RTX 5080, 302 comparisons passed and all ten new mutations changed the readback. For 4,096 lanes issuing
16 dependent loads each, median GPU dispatch time was 2.176 Âµs on the fast range, 5.472 Âµs through a two-row
directory, and 11.616 Âµs through a 1,024-row directory. The direct-buffer reference took 1.920â1.952 Âµs.
These are aggregate throughput measurements for a small resident working set.

The cold census translated 21,254 of 28,139 pipeline calls, gaining 82 with zero lost keys. In the
200-second prologue run, the old PC and numeric scalar-load refusals fell from 505 and 384 per world frame
to zero. Newly exposed refusals included 299 computed descriptors per frame. The BVH group reached 20 of
53 real pipelines (previously 14), so the title still bound the raw window zero times. At recording time,
one of the two 40-byte input buffers came from a command-allocator upload page, while other BVH stages
bound paged root views in a 256 MiB physical page group. The indirect destinations of the gated stores
remain unconfirmed. The prologue HUD drew over black, and the launcher's five-minute exit timeout repeated.
Of the 49 successful stages newly cached during this run, 18 requested the raw window, up from five on
translator 38. All 18 native stage hashes occur in the title's BVH builder DLL.

### Descriptor recording lifetime and raw word UAVs

The oversized title view heap uses 128-entry pages for copies outside the host's direct region. Each recording retains its pages for replay. Once the recording is reset, reclamation follows the last submission on each queue that used it. Unchanged source tables share one GPU descriptor range within a recording. An unknown table extent consumes zero ring entries.

The compute binding path can give one statically identified raw UAV a compatible word view over an aligned R32_UINT buffer range. The graphics fixture verifies a nonzero first element, the old value returned by the atomic, the stored sum, preservation of neighboring words and switching back to the original typed pipeline. A misaligned typed range suppresses the dispatch.

Per-frame GPU, CPU, wait and descriptor measurements are available with `XL_WORLD_PROFILE=1`. See [Profiling a world frame](src/d3d12_xs/README.md#profiling-a-world-frame).

Two 200-second sizing runs peaked at 151,296 and 103,552 reserved descriptors. The default now reserves 196,608, returning 299,008 entries to direct indexing on this PC. Two further runs with the smaller default reached the launcher limit with zero ring exhaustion and zero driver resets. The console program previously seen with a typed UAV at its raw atomic slot did not appear in those traces. Its binding correction is verified by GPU readback.

In the black prologue, matched intervals of 531 and 509 frames had median frame times of 98.17 and 94.61 ms. The 77 and 105 frames taking at least 200 ms averaged 500.43 and 520.41 ms wall time, of which 12.31 and 10.49 ms were covered by recorded GPU lists. All five CPU fence-wait sites took zero time in those frames. No on-title-thread graphics pipeline deserialization occurred in either world interval, while the first 300 frames included 25,450 such calls per run. The expensive world operations included about 200 command-list resets and closes and 5,000 indirect calls per frame, with compiler activity visible in worker stacks. The two most expensive measured programs, `9cd6e63181ee52ef` and `f18ca52f61d24c64`, both used the wave model. The captures showed movement prompts over black.

## Paged buffer views after a partial remap (D30)

A descriptor created while a 1 MiB remap is partway through its 16 page updates can leave a short region in the address map. The completed remap validates every claimed slot, so the short extent can survive into a later dispatch. A subsequent view now grows that region over consecutive pages of the same home and absorbs continuing neighbours as needed. The existing host buffer and its GPU address stay in use.

On the RTX 5080, `xmem_vram_test --half-remap` reproduced both field signatures with `XL_PAGED_GROW=0`. The table UAV at 8 MiB left all 65,536 words zero. A null raw SRV at 12 MiB made the shader write one to every table word. The root UAV remained correct throughout. With growth enabled, both readbacks were exact, including a separate 256 KiB view spanning a held region and two restored pages. The forced fixture recorded three views past a run with growth disabled and zero with it enabled.

Three CPU-loaded runs per configuration completed 36 natural churn rounds each. Every post-round readback was exact in both configurations. During the measured rounds, the views-past-a-run counter increased by 17,790 with growth disabled and 3,003 with growth enabled. This counter includes view creation while remapping is still in progress.

## World-load compute program d639cccd115c67e0

A v57 DRED trace placed this dispatch in flight on two queues at frame 1641.
With v58, pre-submission inspection at frame 1275 retained all 12 bindings.
The translated shader declared four raw UAVs. Root table 1 supplied a
32-byte structured view at slot 1, a 16-byte structured view at slot 2,
and an R32_UINT view at slot 3. Each retained its descriptor revision from
recording through submission inspection. Root table 0 supplied a raw UAV
at slot 185. The generated DXIL matched the v58 warm cache byte for byte.

The runtime can substitute one raw UAV alias. It now refuses this stage
by its 128-bit identity at pipeline creation while reflection requires
multiple raw outputs. The pipeline and skipped-dispatch counters identify
the program. Restoring it requires compatible views for all three outputs
and a timing measurement for the software-wave implementation.

At frame 1805 on v58 the System log recorded 16 NVIDIA shader-warp MMU
faults and three event 153 records. At frame 1618 on heapmap with v52 it
recorded one event 153. Neither run retained a breadcrumb identifying the
faulting command.

Two warm v58 runs with the refusal reached the 240-second launcher limit
with zero resets. The DRED run counted 352 omitted dispatches through frame
1484. Its 872,575 retired operation samples included zero executions of this
stage. The ordinary run counted 820 omissions through frame 1670. Other
compute work remains expensive. With profiling, 130 samples of software-wave
program `39d429730ed3212c` had a median GPU interval of 216.96 ms.

Update 2026-12-02 (branch rawalias): the outputs are served exactly now. Placed structured UAVs are written raw at
creation, R32_UINT views and structured views with counters get raw aliases, and a stage may have any number of them
(src\d3d12_xs\README.md, "Raw UAV aliases"; test `xstest --raw-outputs` under GPU-based validation, control
XL_RAW_ALIAS_MULTI=0). NVIDIA returned the right words through the mismatched views in that test; only the host's
validation shows them. The program itself stays refused by its identity (XL_WAVE_UNMEASURED=1 builds it): it is an
append pass (a global counter in the 32-byte element, a histogram in the R32_UINT view, 16-byte records bounded by
the view's size) whose loops run over counts read from the title's data. The xstime fixture with heap views by kind
measured 4.9 ms at 206 and 220 groups with no loop past 698 iterations, but its synthetic inputs never reach the
output stores, so the title's own dispatch time is still unknown.

## Translator 61 integration

Compute stage `33aaf418db1a0433` uses six channel-class Texture2D reads and a scalar
d16 buffer store in the same lane program. Four reads come from root parameter 0,
two from parameter 1. The typed output is a separate entry in parameter 1.
With complementary float and integer SRVs and an R32_UINT output, a one-group GPU
replay matched 32,768 output words against fixed declarations for each combination.
Both runs wrote 128 zero-extended halfwords and preserved the remaining typed output.
Marking the selected texture-load arm and passing its low half through the first d16
store gave the expected 64 distinct witnesses for each mask.

The full cold cache contains a second mixed program, `3731352068f8f2fb`, also an
8 by 8 lane group. Its two class-selected reads and four-component packed d16
store occupy separate entries. With an R8_UINT output, one active invocation wrote
64 to byte 21. The three UAVs matched the fixed-format reference across all 196,608
bytes for each of two complementary FLOAT/UINT masks. Feeding the selected load
arm through the d16 store changed that byte to the expected marker in each test.
The two mixed programs are the complete overlap among 1,248 successful compute
entries in the cold cache. Neither uses one table slot for both purposes.

On the same 27,888 pipeline keys and 28,139 recorded calls, translator 61 compiled
23,482 keys and 23,709 calls. This is the exact union of translators 59 and 60.
All retained compute stages kept their execution model. Of the 4,406 refused keys,
each gave an exact diagnostic already recorded by at least one parent.

A translator 60 world profile recorded 683 retired software-wave dispatches of
lighting stage `47ab95d0bc45013b`. GPU intervals ranged from 15.61 to 20.32 ms
with a 15.81 ms median. Its 42,780-byte DXIL and reflected bindings are identical
in the v60 world cache and the v61 cold census. Integration 4 ALLOWS this wave by
default: 15.8 ms per dispatch is far below the 2 s TDR limit, and the lit picture
needs the stage (it was the one gated by default in translator 61, commit 6d3d2ec).
`XL_LIGHTING_WAVE_47AB=0` refuses it again by name at PSO creation (verdict
"compute 47ab95d0bc45013b: lighting software wave refused by ...", the verdict table
prints its digits as #), for A/B runs or a
tighter submission budget. Checked through the production PSO builder (xswarm over
integ3's three-program journal): by default two of three pipelines are ready (47ab allowed, d639cccd refused);
with `XL_LIGHTING_WAVE_47AB=0` one is. It is the one wave-model compute program above the
CONTRIBUTING.md ~5 ms gate that runs by default; a future lane translation removes the
cost.

## Array depth views in the black prologue

The object SRV path read the `Texture2D` plane field even for a `Texture2DArray`
view. That field overlaps the array's first slice. A view starting at a later
slice therefore appeared to request an unavailable plane and received a null
descriptor. The array path now uses its own plane field. `xstest --depth-array-srv`
clears two D16 slices to distinct values and reads each through a separate SRV.

The earlier frame dump follows the tone-map draw `a3d2654495436d20` into the
4K upscale `ce8ae4a9f9d2a322` and the presented back buffer. Further upstream,
`bf31c295b86db955` requests three R16_UNORM UAVs over depth arrays. The PC
resources lack UAV access, so those writes are lost. The main deferred passes
`8b18777c200e3c7c` and `4994fa37c525c599` also target a D16S8 texture whose
stencil plane has no host backing. The 24 MiB paged buffer referenced by
`4994fa37c525c599` has no backing in that trace. These failures leave multiple
possible causes of the black frame.

## Integration 4 (translator 61 + heap windows + array-slice SRV + first-bind builders)

One tree from translator 61 (integ3 458c0fb), heapmap f2d20c4 (heap windows: the title's view heap on three host
heaps), Sol's array-slice SRV fix (dark ffcafa7) and Sol's first-bind pipeline builders (dark2 ff176d0, 9cfc7bc,
ce09a16). The translator stays 61: no shader output changed.
- `d16_views_proven` (translator 59's d16 proof) reads the tables through the windows: `windows_direct`, the whole
  heap's `count` as extent, `windows_cpu_of` for the handle; `windows_ready` runs before `allow_d16_views` in
  dispatch and ExecuteIndirect. `bound_float_views` (translator 60) uses `windows_direct` too.
- At ExecuteCommandLists a list is left out when the host refuses it (heap windows' allocator stamp) or when its d16
  evidence changed type; a list already refused by the host does not run the d16 check.
- `47ab95d0bc45013b` runs by default (above).
- Tests: build.cmd with every xstest and control (--windows 6 controls, --ring 3, --lists, --d16s8, --d16 mutations,
  --depth-array-srv, pcache_test builder-order / builder-reserve), bench.cmd 408/408, negative.sh (translator 54 and
  60 mutations fail as they must). Old-code controls outside build.cmd: --depth-array-srv with 446e8d2's
  xs_device.cpp reads 0 from slice 1 (exit 3); the builder fixtures with the earlier xs_translate.obj give order
  3 2 1 4 and no reserved builder (exit 1). 0 driver resets.

## Integration 5 (translator 65: integration 4 + hybrid 63 + rawalias)

One tree from integration 4 (20d4a7d: translator 61, heap windows, first-bind builders), branch `hybrid` (5c948c2:
the paired and hybrid per-lane forms of the wave model, the g-loop gate, DPP8 `fi:0`, no `break` in paired loops;
[shader README section 11](src/shader/README.md#11-the-hybrid-model-a-thread-per-lane-cross-lane-values-through-group-memory-design-2026-12-01))
and branch `rawalias` (b259ba2: raw UAV aliases for any number of raw outputs per compute stage, `List::alias_params`),
plus main 607a448 (three GPU slots). Translator **65**: its output differs from 61 (integ4), 62/63 (hybrid) and 64
(Codex's shader17), so it takes a number of its own (`xshader.h` history comment).
- Shader merge: `channel_classes` (translator 60) runs before the per-lane form choice; the forms emit through the same
  emitter, so the channel-class twins, the d16 proofs and the provenance work reach them unchanged. `negative.sh` keeps
  translator 60's and 62's mutation blocks.
- rawalias meets the heap windows (README of d3d12_xs, "Heap windows"): `ring_table` takes both the alias key and the
  window (callers that passed `UINT32_MAX` as the raw slot pass 0 aliases); `raw_uav_tables` copies into the ring of
  the bound window (`windows_alias_window`), recognises direct tables by `windows_direct`, names DRED handles by
  `windows_cpu_of`; `switch_window` and `emit` (stale) clear `alias_params`, `emit` clears a re-emitted table's
  `aliases`; the d16 proof refuses a slot bound as an alias (`alias_bound`, was `alias_param`/`alias_slot`); integ4's
  removal of `d16_tables_bound` stays. With the windows almost every table is direct, so a raw-alias table of a
  signature with volatile descriptors (all 105 of the title's) refuses the dispatch by name ("raw UAV aliases need a
  bind-ring copy of an unchanged table"); single-alias programs were refused the same way in integ4, programs with
  several raw outputs ran with mismatched views before rawalias. How many world dispatches this refuses is not
  measured (no game run in this task).
- Gate (ea2e3d4): three of the four translator-55 provenance programs (07c502dc375e97f3, 19214e0bfa00bc0f,
  a8adc09d38c4d7d9) translate in the PAIRED form at 65 (b74b3bb30061f225 stays wave). Neither parent ran them in the
  title (61 refused them at PSO creation, 63 at translation), so the timing refusal now holds for every cross-lane
  model; only a lane translation would pass. `d639cccd115c67e0` (paired at 65) stays refused by identity
  (`XL_WAVE_UNMEASURED=1`). `47ab95d0bc45013b` is paired at 65 (wave at 61); `XL_LIGHTING_WAVE_47AB=0` refuses only its
  wave form.
- The runtime keeps conditional d16 stores gated for every cross-lane model. Raw UAV alias copies require matching
  descriptor revisions and space for the root signature's current read span. A direct table's static descriptor
  promise covers only alias slots within its declared span.
- Tests (0 NVIDIA driver resets in every job): `build.cmd` with every xstest and control green (integ4's list: --windows
  and its 6 controls, --ring and 3 controls, --lists, --d16s8, --d16 mutations, --depth-array-srv, pcache_test
  builder-order / builder-reserve; rawalias's --raw-outputs and its XL_RAW_ALIAS_MULTI=0 control). New:
  `xstest --raw-outputs` case 5 (an aliased table with three aliases across a change of window 0 -> 1: a new copy in
  window 1's ring, words exact, no host validation error) and case 6 (a volatile table bound directly in window 0:
  refused, nothing written); controls `XL_WINDOWS_TEST_KEEP_ALIASES=1` (second dispatch: 0 alias binds, 3 host
  validation errors) and `XL_WINDOWS_TEST_ALIAS_WINDOW0=1` (the copy goes to window 0's ring while window 1 is bound:
  4 errors) fail case 5's own checks. `bench.cmd`: all 782 runs passed (integ4 408; hybrid's four models per compute
  test). `negative.sh`: 242 named outcomes, exactly the union of integ4's 224 and hybrid62's 234 (219 mutations
  caught, 17 refusals, 6 passing controls; translator 54, 60 and 62 mutations fail as they must).
- Cold recount (shader4 dump, 27,888 keys / 28,139 calls; `xl-scratch\claude-integ5\compare65.out`): 23,492 keys /
  23,719 calls translate (61: 23,482 / 23,709). Against 61: +10 keys, **0 lost** (2 DPP row/bank masks, 8 the host
  compiler refused in the wave model; all paired now). Against hybrid's 62: +1,385, 0 lost. The union of 61 and 62 is
  23,491: all kept, plus one key neither parent translated (compute `2c950b8a8e4cd6c8`: 61's d16 proof + the paired form,
  which the host compiler accepts where it refused 61's wave text). Compute models: 905 lane (unchanged), 297 paired
  (287 from the wave model, 10 new), 56 wave; no program left the lane model.
- Warm-up (`world65` = a copy of integ4's world61 cache and journal, xswarm 8 threads, two passes): 28,020 pipeline
  records, 23,543 ready (integ4: 23,522) and 4,477 stand-ins, 0 not usable. The first pass parked
  `1a376b38ef31c356` (paired at 65, 1,679,880 bytes of DXIL) at the host compiler's 1 GiB guard (ERROR_RETRY, as
  integ3's v61 pass did with its 1.13 MB wave text); the second pass applied the runaway verdict and finished. Named
  refusals there: the four provenance programs (4 pipelines), `d639cccd115c67e0`, `f08d0079ef441f30` (still wave).

## Translator 71 guarded scalar reads and half medians

The title's depth and material shaders can reuse scalar registers for a
descriptor on one path and for numerical data or an address on another.
A guard derived from SCC, or a mask set to zero on one path, selects which
values the shader can consume. The translator follows that guard through
forward branches and retains the existing named refusal when validity is
unproven. Half-precision median uses the ordered RDNA2 selection rule and
preserves the selected encoding, including signed zero and NaN payloads.

On the 28,139-call dump the CPU recount gained 108 complete pipelines and
185 graphics program blobs over version 65, with zero losses. The recovered
world candidates include all 12 half-median labels and 104 guarded-read
labels across R4, R11 and R15.
[Proof and fixture coverage](src/shader/README.md#guarded-scalar-reads-and-half-medians-translator-71)

## Incremental shader recount on translator 65

XSC6 checks the full stage key and a checksum of the result, including the
execution model, model note, barrier sites and group-barrier loops. Both DXC
attempts in a paired or hybrid to wave fallback use the same content cache.
The 384-pipeline CPU sample matched night1 with empty caches, warm DXIL and
warm stages. A forced hybrid fixture kept 12 sites and two loops on a stage hit.

A version-only bump rebuilt the entire census in 51.2 seconds at Idle priority
with eight workers and a seeded DXIL cache. All 27,888 pipeline verdicts,
21,509 program verdicts and 46,969 stage fingerprints matched translator 65
and the night1 baseline. DXC retried 15 refused inputs.
[Recount procedure](src/shader/README.md#incremental-recounts-and-the-dxil-content-cache)
### HDR producer trace and compute wave number (2026-12-02)

In guarded frame 1437 the tone mapper's HDR input moved by one 64 KiB page
to `0x16951b0000`. Tone mapper `a3d2654495436d20` read the same host texture
as the preceding indirect tile filter. Readback at its UAV-to-RT transition
and again just before downstream reads measured 0.889% of texels with any
nonzero channel. Both indirect draws had zero vertices in their GPU
argument buffer, so neither changed the HDR. The paired tile-compaction
dispatch and argument initialization did record host commands.

The title transitions this HDR to UAV immediately before the full-size
`e7c9a221c8ed1615` pass. The pass was pending in frame 1437 and refused by
the translator in frame 1523. Frame 1437 showed two null UAVs in its
output slot range, two backed float-channel Texture2D UAVs, and mismatched
descriptor records beyond those entries. The render-target input bound to
that pass had zero RGB in the last readback before its dispatch. Earlier
snapshots of that input and of the mip chain produced by `47ab95d0bc45013b`
had nonzero RGB.

The journal pairs both compute programs with root signature
`6ea7c688d1520842`. The Windows root-signature deserializer reports ten
slots in its second table, all matching the metadata of `47ab95d0bc45013b`.
The full-resolution program names a 23-slot table there in its own stage
metadata. A scratch descriptor-window dump confirmed the ten-slot root at
recording and found the producer's slot 20 in the CPU mirror at submission.
It is an `R16G16B16A16_FLOAT` UAV for the exact host texture read by the tone
mapper. The live host table covered none of the six output slots. The
window runs recorded 0.06 and 0.10 descriptor-table bind skips per frame
compared with 76.90 in the focused dark3 run. In the second window run the
scene RGB again reached zero before the skipped full-resolution dispatch.

Translator 64 lowers bits 20 through 24 of the RDNA2 compute TG_SIZE
word. The lane model derives the native wave number from the flattened
group index. The software-wave fixture derives it from its host thread
index. Both matched all 256 written words on the RTX 5080. Taking the
lane index from X alone changed 192 words. The runtime refuses unproved
typed Texture2D stores and unmeasured automatic software-wave selections
for programs using this field. `be67e1d0108ed7a4` still uses the
unmodelled ordered-append field.

### HDR producer, store types and castable R32 targets (hdrprod, translator 66, 2026-12-03)

- **Root signature of the HDR producer `e7c9a221c8ed1615`**: the generic 2-table root `6ea7c688d1520842` (root 1
  declares 10 entries; the program reads 0..22) is the title's own binding (a console table is a base address) and the
  covering host tables make it exact. Ours: a bind recorded before the program was built had only the declared span made
  current (entries 19-22 stale in dark3's frame 1437). Now checked at dispatch (`src\d3d12_xs\README.md` "Table extents
  at dispatch"); in the branch world run it left out 0 dispatches. Heap windows use the same span, so the entries the
  program reads (root 1 entries 15-22) are shown or copied into the bind ring whenever the dispatch runs.
- **Entry 18 store**: typed along every path (`src\shader\README.md` "Store types along every path"); the program now
  translates offline (lane model; entry 18 float, entry 19 uint). Cold recount against translator 61: 27,888 keys both,
  +1 translated (the TG_SIZE program), 0 lost.
- **Entry 19 R9G9B9E5 over R32_UINT**: castable targets (`src\d3d12_xs\README.md` "Castable R32 targets"). World run:
  182 textures made castable, 37 R9G9B9E5 views of GPU-written targets served (the "targets in another format 37" of
  before), 0 left null.
- **World run (170 s, captures every 20 s, unpaused focused pad, warm translator-66 cache)**: 1,686 frames by 119 s
  (control on main: 1,390 frames in 170 s), p50 33.4 ms, mean 53.8 ms (control 118.3 ms); then one GPU hang (nvlddmkm
  153, DXGI_ERROR_DEVICE_HUNG, no page fault): a list recorded in frame 1685 stopped at its 38th draw/dispatch, an
  indirect compute dispatch of `c68744cb4d898807` (after `7029341416612cf3`, `47ca1c200eb9357b`, `aed8b812ff71bc7e`,
  group 8x4x1, the same tables). The control never reached that point, so whether it follows from the newly served
  views or the newly translated producer is open (next: a frame dump before frame 1685, the indirect argument words of
  that chain, and its producer).

## Scene lighting and low graphics addresses in translator 78

The v76 frame had 34 omitted draws on the HDR producer's scene-colour input.
Twenty-three graphics records covering 30 of those draws now translate in the
lane model, including all eight uses of the mixed scalar/mask pair in
`29386d5dad148ead`. A 64-bit scalar move in a wave32 pixel shader can copy an
ordinary number in one word and a lane predicate in the other. Each word
retains its own definedness and EXEC validity through the move. SCC saves in
either VCC word store 0 or 1. VCC_HI can also hold a uniform mask independently
of a vector comparison writing VCC_LO.

Two subsequent 320 Ã 180 compute dispatches bind scene colour at UAV 9 and
UAV 6. Both native programs arrange an 8 Ã 8 group into consecutive quads
before sampling. On the qualified RTX 5080 the paired form keeps each quad
together, including across scalar branches. An independent 8 Ã 8 HLSL
reference matched 4,096 GPU output words for implicit sampling and mip LOD.
The v78 census completed 341 additional distinct pipeline records. All 339
newly completed graphics pipelines use lane-model pixel shaders. The two paired
compute pipelines took 0.038 ms and 0.086 ms at the recorded group counts in
synthetic timestamp fixtures on the qualified RTX 5080.

The 3,128-entry descriptor heap requests 100,096 bytes in a 128 KiB low-address
section. The former XMem fence briefly freed the entire 2â4 GiB window on
each low allocation. A competing host thread captured a 1 GiB range there
in the fixture. XMem now carves only the requested address interval out of
a placeholder. The same fixture obtained 256 consecutive section-backed heaps
while the host made 5,122 unsuccessful claims on the protected remainder.
Holding the requested 128 KiB of VA reproduced error 487 at unchanged commit.
Run `xmem_test test low_descriptors` for both controls.
The dynamic-unload fixture also verified that the module releases its remaining
placeholders while title allocations keep their own ownership.
The warm v78 Prolog capture recorded 354 scene draws and omitted six. The sky
dispatch retired 247 times, with a GPU median of 0.319 ms and p95 of 0.376 ms
at 320 x 180 groups. Its first scene output raised the sampled nonzero fraction
from zero to 100%, with a maximum of 8.9407e-7. The same-present PNG still had
98.712% of pixels within two RGB codes of the median (v76: 97.295%). The title
omitted the translated lighting program `dcc47b948adf04a7` at PSO binding.
Its Texture3D sampler uses point XY and mip (word 2 is `0x14000000`), a
profile still refused by the device sampler check. The shader samples both
volume views at LOD zero.

## Translator 79 point-filtered lighting and relative instance IDs

The SDK cook of a point-filtered 3D texture with clamp on U, V and W produced
the lighting sampler's four descriptor words. With Z filter field zero, both
the base-level samples and the fractional-LOD samples matched explicit host
texel loads across 29,165 pixels, including coordinates outside all six faces.
The device admits this exact non-comparison descriptor. On the RTX 5080 the
paired lighting shader ran 312 times at 320 x 180 groups in the Prolog. Its
GPU median was 0.262 ms, p95 0.649 ms and p99 1.115 ms. One dispatch took
6.812 ms. The world run recorded zero NVIDIA 153 events.

With the lead's world pad script, 3,753 of 10,240 sampled scene texels had
finite RGB at or above the smallest normal half magnitude before the HDR pass.
In its output, 3,990 texels met the same test. The same-present PNG had 57.324%
of pixels within two codes of median RGB (238, 249, 254). The historical v78
capture had 62 qualifying scene texels and 98.712% of PNG pixels near its median.
A v78 control with the same initial save, pad script and 205-second dump trigger
had 119 to 122 qualifying scene texels, 126 to 131 qualifying HDR texels and
97.233% of PNG pixels near the median. Quantization of the saved v78 row images
accounts for the ranges. The two captures landed one second apart.

The vertex fetch adds the draw's start instance when addressing instance data.
An ordinary scalar-buffer value added to the entry instance ID uses the relative
ID instead. Four instances starting at 7 matched the zero-start reference at
all 29,168 written pixels. Ten more graphics pipelines complete in the census.
All previously translated stage fingerprints are unchanged.

Two of 364 scene draws were omitted in the diagnostic frame. One pixel stage
encodes a cube-array slice as eight times a byte-valued slice plus the cube face.
The other draw is a streamed distant-lights pipeline with two render targets.
Its vertex container takes both instance and vertex IDs and exports clip distance.
Its vertex entry ABI is still refused. The pixel stage translates on native lanes.

## Translator 88 typed views

(viewtype2, merged with vecbuf2 onto main 87 as translator 90.)

Compute program `ef012c7e511ff01f` has an R8G8B8A8_UNORM UAV at root 1
slot 5. Its float store sends the original register bits to the host's UNORM
conversion. Program `aa12c4f753b1d89c` has a float depth SRV at slot 1
and an R32_UINT SRV at slot 5. Each uses the declaration for its view even
when subsequent instructions interpret the bits differently. Both compile
in the software-wave model on this branch.

Typed bindings in a fixed root table that lack a compatible class have a
named draw or dispatch refusal. [Descriptor proof and replay](src/shader/README.md#translator-88-typed-view-bindings)

**`XL_TYPED_INDEXED` (open exactness gap).** A typed SRV/UAV that a program
reaches outside a fixed root table (heap-indexed or a root view,
`Binding::root_type != 3`) has no bound-format proof yet. Default (unset): the
draw or dispatch is issued as translator 81 issued it, counted ("outside table
served" in the `typed views` stats line) and named once per program
(`d3d12_xs typed view: ... issued as in translator 81`, at most 256 lines).
`XL_TYPED_INDEXED=refuse` leaves those commands out by name instead ("typed
SRV/UAV outside a fixed root table has no bound format proof"); that drops
10,236 of 22,893 translated graphics pipeline keys (44.7 %) and 211 of 1,271
compute keys. The switch is read in `src/d3d12_xs/xs_list.cpp`
(`g_typed_indexed_refuse`). The fixed-table typed views of the same programs
are checked either way. Closing the gap needs a class proof for indexed views
(the entry the program reads is known only on the GPU).

Audit fixes (viewtype `AUDIT-fable.md`): B2, a graphics table of the windowed
heap kept handle 0 (stored before `windows_table` filled it) and its typed
draws were refused; `xstest --windows` case 12 draws a translated typed
graphics pair there, with the old order as its control
(`XL_WINDOWS_TEST_TABLE_FIRST=1`). The typed check is the last gate of every
draw and dispatch (S3); guest and API descriptor copies no longer carry class
bits from a source that moved (S4). S2 done (imgfix/capfix, 2026-12-04): the
check table chains 512-word blocks per recording (up to 64 = 32,768 words;
the world's compute lists needed 700 to 1,400 and lost ~148 dispatches per
frame to the old one-block "capacity" refusal); beyond 64 blocks "recording has
more than 32,768 volatile typed view words", without memory "no memory for a
typed view check block"; `xstest --typed-chain` (control
`XL_TEST_TYPED_CHECK_FIRST_BLOCK=1`). Not done: S5 (tables without
`DESCRIPTORS_VOLATILE` get no submission check). A command list left out at
submission (a class changed after recording) loses its barriers and copies too,
as with d16. Since translator 94 (colorchain2 audit N2) such a list (host refusal,
d16 or typed check) keeps its place in the batch with `List::gpu_left_out`: its
GPU work is left out whole, its recorded memory values, fence signals and waits
are applied in order like a host-empty list's, so nothing waiting on them hangs
(counters `lists_left_out_kept`, `lists_left_out_values`; `xstest
--left-out-values`, control `XL_LEFT_OUT_VALUES=0` loses the signal). Lists
closed by us or whose Close failed are still removed: their values would be partial.

## Pixel depth ordering

The title uses forced early tests on a UAV-only pass with a read-only depth buffer. Other
packets enable forced early tests and depth writes together. Translator 85 preserves the
timing of depth and stencil updates through pixel discard and carries conservative depth
directions into offline pixel shaders. See the [packet states and controls](src/shader/README.md#translator-85-pixel-depth).

Against translator 81, all 27,888 pipeline verdicts and 21,509 program verdicts match.
The 2,628 changed stage fingerprints are all lane-model pixel shaders with forced early
tests or conservative depth exports. Every execution model is preserved.

## Translator 93 wave32 scalar mask pairs

A wave32 compute shader can copy two numeric dwords into VCC and recover
both with `s_mov_b64`. When a 64-bit scalar operation is lowered to a single
lane predicate, it invalidates the high word's previous register view.
A subsequent read that needs the unrepresented word is refused. The 32-bit
forms, vector comparisons and carry masks still write one dword in wave32.

The 28,139-call census found 14 previously translated pipelines that used
stale high words. Thirteen pair a mesh shader with an affected pixel shader.
The compute program `9a468d0e1fdf1bac` read a stale high word as a predicate.
Compute program `fa8d9a38bbdfc1a5` now translates in the lane model after
recovering both numeric words from VCC. Every retained pipeline keeps its
translator 90 stage fingerprints. The 13 changed mesh fingerprints
belong to refused pipelines and reflect the omitted pixel shader packing key.

## Translator 97 integration

Translator 97 combines translator 94 with the wave32 scalar moves from
hiword and the integer volume formats from widevol. A wave32 scalar pair
copy refuses a partially valid uniform mask when the destination is VCC.
SGPR pair copies carry each word's validity into later reads.

The qualified RTX 5080 census completes 24,728 of 28,139 pipeline calls,
up from 24,713 on v94. All 15 pipelines recovered by v96 still translate,
including two lane-model compute programs. All 27,888 pipeline verdicts,
21,509 program verdicts, and 48,152 stage fingerprints match v96. The integer
volume change qualifies bound descriptors at runtime.

### Integer volume stores

Backed Texture3D UAVs with R32G32_UINT, R32G32B32A32_UINT, or R8_UINT can
select the existing integer store. The first two preserve each 32-bit channel.
Direct3D specifies unsigned saturation at 255 for R8_UINT, and a PC GFX10.3
Radeon probe measured that result. Scarlett still needs a hardware measurement.
The device reports the DXGI format at the first failing slot of each refused
command and totals those refusals by format at shutdown. An admitted format in
that log identifies a missing backing or Texture3D view proof.

Archived frame dumps show R8_UINT at root 1 slot 1 for `0d2292db70606d58`
and `e457e67c002e8a45`. `f7d854261939feb9` uses R32_UINT at slot 8, with
both backed and null instances in the archive. `51f8dbc8ef1f6dbd` uses
R8G8B8A8_UNORM at slot 0 and still needs a conversion proof. All four use
the lane model. [Device checks and GPU fixtures](src/d3d12_xs/README.md#integer-volume-store-fixtures)

## Translator 80 formatted stores and pixel shader register liveness

The dominant d16 refusal in the 1,802-frame depthcls baseline came from a
lane compute clear on a backed R16G16B16A16_UINT buffer. It accounted for
231,571 skipped dispatches. The other 2,889 skips had no backing. The d16
bind proof now accepts that four-channel format after the existing descriptor
publication and submission checks. The store unpacks successive low and high
16-bit halves and writes zero to omitted channels. An R8_UINT view still needs
proof that channel zero fits eight bits.

When the bounded pixel shader analysis reaches its instruction limit, it now
checks which tainted scalar registers and condition codes are live at each
pending successor. In the 28,139-call dump this admits 18 pixel programs and
15 complete pipeline records, including two reads through s40. Previously
translated records and execution models are preserved. The guarded MRT
fixture covers both branch outcomes and a separate load reachable only
on the pending edge.

The 240-second scripted world run accepted 117,082 dispatches of the clear.
Class-wide omissions fell from 130.11 to 65.67 per frame. The remaining
114,559 refusals of that program all reached the command list's 16 distinct
volatile descriptor checks. The profile sampled 31,884 clear dispatches
at 1.9 microseconds median and 3.5 microseconds p99. The undefined
scalar-load class measured 74.71 per frame against 74.27 in the baseline.
The run recorded zero NVIDIA driver resets.

## Translator 98 integration

Translator 98 is main 97 with shader18 (80) and syncsplit. Syncsplit cuts a
host command list at a title GPU wait that follows a write after work, so
the other queue can run between the parts; it changes no translation. The
merge keeps main's submission rules: a list left out by the host-state, d16
or typed-view check is left out with every part and still applies each part's
values in order ([cut lists and N2](src/d3d12_xs/README.md#lists-cut-at-a-wait-branch-syncsplit-2026-12-03-xs_cutcpp-xs_synccpp)).
The census against v97 differs by exactly shader18's 15 pipeline records and
18 pixel programs, all gains. Five lane compute programs with
`buffer_store_format_d16_x` change only their emitted store form.

## Translator 100 descriptor proofs

The v86 gameplay capture logged 158,502 capacity refusals of lane-model clear
`2aab0283b6ad1e0a` on backed RGBA16_UINT. Translator 97 also refused the
format. Translator 100 preserves all formatted d16 output channels, including
zero padding, and allows up to 256 distinct volatile descriptor checks per list.
The existing 16 checks remain inline. A list grows into a pooled block only
when it needs more.

Three additional pipeline records lower to native lanes. Two visibility
computes read X or XY and issue a 64-bit maximum through one view. They require
an R32G32_UINT Texture2D UAV. The third requires an R32_UINT Texture2D for
mixed integer and float use. Fixed computed table offsets can use the same exact
R32_UINT proof. Descriptor addresses obtained from GPU-loaded data still lack
a binding proof. [Runtime checks and GPU fixtures](src/d3d12_xs/README.md#exact-texture-and-d16-descriptor-proofs).

## Translator 106 graphics channel-class twins (branch gtwins, F2)

Translator 88 refuses a draw whose fixed-table typed view has another channel class than the declared one, and a load
without evidence is declared by a guess, so the world lost its tonemap (`a3d2654495436d20`) and exposure
(`d05e4f2a8e4c121d`) passes and others. Translator 106 (gtwins, first built as 101 on 97, merged on 103) extends the
compute twins of translator 60 to pixel, vertex and mesh programs: typed-buffer and Texture2D loads of fixed tables are
declared as float4 and uint4, and the bound view's class picks per draw (pixel bits 0-15 and vertex / mesh bits 16-31 of
the existing class root constant, set through the cut shadow). A load leaves the bound view's own result in the
register, so the matching declaration reproduces it: bit-exact for UINT, FLOAT, UNORM and SNORM views; sRGB and BC1-5
views get the host's decode, which the specification bounds but does not fix to the bit: served and counted as a named
conversion, refused with `XL_UNEMULATED_CONVERT=refuse` (the gap every float-declared load and every sample shares). Sampled, d16, mixed, atomic, stored, `tbuffer_load_format` and other-dimension
views keep the class check (e.g. the forward pixel programs' sampled t162 on R16G16_UINT). GPU proof: `xstest --windows
gtwins` with marked arms, a cut list and wrong-twin / past-the-shadow controls. Census against 103 (shader4 dump, RTX
5080 target): 0 pipeline or program verdicts changed (24,754 of 28,139 calls), 7,686 stage forms changed; 29,980
graphics twin declarations (PS 26,640, VS 1,367, MS 1,973) in 6,825 graphics stage forms. Shader bench 918 of 918 and
the 325 negative outcomes as on 103. World run (240 s, 3,001 frames): 463,245 draws selected twins, no stall.
[Design](src/shader/README.md#graphics-channel-class-twins-translator-106-branch-gtwins-f2) Â·
[Device side](src/d3d12_xs/README.md)

## Volatile direct raw UAV aliases

Translator 97's runtime can bind raw UAV aliases through a volatile direct table. It gathers the
table into the bound window's ring once per recorded descriptor version and checks the source
again at submission. Rewriting a source descriptor excludes the list's GPU work while preserving
its synchronization values. Per-entry revisions let the check accept a write to a neighboring
descriptor outside the copied table. The GPU fixture matched 32 output words, caught API and
native descriptor rewrites after `Close`, and verified readback after the ring reused a page.

In the warm world run with the initial grouped revision check, the previous unchanged-table
refusal fell from 40,008 to 328. The submission check excluded 6,478 command lists. The exposure
program `2c998269546ea00a` reached view validation while recording and had zero completed GPU
timing samples. The neighboring-write fixture exercises the per-entry check added after that run.
[Binding proof and fixture](src/d3d12_xs/README.md#raw-uav-aliases-in-volatile-direct-tables).

## Translator 131: G-buffer partial scalar and packed temporary proofs (picture127)

The frame after visibility restoration still omits G-buffer geometry. In
particular, six-target graphics record 21d47afe9168cfc4 (pixel program
f332eb34e2832743) advances past its partial scalar image offset in the
existing correlated retry, but its unread walk used to carry old VCC taint
through a new ordinary comparison. Every ordinary VOPC VCC comparison
writes the whole mask (inactive bits are zero); this discards the old mask,
not the demand on a scalar operand of the new comparison. Packed f16
interpolation attribute/channel fields are not scalar register reads.
The SGPR and VCC use analysis now agrees with facts_precheck about this.

A separate G-buffer pixel program begins a temporary with SDWA WORD_0
PRESERVE and reads only the written half through FMA_MIX before a full
same-EXEC overwrite. The bounded straight-line proof ignores only the
implicit old-value read in entry validation; the existing PRESERVE IR
remains. Branches, an observed untouched half, or an unproven EXEC restore
still refuse. The GPU fixture compares 29,165 pixels with zero differences;
its wrong-half mutation differs at all 29,165 pixels.

The combined offline census admits 25 additional pipelines (24 graphics,
1 compute) beyond the earlier 131, all lane model: 24,862 of 28,139 records.
No formerly translated pipeline is lost and no retained stage fingerprint
changes. The CPU fixtures cover 3,469 checks, zero failures, including
missing/tainted compare, genuine scalar read, and changed EXEC controls.
The GPU VCC fixture matches all 127 written words; a wrong comparison changes four. The packed interpolation fixture matches all 29,165 drawn pixels on both scalar branch outcomes; its wrong-arm mutation changes all 29,165 pixels.

The SDWA-only warm world run reported 40 actual draws of record
c6103cc3286e836e. With the combined path proof, the 300-second warm-cache
run (3,000 timed presents) captured 41 draws of that record, plus 50 of
21d47afe9168cfc4, 127 of a087f879cba4ef00 and 13 of afb88b3fcd92551b,
all marked RAN ON THE HOST. Partial scalar s_load refusals decreased from
93.73 to 9.04 per present across the two runs. They had different camera
paths/frame counts, not a paired performance comparison. No software-wave
admission, zero NVIDIA resets and zero XMem audit mismatches. The final
image still has severe color/raster corruption. The compiler/root metadata
proof is not a fix for the independent G-buffer output and lighting bugs.

## Translator 131: numeric XOR exchange retaining heap origin

A register holding a root-dword copy is still numeric, but its origin is
needed by an unnamed offline heap load. The compiler exchanges two such
values using a XOR swap with independent instructions interposed. The
existing bounded descriptor-exchange proof now admits the numeric root
origin as an identity worth preserving. The three XORs have the same
observable final SCC and values as the exchanged copies; reading the
intermediate SCC or modifying the exchange is still refused. GPU fixture:
64 words match, wrong exchanged value (and resulting SCC) makes all 64
words differ by 8. CPU fixture and negatives: 3,473 checks, zero failed.
The offline census adds 18 lane graphics pipelines, no losses and no
changed retained stage fingerprint. The large G-buffer geometry program
5ef77f6f0ce1c9fd progresses from the computed-image refusal to a partial
VCC mask at +0x4518; it remains refused. None of the 18 newly translated
records occur in the earlier worldpath frame capture. Runtime world
validation of this extension is pending.

The 300-second worldswap run (3,060 timed presents) ended with zero
NVIDIA resets. Computed-image refusals fell from 42.92 to 1.51 per present,
primarily because the same pipeline reaches a later named refusal. No
newly admitted XOR record occurred in the captured frame. The image was
still not recognisable.

## Translator 131: zeroed conflicted wave32 words and mixed mask exchanges

Several material EIs fail at a NAND of a stale word with EXEC. The old
word is sometimes already a Conflict from an earlier join. On an arrival
proved to have EXEC=0, the first NAND or ORN destroys all of its bits and
sets SCC=1, exactly. The other arrival must have a numeric view. Restoring
EXEC or replacing the first operation by plain OR still refuses. A GPU
fixture with an actual prior conflicting descriptor verifies all 128
words including SCC; inversion removed makes all 128 differ. This advances
221 material refusal verdicts but admits no unmeasured wave programs.

The same bounded XOR exchange proof also works for a true wave32 compute
lane mask exchanged with a nonmask SGPR: the boolean and numeric views
are moved independently, not converted between representations. A final
mask-wide SCC remains unavailable in lane model and an observer refuses.
The GPU fixture exchanges the values in both directions, observes numeric
SCC, compares 64 words exactly and detects the dropped-mask mutation in
two words. Combined CPU evidence: 3,481 checks, zero failed. Combined
census versus the previous XOR version: one additional lane compute,
223 later refusal verdicts, no lost records or changed retained stage
fingerprints. Native material shader b606d0974a4403f1 still requires a
whole-wave OR reduction that cannot follow the pixel-only packing proof.
Runtime acceptance of the new compute is not demonstrated in earlier
captures; the software-wave performance gate stays intact.

The 300-second worldms2 run had 3,480 timed presents and zero driver
resets; scalar-path refusals fell to 59.15 per present. The new lane
compute was not observed in its captured frame, and the image remains
unrecognisable. These runs are not a paired frame-time comparison.

## Translator 131: candidate-isolated scalar validity at guarded joins

The combined unread walk may merge a path on which a candidate has
already been overwritten with a path still carrying stale data; a later
correlated guard then loses precision. A last-resort PS lane lowering
retries the unresolved partial or conflicting read candidates individually.
For each candidate the walk drops a path only when all transitive taint
(including VCC and SCC) is gone. The original conservative cycle and
step-limit handling stays in force. At most 106 candidate walks of 1,536
steps; existing accepted translations do not enter this fallback. The
actual pixel program 9b85da199dd7d231 in G-buffer record bb6d71ff226b0f2a
now translates in 2.35 s offline. Census: 14 new graphics pipelines, 28
new pixel verdicts / 30 stage forms, all lane; zero losses, zero changed
retained stage fingerprints. The CPU two-guard fixture passes with
3,484 total checks, zero failed, and refuses with a nonzero stale guard.
Three GPU cases at 29,165 pixels each are exact, and a mutated second
record result differs at every pixel. Zero resets. Quick shader build
passed; warm-up built 14 PSOs, reused 24,720 in 27.8 s, zero unusable,
zero resets. World validation pending.

Worldsingle5 (300 s) completed with 3,330 timed presents, zero NVIDIA
resets, and zero XMem audit mismatches. Four newly admitted G-buffer
records actually ran: c89434607a84dc37 (12), 415b16e26da7e30e (9),
bb6d71ff226b0f2a (28), c944c9dc69f3f072 (10). The final screenshot still
has severe colour and raster corruption. The unrelated main lighting,
SRV and geometry-pool fixes are not part of this isolated run.

## Translator 131: measured paired FP16 DPP reduction

An actual missed compute (6dcac2e79d7af95d, native wave64, 256 threads,
14 dispatches in the combined frame, 7122 groups) adds the low halves
of a permuted source and the second operand. DPP16 fetch-inactive,
full row/bank masks, quad_perm and row/half mirrors use the existing
DPP lane fetch, half add and rounding/preserve lowering. Other half
DPP forms still refuse. Six GPU fixture cases (wave32/64 in wave,
paired, hybrid) each match all 256 dwords; a wrong self fetch changes
144. Independent integer RNE is important: the host's f32tof16 reference
truncated ties here. CPU fixture generation: 3,496 checks, zero failures.

The complete title program in its paired form (zero barriers, 128 host
threads) was tested with synthetic homogeneous R16G16B16A16_UINT input
and aliased R16_UINT output, in the title's observed view formats. All
16 / 1,952 / 4,096 output rows respectively equal half 256, including
122 groups (observed max), GPU p50 9.5 us, max 9.6 us, and 256 groups
p50 10.7 us, max 10.8 us. The first one-group test was 9.7 us. Zero
NVIDIA resets. `dpp_f16_timing.exe <paired DXIL> <groups>` reproduces
this check with its own resources and bounded fence/timestamp queries
through gpurun. Text content key ca4f7d2b128f0ef7:549eca96a1a95c02,
DXIL 917a1260c5ac5c41:88271ad9ec658e54. Only this paired text passes
translation; the runtime checks the exact DXIL digest once at pipeline
creation, and XL_DPP_F16_TIMED=0 refuses it. The other newly translating
variant b1e76d7b4d34c61f has no observed dispatch size and stays refused.
The ungated exploratory census adds two paired programs with no other
changes; production must admit only the timed one. Runtime validation
pending.

The production census admits exactly one more paired pipeline (24,896
complete of 28,139); the other variant advances its refusal, no losses
or changed retained fingerprints. The combined shader/D3D quick build,
GPU proof and timing fixture passed, the opt-out warm refused the named
pipeline and the default warm built one. In the 300-second combined
world all 14 formerly skipped 6dc dispatches ran in the frame dump.
3,710 timestamp samples at 7122 groups: p50 149.95 us, p99 258.2 us,
max 2.323 ms. Zero driver resets, zero XMem audit mismatches. The image
still has strong colour and geometry corruption; no playable picture.

Dynamic typed-UAVs used by middleware b14b7a37bcb77733 and 7d7d019ff9fe5e28
have a 0x42 compute metadata record with byte 4 = 2, class 1, kind 10.
Own SDK-cooked nonuniform ResourceDescriptorHeap RWBuffer<uint4> and
RWBuffer<float4> samples produce identical declarations (same remaining
bytes except shader hash). Thus this declaration proves class/kind, not
channel type. A runtime publication-lifetime format proof or stronger
index provenance is needed. Guessing UINT from the bit-packed data would
misinterpret the bits of a possible float-channel descriptor.

## Translator 131: explicit wave-width proof for material EIs (held back)

The known two-waterfall `Texture1D` width grammar also permits a native
wave32 lowering: the query is a wave scalar, guarded by EXEC_LO != 0,
not by a lane bit. The image load stays masked per lane. The existing
same heap base/index/incoming EXEC and last-subgroup scalar liveness
checks remain; no descriptor format is inferred from arithmetic alone.
Explicit software, paired and hybrid GPU fixtures match all 64 words
(null and 17-wide mip); wrong mip changes 32. Zero driver resets.
The material programs b606d0974a4403f1 and df1c44cdd209aada now lower
into native wave32 paired text, 32 threads, zero group barriers/loops,
194/195 bindings. The former's generated HLSL is about 3.99 MiB; a
bounded idle DXC compilation was stopped after 240 seconds. This proof
is deliberately held back from default translation before text emission:
no new software or paired material work runs without measured title
indirect dispatch sizes and GPU time. Explicit model selection is only
for fixtures. The `XL_FRAME_DUMP_VALUE_PROGRAMS` diagnostic selector
allows sampling a particular producer's indirect arguments, not the
first reset write of the same buffer.

The production census changes 69 named refusals, admits no new programs,
loses no stage forms and changes no retained DXIL fingerprints. The
combined shader quick build, 3,508 explicit CPU checks, paired GPU
fixture and both frame-dump fixtures passed. A selected-value capture
at 11 stable indirect-argument addresses after compute 597e36eaa5ad77ac
(the actual late writer, not reset b232ff818848470a) returned (0,0,1)
for all 33 samples in three frames; zero missing values or state/budget
refusals, 2.25 MiB peak readback. This is not a nonzero realistic material
workload. Its six count-buffer inputs have candidate skipped writers
625998641e9c7f4f, c17bd66065d6ba9f, 29de9ad6ec1a8a28,
a69d42e8c802ce91, b4d885d7a02a8d5f and 5f539db377be8391. Each has
`image_bvh64_intersect_ray` in its native code: they belong to the RT
port. Candidate UAV bindings do not prove actual writes; other producers
run. The 230-second diagnostic run ended with zero driver resets. Do
not enable unmeasured material waves merely to admit an empty dispatch.

## Translator 131: signed normalized packed colour export

SNORM16 compressed colour export now sign-extends each half and reuses
the exact signed normalized integer decoder (including saturation of
-32768 and -32767 to -1). The existing export channel masks and host
RTV conversion are unchanged. Eight packed root values, including both
endpoints and mixed signs, match independent double-division references
on the GPU with floating-point and R16_UNORM targets (16 comparisons,
29,165 pixels each); the unsigned-normalization mutation differs in
58,330 channels. No NVIDIA resets. The incremental census adds both
graphics pipeline forms of PS 80c402ab3fe1543e, 24,898/28,139 complete,
no lost or changed retained stage fingerprints. World admission pending.

Combined quick shader build, 3,510 CPU checks, incremental warm (two
new pipelines, 24,739 reused, none unusable) and 300-second world passed.
All four previously omitted record 430b5c507fcede29 draws ran on their
actual R16_UNORM target (8,796/5,970/18,627/11,532 vertices). 3,540 timed
presents, zero driver resets, zero XMem audit mismatches. The visual
corruption remains; these draws are not a sufficient fix for recognition.

## Translator 133: exact unsigned NC clamps

RDNA2 ISA 6.5's integer CLAMP is saturation to the integer range.
For v_add_nc_u32, v_sub_nc_u32 and v_subrev_nc_u32 without other
modifiers, a native-width add/subtract and unsigned carry/borrow test
select UINT32_MAX/zero. There is no float conversion or wider runtime
arithmetic. A 64-lane GPU fixture with a destination alias, both
endpoints and ordinary modulo subtraction matches an independent
64-bit arithmetic reference in all 256 words; the ignore-clamp mutation
changes 79. Zero driver resets. Six newly lawfully lowering paired forms
have five barrier sites each, no realistic title timing, and remain
refused by default (including forced compiler fallback; explicit models
only for tests). Two lane compute forms are admitted. Census after
stable DPP text pin: 24,900/28,139 complete; no lost/changed retained
stage fingerprints. The DPP text pin now ignores only its version prefix
(retains native hash and text; the emitted DXIL is byte-identical and
still independently pinned at runtime). No new visible pass proven yet.

Four-word image heap queries are not intrinsically typed: independently
SDK-cooked GetDimensions of one nonuniform Texture2D and a mixture of
Texture2D/Texture1D declare the same sole kind2 heap record. A type may
therefore not be inferred from the sole 0x42 declaration. The particle
mask 053b58378615b1fc has one query after sampling and another before a
sample under narrower EXEC. A proven prefix extent rewrite advanced its
refusal but admitted no complete graphics pipelines; the candidate was
not taken. Actual title descriptor bytes (no second copy) through the
raw-window directory are a better design to examine.
The 133 combined quick build and 300s warm-cache world passed: 3,090
timed presents, zero resets/audit mismatches; the measured DPP and SNORM
passes still run (14 dispatches and 4 draws). Neither new lane-clamp
record was observed in the captured frame; no claimed visual improvement.

A further zero-copy attempt (not admitted) lowered nine more graphics
pipelines by reading the title heap's raw descriptor prefix through the
existing address directory, with an actual heap-base publication and a
scalar escape proof. The end-to-end GPU test failed: the title-visible
texture descriptors of our current runtime intentionally contain a self
identity cookie, not native image words (`tag_self`, xs_device.cpp).
Both heaps were bound and published correctly (two immutable variants,
zero backing refusals); sampled data was correct but all raw dimensions
were zero, with 24,576 channel differences against independent mipped
and null views. Neither test caused a driver reset. This is why simply
reading the original heap memory is NOT an exact solution to these
shader refusals. The candidate and test remain scratch research, not
part of the verified runtime or enabled translator. Any future raw word
path needs an exact native field publication contract, compatible with
the descriptor identity protocol; never infer a type from the sole
heap declaration or use the cookie as native bits.

### LDS append (translator 135, picture127)
Lowered aligned, whole-wave compute LDS `ds_append`: exactly one atomic
addition of `popcount(EXEC)` per native wave, broadcasting the old dword
only into active lanes. Paired and software-wave test forms agree with an
independent oracle (256 words each; full/sparse/empty EXEC, wraparound and
inactive destination preservation); incorrect add-one mutation changes 64.
CPU tests: 3,523 checks, zero failures, including GDS, unaligned, partial
wave, outside allocation and hybrid refusal. All three GPU jobs had zero
153 resets. Default translation still refuses these waves until actual
size and GPU timing are measured. Incremental census: 24,900/28,139
complete, 28 verdicts advanced, no lost or changed retained stage forms.
Two actual one-wave indirect compute programs lower with 2/4 sites and no
g-loops; two direct programs have 5/2 g-loops, and the 3600-group program
reaches a spilled VCC pointer load. No additional title pass is admitted.

### Real indirect dispatch argument diagnosis (picture127)
`XL_FRAME_DUMP_EI_VALUES=1` captures selected dispatch records immediately
before ExecuteIndirect, including a refused pipeline; uses the actual
resource and offset rather than guessing the last UAV producer. The
three-frame GPU-copy fixture read exactly (7,3,1), (8,3,1), (9,3,1);
wrong-offset control recorded zero copies and three missing values.
Final fixtures: zero debug errors, resets and zombie views, 0.19 MiB
peak readback. This is opt-in diagnostic only, not a new rendering path.

## Translator 160: main 132 (rootfar, rootfar2) merged with Sol's 151 (branch integ, 2026-12-06)
The merge of `sol-combined` (ef268c0: picture127 136 proofs on rootfar 132, restored VCC table pointers 150, gated
scalar PC tables and ordered FMIN 138, measured FP16 DPP compute, exact 16-byte texture copy proof, EI argument value
capture) into main c173582 (rootfar2) had no textual conflicts; both sides are kept. `kTranslatorVersion` is 160, above
132 and 151, so no stage or pipeline cache name of the three trees can collide.
- Census (`tools\recount_incremental.py --target-rtx5080-62114 --typed-views --root-far`, shared DXIL content, against
  main's 132 census `xl-scratch\rootfar\census132a`): 28,139 pipelines, 24,837 -> 24,916 complete (+79: 73 graphics,
  6 compute; Sol's 151 census gives the same 24,916), 0 lost, 0 complete pipeline changed; 111 stage forms added,
  3 changed (the mesh stages of three newly complete pipelines only), 0 lost. 414 refused pipelines change reason.
- Warm (`xswarm --changed-only` from Sol's rootfarcombined cache): 160 s, 28,216 pipelines, 1 built, 24,759 reused,
  3,456 stand-ins, 0 not usable, 0 resets.
- World (240 s, still pad, 3 runs, 0 resets, 0 XMem audit mismatches; `xl-scratch\claude-integ`): draws under the portal
  scissor (578,0)-(1778,1358) left out by the translator 506 -> 194 of 2,040/2,104 (main `claude-rootfar2\s1` against
  `claude-integ\r1`); "scalar undefined on some paths (s_load)" 236 -> 25, "SCC undefined" 63 -> 7; the 110-draw list
  that refused for "computed image descriptor" (68) and "v# read before written" (41) now runs 40 and refuses 68 for
  "lane mask moved into EXEC or VCC undefined on some paths". Whole frame: 925 -> 568 draws left out. Newly running:
  a087f879 (158+33), 21d47afe (53), c6103cc3 (40), bb6d71ff (31), c8943460 (14) and smaller groups, 381 draws.
  G-buffer rt0 at the lighting pass: black pixels in the portal 52 % (main f1, one frame) against 20-44 % (three
  consecutive frames); the newly running draws also add long skin-coloured triangle fans (stretched vertices; the same
  class of stretched triangles is already in main's dump). List GPU time per frame 146-160 ms -> 174-177 ms (more draws
  run); 7.8-8.0 -> 6.8-7.2 fps.

## Translator 161: the G-buffer triangle fans (branch fans, 2026-12-06)
**Cause.** Every NGG mesh program of the title (11,252 mesh stage forms: a087f879, 6b14be71, e2d3396d and the rest share
the compiler's prologue) runs `s_mov_b64 exec, 1`; lane 0 alone turns v5 (group base, the same in all lanes) into the
meshlet index (`v_lshrrev_b32 v5, 7, v5`), writes it to LDS, and wave 1 reads it back; then `s_mov_b64 exec, -1` and
`v_readfirstlane_b32 s18, v5`. The lane model reads v_readfirstlane as the lane's own value, so every host thread but
lanes 0 and 64 took group*128 or the stale entry v5: past the meshlet count, i.e. meshlet 0. Their triangles joined
vertices of two meshlets: the long stretched fans (`xl-scratch\claude-integ\w2\dump\F2373_L251_P02_rt0.png`, skin
coloured for a087f879, grey for the other records). The tail's GS_ALLOC_REQ counts (s38/s39 under `exec = s[8:9]`,
`s_cbranch_execz`) had the same gap. No null stand-in view is involved (`XL_NULL_STANDIN_POISON=1` left the fans as
they were, `xl-scratch\claude-fans\p1`).
**Fix** (`src\shader\README.md` 5.1b, `lower.cpp` lane0_pre / lane0_post): EXEC known as a constant, lane 0's value
of a vector register kept in `v<1024+r>` where computable, read by v_readfirstlane; execz/execnz on a known EXEC decided
at translation time; a readfirstlane of a register that a constant mask wrote in some lanes only (and has no copy) is
refused.
- Tests: shader_test.cpp CPU checks (3,262 checks, 0 failed); GPU fixture lane0_proof64_lane against gpu_proofs.hlsli
  lane0_proof: PASS, 256 elements, 0 differ (`xl-scratch\claude-fans\gpuproof.log`). Full build exit 0, 0 driver
  resets (the first full build hit the known `--cpu-video 4 pattern` flake; the rerun passed).
- Census (`--target-rtx5080-62114 --typed-views --root-far`, against `claude-integ\census160`): 28,139 pipelines,
  24,916 complete (unchanged), 0 added, 0 lost, 0 changed; 11,259 stage forms changed (11,252 mesh: every NGG program,
  7 compute), 0 lost; 29 programs that run in the wave/paired model change only their "why not lane" reason.
  (A first rule that also marked registers written under an unknown EXEC lost 643 complete pipelines; the final rule
  marks only writes under a known partial EXEC and carries the mark through sources, v_swap and v_movrel.)
- Warm: all mesh forms change, so nearly every graphics pipeline is compiled again: `xswarm --changed-only` made 7,462
  pipelines in its 2,400 s bound (GPU shared with three other jobs); the rest compiles on first use.
- World (240 s, still pad, 0 resets, `xl-scratch\claude-fans`; before b1 = translator 160 build and warm cache, after
  f1 = 161 with the partly warmed cache161; dumps of rt0 after every a087f879 / 6b14be71 draw): before
  `b1\dump\F3535_L23_P181_rt0.png` shows the stretched skin and grey fans; after `f1\dump\F2511_L24_P153_rt0.png` shows
  the cell, the door frame, the bunk, the inmate's back and the people at the tables without a single fan. The final
  image is still smeared (post-processing, out of scope here): `f1\frames\frame_0241s_002801.png`. Overlay at 240 s:
  FT 144.4 -> 141.2 ms, GPU 221.2 -> 177.5 ms, 7 fps both (f1 still compiles pipelines on first use).

## picture127: additional exact graphics proofs and texture-block consolidation (private port on c98c13f)
Source 88d71f2 integrates the previously qualified narrow scalar/EXEC
proofs (including G-buffer 69876164, 9b18cc7f, CCB and mask spill), native
PS overwrite windows, MS mask copies, fixed pixel D16 UINT buffer stores,
and a read-only W64 minimum-index mesh waterfall. The latter schedules
independent lane lists; global order does not affect results, the reduction
scratch/condition codes are dead and the unchanged outer EXEC is restored
immediately. All newly enabled graphics use lanes. Keep 161's native
lane-0 shadow unchanged; the synthetic min read is explicitly lane-local.
No new compute wave admission or approximations. Pixel D16 accepts only
authentication of the exact fixed typed UINT publication at recording
and submission; a live descriptor cannot certify an immutable ring copy.
Separate typed-view conflicts still refuse. See shader and D3D READMEs.

3,836 CPU checks (0 failures), quick shader/D3D module build PASS (not a
merge build), 149 common fixture bodies match tested code byte-for-byte
except the version comment. Qualified RTX typed-view/rootfar pipeline
census: 25,626/28,139 vs main161 24,916 (+710, 770 added stage forms,
zero previously accepted forms lost or changed). Private warm: 704 built,
24,761 reused, 2,793 stand-ins, 0 unusable, 458.8 s, zero resets. Do not
share the port's 161 stage cache with stock 161; assign an unused version
before release.

Independent texture-memory fix d676f5b orders equal-fill blocks by index
and caches complete unchanged no-fit scans by allocator epoch. The old
policy cannot consolidate four half-full 16 MiB blocks, the new policy
reaches two (64 to 32 MiB, same 32 MiB payload) in 24 moves / 2.156 s
on the new base, 32 textures and 8 copied descriptors exact, 11/11
checks, audit/reset zero. No overall frame-time improvement claimed.

The computed image index remains refused: a bounded opt-in CBV readback
can observe the word at its GPU command position; CPU snapshots alone
are not an immutability proof. No admission is based on a sampled value.
Final private 300 s world run: 3226 presents, normal timed exit,
zero driver resets and XMem audit mismatches. The frame dump shows all
12 c58 min-waterfall mesh draws, 7 9b18 G-buffer draws, 25 69876164 and
32 mask-spill draws actually ran. All 27 newly translated D16 draws
still refuse independent view mismatches; slot238 itself is allowed.
The final image has better-defined architectural outlines, but severe
red/white/green smearing persists, not a recognizable playable world.
Overlay 7 FPS, FT145.7/P99 163.7/GPU179.8 ms, VRAM7.4/14.9 GiB,
RAM14.8/WS20.4 GiB/commit43.8 of65.9 GiB. Not controlled timing.
Actual frame rank: 181 float SRV conflicts, 54 mask-as-number (52 for
61fc, whose guarded retry still reaches the separate immediate-sampler
word s88 refusal at +4428), 34 image-store-not-UAV (28 a614c), 30 mask
form conflicts, 28 integer UAV mismatches. Do not broaden the proof to
make these pass.

The a614c CBV-word diagnostic measured 16/16 CPU/GPU values equal
(8706, a backed R32_UINT Texture2D UAV at observation). Its allocation
is class5 PAGED_SHARED, kind0xbc3 = CPU read/write, GPU read/write,
mappable, low4G graphics; range changes57. This explicitly cannot
certify immutability even though observed words agree. Exact future
solution must represent the dynamic GPU-time index and typed view
publication identity, not freeze a CPU value. See D3D README.

The final user manual launcher smoke is on the separately numbered,
frozen 153 build/cache: 60 s real GameInput, 744 host reads zero
failures, 0 scripted events, 1557 presents, readable account/player
selection plus overlay (30 FPS, FT33.3/P99 33.7 ms), zero resets and
audit errors. Physical buttons were not actuated by the test. The
private port needs a distinct assigned translator number before
switching the production launcher.
## Translator 163: picture127-c98-all on main 161 (branch m163, 2026-12-06)
Sol's verified bundle picture127-c98-all (657e91d, the section above) fast-forwarded onto main c98c13f, numbered 163
(162 = branch m162, not in main). Translator changes only from 88d71f2 (D16 pixel outputs, min-waterfall wave64 mesh
form, the pending scalar classes); d676f5b changes texture-block compaction (equal-fill tie, no-fit skip).
- Full build (all tests): exit 0, gpurun 1179.5 s, 0 driver resets, no flake.
- Census (`--target-rtx5080-62114 --typed-views --root-far`, against `xl-scratch\claude-fans\census161`):
  28,139 pipelines, 25,626 complete against 24,916 (+710 occurrences, 703 distinct pipelines newly translated);
  0 added, 0 lost; 6 pipelines only change their refusal reason; stage forms 770 added, 0 lost, 0 changed.
- Warm (`xswarm --changed-only` on a copy of play161v's cache): 28,258 pipelines, 704 built, 24,761 reused,
  2,793 stand-ins, 0 not usable, 645 s, 0 resets.
- World (200 s, still pad, exclusive, 0 resets, `xl-scratch\play163v`; 161 = `play161v\smoke2`): albedo debug view
  left-out draws 625.2 -> 520.7 per frame, 2,594 -> 2,654 frames in 200 s, last-block p50 151.6 -> 156.2 ms (same
  within noise); the albedo frame at 200 s now has the watchtower, power lines, yard ground and fences that were black.
  Final picture (debug view off): 510.9 left out per frame, 2,819 frames, overlay 7 FPS; still the red/white smear of
  161 (lighting/composite chain), no visible improvement.
## Picture round 3: W64 pixel mask spills (pending translator number)

The pixel lane model can use the existing full-pair spill proof across
independent scheduled VALU/scalar moves. It is a late retry of previously
refused W64 pixel programs only; every prior accepted lowering keeps its
selection. The source pair, spill register, control flow and EXEC must not
be observed or changed across the gap. No new wave exchange or per-frame
work is introduced. A synthetic varying pixel predicate survives this spill
and later clobber, with 29,165 rendered pixels bit-identical to the host
reference. A broken restore differs in 10,287 channel values; four unsafe
native schedules refuse. CPU tests: 3,842 checks, zero failures.

Adapter-qualified corpus versus the private 657e91d base: 25,648/28,139
complete (+22, four other refusals advance), no previously complete
pipeline lost or changed. Four previously standalone mesh forms in the
newly admitted pipelines acquire only the required XLPACK declaration and
primitive key initialisation, no change in any previously running pair.
All four emitted mesh differences were independently inspected. The quick
shader/D3D build passed (not a merge build), and a changed-only warm-up
built 22 PSOs, reused 25,465, zero unusable or driver resets.

A 240 s exclusive albedo world run ended normally with zero NVIDIA
resets and XMem audit mismatches. Four of nine new records ran at their
actual draws; the others still refuse an independent typed-UAV conflict.
They are depth/UAV draws in a later list, not six-MRT G-buffer draws.
The last debug-view screenshot's exact black share, excluding the
first 106 overlay rows, was 12.701% before and 11.187% after; the
lower portal crop was 8.435% versus 6.102%. Four late screenshot medians
are 12.160% versus 11.797% (whole) and 6.329% versus 7.698% (lower
portal). Camera and simulation differ; this does not establish a causal
improvement of the black G-buffer areas. These require other repairs.

The six-target frame dump re-ranks the direct omissions: 35 dynamic
image stores and 19 cube-gradient draws. The 61fc native mask retry
already reaches the independent runtime-sampler refusal. Cube gradients
remain refused: the prior RTX face-gradient experiment disagrees with
2D-array sampling away from edges at 252 of 21,005 pixels, and the
console LOD/filter oracle is missing. The title's cube descriptors and
samplers are dynamic, so a degenerate fixed-mip proof is unavailable.
The a614c CBV index is CPU/GPU-writable and remappable; its observed
R32_UINT target is not immutable. A GPU-time solution would need coherent
per-entry type, bounds and publication identity, and a complete refusal
path for unsupported views (not a silently dropped store after starting
the draw). No approximated cube gradient or inferred UAV class admitted.

Round 3 direct six-MRT mesh admission: a packed SDWA f16 conversion
may preserve an undefined half which is never observed. The bounded
forward native CFG walk permits only the selected-half `v_cvt_f32_f16`
and `v_cmp_class_f16` readers, no EXEC writes, and requires the ordinary
full conversion on every path. The existing emitted instructions are
unchanged; only that proven dead preserve read is exempt from entry
validation. CPU 3,856 checks, no failures. Independent PS and mesh
fixtures cover both scalar arms: each 29,165 and 8,128 written pixels
respectively bit-exact; wrong-half/class mutations differ 13,456,
13,456 and 8,128 values, zero GPU resets. Adapter-qualified corpus
25,663/28,139 complete (+15 vs the spill class), 17 new stage forms,
zero previously accepted stages lost or changed. Quick shader build
(rebuilt the D3D dependency) and changed-only warm passed; 16 new PSOs,
zero unusable. A 240 s albedo world run ended normally without resets
or XMem audit errors. Both previously refused native mesh draws now
execute on all six targets in the portal scissor. The final exact black
share was 12.194% whole, 33.257% portal and 7.223% lower portal; late
medians were 12.507%, 33.078%, 8.043%. Camera and title animation differ
from the prior runs; this shows direct draw admission but not a proven
reduction of missing-geometry pixels. The dynamic-store and cube
classes remain refused.

A third late W64 PS retry proves complete READLANE pairs across an
independent plain EXEC restore or a constant read of a different spill
cell. Neither native read obeys EXEC. The bounded eight-instruction
window excludes branches and observers/writes of either pair or cell;
multiple pending high words retain independent identities. Previously
accepted forms take their original path. CPU 3,874 checks, no failures;
three RTX varying-pixel fixtures (lane, quad, crossed pairs), each
29,165 written pixels exact; four dropped restores differ 10,287,
10,287, 13,154 and 3,162 values. Qualified corpus 25,668/28,139 complete
(+5 vs SDWA), five new stage forms, no previously accepted stages lost
or changed. Four other refusals advance. Shader quick build passed;
changed-only warm built six host PSOs, none unusable, 0 resets.
Exclusive 240 s albedo world (2,849 last captured presents) ended
normally, zero NVIDIA resets and XMem audit mismatches. One of the five
new records was observed running in the later zero-RT depth/UAV pass;
the two SDWA six-target draws still run. Final RGB-zero shares (whole
excluding overlay / portal / lower portal) 12.344/33.935/8.118%, four
late-frame medians 11.597/29.815/6.037%. Different simulation/pose means
these are not controlled causal comparisons. Still 35 dynamic store
omissions and 19 cube-gradient omissions across the six-target lists;
no approximation or unsupported resource admission.

High-first W64 pixel READLANE pairs now have their own late proof. The
complete source mask is normalized to its low cell, the later native
low word must be independently scheduled within eight instructions,
and both destination facts are invalidated at the actual early copy.
The lane and quad crossed-pair fixtures each match 29,165 pixels;
dropping either restore gives 13,154 or 3,162 mismatches in each model.
CPU 3,888 checks, no failures. Qualified corpus 25,672/28,139 complete
(+4 vs prior READLANE class), 4 new stage forms, none lost or changed.
Shader quick build and changed-only warm (5 new PSOs, 0 unusable)
passed. Exclusive 240 s world, 3,413 last captured presents, no NVIDIA
reset or XMem audit mismatch. One newly translated zero-target later
record was observed but still omitted by an independent typed UAV
class mismatch; the other three were not observed. The earlier two
SDWA six-target draws were not present in this frame dump. Final RGB
zero shares whole/portal/lower 12.611/32.727/11.952%, late medians
12.774/28.431/11.716%. Pose and simulation differ greatly (including
cutscene timing); no causal black-area improvement claimed. 36 dynamic
store and 19 cube-gradient six-target omissions remain in this frame.

Round 3 (private, no translator number): bounded native loop
nonobservation, independent scalar beside a dead mesh mask half,
native W64 PS mask permutations, and guarded MS scalar FMA have
now raised the qualified coverage to 25,741/28,139 (115 more than
base 657e91d). No previously complete pipeline or stage lost or
changed; 13 companion link fingerprints only in newly completed
pipelines, audited to the necessary XLPACK/instance-key interface.
CPU 3,934 checks/0; every class has bit-exact RTX fixtures and
failing mutations, its own census, changed-only warm and exclusive
240 s albedo/frame dump. All eight previously omitted observed
six-target draws (two SDWA, one loop, five guarded FMA) now ran
together in one frame. Zero NVIDIA resets or XMem audit mismatches.
Albedo remains incomplete; final capture black shares excluding
overlay/portal/lower 12.831/31.824/7.428%, baseline
12.701/35.239/8.435%; pose and simulation differ. No causal
pixel or speed claim and no software-wave compute admission.
See shader README for proofs and remaining exactness gates.

Independent scalar-OR spill gap follow-up: 25,742/28,139 complete
(+116 from round-3 base), 3,942 CPU checks/0; bit-exact varying
RTX fixture with both wrong mask and wrong OR detected, no old
complete form changed/lost. Warm one built, zero unusable. Exclusive
world 2,228 captured presents, zero NVIDIA resets/XMem audit
mismatches. The one new translated zero-target record still hits
the independent integer UAV/float-channel view gate; all eight
earlier six-target admissions again ran. Final RGB0 shares
11.062/28.427/5.573%, differing simulation, no causal image claim.

Final round-3 private qualification: 25,744/28,139 complete
(+118 from 657e91d), 3,962 CPU checks/0, 150 added stage forms;
13 companion link/interface changes only in newly complete
pipelines, zero previous complete verdict or fingerprint changes.
The byte/full complementary mixed-half proof adds two complete
pipelines and four PS forms; six RTX comparisons bit-exact and
four negative mutations detected, two real PSOs warmed. Final
exclusive world 3,786 captured presents, zero NVIDIA resets or
XMem audit mismatches; different scene in frame dump, no new
record observed. Last black fractions 12.734/32.739/9.011%,
not a controlled comparison. Large G-buffer omissions remain;
no approximation or new software-wave compute. See shader README.

## Translator 166: Sol's picture127 round 3 on main 712f4aa (branch m166, 2026-12-06)
Sol's verified bundle picture127-round3 (657e91d..6df4b1b, 22 commits, the round 3 sections above) cherry-picked onto
main 712f4aa (163 + five raw UAV aliases), numbered 166 (165 = branch hdr165). Only conflict: this README (both appended).
- Census (`--target-rtx5080-62114 --typed-views --root-far`, against `xl-scratch\claude-m163\census163`): 28,139
  pipelines, 25,744 complete against 25,626 (+118; distinct 25,390 -> 25,508); 0 added, 0 lost, 13 change only their
  refusal reason; stage forms 150 added, 0 lost, 13 changed, all 13 in newly complete pipelines (= Sol's numbers).
- Full build (all tests): exit 0, gpurun 1167.0 s, 0 resets. Four earlier runs under a shared GPU failed once each on
  timing tests outside src\shader (xstest --audit-x4c stalled round, 1 of 8 trials; xmem_vram_test --global-window-waits
  control 16 ended by the 3 s directory limit instead of the named reason; xstest --window-close; one run stopped).
- Warm (`xswarm --changed-only` on a copy of play163v's cache): 28,266 pipelines, 118 built, 25,465 reused,
  2,683 stand-ins, 0 not usable, 455 s, 0 resets.
- World (200 s albedo, still pad, exclusive, 0 resets, `xl-scratch\play166v\smoke2`): saves copied from play163v after
  the user played, so another scene (a shop cutscene) than 163's prison yard: 225.6 left out per frame over 4,073
  frames (163: 520.7 over 2,654); NOT a controlled comparison.
