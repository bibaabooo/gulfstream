# src\shader: the shader translator

## Gathers at a level and guarded scalar reads in the wave model (translator 109, branch gbcull)

The gameplay frame's G-buffer GPU culling (world run claude-expo e3, lists L22/L23: offline compute programs
`aebddf264ca1e6be` = stage `8b2993ca333c582d` and `45733281fac806e3` = stage `08fc4c3c0b2195b8`, a hierarchical-depth
occlusion test feeding ExecuteIndirect) was left out, so G-buffer passes 3-39 drew nothing. Both test a 4 x 4 texel
region of a depth pyramid with `image_gather4_l` and three `image_gather4_l_o` (offsets (2, 0), (0, 2), (2, 2)), an
immediate sampler (border / border transparent black, MaxLOD 12) and a level `max(0, ceil(log2(extent)) - 1)`.
`45733281` needed the gathers only; `aebddf26`'s census verdict (s44 "different things on different paths") was its
lane model's first refusal: the guarded retry passes s44 there and then meets a population count of a lane mask, and
the wave model, which needs that count, had no guarded retry.

**Gathers at a level** (`lower.cpp gather_level_checks`, `emit_hlsl.cpp gather_level`, `xl_gather_left`). D3D has no
gather at a level (D3D11.3 22.4.2: gather4 uses "the top level of any mip pyramid"). The translation fetches the four
texels with `Load` at the console's level and applies the address mode to each integer address:
- the level: the code's LOD must be proven a whole number or an infinity, never NaN, in every lane (`float_facts`: the
  defining arithmetic walked back over every forward path, if-regions that save and restore EXEC included:
  conversions from integers, v_ceil / floor / trunc / rndne, sums, products and fused multiply-adds of whole numbers,
  v_max / v_min, whose NaN rule (RDNA2 ISA 12.7) turns `max(0, NaN)` into 0, v_cndmask, constants). With the sampler's
  LOD bias and MIN_LOD whole numbers (MAX_LOD too unless it is 15 or more, past every level a view can have),
  `max(MinLOD, min(MaxLOD, LOD + bias))` (D3D11.3 7.18.11) is a whole number that point and linear mip selection both
  take as it is; the view's level count clamps it. MIP_FILTER none, a secondary bias and fractional clamps are refused.
- the footprint: the rule the host's texture unit applies to its own Gather, measured on the RTX 5080 (621.14) with a
  probe gathering a texture whose texels hold their own addresses (scratch `claude-gbcull\probe2`): the coordinate is
  cut to 21 fractional bits (toward minus infinity), multiplied by the level's size, rounded to 8 fractional bits (half
  up) and half a texel is subtracted; a NaN coordinate reads as 0. That fits all 3,712 probed coordinates (pow2 and
  non-pow2 sizes, ties of 16.8 fixed point, negative and past-the-edge coordinates, offsets); D3D11.3's own reference
  (binary32 `U * size - 0.5`, round to nearest even) misses 218 of them and an exact product 193 (only near a 1/512
  texel band around footprint boundaries, where D3D lets implementations differ). So a gather at level L is
  bit-identical to what the host's Gather gives at level 0 of a view whose top level is L: the standard every other
  gather of this translator already meets; the console's unit may pick the neighbouring texel inside that band exactly
  as for level-0 gathers. Coordinates are clamped to +-16 (every footprint past that lies outside the image on the same
  side with offsets in [-8, 7]); offsets must be constants in [-8, 7] in every lane (every reaching definition a
  `v_mov_b32` of such a constant: `vgpr_reaching_defs`, so lanes an EXEC restore brings back are covered).
  Other sizes (audit S2, 2026-12-05, scratch `claude-gbcull\fix\fp`, `xshader_gputest --gather-levels 42 --gather-size W
  H`): 4,096 threads x 64 gathers per run on an R32_UINT texture whose texels hold their addresses, the translation's
  `xl_gather_left` against the host's Gather with offsets (4, 4) on views of levels 0-6; coordinates within +-1,024 ulps
  of the footprint step `(k + 0.5 - 1/512) / size`, within +-64 ulps of texel centres, and uniform in [0, 1). Sizes 64 x 37,
  1024 x 512, 960 x 540, 1920 x 1080, 4096 x 64 and 16384 x 4: 3 x 262,144 gathers each, 0 differ (0 driver resets). The
  same rule with the cut at 20, 22 or 24 bits differs at 64 x 37 (105-168 of 4,096 hashes), 960 x 540 (524-926),
  1920 x 1080 (693-1,277), 16384 x 4 (533-821) and 4096 x 64 (20 bits: 822; 22 and 24 bits: 0); at 1024 x 512 all four
  agree. So the cut is 21 bits for every probed size up to 16,384 (not a size-dependent precision); measured on this
  RTX 5080 / 621.14 only (other adapters and drivers: audit S3, open).
- edges: CLAMP_LAST_TEXEL and CLAMP_BORDER on X and Y (D3D11.3 7.18.9 on integer addresses); a border texel takes the
  value the host's own Gather returns for the border of the same view and sampler (fetched only when needed), so
  format defaults and the component mapping are the host unit's as at level 0. Other address modes, unnormalized,
  truncated or degamma coordinates, filter modes and border colour tables are refused by name.
- values: `Load` returns float32 denormal texels unaltered, as D3D11.3 22.4.2 specifies for gather4; the RTX 5080's own
  Gather flushes them to zero (measured: 12-29 of 4,096 values per form before the fixture's data avoided denormals).
  The translation keeps them (the console presumably does too: unverified); the level-0 Gather path keeps the host's
  flush.
- what the translation cannot see: a resource MinLOD clamp of the view (T# MIN_LOD on the console clamps the level, the
  Load does not). The device module counts such views (`d3d12_xs texture views with a resource MinLOD clamp`, at exit).

Proof: `tests\gatherlevel.hlsl` (R32_FLOAT, red), `gatherlevel_unorm.hlsl` (R8G8B8A8_UNORM, alpha), `gatherlevel_rg16.hlsl`
(R16G16_FLOAT, green), all from `gatherlevel.hlsli`: the console compiler's `XB_GatherLevel<C>` (SDK docs, Xbox DXC
extensions "Gather Level") on a 64 x 37 texture with 7 levels (`xshader_gputest --gather-levels F`), three immediate
samplers (border transparent black linear MaxLOD 12; clamp / border opaque white point; border / clamp opaque black
MinLOD 1 MaxLOD 4 bias 1), no offset and four constant offsets, coordinates on the 16.8 rounding ties and around them,
texel corners, random, NaN, +-inf, 1e30, -15, levels -3 .. 9, +-inf and the title's `max(0, ceil(log2(x)) - 1)`. The
reference is the host's Gather on a view of the selected level (t2 .. t8). 4 x 15 gathers a thread, 4,096 threads;
container and ACO cook in the auto, wave, paired and hybrid forms: 24 runs, 0 values differ. Mutations
(`negative.sh`, each fails): level + 1, level 0, the bias dropped, D3D's reference rule, a float floor (another
project's rule), rounding down at 8 bits, NaN read as 0.5, the border value dropped, Gather's texel order, the offsets
dropped, another channel.

**Audit fixes (AUDIT-fable of gbcull, 2026-12-05).**
- M1, the retry order (`lower.h RetryOrder`): a cross-lane refusal that the lane model's guarded retry reaches no longer
  ends the retries; it is the verdict (needs_wave) only when the correlated attempts 2-4 fail too, so a program a later
  attempt translates in the lane model stays there. And a program that reaches the wave IR only through 109's routes
  (the wave model's own guarded / correlated retry, or that lane verdict) never ends in the software wave model:
  `ir::Function::wave_by_path_proof`, refused in `translate.cpp` by name ("translator 109 path proof ... in the software
  wave model (GPU time per dispatch not measured)") unless the caller chose the model explicitly; so it runs paired,
  hybrid or not at all, also on DXC's forced-wave retry of a refused paired result. Tests (`shader_test`): RetryOrder
  sequences; `pathsens_popcount` ends paired or hybrid, lower_program marks its verdict, a forced non-explicit wave model
  refuses it and `guarded_number` by name. Mutations checked by hand (the 109 early exit restored, the gate removed):
  the tests fail.
- S1, the level proof refuses (`shader_test` "gather level: ..."): a constant 1.5; a whole number times 0.5;
  `ceil(log2 x) - 1` without the max; a whole level under a narrowed EXEC over an older 1.5, EXEC restored by s_mov; the
  same with an `s_and_saveexec` save; a definition behind a back edge; v_writelane into the level; clamp, omod, SDWA and
  DPP (wave model) definitions. Translate: the title's `max(0, ceil(log2 x) - 1)`, the straight-prefix write (s_mov
  save), a join of two whole definitions (the title's shape), the same values without the modifiers. Hand mutations
  (straight rule for saveexec, back edges walked, clamp/omod followed, offsets of the first definition only, no budget,
  no MinLOD check): each fails its test.
- S4: offsets proven over every reaching definition (above). S5: one step budget of 65,536 (calls plus walk steps) for
  a whole level proof; past it "whose level proof exceeded its budget of 65536 steps" (fixture: 20 nested
  `max(v4, v4)`). S6: MIN_LOD above MAX_LOD refused by name ("MIN_LOD above MAX_LOD"; no census sampler has it).
- Census against census106 (scratch `claude-gbcull\fix\census_a`): identical to the branch's census109 in every list
  (verdicts, program verdicts, fingerprints: no DXIL changed): 23 gains, all paired; lane 1,216, wave 51 unchanged.
- Not implemented, documented: S3 (the footprint rule is this RTX 5080 / 621.14's; lane and hybrid gathers at a level are
  served on any adapter: needs a reflection flag and the paired adapter/UMD check, or a device-start self-test), S7 (the
  resource MinLOD counter counts all clamped views at exit; better: count at dispatch for a bound gather-level view), N1
  (host log2 of negative powers of two is 1-2 ulp toward zero: `ceil(log2 x)` for x < 1 is off by one level on this host;
  the title's form never sees it), N2 (paired `v_fma_f32` as `mad()`, project-wide), N3 (denormal texels), N5 (21 of the
  23 paired gains without GPU time per dispatch). The merged tree needs a translator number above every branch's (the code
  changed under 109; the census output did not).

**Guarded scalar reads in the wave model** (`lower.cpp lower_program`). Translator 71's guarded retry (and 99's
correlated retry, duplicated joins) now also runs in the wave model. The proof (`unread_on_edge`, `unread_walk`) follows
the console's scalar control flow, which the wave model executes as it is (one host thread runs the whole wave; a
branch on EXEC or VCC is the wave's): a register the proof shows unread on an edge until it is written cannot affect
the result whatever its host value. The seeds that came from lane-model facts about masks (`le(s, exec, 0)` and the
validity windows) are not used in the wave model, so a guard decided by such a fact stays refused there
(`guarded_table`, `guarded_scc` in the wave model: refused, checked in `shader_test`). And when the lane model's retry
gets past its scalar refusal to a cross-lane refusal that is not itself a path refusal, that becomes the lane verdict with
`needs_wave`, so the program goes on to the wave model (before, the lane model's first refusal was final and the wave
model was never tried). Proof: the `guarded_number` and five `pathsens_*` fixtures also in the wave model, against the
same references; `pathsens_popcount` (pathsens_number plus `s_bcnt1_i32_b64` of EXEC: refused in the lane model with the
population count, translated automatically in a per-lane form of the wave IR and in the wave model); the inverted and
rewritten guards stay refused in both models.

**`s_flbit_i32_b64`** (zeros before the first one from bit 63, -1 if none; RDNA2 ISA 12.3): the high dword's count when it
has a one, else 32 + the low dword's. Six gather-at-level programs of the census needed it in the wave model. Proof:
`shader_test flbit64` (lane and wave model; the reference walks the bits), mutations `flbit64_low` and `flbit64_halves`.

**Per-lane gathers.** A gather with texel offsets or a level in the wave IR no longer meets the "GPU time per dispatch
not measured" refusal when the program is emitted in a per-lane form (paired or hybrid: each lane's image operation in a
host thread of its own); the software wave model keeps it (`translate.cpp`, `needs_per_lane_form`, also for s_flbit_i32_b64; XS_IMAGES_WAVE=1
still opts in).

**Census** (`tools\recount_incremental.py` over the shader4 dump against `claude-gtwins\census106`, scratch
`claude-gbcull\census109`): 24,548 of 27,888 distinct pipelines translate (+23, 0 lost; no previously translated program's
DXIL changed): 12 gathers at a level, 6 "s# read as data but it holds different things on different paths", 5
`s_flbit_i32_b64`; all 23 compute, in the paired form (lane 1,216, paired 371 (+23), wave 51 (unchanged)); one more
`s_flbit_i32_b64` program (`37deefd7d543b250`) would run in the software wave model and stays refused by name
("translator 109 forms ... in the software wave model"). 74 refused pipelines (68 graphics) now carry the refusal their
lane retry reached instead of the first one (e.g. "s# holds a lane mask and is read as a number" instead of "a scalar
value that is undefined on some paths"). Cost (tests/gatherlevel, 4,096 threads, 15 gathers each, `--time-loads`
median of 17 dispatches): lane form 3.49 us, paired form 5.15 us, against 2.08 / 1.92 us for the host's own Gather on
per-level views. Merge checks of the branch (full build.cmd, then bench.cmd and negative.sh without XS_RESULT_CACHE):
bench all 952 runs passed (gtwins 918), negative.sh 342 named outcomes (325 + 17 new), 0 driver resets.

Not done (measured, not taken: no program of the census gained): the wave model's empty-EXEC edge (EXEC exactly 0 on a
taken `s_cbranch_execz`) as a seed of the scalar proof, and a join of data and lane-mask views as data in the wave model
(a mask is its dwords there). Together they move 161 of the remaining "different things on different paths" programs to
their next refusals (descriptor words read as data, runtime sampler words, computed image descriptors), which is where
that class's work continues.
## Typed buffer atomics (translator 123, branch chain2)

The world's light-list appends (`10f6cf27fb2ac4f8`, an indirect dispatch right before the six lighting dispatches;
`d586aa93ebdfbdcf`, `d1fe63afa0bf6daf`) read a counter view with `buffer_load_format_x` and take slots from it with
`buffer_atomic_add ... idxen glc`; the view is a typed R32_UINT buffer UAV. Before 123 they were refused ("buffer_atomic_add
on a TypedBuffer", 10 dispatches per frame), so the lists and counts the lighting chain reads were never written.
- Console semantics: a MUBUF atomic ignores the descriptor's format; it changes the 32 bits at base + index * stride
  (+ offsets), range-checked all or nothing; past NUM_RECORDS nothing is written and the returned value is 0 (RDNA2 ISA
  8.1.5 "Range Checking", notes 1-3). For an index-only access (no byte offset: anything else is refused by name, as
  for typed loads) every OOB_SELECT mode gives "index >= NumElements" on a stride-4 view.
- Host: the resource (`ir::Resource::typed_atomic`) is declared `RWBuffer<uint>`; loads read element `index` (channel x
  only: a read of another channel, a formatted store or a d16 store through such a view, signed min/max (the uint
  element would make them unsigned) are refused by name). The atomic is `InterlockedOp(view[index], ...)` inside
  `index < GetDimensions()`, else skipped with the old value 0: D3D leaves an out-of-bounds atomic's returned value
  undefined, so the bounds are the emitted code's own.
- Device module: the binding carries `D16UintR32` (the d16 proof machinery): every dispatch proves the table entry
  holds exactly an R32_UINT buffer UAV (no stride, flags or counter; a title null R32_UINT view too: reads 0, nothing
  written, GetDimensions 0 on both sides), again at submission; anything else leaves the dispatch out
  ("d16 store has no proven compatible UINT buffer UAV bound"). Any model (one host atomic per lane).
- Proof: `tests\typedatomic.hlsl` (bench, every model and the offline cook, against the host's own typed atomics on an
  R32_UINT view, including atomics past the view); `xstest --d16` case 9 (the console kernel `typed_atomic_cs`: R32_UINT
  proven and the memory exact, R16_UINT left out, R16_UINT written before execution refuses the list; mutation
  XL_TEST_D16_MUTATION steps by 2 and must fail).
- Census: against 118, 11 programs changed (all former typed-atomic refusals: 7 translated, 4 stop at the cube /
  wave-model timing gate), no other stage form; against census106 0 lost. Bench 949/949, negative suite 325.
- World run w1 (chain2, 300 s, dump at 180 s; 0 resets): 10f6, d586, d1fe, the counter clears 17d0 / b232, 597e and the
  six lighting keys all run (0 left out). d1fe now writes the light list the lighting reads at table entry 0 (L158);
  10f6's lists feed a7a5f8be6fc19ef3 / 338e4a579293843a / f7c9f656e69255b9. The lighting's R16_FLOAT volume still reads
  0 in every sampled row; two of its inputs (R32_UINT buffers at table entries 3 and 6) have no writer among the
  commands that ran, and the frame dump lists no bindings for left-out commands, so their producer is still unnamed.

## Graphics channel-class twins (translator 106, branch gtwins, F2)

Since translator 88 a draw whose fixed-table typed view has another channel class than the one the program declares is
refused by name, and the declared class of a load the code gives no evidence for is a guess (`note_channel_type`). In
the world this refused the tonemap pass (record `a3d2654495436d20`: typed buffers 1/0 and 1/1 declared uint, bound
R32G32B32A32_FLOAT), the exposure pass (`d05e4f2a8e4c121d`: Texture2D 1/1, 1/2 declared uint, bound R32G32B32A32_FLOAT)
and others. Translator 106 (first built as 101 on 97) gives pixel, vertex and mesh programs the twins compute has had since translator 60
("Channel class" below): `translate.cpp graphics_channel_classes`.
- Why exact: the console's loads have no return type; the descriptor's format decides ("Float or normalized data is
  returned as floats; integer formats are returned as integers", RDNA2 ISA 8.1). With the declaration that matches the
  bound view the register holds that result whatever the code does with it, so evidence does not matter for loads: the
  float arm is what a float-evidence declaration emitted before, the uint arm what an integer-evidence one emitted.
  Bit-exact for UINT, FLOAT (16-bit: exact widening) and UNORM / SNORM views (D3D fixes the one correctly rounded
  result). sRGB and BC1-5 views get the host's decode, which the specification bounds (sRGB 0.5 ULP) but does not fix
  to the bit (audit F4; every float-declared load and every sample already had it): served and counted per command as
  the conversion "sRGB or BC1-5 view loaded through a channel-class twin (decode not bit-exact)" (a heap plane
  `Decoded`, xs_float_views.h); `XL_UNEMULATED_CONVERT=refuse` refuses them by name for A/B runs. SINT, typeless,
  unknown and null views are refused by name ("unproven").
- Admitted: full-width loads (`FmtLoad`, `ImgLoad` with 2D coordinates and no LOD/extra operands) of typed buffers
  (`Buffer<float4>` + `Buffer<uint4> _i`) and Texture2D (`Texture2D<float4>` + `Texture2D<uint4> _i`) from a fixed root
  table (root_type 3, parameter < 64), with or without evidence (open loads first), also in programs that have
  heap-indexed typed views (unlike compute; measured: the forward pixel programs 8ee46273 / 1b6788e0 / 916f82c8 compile
  in the same 6-11 s with and without their twins).
- Not admitted (one declaration, the named class check at the draw stays): sampled, gathered or compared textures (the
  sampler needs float channels; e.g. the forward programs' t162 of table 0, sampled with a heap sampler, bound
  R16G16_UINT, stays "float typed SRV bound to an unsigned integer view"), d16 / narrow loads, typed buffers used as
  both floats and integers (`mixed`: an integer view is required), atomics, UAV stores (their value's evidence feeds the
  conversion; F1), `tbuffer_load_format` (MTBUF: the console converts by the instruction's format, not the view's;
  `ir::Resource::instruction_format`, audit F3), other dimensions, any other statement on the resource, heap-indexed
  views.
- Bands: pixel and vertex / mesh stages of one pipeline share the class dword (b0 space 95, `class_param`): the pixel
  stage numbers its twins from bit 0, the vertex / mesh stage from bit 16, 16 each (`xshader.h channel_class_base /
  channel_class_limit`); compute keeps bits 0-31. Twins past the band keep their evidence declaration.
- Device side (`src\d3d12_xs\README.md` "Graphics channel classes"): `TypedViewWord::band`, `check_twins`, the dword set
  through `hs::constants` (the cut shadow replays it) from the same float bits the class check reads; no new root
  parameter, no change to the host key's inputs, one root constant per draw of such a pipeline (the compute cost).
- Measured on the RTX 5080 (driver 621.14): a load through the mismatched declaration returns the same bits (the GPU
  converts by the view's format), so a wrong selection is invisible in a picture; `xstest --windows gtwins` marks each
  arm (`XS_TEST_MUTATE=twin-float / twin-uint`) to prove the selection.
- Reflection prints "channel-class twin (the bound view decides)" for such a binding.

## Compute channel-class twins for every exact typed access (translator 107: 104 of branch ctwins on main 106, F1)

Translator 107 is branch ctwins (built and measured as 104 on 101) merged onto main 106. Merge rules: the class dword
of a dispatch goes through the host shadow (`hs::constants`, gtwins audit F1); the float arm on an sRGB / BC1-5 view is
served and counted as a named conversion for compute twins too (audit F4, `xs_list.cpp typed_views_ok`); translator
100's proofs stay: a computed table offset (`computed_image`) keeps its R32_UINT proof and gets no twin, and a Texture2D
used both ways that translator 100's proof covers (uint declaration, exact R32_UINT view, d32 X access, fixed offline
table entry, lane model: `Resource::mixed_uint_proof`) keeps that proof instead of a twin, so every program main 106
translated behaves as there (the proof's descriptor identity check at submission leaves a list out when the title
rewrote the entry raw after recording, `xstest --mixed-view` case 5; a twin's class check would not see a same-class
raw rewrite, the general limit of class-checked views). Twins take the mixed textures the proof does not cover; a twin
binding carries no `TypedUsesMixedBits`.

Translator 88's class check refused 77 compute programs of a gameplay frame (88 dispatches; `claude-imgchain`
`ROOTCAUSE.md`, `predict83at97.txt`): their declared channel class was the guess of the first use (`note_channel_type`)
and the title bound the other class. Translator 60 had twins for compute (see "Channel class" below) only for Texture2D
reads without evidence, stores without evidence, and nothing in programs with heap-indexed typed views. Translator 104
lifts those limits where both arms are exact (`translate.cpp channel_classes`):
- Why exact: a typed load puts the bound view's result bits into the register (RDNA2 ISA 8.1: "Float or normalized data
  is returned as floats; integer formats are returned as integers"; the descriptor's format decides), and a typed store
  hands the register's 32-bit words to the view's conversion. Neither depends on what the code does with the bits, so
  evidence only guessed. Each arm is exactly what a single declaration of the bound view's class did before (which the
  class check accepted), and the other arm never runs in that dispatch; all accesses of one view use one bit.
- Admitted now: loads and stores WITH evidence (a store's raw register words go to both arms: `emit_hlsl.cpp store_twin`,
  `[branch] if (class) V[at] = asfloat(xl_tw); else V_i[at] = xl_tw;` - before, the uint arm of a float-evidence store
  would have converted values); d16 image stores (translator 104 lowers their values as the halves zero-extended,
  `ImgStore` imm `kStoreHalves`; the integer arm stores them so, the float arm `f16tof32` of them, exactly what the two
  single declarations did; e.g. the depth material-class writer `8b18777c200e3c7c` storing d16 halves into R32_UINT and
  R8_UINT views); UAVs that are read and written; Texture1D, 1D / 2D arrays, Texture3D SRV reads, typed
  buffers (`FmtLoad`, `FmtStore`); textures used both as floats and as integers (`mixed`: lower.cpp no longer refuses
  them while lowering; `mixed_texture_refusal` refuses them by the old name when they get no twin); programs that also
  read typed views from the heap by index. A texture used both ways that is also SAMPLED (no twin: the sampler needs a
  float view) is declared with float channels instead of refused: the dispatch check requires a float view, and on one
  its loads give the view's float bits whatever the code does with them (`mixed_texture_refusal`).
- Performance gate (CONTRIBUTING.md, wave model): a program enabled only because a texture used both ways got a twin or a
  float declaration (`Function::mixed_resolved`) that runs in the wave model (not paired / hybrid) has no measured GPU
  time; it is refused by name ("texture used both as floats and as integers in an unmeasured software-wave dispatch")
  unless `XS_MIXED_WAVE=1` (part of the stage cache key). The lane, paired and hybrid forms are served. Measured (census
  107: two programs, both wave64 8x8 with g-loops, so paired / hybrid are held back by README 11.15): the world's GI
  filter `c1e17366c670a0f1` (one ExecuteIndirect per frame, R11G11B10 target; scene colour 2560x1440) in the wave model
  with synthetic inputs (xl-scratch `claude-ctwins/r2/xstime`: xstime with twin ranges, GPU timestamps, median of 9):
  120x68 groups 3.3 ms, 160x90 (half of 2560x1440) 5.7 ms, 320x180 (full) 22.6 ms; over the ~5 ms bound, so it stays
  behind the switch. `1764c76cf5041f3c` (not in the recorded gameplay frame) likewise. Translator 113 admits both by key
  to the hybrid form (11.25: bit-exact against the wave model, 0.25-1.8 ms per dispatch); `XS_GI_HYBRID=0` refuses them
  again.
- `XS_TWIN_WHY=1` (diagnostic, stderr) prints for every fixed-table typed view of a compute program why it gets no twin,
  and for a refused mixed texture its binding.
- Kept as before: sampled / gathered / compared / atomic / d16-loaded / float-fallback views (the IR already chose a class),
  cube views, Texture3D UAVs that are read (stores keep translator 95's volume selector, without evidence only: see below), typed
  buffers accessed by `tbuffer_*` (MTBUF: the instruction's format converts, not the view's; `Resource::instruction_format`,
  AUDIT-fable of gtwins F3). Size queries and descriptor words of a twin view read the float declaration (they do not
  depend on the channel type).
- Order when 32 bits do not suffice: mixed textures (without a bit the program is refused), open loads, volumes (two bits
  each, all or none), the rest; a view without a bit keeps its evidence declaration and the dispatch-time class check.
- Translator 111 (black107; AUDIT-fable of ctwins B1): a volume twin (store-only Texture3D UAV, since 107 also with
  evidence) reflects the class of its stored words' evidence (`Binding::volume_evidence`: 1 integers, 2 floats), and the
  device (`xs_list.cpp` `typed_views_ok`, `volume_evidence_slots`) serves such a slot WITHOUT the exact packing proof
  when the bound view's class is the evidence's class: what 106's single declaration of that class did (the arm of that
  class is the same store; a float store to a UNORM view is the named conversion gap 16, as for 2D stores; the slot's
  class is checked again at submission through its twin bit). Why: the selector's proof (`exact_volume_format`: R32*,
  R8_UINT, R11G11B10_FLOAT, RGB10A2) is stricter than that class check, and 107 refused 41 programs' RGBA16F /
  RGBA8_UNORM / R8_UNORM evidence stores that 106 ran ("volume store bound to a format without an exact packing proof"),
  among them the whole grading LUT chain (`21bc07bc9cb4aa15` 64^3, `2d8a4555f7c9a761`, `c49e7f1fe8701788`,
  `20ec1147d93d77a4`, `48749b890448f511` 33^3): the LUTs stayed zero and the tonemap made every frame black from the
  title card on (xl-scratch `claude-black107`, world run b1: exposure 1x1 unchanged at (0.0221, -5.5, -5.5, 0),
  tonemap output max 1/255). Evidence stores on an exact-proven view of the other class (e.g. float words to R32_UINT,
  `cae05de73dc80a93`, `d29dddf40cd50b1d`) stay served as in 107. Tests: shader_test "a Texture3D store with float
  evidence is a volume twin that reflects float evidence"; xstest --volume-packing evidence cases (RGBA16F served with
  its halves, R16_UINT refused, RGBA8_UNORM served / refused under XL_UNEMULATED_CONVERT=refuse) on static, volatile
  and ring tables; control `XL_VOLUME_EVIDENCE=0` (107's rule) must fail them (build.cmd). The stage key now also folds
  `XS_TWINS_EVIDENCE_FIXED=1` (audit S5). World run b2 (warm cache, xswarm --changed-only for 111: 2 built, 24,628
  reused, 97 s; 0 driver resets): the five LUT programs run, RGBA16F / R8_UNORM volume packing refusals 0 (b1 on 107:
  8,926 / 661), the remaining refusals are 106's set (R32_UINT without a backed view, RGBA8_UNORM 51f8dbc8ef1f6dbd);
  tonemap a3d2654495436d20 output mean (0.80, 0.79, 0.97) instead of max 1/255: no longer black.
- Translator 114 (vol32 on f16vol; 112 and 113 are reserved by the merge train and gifilter): the float arm of a d16
  image store (twin or single float declaration) widens its halves bit for bit with integer operations only
  (`xl_half_widen.hlsli`, emitted when a program has such a store), not with `f16tof32`: on the RTX 5080 (driver
  32.0.16.2114) `f16tof32` returns the canonical NaN for 2,045 of the 2,046 NaN halves, so a NaN half stored through a
  float view lost its sign and payload (claude-f16vol). The new form gives NaN = sign | 0x7f800000 | payload << 13 (a
  signalling NaN stays signalling), the host's narrowing typed store (toward zero, payload truncated: f16vol) then
  returns the same half; denormal halves are normalised exactly. Proof: `run\f16store_test.exe` includes the same
  .hlsli (one source for the emitted text and the kernel that tests it) and requires all 65,536 halves back through
  RGBA16F Texture3D and Texture2D views on the RTX and the PC Radeon; the control `--d16-f16tof32` must fail on the RTX
  (build.cmd). A wider float view (R32_FLOAT) gets the payload-preserving widening, the conversion the PC Radeon's
  `f16tof32` performs (it kept every half); the Scarlett unit is not measured.
  Also in 114: a volume twin gets an 8-bit UNORM selector bit (`Binding::volume_unorm8`, the former reserved[0];
  `first_volume_unorm8_bit(count)` = 32 - 2 x count, right below the format bits, same order), all or none, only from
  the room left after every other twin (no program loses a twin it had). Its float arm then applies `xl_unorm_8888`
  (`xl_unorm8.hlsli`): the console's binary32 -> UNORM8 conversion (exact product x * 255 to nearest, measured on the
  PC Radeon), which the RTX 5080's own typed store does not give near the midpoints (d3d12_xs README "RGBA8_UNORM
  volumes"). shader_test: "a volume twin gets its 8-bit UNORM selector below its format bit (translator 114)".
- The DXC "stall" of the viewtype recount at blob `597c76ae88910ac7` (pipeline `ffe265c0fd62dfe2`, a 3.4 MB paired-form
  program) is not caused by its twins: its translator-81 HLSL WITHOUT twins (`codex\viewtype\slow-81.hlsl`) does not
  finish in DXC within 20 minutes either (`claude-ctwins\stall\times.txt`). Its DXIL came from the content cache since.
- Census (translator 107, shader4 dump, RTX 5080 target, incremental vs gtwins' census106 of main 106): 0 pipelines and
  0 programs lost; 41 pipelines / 37 programs (33 compute, 4 pixel) refused -> translated (24 programs "typed resource
  whose values the code uses both as floats and as integers", 13 "mixed float and integer Texture2D needs d32 X access");
  compute translated lane 1,216 -> 1,239, paired 348 -> 358, wave 51 -> 51. The two classes together: 189 programs
  (86 compute, 103 pixel) -> 13 (6 compute, two of them the wave-model gate above; 7 pixel: graphics has no mixed
  twins); 149 programs uncovered a later verdict (73 "image store to a resource that is not a UAV", scalar proofs).
  The 77 compute programs predicted refused in the gameplay frame (claude-imgchain `predict83at97.txt`) have exactly the
  typed-view declarations of the 104 census (26 lane, 51 paired; 4 still refused at dispatch: sampled SRVs bound to
  R32_UINT / RG32_UINT views). Full build.cmd, shader bench (918 runs) and negative suite passed, 0 driver resets.
- Tests: `xstest --windows ctwins` (case 14, real device path, `src\d3d12_xs\README.md`); `shader_test` ("a typed store
  with float evidence is declared both ways, raw words in both arms"; `XS_TWINS_EVIDENCE_FIXED=1`, tests only, keeps the
  single declaration for views with evidence so the evidence analysis stays tested). `xshader_gputest` reads the class
  bits of a translation from the HLSL beside its DXIL (`<stem>.hlsl`) and sets each bit from the format bound at that
  view, so bench tests whose typed buffers or 1D stores now have twins run with the right constant.

## Volume packing and compute lowerings (translator 92)

For an offline full-register Texture3D store with unresolved channel type, the
translator emits UINT and FLOAT declarations at the same table slot. The device
uses one root dword for channel classes and RGB10A2 selectors. Reflection records
both positions. Packing selectors occupy the high bits in root-parameter and
table-index order. Existing 2D twins have priority when space runs out.

The RGB10A2 quantizer clamps the binary32 input, selects the nearest 10-bit or
2-bit code with ties rounded up, and feeds its centre to the host store. This
rounding assumption comes from PC GFX10.3 measurements. Console rounding remains
open. The bench runs both binary32 neighbors of every one of the 1,026 measured
transitions and 15 special inputs on Radeon 1002:13c0 and on the corrected RTX
path. A raw RTX store is its negative control.

The wave64 offline group-index lowering accepts the compiler's exact TG_SIZE
mask 0xfc0. Its value is the first linear thread index in the wave. Packed
VOP2 FP16 fused accumulation accepts a literal src0 with independent low and
high halves. The cube gate admits a paired wave32 group of 32 lanes with zero
barrier sites or group loops. The cached paired-result adapter check also applies
to these shaders. An automatic DXC retry also preserves the software-wave performance gate.
For HDR store type inference, the group-base read supplies evidence only after
lowering reaches it. An earlier store uses the existing local inference rule.

## Heap image width and formatted buffer stores (translator 82)

In the world dump, a wave32 compute program walks the same heap indices twice under the
same restored EXEC. The first walk loads the first four words of a descriptor. Its scalar
instructions assemble WIDTH from word 1 bits 31..30 and word 2 bits 13..0, add one, and
shift by BASE_LEVEL from word 3 bits 15..12. A zero word 1 selects width zero. The second
walk loads eight words from the same heap entry and uses them for a 1D image load.
The lane lowering verifies both loops, the preserved index and base, and the matching EXEC.
It issues one `Texture1D.GetDimensions(0)` on the selected view. The base mip is already
part of that view. Both heap reads execute only inside EXEC. The vector copy retains its
lane's width. The scalar result cannot escape the loop, where the console register would
hold the last subgroup's width. Intermediate descriptor words remain unavailable to other consumers.
Exact only under a device obligation (audit F2): the heap entry's host view must be the title's Texture1D view; where
the device writes a null stand-in (no host texture, `xs_device.cpp`), the host answers 0 while the console reads the real width.
The GPU fixture alternates a typed null descriptor with mip 2 of a 69-texel texture.

A formatted MUBUF store uses the buffer descriptor's format for conversion and writes
to the indexed element. The d16 x form consumes the low half of its source. A compute
table load can now use an SGPR proven to contain the aligned byte offset of a
compiler-recorded buffer UAV. Ambiguous d16 stores still require the scalar UINT
view check at recording and submission. An unbounded heap index gives no fixed
slot for that check. The 35 stores newly exposed by 74 read the low 24 bits of a
word in a GPU-selected record. The offline descriptor-kind record omits the load-site
offset and the channel format. Those stores retain an explicit refusal.

Against the 74 census, 268 of the 282 newly exposed image-width programs translate
in the lane model. Fourteen of these park two numeric SGPRs in wave32 VCC and read
its high word as data. Eight of the remaining programs use a cross-lane DPP subtract
and six lack a lane-mask proof. Two more compute programs can translate through
the numeric VCC pair. All 270 gained stage fingerprints are lane compute.

The comparison with main at translator 81 removes no pipeline successes and preserves all
47,815 existing stage fingerprints. The 270 gains are lane compute. The two gains outside
the width-query class reproduce their v81 refusals if only the numeric VCC lowering is disabled.
One other compute program reaches a later sampler refusal through that change. The 37
GPU-indexed formatted stores now identify the missing UAV and channel-format proof by name.

## Translator 76 HDR stores and wave32 pixel condition saves

The zero-bit 64-bit logical right shift copies both source words. Follow the matching
word through this instruction when inferring the type of a store in the same block.
In the HDR producer this identifies UAV 20 as float. The reaching-definition search
for otherwise ambiguous stores applies to 2D compute writes in programs that actually
consume the TG_SIZE wave number. Restricting the proof preserves the paired program
`c68744cb4d898807` and the runtime's integer-volume refusal when its UAV 11 or 12
has a backed float-channel view. The direct and indirect ring fixtures check both the
valid integer target and an untouched float-target canary.

In wave32 a pixel program can use VCC_HI as an independent scalar word. Its move from
SCC passes through the existing definedness check and produces exactly 0 or 1. The
`w32_scc_word` fixture reads the saved word as an integer and compares it with one.
The false-source and true-mask mutations exercise each value. The corpus gained 198
pixel stage forms. Their newly linked companions comprise 182 mesh and 16 vertex forms.

## Store types along every path (translator 66, hdrprod)

A typed image or buffer store's declaration (float4 or uint4) comes from the evidence of the instruction that defines
the stored value (`stored_value_type`, lower.cpp). Before, only the store's own block was searched: a value defined in
the blocks before a join had no evidence, the declaration was uint4, and a compute program that reads the TG_SIZE wave
number refused it ("compute TG_SIZE program has an unproved typed Texture2D store", dark3's guard). The HDR producer
`e7c9a221c8ed1615` stores so into its R8_UNORM UAV at root 1 entry 18 (a float product on one path, `v_mov_b32 0` on the
other, then register copies). Now every path back from the store is followed (block leaders, branch and fall-through
edges; `v_mov_b32`, `v_cndmask_b32` and `v_lshrrev_b64 0` follow their sources; constants are neutral; any other
definition gives its own evidence); all paths must agree, else no evidence (as before). Path evidence is weak: the
store's own block still decides first; path evidence is collected per resource and applied after the whole program is
lowered, only to a resource without any channel type by then and only when all its stores' paths agree. Applied at once
(the first version), the cold recount refused five programs translator 61 translated (d16 stores had made a view float,
a merged 32-bit store into it said integer); weak, no program translated before changes unless a resource had no
evidence at all. Programs with calls
(`s_setpc` / `s_swappc`) keep the block-local rule; more than 512 visited states give up. Tests: `shader_test` builds the
merged store with a float path (float4), an integer path (uint4), and the control `XS_STORE_TYPE_LOCAL=1` (the old rule,
read at each call), which must be refused by name; `tests\mergedstore.hlsl` runs a merged float store into an
R8G8B8A8_UNORM texture against the host compiler's (`xshader_gputest --tex2d-format 28`; the console compiler keeps
float evidence in the store's block there, so it proves the float4 store, not the path rule). Offline, the HDR producer
itself (`xshader offline` on dark3's e7c9a221c8ed1615 files, scratch only) translates in the lane model with entry 18
float and entry 19 (R9G9B9E5 packed as R32_UINT) uint; with `XS_STORE_TYPE_LOCAL=1` it is refused at root 1 entry 18.

## Channel class (translator 60)

The world's deferred lighting (four offline compute programs, branch picture: 8b18777c200e3c7c, c07b8592a7690ab2,
4994fa37c525c599, 47ab95d0bc45013b) was refused at every dispatch with "integer Texture2D load bound to a backed
float-channel SRV": loads whose values the code only tests against 0, moves across branches, stores as they are, copies
into a scalar register (`v_readfirstlane`), or uses only after a branch give `loaded_value_type` no evidence, so they
were declared `uint4`, and the title binds float views to them (R8G8B8A8_UNORM, the R32_FLOAT depth view). Other
programs bind R8G8B8A8_UINT and stencil views to such loads, so no single declaration is right.

The register the console's texture unit writes holds the VIEW's result bits: the float's bits for UNORM / SNORM /
FLOAT views, the integer for UINT views; the code then does what it does with those bits. So such a load is declared
both ways and the bound view picks, per dispatch (`translate.cpp channel_classes`):
- `Texture2D<float4> xl_p<P>_t<K> : register(t<K>, space<100+P>)` and its twin `Texture2D<uint4> xl_p<P>_t<K>_i :
  register(t<K>, space<200+P>)`, the same table entry through an aliasing SRV range of the host root signature
  (`xs_rootsig.h uint_twin_range`; ranges of one type may overlap in a table, so no root dword and no descriptor);
- `cbuffer xl_channel_classes : register(b0, space95) { uint xl_channel_class; }`: one root constant appended after
  every other parameter of the derived signature (`append_channel_class`; refused by name when no dword is left);
- each channel: `((xl_channel_class & bit) != 0u ? asuint(F.Load(..).c) : F_i.Load(..).c)`, a uniform branch;
- `Binding::channel_class` = 1 + the bit; bits are numbered in (root parameter, table entry) order, so the device module
  packs them per 64-entry slice of a table (`xs_translate.h ChannelClassWord`) and sets the constant at every dispatch
  from the descriptor heap's float-channel bits (`xs_list.cpp bind_channel_classes`, the same bits the old refusal read:
  backed Texture2D SRVs whose format has float channels). Unknown and null descriptors read as integer views (a null
  view returns 0 through either declaration).
This is exact for every use of the loaded bits, so it needs no evidence at all; evidence still decides where it exists
(a float or integer arithmetic use keeps one declaration and no branch). Scope: compute programs (the device module has
no channel check for graphics stages yet), table Texture2D reads that are not sampled, not atomic, not d16, not one of
the float-fallback forms, at most 32 per program; everything else keeps translator 58's rule. In the same programs
`v_readfirstlane` / `v_readlane` no longer count as integer evidence for a 2D image load (they copy bits; 47ab95d0's
only use of its texel).

Measured: this GPU (RTX 5080, driver 621.14) returns the view's own bits through EITHER declaration (a uint4 load of an
R8G8B8A8_UNORM view gives the float's bits; tests/typedbits saw the same for buffers), so the old refusal guarded against
behaviour the D3D12 specification leaves undefined, not against wrong values seen here. The twin keeps the translation
inside the specification on every host. Tests: `chanclass_f` (R8G8B8A8_UNORM), `chanclass_d` (R32_FLOAT), `chanclass_u`
(R8G8B8A8_UINT) with `xshader_gputest --tex-t1 <format>` (t1 a 64 x 64 texture of that format; the translation's root
signature gets the twins and the constant, set as the device module sets it), all four forms each (lane / wave model,
container / ACO cook), bit-exact. Because the declaration itself is invisible on this GPU, the negative mutations mark
each ARM instead (its bits XOR 1): the float arm on the UNORM and R32_FLOAT views and the twin on the UINT view must each
change the output (they do), so the constant picks the float declaration for float views and the twin for integer views.
Cost (chanclass_f, 4,096 groups of 64 on the R8G8B8A8_UNORM view, `--time-loads`, median of 17 dispatches, three runs
each): the dual translation against the same translation with the select removed (float declaration only): lane model
2.85-2.88 us against 2.94 us, wave model 1,667-1,694 us against 1,713-1,749 us: no measurable cost (a uniform branch on a
root constant). CPU: one `SetComputeRoot32BitConstant` and one float-bit read per 64-entry slice per dispatch of such a
program, only for those programs.
Cold recount (shader4 dump, empty cache, against translator 58's `integ1\cold58.tsv`): 22,101 of 27,888 distinct
pipelines (22,316 calls) against 22,098 (22,313): 0 lost, +3 compute programs (their only integer "evidence" was a
`v_readfirstlane`, which had made them "both as floats and as integers"). The four lighting programs translate with
4 / 1 / 2 / 1 reads declared both ways (8b18777c's t110, t158, t52, t54; c07b8592's t56; 4994fa37's t52 and t2 of
parameter 1; 47ab95d0's t159); their remaining uint4 reads (t61, t127, c07b8592's t4) have integer arithmetic uses.

## LDS bounds (translator 52)

The console's LDS unit checks every DS access against the work group's allocation: a read past it returns 0, a
write or atomic past it has no effect and an atomic with return gives 0 (RDNA2 ISA 3.6.1). M0 no longer limits
DS accesses on GFX10 (ISA 10, only the ADD_TID forms read it). The allocation is LDS_SIZE (COMPUTE_PGM_RSRC2
bits 23:15 in 512-byte granules; an offline mesh stage's SPI_SHADER_PGM_RSRC2_GS) rounded up to the 1 KiB blocks
the GFX10.3 SPI allocates in (ISA 3.6.6 "blocks of 256 Dwords"; Mesa `ac_shader_get_lds_alloc_granularity`).
Between the declared size and the end of the block the console reaches real LDS, so the host array has the
allocation's size (a program declaring 32 bytes gets 256 dwords). *Read*, not measured on a console: whether the
limit is the encoded 512-byte granule or the 1 KiB block; the title's corpus declares 16..24,576 bytes and its
encodings are 1, 2, 6, 12, 32, 35 and 48 granules, so only the odd ones (1 and 35) depend on it.
Container graphics programs carry no allocation (the driver sets it) and none of the 732 dumped ones has LDS: an
LDS access there is refused by name. The address is the 32-bit sum of the VGPR and the offset (wraps).

Emission (`emit_hlsl.cpp`, `lds_spare`): two cells follow the n dwords. Every thread writes 0 to `xl_lds[n]` at
entry and nothing else writes it, so a read is `xl_lds[min(i, n)]`; atomics go to `xl_lds[min(i, n + 1)]` (a sink)
and a returned value is zeroed past the allocation; stores keep their `if (i < n)`. That is one min per access,
as the old clamp to the last dword had (which returned the last dword and let stray atomics change it). Measured
on an LDS-bound program (256 dependent reads and 64 atomics per thread, 2,048 groups of 128): lane model 50.0 us
before and after; wave model 17.4 ms before, 17.7 / 17.7 / 18.4 ms after (a branch around each atomic instead of
the sink: 20.1-21.4 ms). With no room for the two cells (a 32 KiB allocation, a 28 KiB mesh stage) the reads
compare and select and the atomics are guarded. The sub-dword forms check the allocation in `xl_lds_sub_valid`.
Proof: `tests\lds_bounds.hlsl` (container and offline, lane and wave models: reads in the declared part, in the
rest of the block, at its last dword, past it, near 2^32; stores, add/max/exchange/compare-exchange past it) and
the fixed-encoding `lds_sub_bounds` (u8/u16/i16/d16_hi reads and b8/b16 writes across the block's end), all
bit-identical; negative controls: the old load clamp, the old atomic clamp, returned values not zeroed, atomics
into the zero cell, the declared size as the bound, and the sub-dword bound or clamp each change the output.

## Registers an edge never reads (translator 52, `unread_on_edge`)

The title's pixel programs load a light record only when its index is valid (`if (i >= 0) { r = record(i); ok = (r.z |
r.x) != 0; } else ok = false; if (ok && r.y != 0) s_load_dwordx8 through r.x`). On the `else` arm the record's registers
hold something else, so the join made them "different things on different paths" and the descriptor load was refused
("a scalar value that is undefined on some paths ... (s# in s_load_dwordx#)"), although that arm always skips the load.
Proof per edge and register: follow the edge's single path while its branches are decided by values the edge's state
knows exactly, evaluating scalar logic with known bits (x & 0 = 0, x | ~0 = ~0 whatever x holds) and tracking which
unknown registers each value depends on; stop at the first undecidable branch, the end, or after 256 instructions. The
register is unread on the edge when no value depending on it reaches anything but such logic, and it is written on the
path or not live where the path stops (SGPR liveness over all paths). Then the join takes the other paths' view
(not for lane masks). The mark only changes joins; it is cleared by any write and survives a join only when every
arriving side has it. Results are cached per (target, SCC, known values). Proof: `unread_proof` (GPU fixture of the
light-record shape, both arms) and two refusal variants in `xshader_test`; mutations `unread_else_arm`, `unread_guard`.

## Translator 99 path-sensitive scalar reads

The lane lowering retries scalar path conflicts with the outcome of a
comparison keyed by its operands and opcode. A write to either operand ends
that identity. A write to SCC ends its current comparison and leaves the
earlier branch outcome available for a later recomputation. A join can keep
two fully valid register views when the incoming paths prove opposite
outcomes. The matching branch selects its own view on each successor.

The forward demand proof follows integer bitfields and scalar and vector
comparisons through VCC when a zero mask can remove their effect. At a
back edge or the traversal limit, values still live there remain demanded.
This covers part of the light-record pattern in which a record field feeds
an EXEC guard even on an arm that did not load the record.

When a shared instruction needs different views on its two predecessors,
the translator can duplicate a forward join of at most 32 instructions.
Each copy has one incoming edge. The rewritten control flow retains
the original byte address of `s_getpc_b64`, including inside a copy.
Only a proved empty EXEC or a repeated SCC comparison can remove an
outgoing edge of a duplicated branch. A retry can duplicate at most two
joins and keeps the first named refusal if the new lowering fails.
`XS_FACTS=1` prints the retry verdict and number of duplicated joins.

The five `pathsens_*` fixed-encoding fixtures compare the lane output to
independent HLSL on both paths. Each wrong-definition mutation must
change the output. CPU controls invalidate the guard, overwrite a compared
register, or supply a pointer with no valid representation.

## Program tables through vector registers (translator 52)

Compute programs read 3x3 matrices behind their code per lane: `s_getpc_b64` + displacement (`s_add_u32`, then
`s_addc_u32 hi, hi, 0`, which keeps the high half when SCC is known 0), `v_add_co_u32 lo, c, X, pc_lo`,
`v_add_co_ci_u32 hi, c', 0, pc_hi, c`, `global_load_dword[xN] v[lo:hi]`. The load reads program bytes at displacement +
X + offset, exactly what `ProgramLoad` reads from the program's bytes, when X is proven to keep every lane's whole access
inside the program (`vbound`: X's defining arithmetic, v_bfe / and / min / shifts / u24 and 32-bit multiplies / adds,
walked back over fall-through-only block starts, EXEC writes that only narrow, and if-regions that save and restore
EXEC (`s_mov sX, exec` or `s_*_saveexec sX` ... `s_mov exec, sX`) when nothing in them writes the register and no
branch enters or leaves them). The address registers have no host value: they are tagged; any other reader, a partial
writer, or an EXEC change or block end while a tagged register may still be read (reachability over all paths) is
refused. The ACO cook's form (`buffer_load_dword` through a getpc descriptor, offset `index * 36`) now proves alignment
the same way (`aligned_by_bound`). Lane model only: the four title programs that need the wave model for other reasons
stay refused by name ("s_getpc_b64 vector table address in the wave model (GPU time not measured)", CONTRIBUTING.md
performance gate). Not done: `v_readfirstlane` of such an address into an `s_load` (both title programs that use it are
wave-model or keep the address live across an EXEC change). XCL (`recomp/emit.rs` `rodata_loader`) addresses code from
0 and falls back to its memory model outside the data: not exact without the range proof, not ported. Proof:
`tests\pctable.hlsl` (console compiler and ACO cook; 6-bit index, 64 records, the title's code shape), refusals in
`xshader_test` (no proven range; a table shorter than the index reaches); mutations `pctable_inst_offset`,
`pctable_displacement`, `pctable_aco_dword`.

## 1D image stores (translator 52)

`image_store` with `dim:1D` and a 32-bit coordinate (the title's offline compute programs: dmask 0xf, 7 programs of the
cold corpus) lowers like the 2D store with one coordinate (`RWTexture1D`). Refused by name: 16-bit coordinates or data.
Proof: `tests\imgstore1d.hlsl` (`xshader_gputest --tex1d`: u1 a 1024-texel R32G32B32A32_UINT 1D texture), mutations
`imgstore1d_texel`, `imgstore1d_channels`.

Bench header `// wave refused <why>`: the run forced into the wave model must be refused with that reason.

## Embedded and computed buffer reads (translator 48)

An ordinary SGPR copy can carry either half of a symbolic program address. The
lowerer matches both halves before reading the program's immutable bytes. An
absolute PC value used as a number still refuses. A scalar buffer load from an
embedded table aligns the sum of the immediate and register offsets and checks
each returned dword against the table's byte count. The vector path also accepts
a constant left shift of an SDWA byte or halfword when the destination is a full
dword. A descriptor can hold its size and controls in numeric VCC dwords.

Computed SMEM buffer reads use the existing raw-address directory when the code
proves a zero stride. The address and byte count remain runtime values. The
scalar cache uses the first three descriptor words and returns the in-bounds
prefix of a wide read. Vector buffer reads additionally require aligned dword
addresses, the canonical raw control word, no swizzle, a zero scalar offset
and no index. They check the entire payload with a widened offset (translator 74 replaces the vector path: next
section). Both
paths capture the read before overwriting registers that supplied its address.
The contiguous range and the directory share the same physical backing as
GLOBAL reads. The device's existing raw-window counters record the bindings,
refusals and directory publications.

The title sometimes loads all four buffer descriptor words through a numerical
pointer. Some shaders then clear the stride before a scalar read. Unknown
layout fields, other buffer operations and computed image views have named
refusals. See RDNA2 ISA sections 7.2, 7.5 and 8.1.8 for the scalar cache,
dword bounds and buffer fields.

The cold census preserved both 21,292-call baselines across all 27,888 pipeline
keys and added 68 complete calls. Scalar loads through symbolic PC descriptors
account for 52 gains. The aligned vector form accounts for 16. Of the 110
former generic computed-descriptor refusals, 56 now identify the vector raw
load shape and 54 identify an unproven image view.

The title's shaders are programs already compiled for the console's GPU (AMD RDNA 2 class, instruction set
"GFX10"). The host needs DXIL. This folder holds the translator: a static library (`build\obj\xshader.lib`,
interface `xshader.h`), the command-line tool `run\xshader.exe`, a unit test and a host-GPU comparison bench.

State 2026-11-29 (phase 3): the title's pixel and vertex programs translate. Of the 826 programs the graphics
module dumped (`xl-scratch\containers`), **789 translate and compile** (before this phase: 160): 502 pixel
programs (459 in the new quad model), 227 vertex programs, 60 compute programs; 37 do not yet, each with its
reason (section 7). The offline pipelines the title creates through `DeserializeComputePipelineStateX` (native
code + metadata + state packet, no container) have a reader too: 30 of their 39 programs lower (section 2a).
Every feature the title's pixel programs use is proven by a program of our own drawn on the RTX 5080 next to the
same HLSL compiled for the host: textures with mip levels through every sampler source, derivatives, discard,
several render targets, depth export, position, front face, flat inputs, indexed constant buffers: all
**bit-identical** (section 6), with negative controls that fail. The decoder agrees with the vendor's listing
on all 826 title programs: 110,700 instructions identical, 0 different.

    xshader dump <file>                  container parts, programs, binding tables
    xshader disasm <file>                every instruction, in the syntax of the console compiler's listing
    xshader translate <file> [-o x.hlsl] [--dxil x.dxil] [--stage CS] [--model lane|wave] [--cache dir]
    xshader offline <code> <meta> <packet> | --accc <container>  [-o x.hlsl] [--dxil x.dxil]   offline pipelines
    xshader batch [folder...] --cache <dir> [--jobs N]   translate folders ahead of time, on all cores
    xshader census <files or folders> [--list out.tsv]   opcodes, entry patterns, verdicts; one line per program
    xshader_test                         unit tests (run by build.cmd)
    xshader_test --cache-test <new folder>    cache identity regression tests with synthetic shaders
    xshader_gputest a.dxil b.dxil --dispatch X Y Z    run both on the host GPU, compare the output buffers
    xshader_gfxtest vs.dxil ps.dxil vs_ref.dxil ps_ref.dxil [--srv ..] [--samplers ..] [--targets ..] [--depth]
    tests\bench.cmd <work folder>        own HLSL -> console compiler -> translate -> DXIL -> GPU compare
    tests\negative.sh                    deliberately wrong translations that must fail the same comparisons
    tools\refdiff.py, tools\structcheck.py            our listing / our translation against the vendor's listing
    tools\offline_meta.py                the records of an offline pipeline's stage metadata

Words used below. *Proven*: checked by a tool run named in the text. *Read*: taken from a source (SDK header,
SDK tool output, Mesa, LLVM, the old layer's notes) and consistent with the samples, not independently tested.
*Assumed*: a guess that nothing contradicted yet.

## Computed vector buffer loads (translator 74)

The title's compute programs read buffer descriptors from memory: a table of 32-byte records at a user dword (s10)
or the resource heap, indexed per lane, so the ACO cook wraps each use in a waterfall loop (`v_readfirstlane`,
`v_cmpx_eq`, ..., `s_andn2_wrexec`, `s_cbranch_scc1`). Inside the loop it rewrites the loaded V# raw:
`s_bfe_u32 t, w1, 0xe0010; s_max_u32 t, t, 1; s_and w3, 0xcfffffff; s_mul w2, w2, t; s_or w3, 0x30000000;
s_and w1, 0xc000ffff` (stride cleared, NUM_RECORDS times the stride, OOB_SELECT 3; swizzle bits kept). Translator 72
refused two forms of it by name: 55 programs (56 pipelines) with `buffer_load_dword[x2..x4] offen` through such words
("computed vector buffer needs an aligned raw dword read ..."), 280 programs (280 pipelines) with
`tbuffer_load_format_xy ... offen format:[BUF_FMT_16_16_SNORM]` through a heap descriptor no record names
("typed buffer access with a byte offset"). Together about 97 skipped draws/dispatches per world frame.

**Dword loads through descriptor words read as data** (`computed_vector_buffer_load`, emit_hlsl
`buffer_address_load`). Proven statically: word 1 [29:16] = 0 (stride) and word 3 [29:28] = 3 (OOB_SELECT), through
`fixed_scalar_bits` of the edit above; the byte offset (VGPR + instruction offset) a multiple of 4. Everything else
is taken at run time as RDNA2 ISA 8.1.5, 8.1.7 and 8.1.8 say: base = word 0 + word 1 [15:0] << 32; NUM_RECORDS =
word 2 in bytes; each dword k at o = offset + imm + 4k (a 64-bit sum, no wrap) reads 0 when o + 4 > NUM_RECORDS
(dword x2..x4 are range-checked per component, 8.1.8 note 4; translator 48 checked the whole payload, which was
wrong for a partly-in-range vector); swizzled (word 1 bit 31) its address is ((o >> 2) * INDEX_STRIDE + index_lsb) * 4
+ (o & 3) with index = ADD_TID ? lane : 0 (stride 0: the index's high part adds nothing); FORMAT 0 (INVALID, an unbound
resource) reads 0; TYPE (word 3 [31:30]) other than 0 is no buffer V# and reads 0. Dword reads ignore the two low
address bits. ADD_TID's lane is the thread index modulo the wave size, known in compute and mesh programs only: in
other stages the load is refused by name ("... whose ADD_TID_ENABLE may add the lane number outside a compute or mesh
program") unless ADD_TID_ENABLE (word 3 bit 23) or SWIZZLE_ENABLE (word 1 bit 31) is proven 0, and then the lane is not
read (review S1: the quad model's lane is the pixel's index in its quad).

Status of the bounds and placement rules above (review S3): *assumed (sources disagree: ISA manual 8.1.5 vs Mesa
ac_descriptors.c GFX10)* for (1) the OOB_SELECT 3 reading: the manual checks offset + payload > NUM_RECORDS; Mesa's
GFX10 table (ac_descriptors.c 836-852) checks the swizzled address >= NUM_RECORDS for swizzled descriptors and
offset >= NUM_RECORDS otherwise, offset + payload only from GFX11; they differ for swizzled descriptors (the emitted
code checks the unswizzled offset) and for NUM_RECORDS % 4 != 0 (NUM_RECORDS 6, offset 4: the manual reads 0, Mesa
reads the dword); (2) TYPE != 0 reading 0 (no fixture group has one); (3) dword k of a swizzled x2..x4 sitting at
swizzle(offset + 4k). No fixture can decide these without a console; the code follows the manual. A fully in-range, unswizzled read inside the guest window takes one `xl_va.LoadN`; every other dword
goes through `xl_buffer_dword` (window, then the raw-address directory, else 0). Refused by name: other opcodes
("... (only raw dword loads)"), LDS, TFE, idxen, a scalar offset, an instruction offset or register offset not proven a
multiple of 4, a stride or OOB_SELECT not proven, words that are not all data.

**Alignment through control flow** (`vtz`): the trailing-zero proof walks back like `vbound` and may leave a
waterfall loop when the loop's body cannot write the register in other lanes (`waterfall_head`), skip an EXEC
region whose restore puts back a save made while the register's last write ran under that same EXEC (`exec_region`
with `segment`: every path into the restore runs that straight segment), and skip the then-part of the compiler's
if/else to the point before it (`else_entry`: the else's lanes are a subset of the lanes active before the if).
Review fixes (still translator 74): `else_entry` refuses when the if's `s_cbranch_execz` is itself a branch target
(B1: a second arrival with another EXEC, e.g. 0 after a loop) and when a branch of the then-part targets at or before
the save its last EXEC restore reads (B2: the save would run again under a narrower EXEC); `waterfall_head` refuses
a readfirstlane into the loop mask (N1); `exec_region` refuses an `s_mov_b32` restore in a 64-lane program (N2: it
restores exec_lo only). Translate-only unit cases in shader_test (no GPU): accepted, the offset before an if with the
load in the else, written in the saved segment, written in a restored segment, and a pixel program whose descriptor
proves ADD_TID 0; refused, B1, B2, v written between two narrowings before the if, a widening EXEC write in the
then-part, v_writelane of v in the then-part, v written after the segment, the N2 restore (wave model), N1 (vecbuf
fixture variant), ADD_TID in a pixel program (S1). Each refusal case was checked to fail with its rule reverted.

**tbuffer loads at a byte offset through a raw-edited heap descriptor** (`tbuffer_heap_raw_load`): a heap view no
record names, read by `tbuffer_load_format_*` at a register offset, the edit proven as above, the element one dword
(16_16_SNORM: the format name's channel widths sum to 32), the byte offset the register alone and proven a multiple
of 4 (formatted access must be element-aligned, 8.1.7), no scalar or instruction offset (review S4: the host adds them
in 32 bits, the console in 64; all 2,175 such loads in the 335 dumped programs have neither), no index, no d16. Then
the view is read raw (kind 11, as the same cook's `buffer_load_dword` through such a descriptor is) and the bytes are
converted here (`tbuffer_raw_load`): with stride 0 and OOB_SELECT 3 the console checks offset + 4 > NUM_RECORDS bytes,
the raw view's dword check. The payload in that check, 4 bytes (the element), is *assumed (sources disagree: ISA
manual 8.1.5 vs Mesa ac_descriptors.c GFX10)*: the manual's "dwords the instruction transfers" can be read as 8 for
`_xy` (review N3), Mesa's GFX10 rule checks the offset alone; `heaptbuf16_end` proves the host model, not the
console's. Refused by name: "... at a byte offset through a heap descriptor not proven a multiple of 4", "... with a
scalar offset", "... with an instruction offset", "... without the proven raw edit", "... (only one-dword elements)",
"... with an index ...", "(16-bit)".

Proofs: `vecbuf_lane` / `vecbuf_wave` (shader_test, oracle `vecbuf` in `tests\gpu_proofs.hlsli`, 6 groups: raw stride 4,
FORMAT 0, junk stride and dst_sel, swizzle with index stride 8, swizzle with index stride 16 and ADD_TID, ADD_TID alone;
bounds that cut x2..x4 per dword; the offset computed before the waterfall loop), `--global-window` and
`--global-directory`; `computed_buffer` (its oracle now per dword); `tests\heaptbuf16.hlsl` (the title's form: a
waterfall over a non-uniform heap index, the cook's Load2 patched into `tbuffer_load_format_xy` 16_16_SNORM, offsets
past the 16 KiB view; native through the record-named raw view, offline through the unnamed one);
`tests\heaptbuf16_unaligned.hlsl` (offline refused by name). Unit refusals in shader_test (offset 2, offset not
shifted, stride not cleared, OOB_SELECT not set, buffer_load_format_x). Mutations in `tests\negative.sh`:
`vecbuf_format`, `vecbuf_swizzle`, `vecbuf_index_stride`, `vecbuf_add_tid`, `vecbuf_whole_payload`,
`vecbuf_fast_bound`, `computed_vector_payload`, `computed_vector_carry`, `heaptbuf16_sign`, `heaptbuf16_end`,
`heaptbuf16_half`.

Census (incremental recount of the world dump, 74 against night2's 72): 14 pipelines and 13 programs gained (10
compute pipelines, 7 in the paired model and 3 in the lane model; 4 graphics pipelines whose mesh-path stage
translates in the lane model), 0 lost, 0 changed stage forms. Of the 55 dword programs, the others stop at their next
shape: 35 "store to a resource that is not a UAV" (e.g. 01f7bc726672e1f5:
buffer_store_format_d16_x through a descriptor loaded in a waterfall loop), 4 descriptor words read as data,
2 v_cubema_f32 in the wave model, 1 offset whose alignment is not proven, 1 s_or_saveexec section. The
280 heap tbuffer programs all pass that load now and stop later: 279 at "sN read as data but it holds a descriptor
word" (size arithmetic on the heap V#: word 1 [31:30], word 2 [13:0], word 3 [15:12]), 1 at an immediate sampler word.
The review fixes (B1, B2, N1, N2, S1, S4) change nothing in the world dump: an incremental recount against 47d3092's
census shows 0 pipelines, programs or stage forms added, lost or changed.

## Descriptor provenance (translator 55)

Census of the refused programs with a descriptor or sampler provenance verdict (cold journal `warm48`, 2,680
compute programs; the cold graphics census, 1,242 distinct graphics pipelines with such a verdict; scratch
`xl-scratch\claude-provenance`), by the instruction the refusal stopped at:
- **XOR exchanges** (299 compute programs: 244 "holds a descriptor word", 35 "descriptor words of two resources
  combined", 22 "table, heap or buffer pointer"): ACO's parallel copies exchange two registers without a free one
  (`a ^= b; b ^= a; a ^= b`). Translator 32 took the 32-bit form between two SGPRs with nothing but nops between. The
  title also has the 64-bit form (167 programs), VCC as one side (25) and vector arithmetic, scalar moves and spills
  scheduled between the XORs (all 299: every refused XOR is a complete exchange). `descriptor_xor_swap` now takes both
  widths, VCC, pointers, heap addresses and program addresses, and any instruction between the three XORs, in the same
  block, whose explicit operands (sources, results, resource, sampler, offset and address registers) neither overlap a
  side nor name SCC, VCCZ or EXECZ, and that does not read SCC, branch or address registers indirectly. The exchange
  is bit-exact whatever the values; the views change places, registers with host values exchange them, and SCC is the
  last XOR's (a != 0 over the pair) where all its bits are exact, else unknown. These programs then stop at
  `v_cubema` in the wave model (227 of 244) or at runtime sampler words: not provenance any more.
- **One heap descriptor loaded on two paths** (862 of the 1,242 graphics pipelines, verdict "immediate sampler word
  ... holds different things on different paths"): the title's pixel programs reload a sampler from the sampler heap
  into s[60:63] before each waterfall loop. Each load of a heap no record names becomes a resource of its own whose
  kind its first use decides (`decide_heap`), so two such loads of the same register met at the join as different
  descriptors. A heap descriptor is the heap entry named by the index variable keyed by the destination register
  (`Val::d`, set by every load), so two decided records with the same class, kind, heap, key, word, width and index
  variable lower to the same host code on either path: the join keeps one (`same_heap_desc`). Exact also when the
  paths load different entries (the variable holds the path's index).
- **d16 typed stores of unknown channel type, four-channel form** (13 more compute programs): the SDK compiler stores
  `RWBuffer<uint16_t>` with `buffer_store_format_d16_xyzw`. On the R16_UINT view the device proves per dispatch (a
  one-channel format) the console writes the first channel only, which is what the translation stores.

Still refused, by shape (programs; why): runtime sampler words built from constant-buffer data (208 compute, 32
graphics pipelines; the device side of `runtime_sampler.h` is not built, and 191 of the compute ones stop at
`v_cubema` in the wave model afterwards); a register that is data on one path and a descriptor word or lane mask on
another, read as data after the join (75 compute, 139 graphics; several shapes: SGPRs reused across waterfall loops,
lane masks against numbers (section 10), entry values of different user dwords); `s_and_b32 ..., 0xfc0` of an entry
value no record describes (50 compute, 52 graphics); `s_load` through a table pointer parked in VCC (46 compute);
image descriptors read through a computed address (35 compute, 19 graphics: the address is the title's heap memory
plus a computed index; exact only with the heap-window mapping of branch heapmap, which owns the transient region).

Proof: `tests\descswap64.hlsl` (both cooks patched: a 64-bit exchange of descriptor words, or of a word and an edited
word in the cook, with VCC, a v_add between the first two XORs, SCC read after the exchange, an exchange back with a
v_mov between the last two; lane and wave model) and `tests\gfx\heapjoin.hlsl` (offline, records unnamed: a heap
sampler loaded on both branches into the same registers with different indices, sampled after the join). The
translator of main refuses both with the title's verdicts. Negative controls (`tests\negative.sh`): the high dwords
not exchanged, the cook's SCC taken as false, the post-join samples at the other path's index (all must differ); an
instruction between the XORs that reads one side or SCC (must be refused).

## Translator 30 raster packing for pixel light selectors

The project accepts any packing available to the console rasterizer. A contributing pixel in
the recorded ranged selector can acquire light 5 from the change in wave-wide bounds when
a second quad joins it. The local word still has to contain bit 5.

The console SDK GPU overview describes SPI collecting raster quads for PS waves. The
SC packer counters include tile, region and timer wave breaks and partially occupied waves.
These establish that a wave can launch early. They do not specify which quads a particular
draw will assign. We choose one or two whole quads of a single primitive in one aligned
4-by-4 pixel tile. Two quads form a pair only when all eight invocations of a host octet
are present, their API quad indices agree with screen coordinates, and the second quad
occupies a different 2-by-2 cell. The VS supplies instance ID alongside the rasterizer's
primitive ID. Mesh pipelines supply group xyz and the primitive's output slot. Remaining
quads run alone. The choice is fixed before guest control flow. It needs no framebuffer
intermediate, groupshared storage, synchronization between host waves or CPU bookkeeping
at draw time. A larger fixed tile would require exchanging data between independently
scheduled pixel waves and reconstructing helper invocations.

The guest uses lanes 0..3 or 0..7 of a wave32 or wave64. Whole-quad mode expands each
quad independently. Scalar mask tests and read-first use the selected group. SM 6.7
includes helpers in the host wave operations. Guest EXEC determines whether their
values enter a reduction. The recognizer checks the identity select, all four DPP
controls, PERMLANEX16, final row and half combines, restoration and fixed lane read.
Rows and halves beyond the chosen quads have only the selected identity. The reduced
value can therefore be broadcast at the verified read. Every private word, presence test,
BFM, FF1 iteration, per-pixel gate and illumination-body instruction still passes through
ordinary lowering.

`Reflection::light_sections` counts reachable certified sections. The pipeline census
reports these sections across successful pipeline creations. `XS_LIGHT_PACKING=0` restores
the refusal and has its own cache keys. The stage cache stores the count for cold and warm translations.
The focused `tests/lightloop/packed.py` test draws the recorded selector slices through the
production graphics translator. `replay.py` also runs them with explicit native lane memberships
and deliberate changes to EXEC, membership, clipping and the reduction network.

## 0. For the device module: the interface, the cache, the binding rule

**Interface** (`xshader.h`, link `build\obj\xshader.lib`):

    xs::Options o;  o.cache_dir = L"...";            // a folder of the caller's
    xs::Result r = xs::translate(container_bytes, xs::HwStage::CS, o);
    r.ok ? r.dxil : r.error                           // signed DXIL, or the first thing not handled
    r.refl.bindings[]      // per resource: class, kind, root parameter, descriptor index, host register/space
    r.refl.threads, host_threads, native_wave, model, hash

- `translate` is thread-safe (one compiler instance per thread) and may take 10-350 ms on a cache miss
  (measured: 11 ms for a 58-instruction program, 335 ms for a 545-instruction program in the wave model).
  Nothing may be compiled inside a frame: call it when a pipeline is created or, better, run
  `xshader batch <folder of dumped containers> --cache <dir>` ahead of time (default folder:
  `<workspace>\xl-scratch\containers`; 406 programs on 16 threads: 0.34 s cold, 0.01 s warm).
  **Stack:** call it on a thread with a large stack reservation (the tool uses 64 MiB, `run_pool` in `xshader.cpp`;
  only the pages used are committed). Since translator 22 the largest translations (670 KB of HLSL for a 25 KB pixel
  program, 13.8 s in the host compiler, 293 KB of DXIL) exist, and three recounts on 12 threads with the default 1 MiB
  ended in a stack overflow (0xC00000FD) at different pipelines, none of which fails alone (9).
- The stage cache keys the full container bytes or the offline stage's native code, metadata and shader ABI
  inputs. Every entry includes the stage, model option, refusal-offset option, translator version and selected
  DXC and validator binary identities. The compiler's shader hash remains a diagnostic label. A warm container or compute
  stage can be read before unpacking or decoding it. Entries are written atomically and include refusals.
  Translator 28 keeps the XSC4 reflection format and its 32-bit count of packing-independent sections.
  The reader checks both the format and translator version before loading reflection.
- Offline graphics stages share a translation when only blend or other unrelated fixed-function state changes.
  Their keys cover the shader ABI, including RSRC1 (float mode, IEEE and DX10 clamp), the vertex output layout
  consumed by the pixel stage, flat parameter copies, the vertex input layout and fetch program.
  Translator 29 also keys both stages on the signature component masks derived from mesh exports.
  Changing a mesh export's component mask makes a linked pixel shader check the new signature even
  when its own code and the packet are unchanged.
- HLSL goes through `dxcompiler.dll` in-process. It is looked for at `Options::dxc_dll`, then `XL_DXC`, then
  beside the running program, then `<workspace>\sdk\dxc\bin\x64` (the public DirectX Shader Compiler
  release 1.9.2609, downloaded from GitHub; `build.cmd` copies `dxcompiler.dll` and `dxil.dll` into `run\`).
- **Wave model**: `refl.model == Wave` means the host shader has `numthreads(host_threads)` = one thread per
  native wave. The title's `Dispatch(x, y, z)` arguments stay as they are (same groups, same group IDs).

**Binding rule** (`xs_rootsig.h` has it as code, `derive_host_root_signature`). A translated shader declares
each resource where its descriptor comes from in the TITLE's root signature, not at the title's register:

| in the title's root signature | in the host shader |
|---|---|
| root parameter i, descriptor table, descriptor number k of the table | register k, space 100 + i (t/u/b by the range's type) |
| root parameter i, root CBV / SRV / UAV | b0 / t0 / u0, space 100 + i |
| root parameter i, root constants | a cbuffer at b0, space 100 + i, the 32-bit values in order |

k is the range's offset in descriptors from the table start plus the index in the range (the console stores
descriptors 32 bytes apart; the code's byte offset / 32). The host root signature therefore has the same
parameters in the same order with the same types and table layouts; only registers and spaces differ. The
device module derives it once per title root signature and passes every root argument through unchanged
(same table start in a heap that keeps the title's descriptor order, same buffer addresses, same constants).
Why this rule: the title's containers are stripped of their root signature and the native tables carry
registers but no spaces, while the code itself says exactly which user-data dword (= root parameter) and
which byte offset it loads a descriptor from. That information is part of the translation input and is
covered by the stage key. The device module includes the derived host root signature in its host pipeline key.
Proven: `xshader_gputest` builds both signatures from the reference shader's embedded one, gives both
shaders the same root arguments (tables in one heap, root CBV, root constants), and all bench programs
match. Phase 3 (below): samplers, static samplers, heaps and spilled user data are handled; `xshader_gfxtest`
does the same for graphics pairs (static samplers, sampler tables and the sampler heap included).

**Binding rule, phase 3 additions** (all in `xs_rootsig.h` and the reflection):

| source in the native code | in the host shader | device module |
|---|---|---|
| sampler in a descriptor table (16 bytes apart on the console) | `SamplerState` at register k, space 100 + i | sampler heap in the title's order |
| static sampler n of the title's root signature (root layout "immediate sampler": the code builds its four words from constants) | register s<n>, **space 99** | `derive_host_root_signature` moves every static sampler to (n, 99); `Binding::sampler_words` has the hardware words to check against the title's desc |
| immediate sampler whose static binding cannot be inferred from the program | fixed register in **space 98** | one immutable heap window per compatible layout, with pixel and pre-raster positions independent. See [device binding and lifetime](../d3d12_xs/README.md#immediate-sampler-tables-translator-45). |
| SM 6.6 heap index (root layout "sampler heap pointer"/"resource heap pointer": the heap's base, plus byte offset 16 i / 32 i) | `SamplerDescriptorHeap[i]` / `ResourceDescriptorHeap[i]` (NonUniformResourceIndex), a typed local at each use (textures, typed and raw buffers, constant buffers, RW forms; nothing declared at a register) | host heaps keep the title's indices; the root signature needs the `*_HEAP_DIRECTLY_INDEXED` flag (`Reflection::sampler_heap`/`resource_heap`) |
| comparison sampling | `SamplerComparisonState` (`Binding::compare`) | the sampler the title binds must be a comparison sampler |
| root arguments past user dword 16 ("spilled") | as if in registers | nothing: the host root signature is the title's |

The device classes `anisotropic_api_equivalent` and `volume_sdk` use the
translated shader's existing sample and reflected sampler words. The first
preserves the D3D12 filter, maximum anisotropy and implicit gradients. Both
GPUs choose the anisotropic footprint and weights. The second recognizes
the SDK's zero Z-filter encoding for ordinary linear volume sampling, with
point or linear mip selection. An explicit Z override still refuses.
`XS_SAMPLER_ANISO_EQUIV=0` refuses the anisotropic class at pipeline creation.
The device counts allocated pipelines in both classes.

**Buffers are read as dwords** (translator 118, branch nullview; before it, from version 13, "read raw" through
`ByteAddressBuffer`; `translate.cpp` `raw_buffers`). The console has one buffer descriptor for constant, structured, raw
and typed buffers; the title places 86 % of its constant buffers on 16 or 32 bytes (a host CBV needs 256) and puts raw
or typeless views where programs read "structured" data. A host RAW view must start on 16 bytes (the runtime removes
the device otherwise), which nulled 405,938 title views per world run before 118; a STRUCTURED view of stride 4 starts
on any 4-byte boundary. So every such buffer is a dword buffer (kind 11):

| the code reads | host declaration | the device module writes for that entry |
|---|---|---|
| a constant buffer from a TABLE (`s_buffer_load`, `buffer_load idxen` through a CB descriptor) | `StructuredBuffer<uint>` at t<k>, space 100 + i; element `(offset) >> 2` | a dword view (stride 4) of the CBV's bytes, any 4-byte start |
| a constant buffer from the HEAP | `StructuredBuffer<uint>` local from `ResourceDescriptorHeap[i]` | the same |
| a structured or raw buffer (any root type, SRV or UAV) | `(RW)StructuredBuffer<uint>` (`<int>` with signed min/max atomics), element `(index * stride + offset) >> 2` | a dword view at the title view's first byte (counter kept) |
| a root CBV, root constants | `cbuffer` as before | (no view) |
| a typed buffer | `Buffer<T>` as before | the typed view (an R32 view also gets a dword alias for raw readers, d3d12_xs README "Raw UAV aliases") |

The address is exactly the console's (uint32 arithmetic), only shifted: the console's raw access ignores the two low
bits of the final address, so element `a >> 2` is the dword it reads; constant addresses are folded (`n[3u]`). A
resource with signed min/max atomics is declared `<int>` (the host's InterlockedMin/Max take the element's
signedness); values are cast, loads read `(uint)`; signed AND unsigned min/max on one resource is refused by name
("signed and unsigned min/max atomics on one buffer"). A descriptor's NUM_RECORDS (DescWord, section 2c): raw
`min(dwords, 0x3fffffff) * 4`, structured `dwords / (stride / 4)`. A structured buffer whose stride is not a multiple of 4 is refused by name ("NUM_RECORDS
of a structured buffer whose stride is not a multiple of 4", `raw_buffers`, emitter backstop; Fable audit S1): the dword
view drops the tail, so whole elements are not recoverable (stride 6, one element: 1 dword, console 1); its loads,
stores and atomics were refused already. Cold recount with an empty stage cache: 0 added / lost / changed (no version
bump). Cost (gate T7, 2026-12-05, `claude-nullview\fix\t7`): a load-bound kernel (128 dependent table-buffer loads per
lane from a raw and a structured buffer, `--time-loads`, median of 17, three runs each), 115 (`ByteAddressBuffer`, raw
views) against 118 (dword views): lane model 1,024 groups 17.22-17.34 us against 17.25-17.28 us, 16,384 groups
216.00-216.10 us against 216.03-216.13 us; wave model 1,024 groups 4,334-4,360 us against 4,354-4,365 us: within
run-to-run noise. The layer's own buffers (`xl_va`, `xl_directory`, `xl_homes`,
`xl_sampler_table`, `xl_sampler_misses`) stay `ByteAddressBuffer` on raw views the layer places on 16 bytes.
`derive_host_root_signature` turns a table's CBV ranges into SRV ranges (same registers). A table entry read both as a
constant buffer and as a structured/raw buffer is one resource; two element sizes on one entry are refused by name.
Proof (bench, section 6): the benches give the translation its own heap with the module's views (every buffer a dword
view, a CBV a dword view of the same constants copied to 256 + `--cboff`, default 16, any multiple of 4) and the
reference the title's views; `bench.cmd` also runs atomics, branch2, spill and loops with `--view-offset 4/8/12/20`
(the translation's views and root views that many bytes into their buffers) and the control `--views old` (null where
raw views needed 16 bytes), which must fail. Out of range: a load past the view returns 0, a store or atomic does
nothing, as on the console past `num_records` (src\d3d12_xs\test\dword_probe_test.cpp measures it on WARP and the RTX).

Pixel stage, what the device module must know:
- **Shader model 6.6** for programs in the quad model (`Reflection::quad_model`: `IsHelperLane`, quad reads) and
  for heap indexing; everything else stays 6.0. The profile is in the translation (`shader_profile`).
- **Helper lanes**: the host runs helper invocations for derivative quads exactly as the console's whole quad
  mode does. The translation starts EXEC without them (`exec = !IsHelperLane()`), and lets them compute but
  never write: their exports and stores are discarded by the host anyway.
- **Discard** comes from the valid mask: a pixel whose EXEC bit is clear at its last export with the `vm` bit
  dies (HLSL `discard` at the very end, after every quad read). Only when DB_SHADER_CONTROL has kill_enable
  (`Reflection::kills`); the title's 505 dumped pixel programs have it clear, so none of them disables the host's
  early depth test.
- **Depth export** (`exp mrtz`, first channel) is `SV_Depth`, or the conservative form the title's output
  signature names (`Reflection::writes_depth`). Stencil, sample-mask and alpha exports are refused by name.
- **Render targets**: one `SV_Target n` per exported target, typed by the title's output signature (float, int,
  uint). The export code the driver patches per target format is replaced by its 32-bit variant, so the host
  shader writes the full-precision value and the host's render-target format converts (as the console's
  export conversion would).
- **Inputs**: `SV_Position` (x, y = pixel centre, z, w) and `SV_IsFrontFace` are added to the pixel input
  struct where the code reads the hardware's position/face registers; flat inputs (`v_interp_mov_f32 p0`) are
  `nointerpolation`. Vertex-to-pixel linkage is unchanged (one `float4 r<n> : XL<n>` per register).
- **Constant buffers indexed by a vertex value** are read through the constant-buffer descriptor with
  `buffer_load_dword idxen`, i.e. stride 16 (the code sets it itself for root CBVs: `s_bitset1 s9, 20`). Host:
  `cbuffer` array indexing; nothing for the device module.

**Typed resources.** The container does not say whether a texture or typed buffer holds floats or integers.
The translator decides per resource from the code: the first arithmetic instruction that reads a loaded
value, or that produced a stored one (float instruction -> `float4`, integer -> `uint4`; no evidence ->
`uint4`, except compute Texture2D reads, which are declared both ways since translator 60: "Channel class" at the top; contradictory evidence is refused, except for typed BUFFERS: translator 17 declares those `uint4` and
reports `Binding::mixed_typed`, since the title's vertex programs read one `Buffer<uint4>` as indices and, through
`asfloat`, as positions; every float use then reads the loaded integers' bits, as on the console with an integer-format
view (tests/mixedbuf). The device module must check that such a view has an integer format.) Bit tests are no evidence (translator 14, `bit_use`: logic, and integer
compares that test bits, equality and the sign against 0; the title's vertex programs test loaded floats so before
their arithmetic). `Binding::float_typed` reports it. This is a heuristic: a view
whose format class differs from the declaration is undefined behaviour on the host, so the device module
should check it against the view the title binds and log a mismatch.

**What the device module checks for `Binding::mixed_typed`** (translator 17; written down for the module's implementer,
shader7). Such a binding is always a typed buffer (`kind` 10, SRV or UAV) declared `Buffer<uint4>` / `RWBuffer<uint4>`
(`float_typed` 0): the code reads the view's integers and uses some of them, through their bits, as floats. That is
exact only when the host view returns the same 32-bit patterns the console's integer view returns. So:
1. Where the view is: root type 3 (table): descriptor `table_index` of the table the title binds at root parameter
   `root_param`; root type 1: a root descriptor has no format (raw), nothing to check; root type 5 (resource heap): the
   index is computed by the shader, so the check moves to the title's descriptor writes (4.).
2. Allowed: every `*_UINT` format (R32, R32G32, R32G32B32, R32G32B32A32, R16, R16G16, R16G16B16A16, R8, R8G8,
   R8G8B8A8, R10G10B10A2). A 32-bit `*_SINT` format is created as its `*_UINT` twin (the same bits). Not allowed:
   8- and 16-bit `*_SINT` (the hardware sign-extends, a UINT view zero-extends, the console's integer view of that
   format would give the sign-extended bits the translation does not expect), and every UNORM / SNORM / FLOAT / SRGB
   format (the console converts, the host translation reads the raw integers: wrong values).
3. A view that is not allowed is not "fixed": count it (`shader.mixed_typed_mismatch`, per pipeline and binding), log
   the pipeline hash, the binding and the DXGI format once, and bind the view as the title made it (the draw's values
   from it are then wrong, as with any format-class mismatch, and the counter says so).
4. When, without per-draw cost: tables and root bindings at the first bind of a (pipeline, table contents) pair, the
   verdict cached with the table (the module already translates every descriptor the title writes, so it knows each
   slot's DXGI format at write time; a per-slot format-class byte next to the slot is enough). Heap bindings: in the
   module's validation mode only, record at each descriptor write whether a typed-buffer view in the resource heap has
   a non-UINT format, and report pipelines with a heap `mixed_typed` binding drawn while such views exist (the shader's
   index is not known on the CPU; release builds skip this and say so once in the log).
The same check, with "UINT" replaced by "the declared channel type", applies to every typed binding (`float_typed` 1:
UNORM / SNORM / FLOAT views; 0: UINT views), as the paragraph above says; `mixed_typed` only names the bindings where
the heuristic had contradictory evidence and is therefore most likely to meet a view of the other class.

**Image atomics** (translator 20, `Binding::atomic`): a 2D, 3D or 2D-array UAV changed by `image_atomic_*` is declared
`RWTexture2D<uint>` (`RWTexture3D`, `RWTexture2DArray`): HLSL atomics need one 32-bit integer channel. The view the title
binds must be R32_UINT (R32_SINT and R32_TYPELESS are created as R32_UINT: the same bits; the forms translated are the
unsigned and bitwise ones, add, swap and compare-swap, which do not depend on the sign). Any other format: count and log
as in 3. above (the console's atomic unit needs a 32-bit integer format too, so the title should never bind another).
**64-bit image atomics** (translator 23, `Binding::atomic` = 2; the title's visibility-buffer write, `image_atomic_umax
dmask:0x3 a16` in 413 pixel programs): the element is one 64-bit integer (RDNA2 ISA 8.2: dmask 0x3 = 64-bit atomics,
0xf = 64-bit compare-swap; data in two consecutive registers, low dword first; compare-swap: new value, then compared
value), so the view is declared `RWTexture2D<uint64_t>` (shader model 6.6) and the host atomics take the joined value.
The device module: the view must be **R32G32_UINT** (the only format HLSL's 64-bit typed atomics accept; the console's
64-bit surface of the same bits), the device must report `D3D12_OPTIONS9::AtomicInt64OnTypedResourceSupported`, and
`D3D12_OPTIONS11::AtomicInt64OnDescriptorHeapResourceSupported` when the binding comes from the resource heap (RTX 5080:
both; check at start-up, refuse such pipelines by name otherwise). A view with 64-bit atomics that the code also loads,
stores or samples is refused by name. **a16** (16-bit coordinates, 2D only): x in bits 15:0, y in 31:16 of one register,
unsigned (instructions without a sampler take uint addresses). 64-bit sub, tfe/lwe/d16 and a16 on 3D images or arrays are
refused by name. Proof: tests/imgatomic64 and tests/imgatomic16 (section 6).

**Cube maps** (translator 54, 10.8): a cube binding (`kind` 5) is declared `TextureCube` and only ever addresses slice 0
(the translator proves the face is v_cubeid's or a constant 0..5). The view the title binds there must be a cube view; a
cube-array view is a view-kind mismatch (count and log it like a format-class mismatch). Samplers used by cube samples
must leave cube wrap on: constant samplers with S# bit 28 are refused by the translator; `CreateSamplerX` with
`D3D12XBOX_SAMPLER_FLAG_DISABLE_CUBEMAP_WRAP` is counted by the device module (`d3d12_xs samplers with the console's cube
wrap disabled`, at exit), because the host's cube filtering cannot clamp at face edges. `XS_IMAGES_WAVE=1` (off by
default, part of the stage cache key) lets programs that need translator 54's forms run in the wave model; their GPU time
per dispatch is not measured yet.

**Two samplers in one heap load** (translator 20): an offline program's 8-dword load from a heap that no record names,
used as samplers (words 0..3 and 4..7), is samplers i and i + 1 of the SAMPLER heap (`SamplerDescriptorHeap[i]`,
`[i + 1]`). Nothing new for the module: both are reflected as sampler-heap bindings (`root_type` 6) with the load's code
offset in `table_index`, and the sampler heap must keep the title's order, as for every heap sampler.

**Runtime sampler words** (translator 34). `Options::runtime_samplers` opts into the contract in
`runtime_sampler.h`. `Reflection::runtime_samplers` reports that a translated stage uses it. The translator
handles explicit-level compute samples whose four scalar words have numerical values on every incoming path.
Their lookup runs before the sample, once per represented lane in the lane model and once per native wave in
the wave model. Constant words still take the static sampler path. Graphics runtime samples, descriptor or mask
words mixed into numeric keys, and unresolved path joins keep named refusals. The stage cache includes the opt-in
and saves the reflection flag.

The device module can enable this option when it supplies the following bindings and lifetimes.

1. Append a root SRV at `t0, space97` and a root UAV at `u0, space97` to the derived compute signature. Set
   `SAMPLER_HEAP_DIRECTLY_INDEXED`. Bind the matching shader-visible sampler heap before the root signature, and
   bind both root GPU addresses whenever the root arguments need restoring. Allow four root-signature DWORDs for
   the two descriptors. The existing title parameters and indices keep their layout.
2. Allocate one 80 KiB zero-initialized lookup table per published heap generation in GPU-local memory. Each entry has the four
   unmodified hardware words and a packed slot DWORD. The low 16 bits encode a regular sampler slot plus one,
   the high 16 bits a comparison slot plus one. Zero means absent, and a zero packed DWORD marks an empty entry.
   Use `runtime_sampler::bucket` and linear probing with wrap at 4,096 buckets. Every present key must be reachable
   in at most 16 probes with no intervening empty bucket. An identical key fills the existing class field.
3. Register words when the device sees or derives them, including sampler descriptor writes, copies and static
   sampler conversion. Publish only slots whose PC sampler represents those exact console words for the indicated
   class, including the border colour state. Use a 2,048-entry shader-visible heap that keeps the title's
   directly indexed slots. Reserve free slots
   for lookup entries, plus slot 2046 for a regular fallback and 2047 for a comparison fallback. If heap capacity,
   the probe limit, unsupported sampler state or ambiguous border table context prevents exact registration, count
   and report the reason. Keep the translator option disabled for heaps whose contract cannot be met.
4. Bind an initialized DWORD counter in UAV state. A missing key, missing class or invalid slot encoding uses the
   corresponding fallback and adds one miss for each active lane-model invocation or nonempty wave-model wave
   at the sample site. Read and report the counter after an existing fence. A miss means an unsupported sample
   occurred and its output is diagnostic. Use separate counters or a synchronized reset if submissions can overlap.
5. Update on descriptor publication, with table contents and sampler slots ready before any consuming command
   executes. Retain table storage, heap slots and counter storage through every consuming fence point. An immutable
   snapshot may use a DATA_STATIC root SRV. Reuse snapshots whose entries keep the same meanings, and defer
   recycling an entry or descriptor slot until all its commands retire. Bound the pool of live generations.
   Capacity and miss accounting belong in
   the device lifecycle logs. Sampler contents are never scanned during draw or dispatch recording.

## Incremental recounts and the DXIL content cache

XSC6 stage entries key the translator version, native inputs, options and compiler recipe. The `.xsc6` extension
separates the formats with translator version 61 unchanged. The header records the full stage key and a checksum
of the serialized result, including reflection. A load must consume exactly that result. On a stage miss the translator
decodes, lowers and emits HLSL, including fresh reflection. DXC receives that HLSL with a blank first line in
place of the diagnostic banner. Exported HLSL retains the banner and compiler diagnostics retain their line numbers.
The content cache hashes the exact compiler input, its encoding, every ordered DXC argument, and the loaded
DXC binary with its validator mode. For DXC 1.9, the compiler includes its validator. Both disk caches are
bypassed when the mode cannot be established before lookup. Each atomic `.xcd` file holds signed DXIL and a
checksum. Both readers validate the fixed header before allocating, with payload limits of 16 MiB for content
and 17 MiB for stages. Invalid entries are rebuilt. Failed compiles run again when the stage cache misses.

The default content directory is `dxil-content` beside the stage cache. Set `XL_DXIL_CACHE` to one absolute
directory to share across branches and journal replays. `XL_DXIL_CACHE=0` disables this cache. An existing XSC6
hit bypasses DXC and the content cache, so seed the shared content directory once with a fresh stage cache.

`xshader pipelines` is CPU-only, including its DXIL compilation. Run it outside `gpurun`, at Idle priority, with
`--jobs 8` or fewer. `--list` and `--programs` produce deterministic verdicts. If a native blob has multiple
pipeline variants, its program verdict comes from the first pipeline in sorted order. For compute blobs,
`--programs` also includes the model, sites, group-barrier loops and model note from the first successful
variant in that order. The export replaces field and line separators in DXC model notes with spaces.
XSC6 stores the original reflection fields so a stage hit preserves the report.
Use `--fingerprints` for the actual forms by pipeline and stage blob, including stage, execution model
(`0` lane, `1` wave, `2` paired, `3` hybrid) and DXIL hash.

```powershell
python -I tools\recount_incremental.py --dump $dump --tree $newTree `
    --previous-cache $oldStageCache --previous-list $oldTsv --out $out --jobs 8
```

The helper writes a fresh versioned stage cache and `recount.tsv`, `recount-programs.tsv`, `recount-fingerprints.tsv`,
`diff.tsv`, and `recount.log` under `$out`. It uses `XL_DXIL_CACHE` or the previous stage cache's sibling by default.
Keep each verdict list with its `-programs.tsv` and `-fingerprints.tsv` companions to compare program verdicts and
stage forms on the next version. The helper also accepts older lists and reports which companion comparisons it can run.
Use the same translator switches on both sides of a recount.

On the RTX 5080 PC, the 28,139-call CPU recount took 3,719.7 s for the empty cache seed and 56.0 s with a temporary
version bump and a fresh stage directory. The warmed run reused 18,902 compiler results and retried 23 refusals.
Same-version cold and warm runs matched all 22,139 XSC5 files byte for byte. The version bump preserved all
27,888 pipeline verdicts, 21,509 program verdicts, and 46,959 stage fingerprints.

### Across translator versions (fastloop, 2026-12-03)

What a version bump invalidates, and why that is the exact minimum:
- **Stage entries: all of them, by design.** The translator's code is not in any key; `kTranslatorVersion` is its only
  identity there. `xshader_test --cache-test` proves it with a control: a changed translation under the SAME version is
  served the stale stage entry. So a bump must re-translate every program (cheap: 26,409 translations summed 557 s at
  integ74, about 70 s on 8 threads).
- **DXIL: only what changed.** The content key is the exact HLSL text, its encoding, the ordered DXC arguments and the
  loaded DXC/validator identity; DXIL is a function of exactly that, the version is not in it. A re-translation that
  emits the same text is served the old DXIL; one that differs by a byte compiles anew.
- **Host pipelines: only what changed.** A pipeline's name (`src\d3d12_xs\xs_pcache.h`, `Name`) folds each stage's
  content key (so the exact DXIL), the derived root signature's bytes and its static-sampler creation order, and every
  state field; the translator version is in the cache file's header for the log only. Same DXIL + same description =
  the same cached blob; anything else is another name.

So the cost of a bump is the re-translation plus, for each changed HLSL text, one DXC compile and one host compile, but
only if both downstream caches are kept: `XL_DXIL_CACHE` must name the shared content folder (the default
`dxil-content` beside a NEW stage folder starts empty: integ74's warm-up made 21,719 DXC calls for 962 hits, 29,603 s
of compiler time), and the warm-up must run in a stage folder that holds the previous pcache and journal (or a copy).

Switches for proving and measuring it (no effect when unset):
- `XS_TRANSLATOR_SALT=<n>`: a stand-in version bump, folded where `kTranslatorVersion` is (`Options::test_version_salt`
  in tests). A warm-up with a new salt and an unchanged translator measures the cost of a bump.
- `XS_TEST_MUTATE=<program hash, 32 hex> | first`: that program's fresh translation gets one more thread per group in
  x (a stand-in for a translator change; `Options::test_mutate` in tests). Negative test: the mutated program must
  reach DXC and get new DXIL and a new pipeline name. The variable is folded into the stage key (it acts as its own
  salt) and a process that has it set writes no stage entry, so a mutant is never served to a run without it. Before
  this (fastloop audit F1) the mutant was written under the normal key and served later: the stage entries of `w73`
  salt 1 and of R4 salt 2 below were poisoned and are quarantined as `*.poisoned-F1`. The control "same salt, stale
  entry served" is now only the unkeyed hook `Options::test_hlsl_mutation` of `--cache-test`.
`xshader_test --cache-test` runs both on a synthetic program, plus "a run with the mutation, then one without, is not
served the mutant" (build.cmd, shader group).

Measured on the whole dump (`xshader pipelines xl-scratch\shader4\dump --jobs 8`, Idle priority, translator 73,
`XL_DXIL_CACHE` = the shared folder, scratch `xl-scratch\claude-fastloop`; cold recount for comparison: 3,719.7 s):

| run | stage folder | wall | DXC calls | content hits |
|---|---|---:|---:|---:|
| R1 translator 73 | fresh | 86.7 s | 18 | 18,957 |
| R2 `XS_TRANSLATOR_SALT=1` (a bump, translation unchanged) | fresh | 75.9 s | 18 | 19,009 |
| R3 salt 1 again | R2's | 5.7 s | 0 | 0 |
| R4 salt 2 + `XS_TEST_MUTATE=first` (one program changed) | fresh | 83.2 s | **19** | 18,967 |
| R5 control: salt 1 + the same mutation | R2's | 6.9 s | 0 | 0 |

R1, R2 and R3 match byte for byte (27,888 pipeline verdicts, 21,509 program rows, 47,242 stage fingerprints). The 18
DXC calls are refusals, repeated by design. R4 differs from R2 in exactly one fingerprint: the mutated program's DXIL
hash (`a76ee5e3859a335e.cs`: `0409b3a0...` -> `b599cba8...`), from exactly one more DXC call. So a changed translation is
never served the old DXIL. R5 (control) serves the stale stage entries unchanged: within one version nothing sees the
change.

### Incremental benches (`XS_RESULT_CACHE`, fastloop)

`XS_RESULT_CACHE=<folder outside the tree>` before `tests\bench.cmd` or `tests\negative.sh`: `xshader_gputest` and
`xshader_gfxtest` (`result_cache.h`) replay the recorded verdict of an identical earlier run instead of creating a
device. The key is everything the verdict is a function of: the bench executable's bytes (its comparison, patterns,
views, root arguments), every argument (a file argument, or each file of a comma-separated list, by its BYTES; so a
changed translation, a new DXC or a mutation is a new key), every `XS_*`/`XL_*` variable, the adapter (vendor, device,
subsystem, revision, UMD version) and the identity of the D3D12 runtime files. Only runs that end in a `PASS`/`FAIL`
verdict line are recorded (a crash, a device refusal, a usage error never are); stdout, stderr and the exit code are
replayed, so `negative.sh`'s greps see the same text. A replay says `result cache: verdict replayed` on stderr. The
console compiler, the translation and DXC still run every time (they make the DXIL the key needs). Unset: every
comparison runs on the GPU, as before; that is the full run (use it for merges into main and after a driver update the
key would catch anyway). Never put the folder in the tree.

## 1. Test bench: the console compiler runs on this PC (proven)

The SDK ships its shader compiler as PC programs. Both of these work here:

- `gdkx-ref\sdk\devpctools\xdxc.exe` (and the `dxc.exe` of the Scarlett tools, `...\xbox\bin\gen9\dxc.exe`):
  `xdxc -T cs_6_0 -E main x.hlsl -Fo x.cso` compiles HLSL to a console container **with the precompiled native
  program inside**, provided the shader carries its root signature (`[RootSignature(...)]` or
  `-rootsig-define`); without one the compiler says "Precompilation failed - Could not find root signature"
  and stores bitcode only.
- `dxc.exe -dumpbin <container> -Fc listing.txt` prints, for ANY console container (the title's too), every
  field of the native program's metadata by name and a full disassembly with encodings.

So we have (a) test programs whose source we know and (b) the vendor's own disassembly and field listing as
ground truth. Both were used for everything below. Their outputs are SDK- or game-derived and stay outside the
tree (`xl-scratch\shader`); only our own HLSL sources are in `tests\`.

`xdxc` additionally appends a part `ACCC` (compute) or `ACGS` (graphics): a second compilation by the SDK's
"ACO" cooker (`aco_xbox.dll`, a build of Mesa's ACO). The SDK header `aco_compute_pso.h` describes its
directory (magic `XPSF`, 16-byte header, 16-byte entries of type/offset/size; types: packet, pipeline metadata,
compute code, compute metadata). **The title's containers do not have these parts** (below), so this path is
not needed for the title; it matters only as a second compiler for test programs.

## 2. Container

A console shader is an ordinary DXBC container: `DXBC`, 16-byte digest, version, total size, part count, part
offsets; each part = fourcc, size, data.

Parts found in the title's samples (201 containers, all the same set, proven by `xshader dump`):
`SFI0` (feature flags), `ISG1`/`OSG1` (input/output signatures: semantic names and registers), `PSV0`
(pipeline validation data: stage, resource bindings with class/space/range), `HASH` (16-byte shader hash),
`DXIL`, `PRIV`. There is **no `RTS0`** (root signature stripped), **no `STAT`** (reflection), and the bitcode
inside `DXIL` is a 28-byte stub: what remains is the native program and its tables. A container we compile
ourselves has `RTS0`, `STAT` and full bitcode unless stripped.

The `HASH` part's 16 bytes are also the operands of the two `v_nop_xbox_data` instructions every program
starts with. The translator reports this label in its reflection.

Inside the `DXIL` part, after the 24-byte DXIL program header:

    +0x18  "XDAT", u32 count, u32 0x24, then count entries: u32 kind, u32 offset (part-relative), u32 size
      kind 0x07  a DXIL program (header + bitcode, or the stub)
      kind 0x0a  "xbop" compiler options
      kind 0x0d  the native programs, packed: "XBCH", u32 version 3, u64 packed size, u64 unpacked size, zlib stream
      kind 0x0c  the same blob stored unpacked (read from the old layer's notes; no sample of ours has it)
      kind 0x10  16 bytes: the shader hash again (own containers only);  kind 0x12: 16 bytes, meaning unknown

Unpacked native blob (our own inflate; Adler-32 checked):

    "FSSM", u32 version 0x101, u64 payload size, payload (all offsets below are payload-relative)
    payload +0x00  u64 6
            +0x08  u64 x6: record offsets of hardware stages LS HS ES GS VS PS; +0x48 mesh; +0x60 compute
                   (absent = 0xDEADBEEFDEADBEEF). GS and CS slots proven with samples; the rest read.
    record  +0x00  u64 code offset, +0x08 u64 code size (bytes; padded with s_code_end words)
            +0x14  u16 flags: bit 0 "uses the global table" (set in all 195 GS programs and their copy
                   shaders, clear in compute), bit 5 wave32 (proven: the one wave32 sample has it)
            +0x16  u16 number of user-data dwords
            +0x28  u64 root-layout table, +0x30 u64 used-resource table, +0x38 u32 x2 their counts
            +0x40  u8 hardware stage (LS0 HS1 ES2 GS3 VS4 PS5 CS6), +0x44 u32 float mode (0xC0 everywhere)
            +0x4c  u32 LDS bytes, +0x50 u32: bits 0-9 VGPR count, bits 20-27 SGPR count
            +0x60  u64 symbol table (20-byte entries; +18 u16 name length; names follow), +0x68 u32 count
            +0x70  u64 -> block {u64 absent, u64 descriptor-load list, u32 its bytes, u32 7}
            +0x14  bit 2 "calls the vertex fetch routine"; +0x17 u8: the scalar register pair with its address
            compute: +0x78 u32 COMPUTE_PGM_RSRC2, +0x7c u32 x3 thread-group size
            vertex:  +0x78 32 inputs of 5 bytes (usage, signature row, channel mask, first VGPR, last channel),
                     +0x118 u32 their count; +0x11c 32 outputs of 6 bytes (usage, signature row, `exp param`
                     number, ...), +0x1dc u32 their count
            pixel:   +0x78 32 inputs of 8 bytes (usage, signature row, channel mask, attribute number, default,
                     second row, slot, flags: bit 0 flat), +0x178 u32 their count; +0x188 u32 SPI_PS_INPUT_ADDR,
                     +0x18c u32 DB_SHADER_CONTROL; +0x19c u32 export-patch size in dwords; +0x1a0 eight patches,
                     one per render target: i32 code offset in dwords (-1: target not written), then the export
                     code in 10 variants of 10 dwords (the last one exports four 32-bit channels)
            geometry: +0x88 a whole second record, hardware stage VS: the "copy shader" (proven: 195 of 195)
    root-layout entry (20 bytes): u32 kind (0 root constant, 1 root descriptor 64-bit, 3 descriptor table
            range, 4 immediate sampler, 5 resource heap pointer, 6 sampler heap pointer), u32 range offset in
            its table (dwords), u32 user-data dwords taken, u32 base HLSL register, u8 first user-data dword,
            u8 root parameter index
    used-resource entry (20 bytes): u8 type (0 SRV, 2 CBV, 3 UAV), u8 root kind, u32 offset in table (dwords),
            u32 register, u32 element stride, u8 descriptor dwords (4 buffer, 8 texture), u8 user-data dword,
            u8 root parameter index
    descriptor-load entry (16 bytes): u32 code offset of a scalar load, u8 1, u8 class (0 SRV, 1 UAV, 2 CBV),
            u8 DXIL resource kind (2 Texture2D, 10 typed, 11 raw, 12 structured buffer, 13 cbuffer), u8 0,
            u32 register, u32 space

The input and output signatures are the ordinary `ISG1`/`OSG1` parts (32 bytes per element: stream, name,
semantic index, system value, component type, register, mask); the stage data refers to their registers.

Proof: `xshader dump` values against the named fields of the console compiler's dump for compute samples and
for a vertex and a pixel shader of ours (inputs, outputs, patch offset, hardware words)
(code size, counts, registers, thread sizes, all three tables) and by 36,497 instructions decoding to the same
text as the vendor's listing, which would fail on a wrong code offset. Not decoded yet (the reader says so in
a TODO line per program): the stage data of geometry, hull, domain and mesh programs and of copy shaders, the
hardware state words of the vertex stage, symbol tables with more than one entry.

**Important limit**: the descriptor-load list exists in all compute programs seen and in none of the 390
geometry-stage programs, and even in compute it does not name every load (one title program: 5 of 10). The
translator therefore identifies a resource by the load itself (which user-data dword the table pointer came in,
which byte offset) and takes the list only as the best source of the resource's kind; the used-resource table
gives type, stride and descriptor size for the rest (section 0, "Binding rule").

## 2a. Offline pipelines (no container): code + stage metadata + state packet

The title also creates pipelines from its own cache with `DeserializeComputePipelineStateX` /
`DeserializeGraphicsPipelineStateX` (`D3D12XBOX_DESERIALIZE_*` in `d3d12_xs.h`: `pPacket`, `pMetaData`, and per
stage `pGpuInstructions` + `pMetaData`). The device module dumps them as `<name>.packet` (named by the packet's
own hash), `<name>.<stage>.gpu` and `<name>.<stage>.meta`. They are the output of the SDK's **ACO cooker**
(`aco_xbox.dll`, a build of Mesa's ACO; `aco_compute_pso.h` describes its directory), not of the compiler that
made the containers. `xdxc` appends the same cook to every container we compile (part `ACCC`, an XPSF
directory: 0 packet, 1 pipeline metadata, 6 code, 7 stage metadata), which gave us the layouts below, each
field checked by changing one thing in an own HLSL program (thread-group size, wave size, LDS, resources):

    state packet, compute (28 bytes): [0] 0x4005CF0x  [1] 0x6C090102  [2] 0  [3] threads x | y << 16
                                      [4] threads z | bit 20: wave32  [5] COMPUTE_PGM_RSRC1  [6] COMPUTE_PGM_RSRC2
    stage metadata: u32 0x403, u32 size - 20, u32 code size in dwords, 3 x u32, then 32-byte records:
      0x41  a used resource: exactly the 20-byte entry of the container's used-resource table, then -1, 0
      0x42  a descriptor kind: u32 0, u8 1, u8 class, u8 DXIL kind, u8 0, u32 register, u32 space (no code offset)
      0x43  the 16-byte shader hash (the leading v_nop_xbox_data words), then the end
    pipeline metadata (20 bytes, compute): a 32-bit checksum, 3, zeros (not needed)

There is no root layout: each used-resource record says where its root argument arrives (user dword, root
parameter, kind), which is enough; root constants are declared as far as the code reads them. The entry ABI is
the containers' (user data in s4.., spilled user data through s[0:1], thread-group IDs after the user SGPRs,
thread IDs in v0..v2). The cooker's code differs in style: it merges neighbouring descriptor loads into one
`s_load_dwordx16`, rewrites structured-buffer descriptors into raw ones in place (stride cleared, size
multiplied by it, then byte offsets: the translation keeps the descriptor's identity, `descriptor_edit`), uses
`s_clause`, `s_lshl<n>_add_u32`, 64-bit shifts, `v_cmp_class_f16` as a bit test, `s_andn2_wrexec`, 64-bit LDS
accesses; all handled.

API: `xs::translate_offline(code, meta, packet, options)`. The stage cache includes all three inputs. The packet
supplies the thread-group size and entry registers. Section 2b describes how the graphics path was added.

Proof: every own compute program (9) is translated once from its container and once from its ACO cook; both
run bit-identical to the host-compiled HLSL in both models (bench.cmd, "[offline auto|wave]", 18 runs). In the
title's dump: 39 compute programs; 7 have code and metadata that are all zero, one has metadata zero from its
eighth record on (the blobs were not yet written when the device module dumped them: the device module should
look at when it reads them); the dump does not say which packet belongs to which program (5 distinct non-zero
compute packets, all 8x8x1 threads); with one of them each, 30 of the 32 real programs lower (`xshader batch`).

## 2b. Offline graphics pipelines (vertex and mesh pipelines from the title's shader cache)

The title creates almost all of its graphics pipelines with `DeserializeGraphicsPipelineStateX`: a state packet, a
pipeline metadata blob and per hardware stage code + stage metadata (the device module dumps them per pipeline; the
recorded start-up has 28,139 such calls, `xshader pipelines <dump> --list f.tsv` translates them as the device
module would). Reader: `xs_offline.cpp` (`read_offline_pipeline`, `read_offline_graphics`), API
`xs::translate_offline_graphics` (both stages of a pipeline in one call, because their linkage is decided together).

Ground truth: `xshader_cook` (`cook.cpp`), a console program of ours linked against the SDK's import library and run
against the SDK's PC driver (`gdkx-ref\sdk\devpctools`, null GPU, from a folder without our `d3d12_xs.dll`): it builds
a pipeline from our own console containers with a state given on the command line and writes what
`SerializeGraphicsPipelineStateX` returns. Each packet field was found by changing one thing and seeing which word
moves; the registers are the hardware's documented ones (Mesa's tables), checked one by one.
- **Packet**: word 0 `0x4005d8xx`, word 1 the kind: 4 = vertex pipeline (hardware VS + PS), 6 = mesh pipeline (the
  mesh shader runs as the hardware geometry stage, its pixel/fixed-function block 0x54 bytes later). The packet holds
  SPI_SHADER_PGM_RSRC1/2 of both stages (float mode, user SGPRs, spill), SPI_PS_INPUT_ENA/ADDR, the number of
  interpolants and SPI_PS_INPUT_CNTL per attribute (flat, default value, FP16_INTERP_MODE, USE_DEFAULT_ATTR1),
  DB_SHADER_CONTROL, colour/depth export formats, CB target mask and blend per target, VS output config and clip
  control (clip/cull distances), raster (fill, cull, winding, depth bias, clip, MSAA, line AA, conservative), depth /
  stencil state, alpha to coverage, sample mask. `GraphicsResult::state` gives all of it in D3D12 terms for the host
  pipeline; values without a D3D12 name are refused by name.
- **Stage blobs**: code (instructions, `s_code_end` padding, a 20-byte trailer of the driver) and stage metadata in
  the record format of 2a (used resources, descriptor kinds, the hash). The vertex stage's fetch routine is part of
  the blob (inlined at its `s_swappc`), which gives the input layout (`refl.vertex_inputs`: semantic, format, slot,
  offset, per-instance step).
- **Linkage**: the host stages are linked one member per parameter row as in section 4. A parameter that the pixel
  stage reads both interpolated and flat (`v_interp_mov_f32` of a non-flat attribute) or by 16-bit interpolation gets
  a *flat copy* in extra rows of both stages (the host cannot read one input two ways). Centroid and sample
  interpolation follow the barycentric registers used; clip and cull distances go last.
- **16-bit interpolation** (`v_interp_p1ll_f16` + `v_interp_p2_f16`, FP16_INTERP_MODE): the host reads the three
  vertices' 32-bit words of the flat copy with `GetAttributeAtVertex`, takes the low or high half (`high`, operand bit
  8), and computes P0 + I (P1 - P0) + J (P2 - P0) with the host's `SV_Barycentrics` of the same kind (perspective or
  not; at most two kinds, semantic index 0 and 1), then rounds to half by the rounding mode in force (section 6,
  "Rounding modes"). Shader model 6.1 for such pixel programs. Container programs with it are refused ("outside an
  offline pixel stage"; none in the title's container set).
- **Mesh pipelines**: the mesh shader's `s_sendmsg GS_ALLOC_REQ` (M0 = vertices | primitives << 12, as a number),
  position/parameter/primitive exports become `SetMeshOutputCounts` and the host mesh shader's outputs.

Bench: every `tests\gfx\*.hlsl` is drawn twice, as a container pair and as an offline pipeline cooked from the same
containers with the bench's state (plus `// cook key=value` lines); `tests\mesh\*.hlsl` only as offline mesh
pipelines; `// offline only` tests skip the pair. Test-only cook options that make material the SDK's compilers do not
produce for our programs (each says what it patches and refuses to run if it finds nothing to patch): `psround=keep`
(the pixel program's `s_setreg` of the rounding mode becomes `s_nop`), `pshigh=1` (16-bit interpolation of high
halves), `vsswap=a:b` (exchange the parameter numbers of two vertex exports), `patch=<stage>:<offset>:<old>:<new>,...`
(replace code words of a stage; each must hold the old word, else the cook fails: the material stays tied to the exact
code the SDK compiler made), `unname=1` (the descriptor-kind records of the stage metadata lose their code offsets,
as in the title's recorded pipelines, whose records name no load: the translator then takes each heap view's kind from
the code), `nostatic=1` (the used-resource records of static samplers are dropped, as in the title's recorded pipelines,
whose code builds the sampler words and whose records name none: the translation then takes every sampler by its words,
space 98). Mesh tests may carry `// cook` and `// target 6_6` lines too.

## 2c. Descriptor words read as data: the synthetic descriptor of the view

The console compilers implement view queries inline from the descriptor's words: the title's mesh programs compute a
1D texture's width as ((word2 & 0x3fff) << 2 | word1 >> 30) + 1, shifted right by BASE_LEVEL (word3 [15:12]), to
clamp an index; the SDK's compiler does the same for `GetDimensions` of 1D and 2D textures (levels from LAST_LEVEL,
word3 [19:16]; height from word2 [29:14]). The host has no console descriptors, so a word read as data is the word of
a SYNTHETIC descriptor that describes the host's view as if it were a resource of its own (`xl_descword`: width,
height and levels from the view's `GetDimensions`, base level 0, every word 0 for a null view). That is exact for
everything the code can compute about the VIEW (which is all HLSL lets a program observe), not for the resource
behind it.
- Soundness: every scalar register carries the mask of bits that are exact in the synthetic descriptor
  (`RegView::fmask`): image word1 [31:30], word2 [29:0], word3 [19:12]; constant shifts, `s_bfe_u32`, `s_and` / `s_or`
  with constants follow the bits; other arithmetic is exact only from exact operands. A register whose bits are not
  all exact is refused wherever it is used as data ("bits taken from a descriptor"). Instructions on descriptor words
  are lowered as usual in `descriptor_edit` (values for the host) while the views keep the descriptor's identity for
  the instructions that use the edited descriptor (the ACO cooker's raw views).
- Supported: shader-resource views of Texture1D and Texture2D (the bench's 1d, 1dv (levels 2..5 of a resource: the
  BASE_LEVEL shift), null1d and 2d views), from tables and from the descriptor heap. Other kinds are refused by name.
- **Buffer views** (translator 23; shader-resource and unordered-access views, not constant buffers or samplers): word 2
  NUM_RECORDS is exact as a whole: the number of elements of a typed view (`Buffer.GetDimensions`), the bytes of a raw
  view, the elements of a structured view (bytes / stride, the stride from the compiler's records). The SDK compiler's
  own `GetDimensions` reads word 2 so for all three (and the ACO cook multiplies a structured view's word 2 by its STRIDE,
  word 1 [29:16], to make it raw), which is how the console driver fills the descriptor. Word 1 [29:16] (STRIDE) is exact
  for views the records call structured. Words 0 and 3 have no exact bit; a word whose kind turns out not to have exact
  bits is refused where it is read as data, and is 0 where it only goes back into descriptor words (its edits are dead).
  **What the device module must do:** the raw view it writes for a structured view covers exactly the title's elements
  (FirstElement * stride .. (FirstElement + NumElements) * stride), and the title's StructureByteStride equals
  `Binding::stride` (the code's element size; the same assumption the translated `index * stride + offset` addressing
  makes); a typed view keeps the title's NumElements.
- A value computed from descriptor words moves with `s_mov_b32` as such (DescBits view and host value), and words of two
  descriptors may be combined where every bit read is exact (two buffer sizes added): tests/bufdims.
- The title's **null test** (`s_cmp_eq_i32 word1, 0; s_cselect_b32 width, 0, width`, and the `s_cmp_lg` forms): a
  comparison of the whole word 1 of an image descriptor with 0 is exact, because the synthetic word 1 is 0 exactly for
  a null view (it carries a non-zero format field otherwise), as the console's is. No SDK compiler makes such a test
  for our programs, so `tests\mesh
ulltest.hlsl` has the SDK's compiler make two uniform tests of root data while both
  descriptors are loaded, and the cook's test option `patch=` (2b) turns them into the title's two forms on word 1 of
  a 1D view and of a null view (three checked code words). 2 targets, 0 differ; mutations: word 1 of a null view not
  0 (18,066 values differ), the test made on word 0 (18,066).
- A write into a descriptor's word 0 keeps the descriptor's identity only as an edit in place (the register is also a
  source); the compiler reuses dead descriptor registers for values computed from other words (tests/mesh/heap).
- Proof: `tests\mesh\dims.hlsl` (offline mesh pipeline): 2 targets, 0 differ; mutations base level 1, width without
  the -1, height one bit higher fail (72,264 / 54,198 / 18,066 values). `XS_DESC=1` prints the exact-bit mask of every
  instruction on descriptor words.

## 3. Instruction set

Public documentation, cited in the code: Mesa `src/amd/compiler/aco_opcodes.py` (MIT) for mnemonics, formats
and GFX10 opcode numbers; Mesa `aco_assembler.cpp` and LLVM's AMDGPU backend (`SIInstrFormats.td`,
`AMDGPUAsmGFX10.rst`) for bit layouts and operand numbering. `gfx10_opcodes.inc` (1235 opcodes) is generated
by `tools\gen_opcodes.py` from a copy of Mesa's file kept outside the tree; the only console-specific opcode
found is `v_nop_xbox_data` (a `v_nop` in three-operand form with 64 data bits).

Proof of the decoder:
- `tools\refdiff.py` compares our listing with the console compiler's, per instruction (offset, encoding
  words, text with blanks collapsed): 6 compute + 195 geometry containers of the title (396 programs counting
  the copy shaders) + our 8 test programs = **36,927 instructions identical, 0 different, 0 unknown opcodes**.
  This covers SDWA, DPP16 and DPP8 forms, NSA image addressing, literals, all branch forms.
- Phase 3, the 826 programs of the current dump against `dxc -dumpbin` of each: **110,700 identical, 0
  different** (constant tables behind the code included: a second `s_endpgm` right after one opens a table
  that runs to the next `s_endpgm`, printed as data words; where a program's table has no such marker the
  vendor decodes it as instructions and so do we, down to its names for encodings without an instruction:
  `v_illegal`, `ENC_SOP1_invalid_<n>`, `invalid sel:<n>`). The phase 1/2 sets again: 2,217 + 34,280 identical,
  0 different. Our 20 own containers of this phase (every image sampling
  form, gathers, 3D and array images, quad swizzles, flat interpolation, depth export, `v_fmaak`): 1,057
  identical, 0 different. Fixed on the way: `s_setreg_imm32_b32` carries a literal (it shifted every following
  instruction), FLAT/GLOBAL operand forms and offsets, DS instructions with results that are not reads
  (`ds_swizzle`, `ds_bpermute`), MIMG suffix parsing (`_c_l` lost the compare), 6-bit `lgkmcnt`, compressed
  export text, hardware-register names, buffer format names (LLVM's GFX10 unified formats), the VOP2 forms with
  a constant K (`v_fmamk/v_fmaak/v_madmk/v_madak` always carry a literal).
- `xshader_test`: 45 fixed vectors, a round trip of all 1235 table opcodes through an independent encoder,
  operand numbering, SDWA/DPP words, zlib, refusal of malformed containers (2908 checks).
- Not proven: VOP3P beyond the 12 title instructions, SCRATCH, MTBUF beyond `tbuffer_load_format_x`.

## 4. Entry ABI

Compute (proven by translating and running our own programs; consistent with the six title programs):

- User data: the root signature's parameters arrive in scalar registers `s0..s(n-1)`, n = `user_sgpr` of
  COMPUTE_PGM_RSRC2. The root-layout table says which dword holds which parameter: a descriptor table is ONE
  dword, the 32-bit GPU address of its first descriptor (the code zeroes the high half itself); a root
  descriptor is two dwords (64-bit buffer address; the code builds a 4-dword buffer descriptor around it:
  address, high bits OR 0x00100000, size -1, a format word); a root constant is the value. Dwords the layout
  does not mention (s0..s3 in every sample) are unknown and the translator refuses programs that read them.
- **Spilled user data** (proven, `tests\spill.hlsl`): when the root arguments need more user dwords than there
  are user SGPRs, those from user dword 16 on are in memory and `s[0:1]` (40 bits: `s1[7:0]` high) points at
  the one for dword 16: dword u is at byte (u - 16) * 4. The title has 52 such programs (user_sgpr 4 or 16,
  layouts up to dword 47). A load from the table becomes what the dword would be in a register. Own program:
  a 24-dword root signature (8 + 6 root constants, five root descriptors) spills; translated, it runs
  bit-identical in both models, and every spilled constant and descriptor is distinguishable (root constants
  0x1000 + index, distinct buffers), so a wrong offset would show. Not handled: a pointer passed IN root
  constants and loaded through (`s_load ... s[8:9]` where s8/s9 are root-constant values; 8 title programs
  do that: raw GPU addresses, which DXIL cannot express).
- Then the enabled system values, in order: thread-group ID x, y, z (bits 7-9), thread-group size (bit 10).
- Vector registers `v0..v2`: thread ID inside the group (x, y, z as far as `tidig_comp_cnt` says).
- EXEC: all lanes of the wave that hold a thread. Waves are 64 lanes (32 with flag bit 5), threads in order.
- Descriptors in a table are 32 bytes apart (8 dwords); buffers use 4 dwords, textures 8. The code loads them
  with `s_load_dwordx4/x8 <dst>, <table pointer>, <byte offset>` and passes the registers to
  `buffer_*`/`image_*`/`s_buffer_load_*`.

Vertex stage, the form our own shaders compile to (proven by the rendered test):
- User data as in compute (count in the record). The program first calls the driver's *vertex fetch
  routine* (`s_swappc_b64` through the register pair the record names): it leaves every input of the input
  layout in vector registers, signature row r channel k in `v<first + k>` as the stage data lists. The
  translation reads the host shader's inputs there (declared with the title's semantic names, because the
  pipeline's input layout names them).
- `exp pos0` is SV_Position; `exp param<n>` carries the output-signature row the stage data gives for n.
- Not modelled: the entry vector registers (vertex id, instance id...): a program that reads one is refused.
  Exception, proven (`tests\gfx\vid.hlsl`, 8,959 pixels identical; an off-by-one vertex id fails with 28,471
  values): a vertex program without the fetch routine whose only input is `SV_VertexID` finds the vertex index
  in v0 (the title's `VS_Clear`). Instance id and other entry registers: not modelled.
- `exp param<n>` that the stage data does not list (3 title programs export param0 with only SV_Position in
  the signature: the hardware wants at least one parameter export) has no host output.

Pixel stage (proven by `tests\gfx\*.hlsl`, section 6):
- User data, then one scalar register with the pointer the interpolation instructions use (moved to M0).
- Vector registers at entry follow the enable bits of SPI_PS_INPUT_ADDR in order (read from Mesa, which
  documents this register for the same hardware family): an I,J pair per enabled interpolation mode
  (perspective sample, centre, centroid; pull model = 3 registers; linear sample, centre, centroid), then
  one register each for line stipple, position x, y, z, w, front face, ancillary, sample coverage, fixed-point
  position.
- An input is `v_interp_p1_f32 dst, I, attr<n>.<c>` followed by `v_interp_p2_f32 dst, J, attr<n>.<c>`; the
  stage data maps attribute n to a signature row. The translation turns the pair into a read of that row's
  channel with the interpolation modifier of the I,J pair used, and refuses anything that reads `dst` between
  the halves.
- Colour is exported by code the driver patches per render-target format; we put in the variant for 32-bit
  channels (`exp mrt<n>, r, g, b, a`), which names the registers holding the colour, and let the host convert.
- Position x, y, z, w and front face are the registers after the barycentrics (SPI_PS_INPUT_ADDR bits 8-12):
  written at entry for every lane, helpers included, from `SV_Position` and `SV_IsFrontFace`. Position x/y is
  the pixel centre on both sides (proven: the console code uses the register as `SV_Position` with no 0.5
  added, and the pictures agree). Front face: the console compiler tests the register as an integer (`v_cmp_ne_u32
  0`); the translation gives 1.0f (0x3f800000) for front and 0 for back, which is right for that test and for a
  float `> 0` test (the bit pattern the hardware writes is assumed, not read).
- `v_interp_mov_f32 dst, p0, attr<n>.<c>` is a flat input (the provoking vertex's value; host
  `nointerpolation`). `p10`/`p20` (parameter differences) are refused.
- Exports: `mrt0..7` colour, `mrtz` depth (first channel; others refused), `null`; the `vm` bit marks the
  export whose EXEC is the valid mask (kill, section 0). The title's 505 programs: persp-centre interpolation
  and, in 68 of them, position x/y; one flat input; one render target; no discard, no depth export.
- Image sampling (proven, `tex`): address registers in the machine's order, offset, bias, compare value,
  derivatives (x then y, one per coordinate), coordinates, lod or clamp; array slices as floats.
  `image_sample` (implicit LOD), `_l`, `_b`, `_lz`, `_d`, `_c_lz`, `_c`, `_cl` become `Sample`, `SampleLevel`,
  `SampleBias`, `SampleLevel(0)`, `SampleGrad`, `SampleCmpLevelZero`, `SampleCmp`, `Sample(.., clamp)`;
  `image_gather4_lz` with one dmask bit is `Gather<Red|Green|Blue|Alpha>` (the texel order of the result agrees:
  proven). Texel offsets, 16-bit addresses, d16 results and cube maps (the console code projects cube
  coordinates itself with `v_cube*`) are refused by name.
- Derivatives: the console compiler forms ddx/ddy with `ds_swizzle_b32` in quad mode (offset bit 15: lane i of
  a quad reads lane sel[i]): coarse ddx = lane 1 - lane 0, fine ddy = [2,3,2,3] - [0,1,0,1]. Quad lanes on the
  console are 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right, as the host's quad lane numbering
  (proven by `deriv`, and the negative control with a wrong lane index fails).

Stage linkage on the host: outputs of the vertex stage and inputs of the pixel stage are declared one member
per signature REGISTER, in register order, as `float4 r<n> : XL<n>` (the position row as `SV_Position`). Both
stages of a pipeline are translations, so the names only have to agree with each other, and one member per
register gives both the registers the title's own signatures have, whatever the title packed into them.

Geometry stage (observed, not yet used): the GS program reads its input vertices from LDS (`ds_read`),
writes its output vertices to LDS and emits with `s_sendmsg`; the embedded copy shader (hardware VS) reads
them back and does the `exp pos`/`exp param`. `s3` carries packed wave information (the code extracts bit
fields at 8 and 16 and builds EXEC with `s_bfm_b64`), `s8`/`s9` a 40-bit pointer to a "global table" read at
+0xb8. Vertex, pixel, hull, domain and mesh entry conventions: no samples in this folder yet.

## 5. Translator design

    container -> decode (gfx10) -> IR (ir.h; lower.cpp) -> HLSL text (emit_hlsl.cpp) -> DXC in-process -> DXIL -> cache

### 5.1 Lanes and waves: two models, and when each is used

The native program is written for a whole wave: vector registers hold one value per lane, scalar registers
one per wave, EXEC and compare results are bit masks over the lanes, branches test whole masks. A host shader
is written for one thread. The RTX 5080 reports 32-lane waves (`xshader_gputest` prints "wave lanes 32..32");
the title's programs are compiled for 64 (one sample for 32).

**Lane model** (one host thread = one native lane; fast). A vector register becomes a 32-bit value, a lane
mask the lane's bit as a boolean, a masked instruction `if (exec) ...`, and "no lane left" tests the lane's own
bit. It is exact because a wave with a single lane is a legal wave: the compiler's code must give every lane
its result whatever lanes share its wave, so a program WITHOUT cross-lane data flow gives the same results
when every lane runs alone. The host's wave size plays no role. `v_readfirstlane` is the identity here (the
first lane of a one-lane wave is that lane).

**Wave model** (one host thread = one native wave; exact, slower). Scalar registers and masks are the
machine's dwords (EXEC and VCC are two dwords each for 64 lanes), every vector register is an array over the
lanes, and the statements of a vector instruction run in a loop over the lanes. Cross-lane instructions
(DPP in all its forms, `v_permlane(x)16`, `v_readlane`, `v_mbcnt` on a real mask), mask arithmetic
(`s_bcnt1`, constants moved into EXEC, `s_bfm`), wave-wide branches and "whole-wave sections"
(`s_or_saveexec -1`) are then literally what the machine does; nothing has to be recognised. The host shader is
`numthreads(ceil(threads / wave size), 1, 1)`; lanes hold the group's threads in order (assumed from the
public drivers, and the title's own code relies on it: it takes `thread >> 6` as the wave number and lane 63
as the wave's last thread).

**The rule (implemented in `translate.cpp`).** A program runs in the lane model if and only if all of:
1. it has no cross-lane instruction and never reads a lane mask as a number (lowering refuses these with
   "needs the wave model"; `v_readfirstlane` and mask logic do not count),
2. it does not use LDS, OR its thread group is larger than one native wave (then the native program has
   its own `s_barrier`s, which become `GroupMemoryBarrierWithGroupSync` at the same places), OR the group fits
   one wave and the order of its LDS accesses can be restored (5.3).
Otherwise it runs in the wave model. The translator tries the lane model first and falls back; `--model`
forces one for tests. Since translator 57 a compute program the lane model refuses runs in the paired or the hybrid
form of the wave model where they apply (11.11-11.13), and only otherwise in the wave model itself.

**What the wave model costs.** The same instructions are executed, but by threads/64 host threads instead
of `threads`: a group's lanes run one after the other. Wall time per group is up to 64x (32x) that of a
parallel execution, and each lane loop tests all lanes of the wave. This is acceptable only for small,
rarely dispatched utility programs, which is what needs it among our samples (title: `ray_tile_sort` 256
threads, `defrag` 128, `water_compaction` 16; two of them hand-written wave algorithms that cannot be mapped
to 32-lane host waves at all). No number is measured yet (step 5). If a hot program ever lands in the wave
model, the remedy is the hybrid sketched in phase 1 (per-lane threads, cross-lane values through group-shared
memory with one barrier per step; designed in section 11); the census counts the model per program so that this shows.

| sample | threads | wave | model chosen | why |
|---|---|---|---|---|
| water_codec_sum_rows | 32 | 64 | lane, 2 barriers restored | group fits one wave, LDS order restorable |
| water_codec_output_patches | 32 | 64 | lane, 1 barrier restored | same |
| weather_begin_update | 32 | 64 | lane, 1 barrier restored | same |
| water_compaction_vertex_moves | 16 | 32 | wave | EXEC read as a number, LDS inside loops |
| ray_tile_sort | 256 | 64 | wave | prefix sums over the wave (DPP, permlane, readlane) |
| defrag_compute_relocations | 128 | 64 | wave | readlane/mbcnt/bcnt inside a wave-level loop |

### 5.1b Constant lane masks in the lane model (translator 161)

**The gap.** The lane model is exact because a one-lane wave is legal, and it reads a constant moved into EXEC
with the lane's real number in its wave (`const_lane_bit`, compute and mesh). The two do not mix: the title's mesh
programs (NGG, every record of the a087f879 / 6b14be71 kind) start with `s_mov_b64 exec, 1`, let lane 0 alone turn v5
(group number times 128) into SV_GroupID.x (`v_lshrrev_b32 v5, 7, v5`; the second wave reads it from LDS), and take it
with `v_readfirstlane_b32 s18, v5` once EXEC is -1 again. Before 161 every host thread but lane 0's read its own v5:
the group number times 128 (wave 0) or the stale entry value (wave 1), so lanes 1..63 of every group after the first
worked on another meshlet (beyond the meshlet count: meshlet 0) while lanes 0 and 64 had the right one. Their
triangles joined vertices of different meshlets: the long stretched fans in the G-buffer (xl-scratch\claude-fans,
README.md "fans"). The tail did the same for the GS_ALLOC_REQ counts: under `s_mov_b64 exec, s[8:9]` (the saved 1)
the other lanes skipped the block (`s_cbranch_execz` on their own bit) with the readfirstlanes of s38/s39 in it.

**What 161 does** (`lower.cpp` lane0_pre / lane0_post, compute and mesh programs in the lane model):
- `State` knows EXEC when the code moved a constant into it (or a scalar pair that holds a copy of such an EXEC), and
  which scalar pairs hold such a copy. Any other EXEC write makes it unknown; a join keeps what both sides know.
- Every host thread keeps lane 0's value of a vector register in `v<1024 + r>` where it is computable: lane 0 is in
  the known EXEC and the instruction is `v_mov_b32`, `v_lshrrev/lshlrev_b32`, `v_add_nc_u32`, `v_and/or_b32` (no
  modifiers) or `ds_read_b32`, of constants and lane-0 copies (the mesh v5 is the same in every lane). A write that
  lane 0 does not make (known EXEC without bit 0) keeps the copy; anything else ends it. A conditional branch on a
  lane's own bit (EXEC or VCC unknown, or SCC from lane masks) ends all copies (the host threads of a wave may part).
- `v_readfirstlane` with EXEC a known constant whose first lane is lane 0 (or EXEC empty) reads the copy. A register
  that a known constant mask wrote in some lanes only and that has no copy: "needs the wave model" (refused in the
  lane model; before 161 it was read as the lane's own value). The mark ("partial") is set by a write under a known
  EXEC that is neither empty nor all lanes, and carried by every write whose vector source is marked (under EXEC -1
  or an EXEC that is not a known constant; `v_swap_b32` trades the marks, `v_movrel*` marks everything if anything
  is marked). A write without a marked source under EXEC -1 or an unknown EXEC clears it: that is the lane model's
  own case (each lane reads what it wrote itself). This keeps the census at 0 losses against translator 160.
- `s_cbranch_execz/execnz` on a known non-empty EXEC is decided at translation time: the wave's test, as the
  console makes it, so every host thread runs the scalar instructions of the block (its vector writes stay under EXEC).

Exact under the lane model's own assumption that a scalar register holds the wave's value: the copy is computed by the
same operations from the same constants and LDS words lane 0 uses (the LDS read is at the same program point, after
the program's barrier). Proofs: shader_test.cpp (CPU: the copy is read, the branch is static, a per-lane source is
refused) and the GPU fixture lane0_proof64_lane against gpu_proofs.hlsli lane0_proof (bench.cmd).

### 5.1a The quad model (pixel stage)

A pixel program cannot run in the wave model (the host decides which pixels a thread is), and the lane model is
wrong as soon as the program uses **whole quad mode**: `s_wqm_b64 exec, exec` turns on the helper lanes of every
quad that has a live pixel, the lanes of a quad then exchange values (derivatives), and a lane's own EXEC bit
no longer says whether a block runs for it. 461 of the title's pixel programs do this (every program that
samples with an implicit LOD).

The quad model is the lane model with the **pixel quad as the wave**. That is exact for the same reason the lane
model is: the hardware packs quads into waves arbitrarily, so the compiler's code must give every quad its
result whatever other quads share its wave; a wave that holds just one quad is a legal wave. Concretely:
- one host thread per lane; EXEC is the lane's bit; at entry it is `!IsHelperLane()` (the console starts with
  the covered pixels only; the host's helper invocations are exactly the console's helper lanes of a quad);
- every wave-wide test (`s_cbranch_execz/vccz`, SCC of mask operations, `s_wqm`) is "any lane of the quad": the
  lane's bit OR-ed with `QuadReadAcrossX/Y/Diagonal` of it; so all four threads of a quad take every branch the
  same way and stay together for the quad reads that follow;
- `ds_swizzle` in quad mode and DPP `quad_perm` read another lane of the quad (`QuadReadLaneAt`; the lane index
  comes from the pixel position); `v_readfirstlane` reads the first quad lane in EXEC; anything that crosses
  quads (row shifts, `v_readlane`, mask counts) is refused: the pixel stage has no wave model to fall back on;
- image sampling runs **unguarded**, in every lane of the quad, so that the host's implicit derivatives see the
  coordinates every lane holds, as the console's texture unit does whatever EXEC says (the console compiler
  relies on this: in `deriv` it narrows EXEC with `v_cmpx` and then samples); only the result is written
  under EXEC. The negative control that guards the sample fails.

What stays assumed: that NVIDIA keeps the four threads of a quad converged through our structured `if (next ...)`
blocks (they take the same branches, and the reconvergence points are the ends of the blocks); that a helper
lane's register values that the native code never computes (exact-mode code) are not read by a derivative
(the console compiler would have a bug otherwise).

### 5.2 IR and soundness

`ir.h`: blocks of simple statements over registers, temporaries and booleans (about 90 operations), each
with an optional guard and, in the wave model, a "runs per lane" flag. Machine instructions are expanded
during lowering (`v_lshl_add_u32` = shift + add; a compare in the wave model = clear the mask, then each
active lane sets its bit; SDWA = extract, operate, insert; DPP = fetch from the source lane with the
range/active/`bound_ctrl`/`fi` rules, then the plain operation), so the back end never looks at an encoding.
Not SSA yet (step 5): the back end declares one variable per register and DXC builds SSA.

Nothing is translated approximately. Every scalar register carries a *view* (data, lane mask, descriptor,
opaque pointer, unknown, conflict) through a forward data-flow that is iterated to a fixed point over loops;
SCC carries a "known" flag. A read the model does not explain refuses the program with the reason.

Translator 14 (shader5): a *uniform mask* is data whose every bit is one wave-uniform boolean (`s_cselect -1, 0` and the
constants 0 / -1 into scalar registers, logic of such registers). Its number is the same in every lane, so it reads
exactly as a number; its lane bit is kept in the mask variable too (`m<r> = s<r> != 0`), so it reads exactly as a lane
mask; at a join with a real lane mask it becomes that mask (the bit is in `m<r>` on both paths), and data on an
"EXEC empty" skip path gives way to it as it gave way to a lane mask before. VCC is tracked like a register pair: a
compare makes it a lane mask, a number written into it (loads into `s[104:107]`, moves and logic of numbers) makes it
data, and each reading is allowed only where VCC holds that kind of thing (a lane-mask reading of a number goes to the
wave model). In a 32-lane program `vcc_hi` is an ordinary register (a number, or a lane mask of its own). Before 14
loads into `s[104:107]` wrote VCC's number without changing its view, so a later lane-mask reading would have taken the
stale mask (not checked whether a title program translated by 13 did that; the two compute programs that write a
number into VCC with `s_bitreplicate` and read it as a mask run in the wave model, as under 13). SCC is
modelled exactly for the instructions lowered (carry, borrow, signed overflow, "first operand chosen",
result != 0).

### 5.3 Control flow, LDS, barriers

**Control flow.** Loops are emitted as loops: the block range of every backward branch becomes
`while (true) { ... break; }` (overlapping ranges are merged; backward branches are `continue`, with a
cascade for a branch to an outer header). Forward branches set `next`, the code offset of the next block to
run, and each block that can be skipped runs under `if (next <= offset)`. This is exact for any graph,
reducible or not, and needs no pattern matching; its cost (the host compiler has to thread the `next`
tests) is to be measured in step 5 and removed where it matters by emitting `if/else` directly.
Blocks that every thread passes exactly once (they post-dominate the entry and lie in no loop) are emitted
bare at the top level.

**LDS** is `groupshared uint xl_lds[]`; `ds_read/write(2)(st64)` are loads and stores (index clamped,
out-of-range stores dropped), the atomics are `Interlocked*` (signed min/max by a compare-exchange loop).

**Barriers the native program did without.** When the thread group fits one wave, the console compiler
deletes every barrier: all lanes finish instruction n before any starts n+1 (4 of the 6 title programs).
In the lane model that order is put back (`restore_lds_order`): walking the program in order, an LDS
access that conflicts with an earlier one since the last barrier (read after write or atomic, write after
anything, an atomic after a different one; equal commutative atomics may interleave) needs a
`GroupMemoryBarrierWithGroupSync` between the two, at a point every thread passes exactly once: right
before the later access if it stands in such a block, else at the end of the last such block before it,
provided the earlier access is not after that point. If no such point exists, or an LDS access is inside a
loop, the program goes to the wave model, where the order is exact by construction (one thread runs the
whole group). In the wave model native `s_barrier`s separate the waves of a larger group as on the console.

### 5.4 Emission target

HLSL text through DXC, behind `emit_hlsl`. Reasons unchanged from phase 1: translations are made ahead and
cached, DXC's optimiser removes the register round trips, and every translation is readable. Each carries
one comment per machine instruction (`// +0x<offset>  <instruction>`), which is what `structcheck.py`
verifies and what a person reads next to the vendor's listing. `-Gis` keeps IEEE semantics. Known costs:
`mad()` is not guaranteed fused; no goto. A direct DXIL writer remains the option if the ahead-of-time pass
proves too slow (it is not: 1.3 s of compiler time for 16 programs, in parallel).

**Performance goals for generated code** (unchanged; no measurement yet, step 5): within 1.5x of the native
program's GPU time in the lane model; exec guards removed where EXEC is known true; no barrier beyond those
the order needs.

## 6. What is proven, and how

`tests\bench.cmd <folder>`: each `tests\*.hlsl` is compiled by the console compiler, translated, compiled by
DXC in-process, and run on the RTX 5080 against the same HLSL compiled for the host (`-DXL_HOST` where a test
spells out wave results as loops), with the derived root signature and the title's root arguments. Every
test runs in the model the translator picks and again forced into the wave model. 16 runs, 4096 elements per
output buffer, **all bit-identical**; a deliberately wrong pairing fails.

| test | what it exercises | model picked |
|---|---|---|
| add, branch, branch2 | arithmetic, data-dependent branches, exec-mask idioms, constants by table and by root descriptor, 1D/2D thread IDs | lane |
| loops | a loop with a per-thread trip count, a bounded loop with early exit | lane |
| lds_sum | group-shared memory, 32 threads = one native wave: no native barrier, 3 restored | lane |
| lds_hist | group-shared memory, 128 threads = two native waves: native barriers | lane |
| wave_ops | WavePrefixSum, WaveActiveSum/Max/CountBits, WavePrefixCountBits, WaveReadLaneAt, lane index, also under a branch: DPP16, DPP8, permlanex16, readlane, mbcnt, bcnt1, whole-wave sections, constants in EXEC | wave |
| wave32 | a 32-lane program with wave intrinsics, a branch and LDS | wave |

`tests\gfx\tri.hlsl` (run by the same bench with `xshader_gfxtest`): a vertex shader (constant buffer
through a root descriptor, three inputs, position and two parameter exports) and a pixel shader (two
interpolated inputs, a checker pattern, one colour target) are compiled by the console compiler, translated,
and drawn (two triangles, 256x256, R32G32B32A32_FLOAT) next to the host-compiled pair with the derived root
signature: 79,156 non-zero channel values, **0 differ bit for bit**; against a deliberately changed
reference 29,547 differ. `structcheck` passes for the vertex shader; for the pixel shader it reports exactly
the three instructions of the export patch, which the translation replaces on purpose.

**Phase 3 graphics proofs** (`tests\gfx\*.hlsl`; each a vertex+pixel pair compiled once by the console
compiler and once for the host; `xshader_gfxtest` draws three triangles of both windings into 256x256 targets
with the bench's resources; every channel of every target and the depth buffer compared bit for bit):

| test | what it proves | compared | result |
|---|---|---|---|
| tri | constant buffer through a root descriptor, interpolation, one target | 1 target, 21,005 pixels | 0 differ |
| tex | 2D texture with 7 mip levels sampled with implicit LOD (quad model), `SampleLevel`, `SampleBias`, `SampleGrad`, `SampleCmpLevelZero` on R32, `GatherGreen`, 2D array, 3D; samplers from a table, from `SamplerDescriptorHeap[root constant]`, and a static sampler | 4 targets x 21,005 pixels | 0 differ |
| deriv | `ddx`, `ddy`, `ddx_fine`, `ddy_fine`, `ddx_coarse`, `ddy_coarse`, `fwidth` of interpolated and computed values; implicit-LOD sampling of computed coordinates, also under a branch that differs between quads | 2 targets x 21,005 | 0 differ |
| discard | `discard` by an interpolated value, then by a sampled value after implicit-LOD sampling (live mask, `s_wqm` of it, valid-mask export) | 9,559 pixels written, 55,977 discarded (incl. outside) | 0 differ |
| mrt | three targets (float, float, uint), `SV_Depth`, `SV_Position` xyzw, `SV_IsFrontFace` (front and back triangles), a `nointerpolation uint` | 3 targets + depth | 0 differ |
| cbidx | vertex program reading constant buffers indexed by a vertex value (root CBV and table CBV), `buffer_load_dword idxen` | 1 target | 0 differ |
| vid | vertex program from `SV_VertexID` alone (v0), no fetch routine | 1 target, 8,959 pixels | 0 differ |

Exact, not within an ulp: both pictures come from the same GPU, and the translation computes the same values
(texture filtering, LOD selection and derivatives are done by the host's hardware on identical coordinates).
Negative controls (`tests\negative.sh`, a deliberately changed translation, same comparison): quad lane index
0 for every lane: 12,695 values differ; sampling under the EXEC guard: 2,496 differ; valid mask ignored (no
discard): 47,068 differ; front-face pattern swapped: 21,005 differ; constant-buffer elements 8 bytes apart:
fails. One mutation does NOT fail: starting EXEC with the helper lanes in it (`exec = true`); no test of ours
can see the difference (helper lanes' writes are discarded either way), so `IsHelperLane` stays the defined
choice, not a measured one.

Offline pipelines: all nine compute tests again through their ACO cook (section 2a): 18 runs, 0 differ.

**Phase 4 proofs** (shader4 branch; each with mutations in `tests\negative.sh` that must fail and do):

| test | what it proves | result | mutations (values that differ) |
|---|---|---|---|
| omod | output modifiers mul:2, mul:4, div:2 and `clamp div:2` (VOP3 omod, applied before the clamp) | 2 x 4,096 values, 0 differ, both models, both code sources | each modifier dropped 4,096 / 4,096 / 2,095; clamp before omod 1,090 |
| gfx/interp16 | 16-bit interpolation `v_interp_p1ll_f16`/`p2_f16` of half inputs (perspective and noperspective, w differing between vertices) with the SDK compiler's f16 rounding "toward zero" (`s_setreg` MODE 2..3 = 3); offline pipeline only | 2 targets x 21,005 pixels, 0 differ | nearest even instead 42,047 + 41,998; vertices 1 and 2 exchanged 82,106 + 83,997; perspective barycentrics for the noperspective input 41,952 |
| gfx/interp16n | the same program with the rounding left at nearest even (the cook option `psround=keep` turns the `s_setreg` into `s_nop`), as the title's programs interpolate | 0 differ | toward zero instead 42,047 + 41,998 |
| gfx/interp16h | the high halves of packed f16 parameters (below) | 0 differ | the low half read instead 84,012 + 84,015 |
| bfm | `s_bfm_b32` of register operands (uniform counts and offsets, 40 of them; the ACO cook unrolls the loop) as numbers in the lane model; `s_bfm_b64` of constants (wave_ops: `s_bfm_b64 exec, 32, 32`) | 2 x 4,096 values, 0 differ, both models, both code sources | offset ignored 4,096; count one larger 2,381 |
| mesh/nulltest | the title's null test of a descriptor (`s_cmp_eq_i32 word1, 0` + `s_cselect` with the operands exchanged, `s_cmp_lg_u32 word1, 0`), patched into the SDK compiler's code by the cook (`patch=`) on a 1D and a null view | 2 targets x 18,066 pixels, 0 differ | word 1 of a null view not 0: 18,066; the test on word 0: 18,066 |
| heap | compute: a constant buffer (uniform and per-thread offsets), a raw buffer, a typed buffer and a RW raw buffer (stores, an atomic) from `ResourceDescriptorHeap[root constant]` | 2 x 4,096 values, 0 differ, both models (the ACO cook: refused by name, below) | constant buffer one element off: 4,032 |
| mesh/heap | 2D, 1D, 2D array and float textures from the heap in a mesh shader (loads, a 1D size from the descriptor words), a 2D load in the pixel stage | 2 targets x 18,066 pixels, 0 differ | the 2D texture taken at another heap index: 72,264 |
| gfx/heaptex | pixel stage: 2D and 2D-array views and samplers from the heaps (`ResourceDescriptorHeap`/`SamplerDescriptorHeap[root constant]`): implicit LOD, gradients, level 0, in branches; container pair and offline pipeline | 2 targets x 21,005 pixels, 0 differ, both code sources | the implicit-LOD sample with the other heap sampler: 84,020 |
| heapcopy | compute: a heap raw buffer whose descriptor the ACO cook copies (s_mov of word 0, words 1..3 edited in other registers) and whose own registers are then reloaded with a typed view while the copy is still read (the title's compute shape): the copy keeps the previous index in a variable of its own (`keep_heap_copies`) | 2 x 4,096 values, 0 differ, both models, both code sources | the copy read at the reloaded index 4,096 + 4,096 |
| mesh/heapreuse | a 2D texture and then a 2D array taken from the heap into the SAME registers (the array's index depends on a value loaded through the 2D view, so the compiler reuses its dead registers): heap resources keyed by register and the record's kind | 2 targets x 18,066 pixels, 0 differ | the array read through the 2D view's index 18,066 |
| mesh/heapreuse_u | the same with the records' code offsets stripped (cook `unname=1`), as in the title: the kind comes from the next image instruction on the registers (`heap_view_hint`) | 0 differ | the same mutation 18,066 |
| mesh/heapreload | a heap sampler loaded over the first four registers of a dead heap image (cook `patch=` moves the array to s[32:39] and the sampler to s[4:7]: the image's words 4..7 stay in s[8:11]): left-over words are not a copy | 0 differ | the sampler at the other heap index 54,198 + 18,066 |
| gfx/getlod | `image_get_lod` of a 2D texture with two samplers (clamped and unclamped levels, derivatives from tiny to huge), container pair and offline pipeline | 2 targets x 21,005 pixels, 0 differ, both forms | clamped computed unclamped 24,711 + 24,021; the two levels exchanged 49,401 + 44,926 |
| gfx/samplers_ns, gfx/tex_ns | offline programs whose metadata names no static sampler (cook `nostatic=1`, the title's case): every sampler the code builds from constants is declared by its words (space 98; one and four samplers) | 0 differ, both forms | two samplers exchanged 84,013; linear instead of point filtering in the words 51,735 |
| gfx/w32_* | 32-lane pixel programs (PS_W32_EN; the title has 447 such packets, none was proven before): 15 graphics tests (tex, deriv, discard, mrt, half, heaptex, samplers, formats, load, cbidx, getlod, a16, spill, interp16, vid) compiled with `-D__XBOX_ENABLE_WAVE32=1` (the SDK compiler's define), pair and offline; `w32_uselect`: uniform selects of lane masks (`s_cselect_b32` of masks, lowered as mask selects) | all 0 differ | deriv lane index 0; the mask select inverted 31,498 + 63,015 |
| gfx/a16 | sampling with 16-bit addresses (`a16`): coordinates and level packed two halves to a register (low first), the bias a half alone in its register (the vendor listing shows the layout; its register ranges for non-NSA forms are one short); implicit LOD, level, bias, level 0, 2D and 2D array, container pair and offline | 2 targets x 21,005 pixels, 0 differ, both forms | high halves read as low 83,709 + 67,236; the bias's half read as a float 47,027 |

**Phase 5 proofs** (shader5 branch, translator 14; mutations in `tests\negative.sh`, all fail):

| test | what it proves | result | mutations |
|---|---|---|---|
| gfx/umask, gfx/w32_umask | uniform lane masks: `s_cselect -1, 0` into scalar registers (the title's form; the SDK compiler makes `s_cselect exec, 0`, so the offline variant's cook patches the four selects, `patch=`), combined with compare masks by and/or/xor, logic of two uniform masks read as numbers, `v_cndmask` by them; the offline variant also routes two bit tests through `vcc_lo`/`vcc_hi` as numbers (VCC as data); wave64 and wave32, pair and offline, constants 5,8 / 0,3 / 7,4 / 1,12 | 2 targets x 21,005 pixels, 0 differ, all forms | uniform mask bit inverted (umask_bit, w32_umask_bit); VCC's number read as the mask (umask_vccnum, w32_umask_vccnum); the `v_cndmask` neg modifier dropped (umask_cndneg) |
| gfx/load1d16 | 16-bit (d16) loads of a 1D texture in the vertex and the pixel program, levels 0..2 (the title's vertex programs: `image_load dim:1D d16`); the bench's RGBA8 values: f32 then f16 rounding equals the direct rounding for all 256 values (checked offline) | 2 targets x 21,005 pixels, 0 differ, pair and offline | rounded toward zero (load1d16_rtz); the high half not shifted (load1d16_halves) |
| typedbits | compute: a typed buffer of floats (RGBA8_UNORM view) loaded twice: tested as bits first (integer sign test, equality with a pattern; the title's form) and used as floats after a branch, and used as floats directly. Bit tests are no evidence of the channel type (`bit_use`), so the view is declared float4 (13 refused: "both as floats and as integers"). This GPU returns the same values for a uint4 declaration on that view, so the comparison does not see the declaration itself | 4,096 values, 0 differ, both models, both code sources | the sign test always true (typedbits_sign) |

**Phase 6 proofs** (shader6 branch, translator 15; mutations in `tests\negative.sh`, all fail):

| test | what it proves | result | mutations |
|---|---|---|---|
| sdwa16 | f16 instructions with SDWA selects, as the ACO cook writes them when it builds vectors of halves in one register (the title's vertex and pixel programs: `v_add_f16 vN, 1.0, 0 dst_sel:WORD_0 dst_unused:UNUSED_PRESERVE src0_sel:WORD_0`, a half3 default of (1, 1, 1)): inline constants 1.0 / 0.5 / -2.0 into the low or the high word, the other word kept; high words of two registers added into a high word; a max into a low word with the other word zeroed (PAD); a product into a high word. An inline constant is its f16 value (the low word of the 32-bit float 1.0 would be 0). Byte selects, sign extension, the high word of a constant and the 16-bit integer forms are refused by name (no material) | 2 x 4,096 values, 0 differ, both models, both code sources (only the ACO form has the instructions) | high words read as low 3,750; the constant's 32-bit low word 4,096 + 4,095; the high-word result into the low word 4,096 + 3,837. PAD keeping the other word is not visible (the cook overwrites that word next) |
| heapbuf | one heap index read raw (`ByteAddressBuffer`, 16-bit words) or typed (`Buffer<uint>`), chosen per group by a flag, the view loaded into the same registers on both paths (the title's vertex programs read index buffers so). The offline form's records name no load: a 4-dword heap load is keyed by the next buffer instruction on its registers (`heap_buffer_hint`: typed when it converts by the descriptor's format), so each path is a resource of its own; a wrong hint is refused at the use, it cannot make wrong code | 2 x 4,096 values, 0 differ, both models, both code sources | the typed path's element index changed 2,048 + 2,048 (views of the wrong type at an index are undefined on the host, so no mutation swaps the kinds) |
| mixedbuf | a typed buffer of integers (R32_UINT view) used both as integers (index arithmetic) and, through `asfloat`, as floats (compares, a product): declared uint (translator 16 refused it). Compiled for the console with `-Gis`: without it the console compiler assumes no NaN and inverts the float compares, which the bench's random bits (NaNs among them) show | 2 x 4,096 values, 0 differ, both models, both code sources | the loads converted to float values instead of keeping the bits 4,096 + 4,094 |
| fma16 | half fused multiply-adds: `v_fmac_f16` (new), `v_pk_fma_f16`, and in the ACO form `v_pk_fmac_f16` (new), on values where a 32-bit fma rounded once more to half is one ulp off (1.5 x (0.667 x 2^k) lies halfway between two halves, a tiny addend +-2^(k-24) decides). The translation computes the product exactly, the sum with TwoSum, rounds it to odd at 32 bits and then to half (`xl_fma16`); the reference computes the exact value in double and rounds it to odd itself | 2 x 4,096 values, 0 differ, both models, both code sources | a plain 32-bit fma (translators 17 and before) 1,020 + 1,020, also in the ACO form; the round-to-odd step left out 1,020 + 1,020 |

**Phase 7 proofs** (shader7 branch, translator 20; mutations in `tests\negative.sh`, all fail):

| test | what it proves | result | mutations |
|---|---|---|---|
| lanespill | compute: 100 wave-uniform values live across a uniform loop, so both the SDK compiler and the ACO cook spill scalar registers into lanes of vector registers (`v_writelane_b32` / `v_readlane_b32`, constant lanes, 4 registers x up to 64 lanes; VCC parked as data among them) | 2 x 4,096 values, 0 differ, both models, both code sources | a restore reading the next slot (lane off by one): 4,096 differ |
| gfx/lanespill, gfx/w32_lanespill | pixel stage: the same pressure, with per-pixel conditions (lane masks, wave64: register PAIRS moved by two consecutive lane moves) and a texture descriptor live across the loop; wave64 and wave32, pair and offline | 2 targets x 21,005 pixels, 0 differ, all forms | every restored lane mask taken as "every lane": 4,298 + 2,210 (both wave sizes) |
| gfx/heapsamp2 | two neighbouring samplers of the sampler heap loaded by ONE `s_load_dwordx8` (the title's form; the cook merges the SDK compiler's two 4-dword loads, `patch=`, and strips the records' code offsets, `unname=1`), used for implicit-LOD and level sampling; the pair runs the unmerged code | 2 targets x 21,005 pixels, 0 differ, pair and offline | the second sampler read at the first's index: 84,012 |
| gfx/vccsamp, gfx/vccsamp32 | an immediate sampler whose words the code builds in s[104:107], two of them in VCC (`s_mov_b64 vcc, lit` then `s_brev_b32 vcc_hi`; vccsamp32: `s_mov_b32 vcc_lo, lit`), the title's form, patched by the cook into samplers.hlsl's code (nostatic=1); translator 19 refused both ("a constant other than 0 or -1 used as a lane mask", "EXEC or VCC written with a number") | 2 targets x 21,005 pixels, 0 differ, pair and offline | VCC's word read as 0: 58,422 (both) |
| imgatomic | compute: image atomics on a 64 x 64 R32_UINT UAV texture (`xshader_gputest --tex2d`): umin, umax, add, and, or, xor, swap, compare-swap with the old value returned on texels of their own (deterministic), and umin (the title's form, no returned value), umax, add, or, xor on texels shared by many threads (one form per region); the ACO form also has `image_atomic_sub` | 4,096 values + 4,096 texels, 0 differ, both models, both code sources | the title's umin done as umax: 400 texels; compare and new value exchanged; sub done as add (ACO) |

**gshader1 proofs** (translator 23)

| test | what it proves | result | mutations |
|---|---|---|---|
| salu_scc | Carry and borrow chains, uniform SALU and structured-buffer accesses in an SDK-compiled compute shader | 4 bit-identical runs, container and ACO, auto and forced wave | See the fixed SCC fixtures below |
| cmp_overlap | 64-bit and 16-bit compares with wave ballots. The container has an overlapping signed 64-bit compare | 4 bit-identical runs, container and ACO, auto and forced wave | See the fixed compare fixture below |
| scc_proof_lane, scc_proof_wave | Fixed RDNA2 instructions keep a live, runtime-dependent SCC across a descriptor `s_mul_i32`, set SCC on pointer OR and clear it on descriptor AND. The fixture writes both outcomes of the uniform compare | 128 written values each, 0 differ | Clear SCC at the multiply, set the wrong SCC on OR or AND |
| cmp_proof_wave | Fixed RDNA2 instructions force both words of a 64-bit operand, an `op_sel` high half, an SDWA word, a class mask with a negated input, and EXEC to overlap their result | 64 written values, 0 differ | Read cleared source words or re-read EXEC after a previous lane changed it |

`shader_test.cpp` also checks the wave32 snapshot, an f16 high-half select with negation, refusal of a read after
an unknown SCC write, and refusal of `s_getpc_b64`. The fixed GPU fixtures use the same program translator as
the container and ACO paths and provide their own host references in `tests\gpu_proofs.hlsli`.
**Phase 8 proofs** (shader10 branch, translator 23; mutations in `tests\negative.sh`, all fail):

| test | what it proves | result | mutations (values that differ) |
|---|---|---|---|
| imgatomic64 | compute: 64-bit image atomics on a 32 x 64 R32G32_UINT UAV texture (`xshader_gputest --tex2d64`, `RWTexture2D<uint64_t>`): umin, umax, add, and, or, xor, swap and three compare-swaps (one succeeds, two fail, one of them only in the high dword) with the old value returned on texels of their own; the title's umax without a returned value and umin/add/and/or/xor on shared texels. The SDK compiler makes dmask 0x3 / 0xf with 32-bit coordinates; the ACO cook makes the title's a16 form (with and without glc) from packed `uint16_t2` coordinates (`uint16_t2(a, b) & uint16_t2(31, 63)`: no patch needed) | 4,096 values + 2,048 texels (4,096 dwords), 0 differ, both models, both code sources | value dwords exchanged 1,024 + 3,861; title umax done as umin (ACO) 640; old value's dwords exchanged 1,024; a16 y read from the low half (ACO) 23 + 39; compare and new value exchanged (ACO) 1,024 + 1,781 |
| imgatomic16 | compute: 32-bit umin/umax at 16-bit coordinates (a16, ACO form; one title pixel program has `image_atomic_umax ... a16`), with and without the old value | 4,096 values + 4,096 texels, 0 differ, both models, both code sources | x taken as the whole register 1,984 + 2,106 |
| bufdims | compute: buffer sizes from descriptors as data: a structured view of 80-byte elements (`--stride 0 80`: 204 elements; the translation's raw view the same bytes), a typed view, a written raw view and a written structured view: `GetDimensions` as numbers, as float, index clamps `min(i, n - 1)`, the last element's byte offset `n * 80 - 80` (the title's forms), a per-thread compare with the count, two sizes added; the ACO form also raw-ifies the structured views (word 2 times the STRIDE of word 1) and reads a raw size through `s_lshr` | 2 x 4,096 values, 0 differ, both models, both code sources | element count as bytes / 64: 4,096 + 4,096; typed count + 1: 4,096 + 4,096; raw size - 4 (ACO) 4,096 + 4,096 |

Scalar registers spilled into lanes (`spill_move`): each (vector register, constant lane) is a scalar register of its
own (State index 128 + slot, up to 256 slots), carrying the view of what was parked there; the moves are scalar moves.
In the lane model that is exact for the reason scalar registers are (one lane is a legal wave; `v_writelane` and
`v_readlane` ignore EXEC); in the wave model by construction. The vector register may hold ordinary values at other
times (the allocator reuses it): an ordinary read while slots were written since its last ordinary write is refused
(lane L would read the slot), an ordinary write ends its slots (a later `v_readlane` of them reads "different things",
refused where used). A wave64 lane mask or uniform mask moves as a mask only as a PAIR of consecutive lane moves of
registers r, r + 1 to lanes L, L + 1 (the compiler's form); a half moved alone is no mask afterwards.

Two samplers in one heap load: see section 0. A program's first sampler use of such a load is found during a pass;
`heap_kind` then says "two samplers" for that load and the pass starts again from the entry (`Again`), since views of the
old reading are in the entry states.

Found on the way (shader5): `v_cndmask_b32` in three-operand form with an `abs`/`neg` modifier lost the modifier (the
emitter applies modifiers only to float reads, the select is not one): translator 13 emitted `m ? v6 : v6` for
`v_cndmask_b32 v0, -v6, v6, s[4:5]`. 14 applies them as sign-bit operations on the bits (`sign_mods`); gfx/umask showed
it (7,232 + 470 values differed in all four forms before the fix). Every title program translated by 13 with such an
instruction was wrong there; the cache key's version change retranslates them.

Found on the way (measured on the RTX 5080, driver 621.14): the host compiler does NOT contract `a * b + c` into a fused
multiply-add (353 of 4,096 results differ from a double-precision fma), while HLSL `mad()` IS executed fused (0 of 4,096
differ). The console compiler contracts, so a test's reference must spell `mad()` where the console code has `v_fma`;
the translation already emits `mad()` for every `v_fma*`/`v_mac`/`v_mad*`, which is therefore exact on this GPU. The
old tests/omod failure (353 values) was exactly this, not the translation.

Found on the way (shader6): `v_fma_f16` and `v_pk_fma_f16` were lowered as a 32-bit `mad()` rounded to half, which rounds
twice: in the tests/fma16 cases one f16 ulp off (1,020 of 4,096 values). Translator 18 rounds the 32-bit sum to odd
first (`xl_fma16`, exact: 24 >= 11 + 2 bits), in every rounding mode. `v_fma_mix*_f16` (32-bit operands) still rounds
twice (section 6, "Rounding modes": assumed rare).

The interp16 reference is written from the instruction set's definition, independently of the translation's
register mapping: the host shader declares the inputs `nointerpolation`, reads the three vertices with
`GetAttributeAtVertex` and its own `SV_Barycentrics`, computes P0 + I (P1 - P0) + J (P2 - P0) with `mad`, and rounds
with the host's own conversions (`f32tof16` truncates; `(half)` rounds to nearest even). Against the host's own
hardware interpolation of float inputs instead, 380 of 126,030 values differ by one f16 ulp (where a value lies on an
f16 boundary and the two f32 formulas differ in the last bit): the console's formula is the one above, so the proof
uses it.

High halves of packed parameters (`high`, operand bit 8; 306 of the title's 319 such pixel programs read them): the
SDK's compiler never packs two halves into one parameter word for our programs (tried: 31 half4 inputs, mesh
stages), so `gfx/interp16h` makes the material itself: its vertex shader computes the packed words (two exact
halves each) as uint outputs K0/K1 next to the half outputs P0/L0 that the pixel shader declares, and the cook
(test options `vsswap=0:2,1:3` and `pshigh=1`) exchanges the parameter numbers of those exports and sets the high
bit of all 16 interpolation instructions. The reference takes bits 16..31 of the three vertices' words. 2 targets x
21,005 pixels, perspective and noperspective, 0 differ; reading the low half instead: 84,012 + 84,015 differ. The
flat copies carry the packed words as floats through the host's linkage; the tests show denormal patterns pass
intact (every word of interp16 is one); NaN patterns (a high half that is an f16 NaN) are assumed to pass too.

**Rounding modes.** MODE bits 0..3 are followed through the program as part of the register views (entry: the
float mode; `s_round_mode`, `s_setreg` of MODE; a join of different modes is "unknown"). f16 results (conversions,
16-bit arithmetic, `v_fma_mix*_f16`, `v_interp_p2_f16`) round to nearest even or toward zero by it; f32 rounding
other than nearest even, f16 rounding towards plus or minus infinity, an f16 result under an unknown mode, and
`s_denorm_mode` changes are refused. The title switches to "toward zero" (`s_round_mode 0xc`) after its
interpolation, for `v_fma_mixlo/hi_f16` (2,699 of them in the 319 programs) and back. Exact for conversions of
exact values; for 16-bit arithmetic computed in f32 the result is the f32 value rounded once more (double rounding:
harmless to nearest even for +, -, *, but with "toward zero" a fused `v_fma_mix*_f16` may come out one f16 ulp
larger in magnitude when its exact value lies just below an f16 value and the f32 rounding reaches it; assumed rare,
not measured: no console GPU here).
`tests\bench.cmd`: **43 runs, all passed** (9 compute tests x 2 models x 2 code sources, 7 graphics pairs).

Title programs (inputs unknown, so no GPU comparison): all six translate in both the picked and the forced
wave model, the host compiler accepts all twelve results, and `tools\structcheck.py` finds every instruction
of the vendor's listing exactly once, in order, with every branch target starting a block (2,217
instructions; 5 alignment `s_nop`s behind unconditional branches are unreachable and absent).

Assumed, not proven:
- lanes hold a group's threads in order, and a group's waves are consecutive 64-thread ranges (see 5.1);
- `v_min/max_f32` NaN behaviour equals HLSL `min/max`; `v_rsq_f32`/`v_rcp_f32` are within the host's
  rounding; `mad()` is fused on the host as `v_fma_f32` is; `v_med3_f32` with NaN operands; float-to-int
  saturation at the limits; `v_perm_b32` (written from the public instruction-set reference, no test);
- lane order of simultaneous LDS writes and of `ds_*_rtn` results within one instruction (a race in the
  HLSL source, so no correct program depends on it);
- the channel type of typed resources (heuristic, section 0);
- typed-buffer and image accesses outside the resource (the host's defined behaviour is taken as is).

Assumed in phase 3 (besides 5.1a): float denormals: the title's float mode (0xC0) flushes f32 denormals,
the host shader keeps IEEE semantics (`-Gis`), so results with denormal inputs may differ; `v_log_f32`,
`v_exp_f32`, `v_sin/cos_f32` (the console takes revolutions: `sin(x * 2 pi)`), `v_rcp`, `v_rsq` within the
host's own approximations (not bit-exact; no title pixel program of the proofs uses them); `v_cvt_pkrtz` and
16-bit results with the high half zeroed; `ds_swizzle`/`ds_bpermute` read 0 from a lane outside EXEC (read
for `ds_bpermute`, assumed for `ds_swizzle`); NonUniformResourceIndex on every heap index (correct; its cost
is not measured).

Not handled (refused by name): geometry, hull, domain and mesh programs, copy shaders, vertex programs
without the fetch routine (other than from SV_VertexID alone); stencil, sample-mask and alpha exports; cube maps other than level / level 0 sampling (10.6, 10.8), texel offsets other than on 2D gathers (10.8), d16 and a16
images; structured buffers taken from the resource heap (their element size is in the view); several static
samplers in one program (which one the code builds is not decided: matching the hardware words against the
title's descriptions would decide it); pointers passed in root constants; raw global memory and the constant
tables in the code (`global_load` through `s_getpc_b64`, 17 compute programs); 16-bit buffer loads, buffer
atomics, typed buffer loads with a format; scratch memory; DPP wave shifts; carry chains in the wave model.

### f16 transcendentals: the one documented approximation (translator 56, f16 branch)

The user decided on 2026-12-01 (CONTRIBUTING.md, "The ONE documented exception") that `v_rcp_f16`, `v_sqrt_f16`,
`v_rsq_f16`, `v_log_f16` and `v_exp_f16` use the host's functions: the console's last-bit rounding of them is not
documented (the ISA says "0.51 ULP") and cannot be measured without a console. Everything else stays exact or refused.
- **Where**: `lower.cpp` `half_transcendental` (IR `F16Transc`), `emit_hlsl.cpp` `xl_f16_transcendental`. Counted:
  `Reflection::f16_host_transcendentals` (instructions per stage, cached), printed by `xshader translate` and as a
  total by `xshader pipelines`. `XL_F16_TRANSCENDENTAL_EXACT=1` refuses them again (in the stage cache key).
- **The core** (the only part that may differ from the console): for a finite input that is not a special case, the
  host's f32 function of the exact input (a half is exact in f32), rounded once to half, to nearest even. For rcp,
  sqrt and rsq that half is then corrected to the CORRECTLY ROUNDED one: the f32 result is within one half of it, and
  the exact value is compared with the midpoints next to the candidate in exact f32 arithmetic (`c x` vs 1, `x` vs `c c`,
  and `c c x` vs 1 split into two exact products; no exact result is a midpoint). For exp2, inputs <= -25 give +0
  (2^-25 is the tie with the smallest half, to even) and >= 16 infinity, decided exactly; log2 and exp2 between keep
  the host's last bit.
- **Exact around it** (proven bit for bit, not part of the exception): the ISA's special values (rcp(+-0) = +-inf,
  rcp(+-inf) = +-0, sqrt(+-0) = +-0, sqrt / rsq / log of a negative number = 0xfe00, rsq(+-0) = +-inf, rsq(+inf) = +0,
  log(+-0) = -inf, log(+inf) = +inf, exp(+-0) = 1, exp(-inf) = +0, exp(+inf) = +inf), denormal inputs and results
  (f16 denormals kept), a NaN input (the same NaN with the quiet bit set: IEEE 754-2008 6.2.3; the ISA has no example
  for it), neg / abs on the operand, SDWA word selects (src0 WORD_0 / WORD_1 / DWORD; result WORD_0 / WORD_1 with
  PRESERVE or PAD) and the half the result goes into (VOP1 and VOP3 keep the other half: mesa `aco_ir.cpp`).
- **Refused by name** (no material in the title's programs or from either console compiler): DPP, op_sel, the clamp
  bit (what it makes of a -0 result is not documented), the output modifier, SDWA byte selects / sign extension /
  dst_sel DWORD (the container compiler's form for a half it masks afterwards: its high word is not documented), f16
  denormal flush modes (FLOAT_MODE bits 6..7 not both set: the ISA does not say whether the mode applies), f16 rounding
  other than to nearest even, FP16_OVFL (RSRC1 bit 26 compute, 29 pixel, 31 vertex / geometry).

**Measured** (RTX 5080, driver 621.14, all 65,536 inputs, both halves, container and ACO cook, lane and wave model; xl-scratchaude-f16
un1gpu1.out): special values 0 differ; rcp, sqrt, rsq 0 ulp for every input; log2 and exp2 1 ulp for 2 inputs each, else 0. The f32-then-round core needs no midpoint correction on this driver (measured identical with and without); the host's native half functions (cand_native) are far worse (about half of sqrt/rsq/log/exp results 1 ulp off, specials wrong). The final helper: 14 of 14 f16test runs PASS (run1\gpu2.out). Cold recount over xl-scratch\shader4\dump (28,139 calls, 27,888 distinct): 21,360 -> 21,392 complete (+32 pipelines: rsq 15, rcp 12, exp 3, sqrt 2; 151 instructions), 0 lost; the remaining f16-transcendental pipelines stop next at immediate sampler words (123) and v_med3_f16 (22). WIP: full bench, negative suite (the f16 mutations did not compile under gpurun: MSYS_NO_PATHCONV) and full build.cmd still to run.

## 7. Verdicts on the title's programs (`xshader batch`, 2026-11-29)

The graphics module's dump `xl-scratch\containers`: 826 containers (one program each: 505 pixel, 227 vertex,
94 compute), plus the offline pipelines (39 compute, 8 pixel, 8 vertex; section 2a).

| verdict | before (phase 2) | after (phase 3) |
|---|---|---|
| translated and compiled | **160** (128 VS, 30 PS, 2 CS) | **789** (502 PS: 459 quad model, 43 lane model; 227 VS; 60 CS: 34 wave model, 26 lane model) |
| `s_wqm_b64` (whole quad mode) | 461 | 0 |
| vector load from a constant buffer | 96 | 0 |
| `image_sample_l` | 32 | 0 |
| s0/s1 read as data (spilled user data) | 35 | 0 (8 load through pointers in root constants: "s_load through s<n>, which holds data") |
| unknown opcode (decoder: `s_setreg` literal, code tables) | 17 | 0 |
| `s_brev_b32` | 7 | 0 |
| v2 read before written (pixel position) | 12 | 0 |
| parameter export the stage data does not list | 2 | 0 |
| `s_load` with a register offset | 1 | 0 (heap index) |
| `v_interp_mov_f32`, `v_log_f32` | 1 + 1 | 0 |
| global memory (`global_load/store`, constant tables through `s_getpc_b64`) | (behind other verdicts) | 17 |
| pointer in root constants (`s_load through s0/s2/s4/s8, which holds data`) | (behind s0/s1) | 8 |
| 16-bit buffer loads, buffer atomics, typed buffer load | | 3 + 3 + 1 |
| several static samplers in one program | | 2 |
| vertex program without the fetch routine | 1 | 0 (vertex id in v0) |
| structured buffer from the resource heap; carry chain in the wave model; 64-bit `v_cmpx` | | 1 + 1 + 1 |
| unreadable (offline pipelines, no container) | 119 | 32 (the offline graphics blobs, all zero bytes) |
| offline compute programs (code + metadata) | (unreadable) | 39: 30 lower with one of the dumped packets (pairing unknown), 7 all zero, 1 half zero, 1 entry register |

Per program: `xshader census <folder> --list out.tsv`. Translation speed: 826 programs in 1.4 s on 16 threads
(19 s of host-compiler time summed), 3.7 MB of DXIL; warm cache: one file read per program.

## 8. Next steps

1. The device module: host pipelines for translated pairs (SM 6.6 where `quad_model`/heaps say so, static
   samplers at space 99, heap flags), and the offline compute pipelines through `translate_offline` with the
   packet it has in hand (the dump cannot pair them); find out why the offline blobs were zero when dumped.
2. The rest of the compute programs: constant tables in the code and raw global memory (`s_getpc_b64` +
   `global_load`, 17), pointers in root constants (8: a host buffer that covers the title's GPU memory, or a
   rule from the device module), buffer atomics and 16-bit loads; several static samplers (match the words).
3. SSA over the IR; exec-guard removal; `if/else` emitted directly; then GPU time of translated against
   natively compiled HLSL (the quad model's quad reads for branches cost something: measure), and the
   geometry stage.

## 8a. Shader11 descriptor loads (2026-11-30)

Translator 30 recognizes the heap waterfall's consecutive low add, carry add, and
descriptor load in one basic block. The relative byte offset goes to the existing heap
index path. Neither address dword has a host scalar value, and the carry-out from `0 + SCC`
is zero. A native container must name a one-dword heap argument. For an offline cook,
the read-first-lane and EXEC compare identify the waterfall. If its base sits inside a
synthesized root-constant range, a preceding register-offset heap load must corroborate
the same entry dword with a zero high half. The recorded compute shaders use both forms
of the heap load with the same base.

`tests/heapaddr.hlsl` exercises two heap slots in the same wave32. The ACO cook naturally
emits the carry sequence. The container patch covers overlap of the index, the computed
address, and the load destination. The negative checks exchange the two slots and change
the high address calculation to `1 + SCC`. The cold recount compiled 21,069 of 28,139
calls, 16 more than translator 29, with zero losses. Another 254 calls reached a typed
buffer byte-offset refusal.

Translator 31 preserves descriptor-word identity through VCC pair moves in both models.
Scalar logic can write a synthetic descriptor field into VCC. A subsequent number read
still requires every bit it uses to be exact. Reading an opaque descriptor as a lane mask
is refused.

Three XORs that exchange a descriptor word and another scalar become a swap of views
and any exact values. The matcher stays in one basic block and can skip nops and scalar
spills that read neither register nor SCC. The final SCC is the nonzero test of the
original second operand when its numerical value is available. `tests/descmoves.hlsl`
patches both wave32 cooks to park a descriptor pair in VCC, mask the count, and swap the
opaque address word away and back before loading. The controls mutate the count, read
SCC halfway through the swap, or use the descriptor field as a lane mask. The cold
recount compiled 21,147 calls, 78 more than translator 30, with zero losses.

Translator 32 treats SCC as the scalar number 0 or 1 when `v_writelane_b32` saves it
in a scalar spill slot. The usual SCC validity check applies at the write. The slot
keeps the value even when another instruction updates SCC before `v_readlane_b32`
restores it. `tests/sccspill.hlsl` checks alternating values across thread groups
in both wave32 cooks. The controls replace the saved value with zero and attempt
to spill an SCC that depends on unavailable pointer bits. The cold census compiled
21,147 calls again. Of the 23 SCC spill calls, 21 reached `v_cubetc_f32` in the wave
model and two reached runtime sampler words.

## 8b. Shader12 immediate samplers and scalar pairs (2026-11-30)

The wave model already wrote both halves of a positive literal move to VCC. It now keeps
their constant facts for the existing static sampler binding. The title builds a sampler
in s104:s107 with this form. The wave32 fixture `sampler_vcc64` supplies the same encoding
in the container and offline paths, with point filtering as the mutation.

The lane model writes both scalar dwords for `s_mov_b64` of zero or negative one into an
ordinary SGPR pair. In wave32 each dword also has its own uniform mask value. Some recorded
loops clear a pair with zero and use the high dword as a counter. The old lane model left
its descriptor view or numerical value in place. `wave32_scalar_pair` starts with a live
high scalar and uses it in computing an output after the reset.

The opt-in runtime sampler fixtures load four words through a root CBV and select either
a regular or comparison sampler. The lookup table contains another key in the first
bucket of the second sampler. The comparison exercises full-key checking and probing.
Removing the second key exercises fallback and the miss counter. See section 0 for the
device contract.

## 9. Hand-off (shader10 branch, 2026-11-30, ninth session)

**Recounts** (`xl-scratch\shader10`; helpers `pipes.cmd <tag>` (the tool lowers itself to Idle priority for `batch` and
`pipelines` now; `XS_PRIORITY=normal` keeps it), `py\mini.py` (a dump folder of the pipelines of one verdict, hard links),
`py\atinst.py` (the instruction at each refusal, normalised and counted), `ctx.sh`, `onep.sh`, `cs1.sh`, `gfx1.sh`; the tool's
new `pipelines --programs out.tsv` writes one verdict per distinct stage blob):
- main (translator 22) with the host compiler: **21,506** of 28,139 (`list_main.tsv`), identical to shader9's final list.
- translator 23, lowering only (`--no-compile`, both trees' tools in the same mode, `list_nc22.tsv` / `list_nc23.tsv`):
  21,506 -> **21,653** (+147), **none lost** row by row. Gains by translator 22's verdict: descriptor bits 52, descriptor
  word 12, image atomics 28 (umax 23, add 4, or 1), "SCC read after an instruction whose condition result is not
  modelled" 55 (edits of buffer words now have exact values, so their SCC is modelled). The recount with the host
  compiler was stopped at a third to stay within the session; the next session should run `pipes.cmd t23` (21 min alone)
  and compare with `list_main.tsv` (`py\cmp.py`).
- Note: in `--no-compile` mode both tools translate 35 pipelines fewer than with the host compiler and 35 others more
  (same count); compare lists of the same mode only.

**Classes of this session:**
1. `image_atomic_umax with tfe/lwe/d16/a16` (540 gfx): the title's form is `image_atomic_umax v[d:d+1], v, s[..] dmask:0x3
   a16` (559 instructions in 390 pixel programs; one with glc; one 32-bit umax with a16). Translated (section 0, 64-bit image
   atomics; tests imgatomic64, imgatomic16). Where these pipelines stop now: `buffer_store_format_d16_xyzw` 496 (Codex's
   cshader1), 16-bit interpolation of packed parameters 12, 2 cs programs that also load the 64-bit view (`image_load
   dmask:0x3` of the same texture: refused by name; a `RWTexture2D<uint64_t>` load split into two dwords would do it).
2. Descriptor words as data (552 + 100 + 133 + 98): buffer views' NUM_RECORDS and STRIDE (section 2c; test bufdims), moves
   of edited words, two buffer sizes combined, and SCC of edits only where the result is exact (a soundness fix: before,
   an edit whose result had no exact bits could still leave SCC "modelled"). What the remaining ones are (`py\atinst.py`
   over the mini dump, programs):
   - `s_mov_b64 vcc, s[..]` (84 cs) and `s_and_b32 vcc_lo, word, 0x3fff` / `s_bfe_u32 vcc_hi, word3, ..` (40 ps + gs):
     descriptor words parked in VCC. In the lane model a number in VCC is data (translator 14), but `reg_data` takes only
     Data views, so the edit goes the mask path ("32-bit logic on half of a 64-lane mask") and loses its value; the texture
     size computations behind it are the tests/mesh/dims forms. Small change (accept Desc/DescBits in `reg_data` while
     `fields_mode`), needs material: a cook patch that moves one of dims.hlsl's edits into vcc_lo.
   - `s_xor_b32 a, a, b; s_xor_b32 b, a, b; s_xor_b32 a, a, b` (87 programs): the compiler swaps a descriptor word with
     another register by three xors. Exactly a swap of views and values (tried: recognising the triple in one block, no
     other instruction touching a or b; it moved 80 programs on to other refusals, none to translated, so it is not in this
     branch: no material). Material would be a cook patch of three xors around a descriptor reload.
   - `v_mov_b32 v, s<word>` (46 ps), `s_cmp_eq_i32 word, 0` on other words than image word 1 (18): need the field read.
   - texture sizes shifted by BASE_LEVEL through `s_lshr_b32 x, w, vcc_hi` (28 ps, 28 gs): exact once the VCC parking
     above keeps values.
3. cs `s_load through s<n>, which holds data` (428): 398 cs + 17 gs of them are ONE shape, a waterfall loop over a
   non-uniform heap index: `v_readfirstlane_b32 s19, v8; v_cmpx_eq_i32 exec, s19, v8; s_add_u32 s26, s10, s19;
   s_add_u32 s27, 0, scc; s_load_dwordx4 s[36:39], s[26:27], null` with s10 the resource heap's 32-bit base (a user dword
   whose high half is 0, as the code's `0 + carry` says). The sound rule: a 64-bit add of (heap or table pointer, high 0)
   and a uniform number, with the high half computed as 0 + carry, is the same address the existing register-offset
   path computes for `s_load ..., s[base:base+1], s19` (the hardware adds the offset to the 64-bit base), so the load is the
   heap descriptor at byte offset s19, which the lane model reads per lane (readfirstlane is the identity, the cmpx keeps
   the lane): `ResourceDescriptorHeap[NonUniformResourceIndex(v8 / 32)]`. Implementation: a Ptr view with a register
   offset (RegView: the offset register's value as a D statement) made by `s_add_u32 lo, Ptr, data` and kept by
   `s_add(c)_u32 hi, 0, scc`; `smem` takes it like base + soffset. Material: tests/heap.hlsl with
   `ResourceDescriptorHeap[NonUniformResourceIndex(i)]` (the ACO cook makes the loop). Not started (time).

**Proofs**: section 6, phase 8 (imgatomic64, imgatomic16, bufdims: each pair and ACO form, both models, 12 runs, 0
differ) and 9 new mutations in `tests\negative.sh`, all fail. `xshader_gputest` has `--tex2d64` (R32G32_UINT u1,
checks AtomicInt64OnTypedResourceSupported) and `--stride R S` (a structured t<R> of S-byte elements).
DXIL size: 20 graphics pipelines translated by both trees 636,552 -> 636,392 bytes (-0.025 %, py\size.py). GPU resets: none
caused by this session (gputest and bench runs only; the 153 at 17:23 fell between them, while gpuwait held the bench back).

## 9a. Hand-off (shader9 branch, 2026-11-30, eighth session)

**Recounts** (`xl-scratch\shader9\pipes.cmd`, Idle priority, 12 threads, a copy of the tool in `rc\`; verdicts in
`pipes_c_final.txt` / `list_c_final.tsv`; helpers as in shader8 plus `cubescan.sh` (every cube instruction of the dump),
`mini.py` (a dump folder of the pipelines a crashed recount had in flight), `crashhunt.sh`, `py\size.py` (DXIL of 40
pipelines, shader8 against shader9)):
- start: shader8 as left, **20,718** of 28,139 (`xl-scratch\shader8\list_c_s2f.tsv`).
- end: translator 22 (cube maps, whole-wave sections, the audit's fixes): **21,506** (+788). None lost against shader8
  (row by row), and none against the same tree without the audit's fixes (22,798 rows a crashed run had finished).
  Gains by shader8's verdict: whole-wave sections 720 of 1,482, cube instructions 68 of 163.
- Three recounts died with a stack overflow (0xC00000FD) at different pipelines, each of which translates alone: the new
  translations are the largest yet (a 25 KB pixel program: 670 KB of HLSL, 13.8 s in the host compiler, 293 KB of
  DXIL). The tool's workers now have 64 MiB stack reservations (`run_pool`); the final recount ran through. The device
  module must translate on such threads too (0).
- Where the two classes stop now (pipelines whose shader8 verdict was one of them): `EXEC or VCC written with a number`
  197 (wave64 programs that park SCC in `vcc_hi`: `s_mov_b32 vcc_hi, scc`, ps 06644950e5b374ff +0x42c8), immediate sampler
  words that hold different things on different paths 95 + 48 + 48 + 44 + 36 + 35 + 20 (the scalar form of 10.1, 10.5's
  last paragraph), `image_sample_d_cl` on a cube 43 (refused, 10.6), `vcc_lo` read as a number 25, `vcc_hi` as a mask 21.

**Proofs**: 10.6 (cube, w32_cube), 10.7 (wavequad, w32_wavequad, wavequad_t, w32_wavequad_t), the audit's undefskip
(+ `_m2`) and undefmerge runs with bit pattern 39; mutations listed there. `tests\bench.cmd`: **223 runs, all bit-identical** (211 + cube x2, w32_cube x2,
wavequad x2, w32_wavequad x2, wavequad_t, w32_wavequad_t, undefskip, undefskip_m2). `negative.sh`: **105 runs**, each
as it must be (`tex_helpers` and `cube_tie` pass, as documented). DXIL size: 40 graphics pipelines translated by both trees 772,900 -> 772,900
bytes (+0.000 %); all translated pipelines 320.9 MB -> 467.7 MB (788 more: the light-loop programs are 15-45 KB native
and about 10x that as DXIL; a cube-only pipeline without sections has the same ratio, so the section code is not
the size). GPU resets: none caused by this session's runs (bench, gfxtest and mutation runs only; no game run).

**Next steps by count** (`pipes_c_final.txt`, pipelines first refused):
1. The scalar form of 10.1 (immediate sampler words 994 gfx, "different things on different paths" 121 + 37, the
   undefined scalar 252): value names and SCC branch-edge facts (10.5).
2. `image_atomic_umax` with d16/a16 (540): 64-bit or 16-bit forms, test material needed.
3. Descriptor bits read as data (552 gfx + 100 cs), `s_load` through data in compute (428).
4. Lane-mask shapes `s[n:n+1] used as a lane mask but it does not hold one` (383), `EXEC or VCC written with a number`
   (214: `vcc_hi` as an SCC parking place in wave64).
5. Cube gradients (43 + the cs cube programs in the wave model): needs a measurement of the console's cube LOD.

## 9b. Hand-off (shader8 branch, 2026-11-30, seventh session)

### gshader1 verification (translator 23)

| First refusal | Translator 21 | Translator 23 | Additional pipelines that compile |
|---|---:|---:|---:|
| SCC read after an unmodelled condition result | 122 gfx + 27 cs | 37 gfx + 3 cs | 48 gfx + 7 cs |
| Compare whose result overlaps a scalar operand | 127 cs | 0 | 3 cs |
| `s_getpc_b64` | 62 gfx + 97 cs | 62 gfx + 97 cs | 0 |

The compiled census rose from **20,718 to 20,776 of 28,139 pipeline calls**, with zero lost by a row-by-row
comparison of `shader8\list_c_s2f.tsv` and `codex\gshader1-verify\after.tsv` in scratch. The independent
`--no-compile` controls cover the same 27,888 distinct pipelines. Translator 21 lowers 20,734.
The SCC-only build lowers 20,789. Translator 23 lowers 20,792. Every pipeline that lowered with 21 still lowers.
SCC is preserved across opaque instructions that omit an SCC write in the ISA. An opaque write to SCC
emits a value when an exact operand determines the flag and otherwise leaves subsequent reads refused.
Wave-model compares copy overlapping scalar words before clearing their destination or narrowing EXEC.
The copy precedes SDWA extraction, half selection and sign modifiers.

The saved translator-21 census reported 20,718 compiled pipelines. For 17 saved graphics successes,
the same translator-21 executable refuses each row with caching disabled and accepts all 17 with its saved
entries. Eleven refuse on a vector register read before a supported write and six on an immediate sampler word.
That cache-dependent baseline behavior predates these changes.

Of the 127 former compare refusals, 41 now stop at `vcc_hi used as a lane mask`. Other later stops include
buffer descriptor words read as data and sampler words. `s_getpc_b64` returns the next instruction's GPU
address. The title's PC-relative constant tables still need exact address and load lowering.

Verification passed 2,921 unit checks and 222 bit-identical GPU comparisons. All nine new mutations
produce value mismatches. The 83 existing controls retain their prior results, including `tex_helpers`.
The GPU batches recorded zero `nvlddmkm` event 153 resets.

**Recounts** (`xl-scratch\shader8\pipes.cmd`, Idle priority, 12 threads, run from a copy of the tool in `rc\` so that
builds can go on; verdicts in `xl-scratch\shader8\pipes_c_*.txt` / `list_c_*.tsv`; helpers as in shader7 plus
`negtmp.sh <regex>`, which runs only the matching mutations of `tests\negative.sh`):
- start: translator 20 as merged, **20,107** of 28,139 (shader7's `list_c_20107.tsv`).
- step 1, translator 21 (the cheap side classes of 10.0): **20,212** (+105; `*_s1.*`). None lost (row by row).
  - A scalar pair that is no lane mask moves dword by dword with its views (`s_mov_b64`): two words of a buffer
    descriptor into `s[104:105]` or into VCC, a descriptor word and a number. Lane model: VCC can hold descriptor words
    (`desc_in_vcc`): read and edited as such (`s_and_b32 s63, vcc_hi, lit`, descriptor_edit), moved out with
    `s_mov_b32 s60, s104`, and a heap reload keeps a copy there (keep_heap_copies). Before, the pair move carried a
    pointer or descriptor low word only and dropped the value of a number in the high word (latent; no title pipeline
    is known to have hit it). VCC read as a lane mask while it holds an entry value moved there is refused now
    (`vcc_mask_ok`: Undef only as "not written since the entry").
  - `s_not_b64` of a 64-lane uniform mask is a uniform mask (the title: `s_not_b64 s[10:11], s[10:11]` after
    `s_cselect_b64 -1, 0`, then `s_orn2_b64 s[10:11], vcc, s[10:11]`).
  - Proofs: `tests\gfx\descpair.hlsl` (offline only; the cook's patch= builds the title's forms in an own program:
    descriptor into `s[104:107]` through `s_mov_b64 vcc` / `s_mov_b64 s[104:105]`, loads through it, word 3 edited from
    `vcc_hi`, a (descriptor word, number) pair moved and the number exported) and `tests\gfx\umask64.hlsl` (umask.hlsl
    with `s_not_b64` patched in): both bit-identical. Mutations (must fail, they do): `descpair_data` (the number of the
    pair dropped: translator 20's move), `descpair_vccload` (the load through the VCC words dropped), `umask64_not`.
  - Where the other pipelines of these classes stop now (pipelines whose verdict changed): a whole-wave section 148,
    `image_atomic_umax` 54, bits taken from a descriptor 47 + 16 + 14, the scalar join of 10.1 ("different things on
    different paths") 33 + 12, the lane-mask merge 16 + 14.
- step 2, translator 21 (10.1, the undefined lane-mask merge with validity windows; 10.5): **20,718** (+506 over step 1,
  +611 over the start; `*_s2f.*`). None lost against step 1 or translator 20 (row by row; intermediate recounts lost
  3,100, then 128, then 10: a lane-model refusal that did not fall back to the wave model, a skip-edge value that gave
  way as a conflict before, a `static` scratch array shared by the translation threads, `v_interp` attribute fields
  taken for registers, and 10 pipelines whose views did not settle: all fixed, see 10.5). All 506 gains are graphics
  programs first refused at the lane-mask merge (1,512 of that class at step 1: the design's estimate was ~510). The
  scalar form ("read as data but it holds different things", 533 gfx + 60 cs) gains nothing yet: its main shape needs
  value names and branch-edge facts (10.5, last paragraph); most of it now stops later (SCC after the merge's flag is
  rewritten, the scalar value under a scalar branch). Where the rest of the merge class stops now: whole-wave sections
  323, other lane-mask forms (not the merge triple: s[14:15] 116, s[90:91] 30, s[104:105] 22, s[58:59] 20, ...), 16-bit image coordinates 98,
  `image_atomic_umax` 55, partial values read by unlisted instructions 63 + 43.
- Proofs: `tests\gfx\undefmerge.hlsl` (+ `_m1`, `_m0`) and `w32_undefmerge*` (the title's wave64 and wave32 merge
  sequences written by the cook over an own pixel program, one run per kind of arm): bit-identical. Mutations (all as
  they must): fail `undef_arm`, `undef_swap`, `undef_inexec`, `w32_undef_arm`, `w32_undef_inexec`; pass
  `undef_garbage`, `undef_garbage_m0`, `w32_undef_garbage` (the undefined value forced to true: no change); refused by
  the translator `undef_nolive`, `w32_undef_nolive` (garbage bits reach EXEC). `negative.sh` has functions `opass` and
  `orefuse` for the last two kinds.

**Checks at the end**: `tests\bench.cmd`: **211 runs, all bit-identical** (203 + descpair, umask64, undefmerge x3,
w32_undefmerge x3; offline only). `negative.sh`: **83 mutations**, each as it must be except the documented
`tex_helpers`. DXIL size: 40 sampled graphics pipelines translated by 20 and 21: 830,840 -> 830,840 bytes (+0.000 %;
the facts change no emitted statement); all translated pipelines 303.7 MB -> 320.9 MB (506 more). GPU resets: nvlddmkm
153 events during the session (13:37 .. 14:50) are all reported by WER for `<title-exe>.exe` /
`xmem_vram_test.exe` (other agents' runs); none of this session's bench, test or mutation runs.

**Next steps by count** (pipelines first refused, `pipes_c_s2f.txt`):
1. Fable audit of 10.5 (the facts are the soundness boundary of 506 pipelines).
2. The scalar form and the sampler-word form of the merge (533 + 60 + 624): value names instead of register names, and
   SCC branch-edge facts (10.5).
3. ps whole-wave sections (10.2), then cube lookups.
4. Other lane-mask shapes that remain (`s[14:15]` 116 and friends): collect and classify as in 10.0.

### cshader1 recounts (2026-11-30)

The translator 21 baseline reproduced **20,718 of 28,139** complete pipelines from the same version's cache.
Each recount uses eight Idle-priority workers and compares every pipeline's verdict with `baseline.tsv` in
`xl-scratch\codex\cshader1`.

| cshader1 version | Change | Complete pipelines | First refusals in the class | Previously translated pipelines lost |
|---|---|---:|---:|---:|
| 22 | Packed integer coordinates for 3D and 2D-array image loads | 20,718 → 20,888 | 214 → 0 | 0 |
| 23 | Independent VCC_HI mask in the wave32 wave model | 20,888 → 20,895 | 97 → 0 | 0 |
| 24 | Packed typed buffer stores with known channel types | 20,895 → 20,897 | 70 → 67 need format evidence | 0 |
| 25 | Wave32 immediate sampler literal in VCC_LO | 20,897 → 20,897 | 42 → 0 | 0 |
| 26 | Compact declarations for mesh parameters with an unwritten fourth component | 20,897 → 20,897 | 24 → 0 | 0 |

The 44 remaining graphics pipelines from the a16 class reach sampler words with conflicting paths.
The RTX 5080 matched `gfx/load3d_a16` and `gfx/w32_load3d_a16` bit for bit for both containers and offline
pipelines. The wave32 fixture emits nonsequential addresses. The wrong Y half, array layer, and NSA register
each changed the GPU output. The title's 184 stage files in this class contain no a16 3D or array mip loads.
The mip-load fixture reads an SRV, and a16 mip loads through UAV bindings remain refused.

`wave32_vcchi` uses two distinct compare masks. A checked patch moves one compare and its consumers to
`VCC_HI`. The automatic and forced wave runs both passed through the container and offline paths. Using `VCC_LO`
for the second compare mask changed 1,026 output words in each mutation. Seven title compute pipelines gained
a complete translation. Of the other 90, 22 next reach a sampler word that holds runtime data, and the rest
reach descriptor, pointer, or instruction refusals.

`bufstore16` and `bufstore16_uint` cover scalar and four-channel packed stores through both translation paths
in the lane and wave models. The FLOAT, UINT, and four-channel UNORM comparisons matched bit for bit. Treating
half bits as float32 bits changed 1,024 words. Reading the wrong packed half changed 2,048 words.
`Binding::d16_store_components` reports the input width and `float_typed` reports the required view class.
A one-component store requires a scalar view. The device module needs to check the bound format against this
contract. Literal fills in recorded shaders can lack this evidence. The SDK cook's resource records were
byte-identical for the float and unsigned test declarations.
The recount gained one compute pipeline for each store width. Of 45 scalar compute cases, 43 need channel
type evidence and one reaches a 3D or array image store with d16. Of 23 four-component compute cases, 22
need type evidence. Two additional graphics pipelines need type evidence for the four-component store.

`gfx/w32_vccsamp` checks a wave32 sampler whose offline cook puts its third word in `VCC_LO` with a
nonuniform literal move. The lane model keeps those literal bits as data and can still read the corresponding
bit if code later uses the register as a mask. Both graphics runs matched. Zeroing the third sampler word
changed 58,422 output channels in the offline run.
The 42 compute pipelines reach 19 descriptor reads, 11 compares that reuse their destination, nine scalar
loads, two cube samples, and one sampler word that still needs runtime data.

The graphics validator failures came from mesh output declarations that exceeded the host's 32 KiB budget.
The reader checks export enables when full-width declarations could exceed the limit. Both stages declare a
parameter as `float3` when its fourth component is unwritten. Three components preserve a signature register of
their own across the two stages' interpolation qualifiers. The pixel stage refuses reads of components absent
from the mesh export. The pixel cache key includes the affected input masks.

`mesh/wide_exports` passed in the offline mesh bench with flat and interpolated inputs. Zeroing one export
component changed 16,759 channels. Restoring the full-width declarations reproduced the validator error.
Removing an export used by the pixel shader produced the named missing-component refusal.
Eighteen recorded pipelines reach sampler conflicts after the mesh stage compiles. The other six reach two
mixed typed-resource uses, two lane-mask refusals, one scalar load, and one descriptor read.

## 9c. Hand-off (shader7 branch, 2026-11-30, sixth session)

**Recounts** (`xl-scratch\shader7\pipes.cmd`, Idle priority, 12 threads; verdicts in `xl-scratch\shader7\pipes_c_*.txt` /
`list_c_*.tsv`; helpers as before, now in `xl-scratch\shader7`, plus `py\hunks.py` / `py\negstage.py` that staged the
per-class commits and `gputest --tex2d`):
- start (translator 19, recounted): **19,873** of 28,139 (`*_base.*`).
- translator 20, three classes in one recount (`*_final.*` = 20,049, attributed by the old verdict of every pipeline that now
  translates): **20,049** (+176). Scalar registers spilled into lanes (`v_writelane`/`v_readlane`, tests/lanespill,
  gfx/lanespill, gfx/w32_lanespill): +118 (96 gfx of the 489 `v_writelane` class, 22 cs that were refused for a
  descriptor word or pointer parked in a lane). Two samplers in one heap load (gfx/heapsamp2): +43 of 280. Image atomics
  (imgatomic): +15; the title's 392 `image_atomic_umin` pipelines stop next at `image_atomic_umax` with dmask 0x3 and a16
  (386): a 64-BIT atomic max on a texel with 16-bit coordinates (a depth/id visibility buffer, `InterlockedMax` on a
  `RWTexture2D<uint64_t>`), next on the list. The `v_writelane` pipelines that remain (108) stop at other classes
  (descriptor words as data, descriptor words of two resources combined, cube maps, ...); the sampler pairs' at the
  undef lane-mask merge. None lost (lists compared row by row; a first version lost 98 cs pipelines in the wave model,
  where `v_readlane` of an ordinary register was taken for a spill slot: spill registers there must be used for nothing
  else, and a register is a candidate only with a `v_writelane`).
- constants moved into VCC (translator 20, tests/gfx/vccsamp and vccsamp32): **20,107** (+58). In the lane model
  `s_mov_b64 vcc, lit` / `s_mov_b32 vcc_lo|vcc_hi, const` (wave64) make VCC a number with a known value (it was a lane
  mask, or refused as "EXEC or VCC written with a number"); read as a lane mask it is that constant (`vcc_bit`: exact
  lane bits in compute and mesh, refused in vertex and pixel programs as before). The title builds immediate sampler
  words in s[104:107] so. Gains: 25 "a constant other than 0 or -1 used as a lane mask", 21 + 6 sampler words, 6 VCC
  written. Still refused: 42 cs (wave32: `s_mov_b32 vcc_lo, lit` takes the wave32 mask path first; needs a wave32 variant
  of vccsamp) and 50 gfx "EXEC or VCC written with a number" (other instructions). None lost.

**Interface**: `Binding::atomic` (from the reserved bytes; translator 20 changes the cached reflection's meaning, not its
size). Section 0 now spells out what the device module checks for `mixed_typed` and `atomic`, and the sampler pairs.

**Checks at the end**: `testsench.cmd`: **203 runs, all bit-identical** (185 + lanespill 4, imgatomic 4, gfx/lanespill,
w32_lanespill, heapsamp2, vccsamp, vccsamp32 2 each; the vccsamp offline runs were re-run alone after correcting the
patch offset found by the bench). `negative.sh`: **70 mutations**, every one fails except the documented `tex_helpers`
(new: lanespill_lane, lanespill_mask, w32_lanespill_mask, imgatomic_minmax/cmpswap/sub_aco, heapsamp2_second,
vccsamp_word, vccsamp32_word). No pipeline lost against translator 19 (row by row). DXIL size: 40 sampled pipelines
translated by 19 and 20: 956,308 -> 956,308 bytes (+0.000 %: the new lowerings only enter programs that use them); the
new tests' translations are 59-81 % of the host-compiled references' DXIL; all translated pipelines together 282.0 MB ->
298.6 MB (234 more pipelines). GPU resets: nvlddmkm 153 at 12:30, 12:58, 13:05 (WER only), 13:11; every WER report
names `<title-exe>.exe` / `xmem_vram_test.exe` (other agents' runs); none of this session's bench or test runs
reported a device removal.

**Found**: the `immediate sampler word s## is not a constant` class (812 pipelines at 19,873) is mostly NOT words the
code computes at run time: translator 20 names what the word holds: "different things on different paths" 600 (ps 343
blobs: a heap sampler on one path, data or nothing on the other, the scalar form of the undef merge below), "a lane mask"
198 (constants parked in VCC: fixed by translator 20, see above), "data" 48 (words loaded from a constant buffer: the only
real run-time sampler words).

**ps `s## read as data but it holds different things on different paths`** (415 pipelines; ps c4c5fff003a31c5b +0x3318):
the scalar form of the undef lane-mask merge. One path loads s[84:87] (`s_buffer_load_dwordx4`) and sets s[60:61] = -1,
the skip path keeps a heap sampler in s[84:87] and sets s[60:61] = 0; after the join `s_cmp_eq_i32 s85, 0` reads the
register, and its result only matters where s[60:61] says the load ran. Needs the same demanded-value argument as the
lane-mask merge (Fable's design work on branch `wave`); the two should share one mechanism.

**Decision for the device module: sampler words that are data** (`immediate sampler word s## is not a constant (it
holds data)`, 48 pipelines; the rest of the old 812 are joins and VCC constants, see "Found"). The sampler operand's four
registers hold words loaded with `s_buffer_load_dwordx4` from a constant buffer (a sampler stored as data, bindless
style) or through a pointer read from memory. The translator cannot name a host sampler for words it only knows at run
time. Options:
- A. **CPU at draw time**: the translation reports where the words come from (root parameter, constant-buffer byte
  offset); the module reads them from title memory per draw, converts them to a `D3D12_SAMPLER_DESC`, finds or creates
  the sampler in a cache keyed by the words, and writes it into a per-draw sampler table. Exact, but costs a read of
  title memory and a hash lookup per draw and per such sampler, needs the source to be a fixed constant-buffer offset
  (it is not always: pointers, per-path choices), and puts work into the frame that the project's rules forbid
  ("no per-frame scanning of title memory").
- B. **GPU lookup in a table the module keeps (recommended)**: the module already translates every sampler descriptor
  the title writes (CreateSampler into its heaps, static samplers). It gives each distinct set of four hardware words
  one slot in one host sampler heap (bounded: titles have a few hundred distinct samplers; 2,048 slots is D3D12's
  limit for a shader-visible sampler heap) and keeps a small GPU buffer, an open-addressed hash table from the four
  words to the slot (e.g. 4,096 entries of 5 dwords, written when a new word set appears, never per frame). The
  translation, for words that are data, hashes them in the shader, probes the table (1-2 uniform buffer reads, the
  words are wave-uniform) and samples with `SamplerDescriptorHeap[slot]`. Exact whenever the words are ones the title
  made through the API (the only way a title gets valid sampler words); a miss takes a fixed fallback slot and bumps a
  UAV counter the module logs, so it cannot pass silently. Cost: a few ALU instructions and one cached load per
  sample site, zero CPU per draw. Needs: a fixed binding for the table (a root SRV the module appends, or a reserved heap
  index), the hash function shared between `src\shader` and the module (one header), and the SAMPLER_HEAP_DIRECTLY_
  INDEXED flag (already set for heap samplers).
- C. **Words to host sampler in the shader** (no table): impossible: HLSL cannot construct a sampler from data.
Recommendation: B. It keeps the frame free of CPU work, works for every source of the words (constant buffers, pointers,
joins of heap and data samplers), and its only state grows with the title's distinct samplers, not with draws. The
interface (table binding, hash, slot of the fallback) has to be agreed with the module first; the translation side is
then small (lower the four words as data, one new IR statement "sampler from words").

**Next steps by count** (pipelines first refused, `pipes_c_final.txt`):
1. The undef merges (lane masks 1,526 + 329 gfx; scalar data "different things on different paths" 434 gfx + 47 cs;
   sampler words "different things" 600): one demanded-value mechanism, Fable's design on branch `wave`.
2. ps whole-wave sections 1,011 (Fable, as before).
3. gfx `image_atomic_umax` dmask 0x3 with a16, 431 (386 of them the old umin class): a 64-bit atomic max on a texel
   (`RWTexture2D<uint64_t>` InterlockedMax, SM 6.6 with AtomicInt64OnTypedResource; gputest needs an R32G32_UINT
   texture) with 16-bit coordinates; the SDK compilers make the 64-bit form (`InterlockedMax` on `uint64_t`, tried) but
   not a16 for integer coordinates: a16 needs material (a cook patch, or a gfx harness with UAVs).
4. gfx `bits taken from a descriptor` 442, `descriptor word` 216 + cs 149 + 121; cs `s_load through data` 421 (device
   module: pointers / global tables).
5. `v_rsq_f16` 133: not started (no console GPU to measure the hardware approximation; only an argument that the host's
   f32 rsqrt rounded to half is the correctly rounded half for all 65,536 inputs AND that the console's is too would
   make it exact).
6. 42 cs sampler words in VCC through the wave32 mask path (small: a wave32 vccsamp).

## 9d. Hand-off (shader6 branch, 2026-11-30, fifth session)

**Recounts** (`xl-scratch\shader6\pipes.cmd`, Idle priority, 12 threads; verdicts in `xl-scratch\shader6\pipes_c.txt` /
`list_c.tsv`, each state kept as `*_<count>.*`; helpers as in the fourth session, now in `xl-scratch\shader6`):
- start (translator 14): 19,246 of 28,139.
- f16 SDWA (translator 15, tests/sdwa16): **19,248**. The class was 288 gs + 188 ps blobs, but those pipelines stop at
  the next refusal: a heap descriptor used both as a sampler and as a resource 118 blobs, compare with SDWA/DPP 100, the
  undef lane-mask merge 88 + 36 + ..., whole-wave sections 88, `image_atomic_umin` 66, `v_fmac_f16` 36. No pipeline
  that 14 translated is lost (lists compared).
- heap buffers keyed by their format use (translator 16, tests/heapbuf): **19,684** (+436). The vs class
  `buffer_load_format_x on a RawBuffer` (405 blobs, 437 pipelines) was one heap index read raw on one path and typed on
  the other into the same registers; 423 of its pipelines now translate, 14 stop at an immediate sampler word that is
  not a constant. None lost.
- typed buffers used both as integers and as floats declared uint (translator 17, tests/mixedbuf, `Binding::mixed_typed`):
  **19,851** (+167). The gs class "typed resource ... both as floats and as integers" (285 blobs): one table
  `Buffer<uint4>` read as 16-bit index pairs (`v_add_nc_u32 ... src1_sel:WORD_0`) and, as positions, by float
  arithmetic. 176 pipelines of the old class remain: textures (still refused: their results are shaped by the channel
  type while lowering) and pipelines whose other stage stops elsewhere; the next refusal behind it is `v_fmac_f16` (69).
  None lost.
- `v_fmac_f16`, `v_pk_fmac_f16`, and the half fma rounded to odd before the half rounding (translator 18, tests/fma16):
  **19,873** (+22). The `v_fmac_f16` pipelines (238) mostly stop next at `v_rsq_f16` (133: a hardware approximation; the
  host's `rsqrt` would have to be shown to give the same halves) and at the undef lane-mask merge. None lost. The fma
  change also corrects every title program with `v_fma_f16` / `v_pk_fma_f16` (section 6, "Found on the way (shader6)").

**Interface**: `Binding::mixed_typed` (new byte after `pad`, which the device module uses for its stage mark; three bytes
reserved), so the cached reflection's layout changed: translator 19 (output otherwise as 18; recount not repeated).

**Checks at the end**: `tests\bench.cmd`: **185 runs, all bit-identical** (169 + the four new tests x 4). `negative.sh`:
61 mutations, every one fails except the documented `tex_helpers`. No pipeline that translator 14 translated is lost
(19,056 -> 19,672 distinct pipelines, compared row by row; the counts above are of the 28,139 made). DXIL size: 40
sampled pipelines translated by 14 and 18: 706,976 -> 706,976 bytes (+0.000 %); `xl_fma16` only enters programs with
half fmas, of which none was among 400 sampled translated pipelines. GPU resets: nvlddmkm 153 at 11:51:22 (while this
session waited for another agent's game run) and at 12:01:52 (while this session's bench ran next to another agent's
GPU tests started meanwhile: xl-gates built `bvh_gputest` at 12:00:16; every bench run passed, none reported a device
removal); `gpuwait.sh` checks only before a batch and only the names CONTRIBUTING.md lists (not `xshader_gputest`,
`xshader_gfxtest`, `bvh_gputest`).

**Tests this session**: sdwa16, heapbuf, mixedbuf, fma16 (compute, both models, container and ACO forms); 8 new mutations
in `tests\negative.sh` (sdwa16_srchi/const/dsthi, heapbuf_elem, mixedbuf_conv, fma16_mad/noodd/mad_aco), all fail. Scratch
helper `xl-scratch\shader6\gpuwait.sh` (sourced by cs1/gfx1/mesh1.sh): waits while a game run or another GPU test runs;
`py\cmp.py <old list> <new list> <regex>`: lost pipelines and where an old class went.

**Next steps by count** (pipelines first refused, `pipes_c.txt` of 19,873; blobs in brackets):
1. The undef lane-mask merge: gfx 1,335 (ps 781, gs 150) plus `s## used as a lane mask` 247 (ps 149): reserved for the
   Fable design review (9a has the material; nothing new found this session).
2. ps whole-wave sections 959 (626). Seen (ps 1b3bc8bb..., +0x1f48): `s_or_saveexec -1`, `v_cndmask` of the lane's value
   with -1 / 0 for inactive lanes, then a full wave reduction (DPP quad_perm, row_half_mirror, row_mirror, `v_permlanex16`,
   `v_readlane` 0 and 63): `WaveActiveMin` / `WaveActiveMax` of a per-pixel bin index, whose result bounds a
   wave-uniform loop in which each lane tests its own bits (`v_bfe_u32 v, s_loop, 1`): a scalarised light/cluster loop.
   The per-pixel result looks independent of which pixels share the wave (the loop range only has to cover the lane's
   own range), but the translator cannot show that from the code; options: a quad-model rule "a reduction whose only use
   is the bound of a loop that each lane filters by its own value" (needs a proof argument), or host wave intrinsics
   for the pixel stage (`WaveActiveMin` over the host's 32-lane wave: a different range, the same per-pixel result if
   the argument holds). A design question: Fable.
3. `immediate sampler word not a constant` 588 + 143 + 81 (ps 336, gs 131 + 49): sampler words partly from loaded data;
   needs a device-module decision (samplers made at draw time from the words, or a sampler heap keyed by the words).
4. `v_writelane_b32 writes a fixed lane` 489 (ps 310, gs 129); `image_atomic_umin` 392 (ps 309; needs an image UAV in
   gfxtest); ps `different things on different paths` 392 (483); `a descriptor from a heap used both as a sampler and as
   a resource` 280 (ps 275); gs `bits taken from a descriptor` 423 (220).
5. cs `s_load through data` 403 and `descriptor word as data` 327: pointers / global tables, a device-module design.
6. `v_rsq_f16` 133 (behind the `v_fmac_f16` class): a hardware approximation; needs a measurement that the host's f32
   `rsqrt` rounded to half equals the console's halves (no console GPU: only if the result is provably exact).

## 9e. Hand-off (shader5 branch, 2026-11-30, fourth session)

**Where things stand.** Recount (`xl-scratch\shader5\pipes.cmd`, Idle priority, 12 threads; verdicts in
`xl-scratch\shader5\pipes_c.txt` / `list_c.tsv`, earlier states `*_18498.*`, `*_19007.*`): **19,246 of 28,139
pipelines translate and compile** (18,331 at the start: 18,498 after uniform masks and the wave32 mask logic; 19,007
after VCC as data, 64-bit number moves and 1D d16 loads; 19,246 after the skip-join fix for uniform masks and bit tests
as no channel-type evidence). Translator version 14. Bench (`tests\bench.cmd`): **169 runs, all bit-identical**.
`tests\negative.sh`: 52 mutations, every one fails except the documented `tex_helpers`. Scratch helpers as before, now
in `xl-scratch\shader5` (paths to xl-shader5; `gfx1.sh` takes `NOGPU=1` to only compile, cook and translate;
`py\sample.py <verdict regex> <stage> <n> [seed]` translates n pipelines of a class with `XS_WHERE=1` and prints the
refused instruction with the last writers of its scalar registers; `LIST=<tsv>` picks another list).

**Done this session** (proofs in section 6, "Phase 5 proofs"; design in 5.2):
- Uniform lane masks (`RegView::umask`): `s_cselect -1, 0`, 0 / -1 moves and logic of such registers are numbers and
  lane masks at once; wave32 `s_not_b32` / `s_nand_b32` / `s_nor_b32` / `s_xnor_b32` of masks. The ps `s## used as a lane
  mask` class went from 751 blobs to 149.
- VCC tracked like a register pair (lane mask or number; `vcc_hi` an ordinary register in wave32): the title parks
  numbers there (`s_buffer_load_dwordx4 s[104:107]`, `s_mov_b64 vcc, s[x:y]`). `s_mov_b64` of a data pair moves numbers.
- 1D `image_load` with d16 (the title's vertex programs; 598 gs blobs were refused).
- Bit tests are no channel-type evidence (`bit_use`).
- Bug fixed: `v_cndmask_b32` lost `abs`/`neg` (section 6, "Found on the way"); translations before 14 are wrong there.
- 18 pipelines that 13 translated were lost at first and are back (data on an "EXEC empty" skip path now gives way to
  a uniform mask; VCC numbers read as a mask go to the wave model). Not re-checked one by one after the last change.

**Next steps by count** (distinct blobs, `pipes_c.txt` of 19,246):
1. ps `s[##:##] used as a lane mask but it does not hold one` 781 (+ gs 149): the undef lane-mask merge (below).
2. ps `whole-wave section (s_or_saveexec -1)` 596 (newly visible behind the mask classes).
3. gs `v_add_f32 with SDWA/DPP` 288 + ps 188: likely cheap (SDWA operand selects on a float add; look first).
4. vs `buffer_load_format_x on a RawBuffer` 405; cs `s_load through data` 399 and `descriptor word as data` 323.
5. ps `s## read as data but it holds different things on different paths` 353; ps `immediate sampler word s## is not a
   constant` 336 (+ gs 131).
6. ps `v_writelane_b32 writes a fixed lane` 300 (+ gs 129); ps `image_atomic_umin` 293 (needs an image UAV in the
   harnesses); ps `a descriptor from a heap used both as a sampler and as a resource` 275.
7. gs `typed resource ... both as floats and as integers` 285 (from 452 after `bit_use`; the rest not looked at).
DXIL size: +0.08 % on 40 sampled pipelines translated by both 13 and 14 (451,172 -> 451,552 bytes; the `v_cndmask`
modifiers and the uniform masks' bit variables).
GPU resets: nvlddmkm event 153 bursts at 10:57 and 11:05 while this session's bench and `negative.sh` ran (the
`a16_halves` mutation got DEVICE_REMOVED at pipeline creation); run alone afterwards it failed as it must, with no
new event. Whether another GPU job overlapped is not known; check for other GPU jobs before every batch.

**Studied, not done: the undef lane-mask merge** (ps `s[##:##] used as a lane mask but it does not hold one`, the largest
class; wave64 and wave32). LLVM's lane-mask merge `s_andn2 d, prev, exec; s_and t, exec, new; s_or d, d, t` with `prev`
undef on the first path: on that path the register holds whatever was there (descriptor words, loaded data), the other
paths a real mask. Example ps 59e4ab2ef6fddb8e (+0x304): on the undef path EXEC equals `s[10:11]` (the live mask, set at
+0x1c8), and the merged register only reaches `exec = s[10:11] & ~merged`, so its bits for lanes outside EXEC cannot
matter. A sound lowering needs a fact like "EXEC equals register r on this path" carried to the join and a demanded-lanes
argument for the merged register's uses after it (any value for its bits is then exact, e.g. false). Undef bits cannot
simply be taken as 0: a loaded number used as a lane mask would be lane-position dependent (no pixel program can rely on
that, but the argument does not cover every case). A design task (data-flow over lane sets), worth a Fable review.

## 9f. Hand-off of the third session (shader4 branch, kept for its notes)

**Where things stand.** The game's 28,139 recorded pipelines (`xshader pipelines <dump> --cache <dir> --jobs 12 --list
f.tsv`; dump in `xl-scratch\shader4\dump`; helper `xl-scratch\shader4\pipes.cmd`, verdicts in `pipes_c.txt` /
`list_c.tsv`, earlier states in `pipes_c_<count>.txt`): **18,331 translate and compile** (16,762 at the start of
this session: 17,864 after the heap kind keying, 17,996 after left-over words on a reload, 18,233 after image_get_lod,
18,308 after a16, 18,331 after the wave32 mask select; the copy and sampler changes moved blobs, not pipelines). Bench: 159 runs, all bit-identical;
`tests\negative.sh`: 43 mutations, every one fails except the documented `tex_helpers`. Translator version 12.
Branch rawcb (translator 13, buffers read raw, section 0): bench 159 runs bit-identical with the module's raw views
(constants 16 bytes past 256; also checked at 0, 32, 48); `negative.sh` 45 mutations (heap_cb rewritten for the raw
form; new branch2_cb_imm, cbidx_rawcb), all fail except `tex_helpers`; recount 18,331 of 28,139 (unchanged).
Scratch helpers: `cs1.sh` / `gfx1.sh` (now passes `--imm` with Windows paths) / `mesh1.sh <hlsl> <work dir>`,
`gfx1w.sh` (a graphics test compiled as wave32), `one.sh <packet hash>` (one recorded pipeline with `XS_WHERE=1`).
Pitfall: a comment line in a test that starts with `// mesh `, `// gfx `, `// cook ` or `// console ` is read as a
directive (the bench takes the first match): wrap comments so that they do not.

**Done this session** (proofs in section 6, "Phase 4 proofs"):
- Heap resources keyed by register AND view kind: the record's kind if it names the load, else the dim of the next
  image instruction on those registers (`heap_view_hint`; the title's stage records name NO load: their code offsets
  are 0, so the record path never fired for the title). A wrong hint cannot make wrong code (each use checks its dim;
  resources meeting at a join are refused). tests/mesh/heapreuse, heapreuse_u (cook `unname=1`).
- Heap reload over the first registers of a dead image: the left-over words are not a copy (Conflict view); a real
  copy (ACO raw rewrite) keeps the previous index in `xl_d<0x10000 + offset>` (`keep_heap_copies`, no longer
  refused). tests/mesh/heapreload (cook `patch=`), tests/heapcopy (ACO cook, both models). The cs copy class (926)
  is gone; those programs now stop at `s_load through data` (384), `descriptor word as data` (322), compare 220.
- `image_get_lod` (2D/3D; arrays refused by name: the SDK compiler fills the slice from an entry register, no
  material). tests/gfx/getlod.
- a16 sampling (coordinates + level packed by halves, bias a half alone; gradients/compare with a16 refused); the
  decoder's a16 register count fixed (the vendor listing shows non-NSA ranges one short). tests/gfx/a16.
- Offline programs take every code-built static sampler by its words (space 98, Binding::sampler_words), also when a
  record names one (the title's root signature need not have it). tests/gfx/samplers_ns, tex_ns (cook `nostatic=1`).
- **32-lane pixel programs** (PS_W32_EN, 447 title packets) had no GPU proof at all: `-D__XBOX_ENABLE_WAVE32=1` makes
  the SDK compiler emit them; 15 graphics tests run again as `tests\gfx\w32_*.hlsl` (wrappers that #include the
  test) and pass, pair and offline. `s_cselect_b32` of masks in wave32 is lowered as a mask select (w32_uselect).
- gfxtest `XS_D3D_DEBUG=1` (debug layer messages).

**Next steps by count** (distinct blobs, from `pipes_c.txt`):
1. Lane masks: ps `s[##:##] used as a lane mask but it does not hold one` 820, ps `vcc_lo written as a number` 495 before the wave32 select (now gone; ps `s## used as a lane mask` rose to 751),
   ps `s## used as a lane mask` 424, gs `s[##:##] ...` 401, ps/gs `holds a lane mask and is read as a number` 206 +
   159. Seen: (a) wave32 title code `s_cselect_b32 vcc_lo, -1, 0` (an SCC-uniform mask; now lowered when the result is
   VCC/EXEC; with an SGPR result and constant operands it stays a number: a "uniform mask" view whose number is
   scc ? -1 : 0 and whose bit is scc would serve both readings exactly); (b) wave64 ps 6dcb6ee29da344d1 +0x9e4:
   `s_andn2_b64 s16, s[20:21], exec` where s[20:21] is a mask on two paths (`s_mov_b64 -1 / 0`) and the descriptor
   words of an earlier `s_load_dwordx4 s[20:23]` on the others (an LLVM undef phi input of a lane-mask merge). Not
   provable without showing that the merged bits of lanes outside EXEC never reach the result; study before
   treating undef as 0. Material for wave32 now exists (`// console -D__XBOX_ENABLE_WAVE32=1`).
2. gs `image_load of a 1D image (only 32-bit loads)` 598; gs typed resource float/int 448 (check whether it is the
   same register keying as the heap kind fix, for typed views).
3. cs `s_load through data` 384 and `descriptor word as data` 322 (now the front of the former copy class).
4. vs `buffer_load_format_x on a RawBuffer` 352 (the descriptor's format decides; not knowable from the code).
5. ps `immediate sampler word s## is not a constant` 331 (the former "no immediate sampler" class: words partly from
   loaded data), ps `different things on different paths` 328, ps `image_atomic_umin` 300 (needs UAV textures in the
   harnesses: neither gfxtest nor gputest binds an image UAV yet), ps `v_writelane fixed lane` 256.
6. Still assumed (unchanged): double rounding of fused `v_fma_mix*_f16` under "toward zero"; NaN bit patterns of
   packed halves through the linkage; `decide_heap`: an unnamed heap buffer only read is an SRV.

**Code size (graphics engineer's report: single pipelines up to 35 s in the NVIDIA compiler).** Measured: title
compute 2a4619ed4ab614c7 (31,744 bytes native) runs in the wave model (host 1x1x1: one thread runs the 64 lanes):
1.07 MB HLSL, 358,752 bytes DXIL, 65 s in DXC; 665 lane loops over arrays `v<n>[64]` (local memory). The cost is the
wave model itself (every block a loop over 64 lanes, every VGPR an array); the cheap items (multi-dword buffer loads
emitted one dword at a time; per-channel typed loads with a heap local each, e.g. `Texture2D xl_hv0..3` for one
`image_load_mip`; zeroing all VGPR arrays at entry) are small next to it. The real fix is fewer programs in the wave
model (lane model wherever no cross-lane operation needs the whole wave) or a wave model on host waves of 32/64 with
wave intrinsics: a design task, not a cheap edit.
Debug switches: `XS_WHERE=1` (code offsets in refusals), `XS_DESC=1` (exact-bit masks on descriptor words),
`XS_D3D_DEBUG=1` (gfxtest: D3D12 debug layer).

## 10. Wave semantics design (2026-11-30)

A design, not an implementation (translator 19 is unchanged). 10.1 and the side classes of 10.0 are implemented in
translator 21 (shader8): 10.5 says how, where it differs, and the invariants for the audit. Material: `xl-scratch\wave` (`py\collect.py` refusal
offsets per class, `py\classify.py` / `py\shapes.py` the refused instruction and its neighbourhood over every distinct
blob, `py\csmodel.py` the model of every compute pipeline, `probe\`: a scratch copy of the translator with two UNSOUND
switches, `XS_PROBE_UNDEF` / `XS_PROBE_WW`, that accept the refused forms only to count what lies behind them; lowering
only, no host compiler). *Measured* below means one of these runs over the 28,139 recorded pipelines.

### 10.0 What the three classes are (measured)

| class (verdicts of 19,873) | pipelines | what it is | lowers completely once accepted (probe) |
|---|---|---|---|
| lane mask "does not hold one": a merge of three instructions | 1,104 (863 wave64, 241 wave32; 744 ps blobs) | the undef merge, 10.1 | 513; the rest stop next at a whole-wave section 187, 16-bit `image_load` coordinates 102, `image_atomic_umin` 79, `s_mov_b64 vcc, literal` 72, others 151 |
| same verdict: `s_mov_b64` into `s[104:105]` / `vcc` | 328 (gs 210, ps 118), 53 more into other pairs | a buffer descriptor copied into `s[104:107]`: no mask at all; the move has to carry the Desc view | not probed |
| same verdict: `s_orn2_b64` / `s_not_b64` | 48 | 64-bit logic of uniform masks (the wave32 forms exist since 14) | not probed |
| whole-wave section | 959 (586 ps blobs) | 10.2 | **0**: 706 stop at `v_cubema/tc/sc_f32` (cube lookups, `image_sample_l/_lz` on cubes), 133 at an immediate sampler word, 36 at a code-built descriptor, 83 elsewhere |
| compute in the wave model | 267 of 935 translated | 10.3 | (they translate; the cost is code size) |

Item 1 is worth about +510 pipelines at once. Item 2 is worth nothing until cube lookups exist (then up to ~850, with
the 187 behind item 1). Item 3 adds no pipeline; it is about four runaway compiles and 43 MB of HLSL.

### 10.1 The undef lane-mask merge: validity windows

**The code.** The cooker lowers a boolean phi to `D = (P & ~EXEC) | (new & EXEC)` (`s_andn2 D, P, exec; s_and` or
`s_andn2 T, .., exec; s_or D, D, T`; Mesa's `aco_lower_phis` is the public description: a predecessor without a value
gives an undefined operand). In 712 of the 744 blobs it is one prelude: a uniform four-way mode switch; two arms set
`P` to 0 / -1 and narrow EXEC, three reach the merge with EXEC untouched and `P` never written, so `P` holds a number
or two words of a buffer descriptor. `D` has exactly two uses: `L & D` (`s_not x, D; s_andn2 y, L, x; s_wqm exec, y`)
or `exec = L & ~D` after `s_mov exec, L`, where `L` is the live mask saved at entry. On the three arms `L` lies inside
EXEC (EXEC is `wqm(L)`, or was restored from a copy taken while that held), so every undefined bit, all of them
outside EXEC, meets a 0 of `L`.

**Decision.** Prove exactly that, by a forward data-flow over lane sets carried in the register views; refuse what it
does not prove. Not chosen: undefined bits taken as 0 (no argument: a number really used as a mask would depend on
the lane); a recogniser for the prelude (nothing would check the next shape); a backward demanded-lanes pass (same
power, but a second fixed point over symbolic sets); splitting the join per predecessor (the windows below say the
same inside the existing one-state-per-block lowering).

**State added to `State`** (lane and quad model). Names: EXEC, VCC, the constant 0, and the scalar registers that hold
a lane mask or uniform mask (pairs in wave64).
- `sub`: a set of pairs `a <= b`: every lane of a is a lane of b (lane model: `m<a>` implies `m<b>` in every lane).
  Must-facts: a join keeps the pairs both sides have. `a = b` below means both directions plus b's pairs for a.
- per mask register `valid`: `Full` (every mask today), or a set of *windows* `(r, q)`: the host's bit equals the
  console's in every lane of `r` that is not in `q` (`q` may be none).

**Transfer.** A write first copies (rows with `=`), then drops every pair and window naming the written register,
then adds. Narrowing in place (`s_and r, r, x`, `s_andn2 r, r, x`) keeps the windows whose `r` it is. Any instruction
not listed demands `Full` operands.

| instruction | `sub` | `valid` of the result |
|---|---|---|
| `s_mov d, a` | d = a | as a; every window naming a also holds with d in its place |
| `s_and d, a, b` | d <= a, d <= b | both Full: Full. a partial, b Full: Full if b <= r for a window (r, none) of a, else a's windows |
| `s_andn2 d, a, b` (a & ~b) | d <= a | a partial, b Full: (r, none) for each window (r, q) of a with q = b or q <= b; (b, none); a's windows. b partial, a Full: Full if a <= r for a window (r, none) of b, else b's windows |
| `s_or d, a, b` | a <= d, b <= d; with b <= a: d = a | the partial operand's windows (two partial operands: the common ones) |
| `s_xor`, `s_not`, `s_nand`, `s_nor`, `s_xnor` | none | the same |
| `s_<op>_saveexec d, a` | d = old EXEC; then EXEC as the row of `<op>` with operands a, d | a Full; or, and-forms, old EXEC <= r for a window (r, none) of a |
| `s_wqm d, a` | a <= d | a Full |
| `v_cmp* d` | d <= exec | Full |
| `v_cmpx*` | pairs `exec <= b` stay, the others naming EXEC go | |
| `s_cbranch_execz` taken (`execnz` not taken) | on that edge exec <= 0, hence r <= 0 for every r <= exec | |
| a vector instruction that selects by mask p | | p Full, or exec <= r for a window (r, none) of p |
| EXEC or VCC written, a mask read as a number, any wave or quad test of a mask | | Full only. A partial result leaves SCC unknown (`scc_known`: a read is refused as today) |

**Join.** `sub`: intersection. A register that is a mask (or uniform mask) on one side and anything else on the other
(today Conflict, or plain Data in wave32) stays a mask whose windows are those of the mask side (Full counts as every
pair) that are *vacuous* on the other side: `(r, q)` with `r <= q` in that side's `sub`, `(r, none)` with `r <= 0`.
No window left: Conflict as before. Two partial masks: the common windows. Sets only shrink, so the existing fixed
point still terminates. Skip edges take the same rule; with `exec <= 0` on them the windows prove the mask cases that
`gives_way` takes on trust today (count the programs that still need `gives_way` for a mask; the goal is none).

**Soundness.** Invariant at every point, for every execution and every lane i: (1) each pair of `sub` holds; (2) for
a mask register p: Full: host bit = console bit; window (r, q): equal if i is in r and not in q; (3) all other state
is equal, as before. Each row preserves it. Example `d = p & ~b`, p with window (r, b): for i in r outside b both
bits are p's bit, equal by the window; for i in b both are 0 whatever p holds. At a join a vacuous window names no
lane on that path. EXEC, SCC, numbers, selected vector values and every wave or quad test are computed from Full
masks, or by a lane inside a window, so no result depends on what the host variable `m<p>` holds elsewhere. The
emitted code does not change: on an undefined edge `m<p>` keeps what it has (zero at entry).
Worked example (ps de39fb7edecd28ca +0x9e4; 9b's 6dcb6ee29da344d1 has the same merge at +0xa28): `sub` has `L <= exec`
on the three arms (`s_wqm exec, L`; a save, `s_mov exec, L` and the restore keep it through the copy): the join gives `P` the
window (L, exec); `s_andn2 D, P, exec` gives (L, none); `s_or` and `s_not` keep it; `s_andn2 y, L, x` is Full because
`L <= L`. Second form: `s_mov exec, L` gives `exec <= L`, so `s_andn2 exec, exec, D` is Full. On the narrowing arms
`s_and_saveexec s, L` / `s_or_saveexec t, s` give `exec = s` again (the `s_or` row), which carries their windows.
Not the merge, but found beside it: 21 compute pipelines (six with 700 KB of HLSL each) are in the wave model only
because of 64-bit logic and selects on masks that are uniform on one path (step 6 below should free them: recount).

**Proofs.**
- Checker unit tests in `xshader_test`, programs assembled with the test's own encoder (no compiler needed): both
  title forms, wave64 and wave32, translate; each of these must be REFUSED: the merged mask ANDed with `wqm(L)` instead
  of `L`; `L` rewritten between its fact and the merge; EXEC widened (`s_or exec, exec, x`) on an undefined arm; the
  merged mask moved into EXEC; SCC of the merge branched on; a window that holds on one predecessor only.
- Bench `tests\gfx\undefmerge.hlsl` (+ `w32_undefmerge`): a pixel program with the prelude (root-constant mode 0..3,
  a per-pixel test under nested ifs in two arms, constants in the others, discard by the merged flag, then an
  implicit-LOD sample so that EXEC is `wqm(L)`), one draw per mode, pair and offline. If the SDK's compilers
  initialise the phi, the cook's `patch=` turns the initialising `s_mov_b64 P, 0 / -1` of the plain arms into `s_nop`
  behind a load into `P`'s registers (the title's situation, tied to the checked code words).
- `XS_UNDEF=0|1|2` sets `m<p>` on every undefined edge to false, true or the lane's parity: all three bit-identical
  to the reference in every mode (the theorem, observed on the GPU).
- Mutations (must fail): `undef_inexec` (the merge takes `P` inside EXEC), `undef_nolive` (the use without `& L`, with
  `XS_UNDEF=1`), `undef_swap` (new value and `P` exchanged), `undef_arm` (the -1 arm's constant read as 0).

**Risks.** A stale pair in `sub` is a wrong proof and a silently wrong picture: keep the kill rule dumb (every write
kills, then the row adds), print the facts with `XS_FACTS=1` (as `XS_DESC` does), have the diff audited. Forms outside
the table stay refused (32 blobs).
**Steps.** (1) `sub` and windows in `State`, `join`, the rows, `XS_FACTS`; (2) `mask_bit` and the mask readers ask for
Full or a covering window; new refusal "a lane mask that is undefined in some lanes is read there"; (3) unit tests;
(4) bench, `XS_UNDEF`, mutations; (5) recount, `py\cmp.py` for lost pipelines; (6) separately, each with its test:
descriptor pair moves (328 + 53), 64-bit logic of uniform masks (48, and the 21 compute pipelines), `s_mov_b64 vcc,
literal` as a number (the verdict "a constant other than 0 or -1": 103, and 72 behind the merge).

### 10.2 Whole-wave sections in the pixel stage: the solo quad and its vacant lanes

Translator 26 refuses the light loops described below. The per-pixel mask and range come from different buffers. Two pixels can share a mask word while their individual ranges exclude different light bits. The wave-wide range then changes which lights affect each pixel. A proof about the buffer producer is still needed.

**What the two consumers establish (lightloop, translator 29).** In PS `fa961672e1754007`,
root parameter 0 table index 18 supplies the first/last pair at +0xd40. The depth index is
clamped to 1023. Index 78 supplies a presence word at +0xd90 and the selected mask word at
+0xedc. Each cluster starts at 13 times its cluster index. Word `w` is at base + 1 + `w`.
The wave MIN and MAX select the words to visit. Within a word the shader clamps
`first - 32*w` to [0,31] and takes `min(last - first + 1, 32 - start)` bits starting there,
with an explicit all-ones case for width 32. The width uses the **total** span even for the
last word. A proof covering multiple words must follow that arithmetic.

In word zero, let a covered pixel A have endpoints [2,2], presence 1 and mask 0x24.
Alone it enters the body for light 2. With another covered quad whose endpoints are [5,5],
it also enters for light 5. The extra bit already belongs to A. At +0xf88 the shader tests
A's mask, then at +0xfb0 addresses a 512-byte record using the selected ID. Three FMAs at
+0x2394..+0x239c can update the RGB accumulators. The body uses the light record, shading
inputs and textures. Proving zero contribution requires their producer contracts, including
the floating-point effect of a skipped update. The gate alone proves a difference in visits.

PS `5fd10f37f73e0650` has a different gate. It visits eight word slots and OR-reduces
the eligible lanes' masks. For every contributing lane with word M, M is a subset of the
wave union U, so `M & U == M`. The ascending FF1 loop and local bit test give that lane
exactly its own IDs in order. This proves independence of its candidate sequence. The
shader distinguishes contributors from lanes executing in whole-quad mode before the
OR, then tests the original word. A helper can enter for a bit supplied by another quad.
A general lowering must account for any helper results used by covered pixels, scalar
state that survives an iteration, and side effects. This PS also has explicit cube samples
in the light body, including +0x4160.

The SDK's GPU overview identifies the rasterizer's quad packers and SPI wave launch,
and PIX exposes histograms of packer occupancy. The recorded pipeline packets give wave
width. None of these identifies the constituent quads of a particular pixel wave.
A host group can replay a **given** membership. Assigning screen tiles or host waves
to groups would add a membership assumption. Taking every cluster light would admit
light 5 in the solo case above. A sufficient producer invariant would put every set bit
of the pixel's effective mask inside its own interval, or prove extra visits observationally
inert throughout the body and subsequent export.

**GPU replay.** `tests/lightloop/replay.py` patches an SDK compute cook with byte-checked
sections of these three pixel programs from the local dump. One virtual wave per compute
group fixes membership for the experiment. The probe records the sequence of IDs passing
the original per-lane test. The body and its FP lighting calculation are outside the probe.
Run it with the shader run directory, pipeline dump directory and an external scratch
directory, under the project GPU lock. Each of 21 comparisons checked 4,096 integer outputs.
All six equality controls were bit-exact and all 15 negative controls produced differences.

On the RTX 5080 the solo reference differed at 100 wave32 outputs and 50 wave64 outputs.
An unrestricted range differed at 120 and 60. Endpoints [31,33] with mask words
0x80000000 and 7 admitted lights 31 through 34 in the native two-word loop.
For the OR-only loop, covered lanes matched the solo reference at every output. Observing
the helpers under partial coverage instead exposed 84 differences. Exact whole-shader
lowering must establish whether those helper values can affect an observable result.

A search of 2,680 compute blobs for an inline multiply by 13 and a buffer write
found three matches. Two load from the computed index. CS `7ae371c9641be746`
copies the first element of each 13-element record and ANDs each of the other
12 with a mask selected by its position in the record. Its typed output is root
parameter 1, table index 1. This gives a specific UAV to trace against the pixel
shader's index 78. Pipeline creation records alone do not link the views or
establish any depth-bin invariant.

**Translator 22 history**


**The code.** All 586 blobs are a clustered light loop scalarised with wave intrinsics. 426 blobs (367 of them
wave32) take `WaveActiveMin` / `WaveActiveMax` of a per-pixel word range and loop over it; inside, and directly in
the other 158, `WaveActiveBitOr` of the per-pixel light mask drives a find-first-bit loop in which each lane tests
its OWN bit (`v_bfe_u32` + `v_cmpx`) before it shades; the light's data is loaded once per wave by scalar loads. A
reduction is `s_or_saveexec d, -1`, `v_cndmask` (old EXEC ? value : identity), the cooker's network (`quad_perm`
twice, `row_half_mirror`, `row_mirror`, `v_permlanex16`, in wave64 a `v_readlane` pair), `s_mov exec, d`, and
`v_readlane` of lane 31 / 63.

**Why not the host's wave.** The reduction's value depends on which pixels share the console wave; the console's
rasteriser decides that and nothing here can know it. A host `WaveActiveMin` reduces over the HOST's wave: 32 lanes
of the driver's choosing, without helper lanes (defined so since SM 6.7, undefined before), while the console code
decides by its own EXEC whether helpers take part. A host wave is therefore neither the console's wave nor one the
console could have formed. 32 against 64 lanes is not the point; membership is.

**Decision.** Keep the quad model's wave and make it explicit: the console wave is **one quad at lanes 0..3 and
W - 4 vacant lanes** (never in EXEC: no pixel, no helper). The console forms such a wave (a draw that covers one
quad); the host's four invocations are exactly its lanes; helper and dead lanes are in or out of EXEC as the code
itself says; the section's instructions get their machine meaning, nothing is recognised. What that is exact for:
- always: the picture is what the console computes when every quad has a wave to itself;
- equal to the console's picture under ITS packing only if a pixel's result does not depend on wave membership. The
  light loop has that property through its data (a pixel's mask words outside its own range are 0; a lane acts on a
  light only by its own bit), which no translator can prove; the console's own picture would otherwise change with
  triangle order. `Reflection::wave_sections` counts the sections for the device module's log.
Loop ranges become the quad's own (never more iterations than on the console).

**State and rules** (quad model; the lane model of vertex-type stages the same with one real lane: 10 pipelines):
- per mask register and EXEC a *vacant bit* 0 / 1 / unknown, one for all vacant lanes: EXEC 0 at entry; compare
  results 0; constants 0 and -1 give 0 and 1; logic bitwise; moves and saveexec copy. `s_or_saveexec d, -1` makes
  EXEC's 1 and opens a section, the restoring move closes it. While EXEC's vacant bit is not 0, a branch, memory
  access, export, sample, compare or scalar-result instruction other than `v_readlane` is refused by name.
- per vector register a table `vac[4..W-1]` of *deferred expressions*: undefined (entry; anything computed from
  undefined), a constant, a scalar's value, `real(v, k)` (lane k of the quad's value of v at that instruction: a
  `QuadReadLaneAt` temporary), or op(expression, expression). Inside a section a vector instruction updates the real
  lanes as the quad model does today, and every `vac[j]` symbolically: operands lane by lane; `v_cndmask` by the
  mask's vacant bit; DPP `quad_perm`, `row_mirror`, `row_half_mirror`, row shifts and `v_permlane(x)16` by their lane
  arithmetic (a real lane that reads a vacant one takes its expression; a vacant lane that reads lane k < 4 takes
  `real(v, k)`). Outside sections vacant lanes are not in EXEC and the tables stay as they are.
- `v_readlane s, v, n`: n < 4 is `QuadReadLaneAt`; else the expression `vac[n]`, turned into IR on demand (memoised;
  op(x, x) of an idempotent op is x; integer constants fold): about a dozen statements per network. An undefined
  expression that reaches a real lane or a scalar: refused.
- `v_readfirstlane` and constant lane masks follow the same wave (bit k of the constant for real lane k).

**Soundness.** Every rule is the instruction's machine meaning for that wave. Assumed: a lone quad sits at lanes
0..3 in the host's quad order (section 4 for the order; the networks do not depend on the position); a vector value
never computed for a lane is undefined on the console too; `QuadReadLaneAt` returns a helper or dead lane's value
(5.1a relies on it already).

**Proofs.**
- `tests\gfx\wavequad.hlsl` (+ `w32_`), packing-SENSITIVE on purpose: targets hold `WaveActiveMin/Max/BitOr/Sum/
  CountBits` and `WaveReadLaneFirst` of per-pixel values, before and after a discard and under a branch; the
  `XL_HOST` reference spells each as a quad reduction (`QuadReadAcross*`) with the active flag the console listing
  shows (`!IsHelperLane()` where the code reduces outside whole quad mode).
- `tests\gfx\wavelights.hlsl`, packing-INDEPENDENT: the light loop over a mask texture. Reference 1 is the plain
  per-pixel loop, reference 2 the host's own wave intrinsics; all three bit-identical.
- Mutations (must fail on wavequad): `wq_own` (reduction over the own lane), `wq_noident` (inactive real lanes not
  replaced by the identity: the partly covered quads on triangle edges show it), `wq_vacant0` (vacant lanes 0 instead
  of the identity), `wq_helpers` (helper lanes forced into, and out of, the reduction), `wq_lane` (`v_readlane 31`
  taken before the last network step).
- Unit test: the wave32 and wave64 networks through the table against a small reference interpreter in
  `shader_test.cpp` (64 lanes as arrays, lanes 4.. inactive, random values).

**Risks.** Equality with the console's packing rests on the title's data. The gain is 0 until cube lookups (`v_cube*`
+ cube sampling) exist: that class comes right after and needs its own note (seams, face selection).
**Steps.** (1) vacant bits and section state; (2) the expression table with the DPP / permlane rules; (3)
`v_readlane`; (4) tests, mutations, the unit test; (5) recount.
**Not this mechanism:** `v_writelane v, s, n` / `v_readlane s, v, n` on a register that nothing else touches (489
pipelines first refused there, 20 more behind item 1) is the cooker spilling scalar registers into lanes of a spare
vector register (halves of a saved EXEC among them). That is a scalar cell per (register, lane) carrying its own
`RegView`, exact in every model and for every wave; lower it so, before anything in this section.

### 10.3 The wave model's code size

**Measured.** 267 compute pipelines run in the wave model: 43.3 MB of HLSL, 162 KB on average, twelve above 650 KB.
Groups: 8x8x1 120, 64x1x1 69, 32x1x1 20, 16x16x1 13, 4x4x4 10, 256 threads 10, 1024 threads 8, others 17. Native
wave64 237, wave32 30. Why not the lane model (first refusal when forced): a mask or EXEC as a number 64 (the
wave-optimised atomic add: one lane adds `bcnt(exec)`, every lane takes the base plus `mbcnt`), DPP reductions and
prefix sums 66, whole-wave sections 34, LDS order 33, `v_mbcnt` 21, population counts 21, mask-view gaps 21 (10.1),
fixed-lane accesses 7. Apart from those 21 these are real wave semantics, and a compute wave is known to the title
(threads in order; it computes `thread >> 6`), so "each lane alone" is not a legal wave here as the lone quad is.
Runaway `78a7916ffecf6bc3`: 9,152 bytes native, 1024 threads, a histogram (25 population counts of compare masks,
per-wave counts through LDS, sums behind the barrier); 377 KB of HLSL, 478 lane loops over 40 arrays, 56 gated
blocks, no loop. DXC takes 1.7 s for 201,972 bytes of DXIL, and 229,432 bytes when the lane loops' bound is not a
constant: DXC does not unroll them; the explosion is the driver's (suspected, not shown: 478 loops unrolled 64 times,
40 x 64 array elements split into values that merge at every block). About 850 of its instructions (401
`v_readfirstlane`, 200 `ds_read_b64`, 196 `ds_write_b128`, moves) appear to carry one value for the whole wave.
`2a4619ed4ab614c7` (twelve wave-optimised atomic adds): 665 lane loops, 770 gated blocks, 61 loops, 48 arrays.

**Decision.** One cross-lane model stays: a host thread runs a console wave (exact by construction; the host's wave
size plays no role). Its code shrinks by the four changes below, each a re-expression of the same semantics, checked
by the bench that already runs every compute test in both models. No wave model on host waves:
- `[WaveSize(64)]` is rejected on this GPU (lane count 32..32). Two 32-lane host waves per console wave must exchange
  every mask, `v_readlane` and `v_readfirstlane` through group-shared memory. A group barrier per exchange is legal
  only while all waves of the group run in step (one console wave per group; the XCL notes report NVIDIA hangs with
  such barriers), and a spin on arrival counters is a GPU wait on a value nobody guarantees (CONTRIBUTING.md; a miss resets
  the user's desktop). D3D12 defines neither which threads share a wave nor that waves are full. Wave-size ranges
  (SM 6.8) choose among sizes the hardware has; they add none.
- Revisit only on a measurement: a wave-model program above 0.5 ms of GPU time per frame (`XL_D3D_GPU_TIMING`) after
  the changes. Then, for groups of one console wave only: a thread per lane, exchanges at group barriers, every
  wave-wide branch that guards an exchange being an exchange itself. A design of its own: section 11 (measured need:
  hang4; it also covers groups of several console waves).

**The four changes.**
- **A. Active-lane iteration.** A lane loop visits the set bits of a snapshot of EXEC (find-first-bit) instead of
  `l < 64` with a guard per statement; compares still clear their mask first; `v_cmpx` reads the snapshot and writes
  the live EXEC. Same statements, same lane order. The trip count is data: no compiler can unroll 64 times or split
  the arrays by constant index, and inactive lanes cost nothing.
- **F. Fusion and loop locals.** A scalar instruction between two vector runs of a block moves in front of the fused
  loop when neither side reads what the other writes (masks, SCC, lane reads, memory). A vector register written and
  last read inside one loop is a loop local; the array remains for values that cross a loop. Arrays written before
  they are read are not zeroed.
- **U. Uniform overlay.** A vector register written from wave-uniform operands (scalars, constants, uniform
  registers, an LDS or buffer read at a uniform address) under EXEC = e is the pair (value u, mask e) laid over its
  array: lane l holds `bit(e, l) ? u : v[l]`. e is a name in `sub` (10.1; a copy of EXEC). A reader whose EXEC is
  inside e uses u and stays uniform: no loop. `v_readfirstlane` under a non-empty EXEC inside e is u; a uniform
  store is one store if EXEC is not empty. Any other access first flushes the overlay into the array (one loop over
  e), as does a block end in front of a join.
- **S. Structured control flow** (5.3's plan; all models): `if / else / while` from the dominator tree where the graph
  is structured (the cooker structurises non-uniform flow), `next` gating only for the rest. The two graphics
  runaways are lane-model programs without arrays, so they point here; they are not in the recorded dump under the
  device module's names, and step 0 has to fetch them.

**Proofs.** The bench as it is, plus `tests\uniwave.hlsl` in both models and code sources: a histogram with per-wave
counts through LDS and uniform reads (groups of 1 and 16 waves), a uniform value overwritten per lane under a
narrower EXEC and read after EXEC is restored, `WaveReadLaneFirst` under a partial EXEC. Mutations: `uni_stale` (no
flush before a per-lane write), `uni_wide` (u used by a reader whose EXEC is not inside e), `uni_empty` (a uniform
store with EXEC empty), `act_all` (all lanes visited, guard dropped), `fuse_live` (a loop local that is live out),
`fuse_order` (a scalar instruction moved across a mask it reads), `cf_else` (an else arm on the wrong test).
`structcheck.py` stays the check that every instruction appears once and in order.
**Steps.** (0) `xshader_gputest --compile-only <dxil> --mem-cap <MiB> --seconds <n>`: pipeline creation in a child
process under a job-object memory limit (a GPU job for the one-at-a-time rule); baseline for the two compute
runaways, `2a4619ed4ab614c7` and the two graphics ones: peak memory and time. (1) A; (2) F; (3) S; (4) U; after each,
step 0's numbers and the bench. (5) `Reflection::lane_loops`, `arrays`, `gated_blocks`, so the device module can
order heavy compiles. (6) Remove the cache's runaway list, recount. Accepted when all five compile inside the device
module's hard limit (1024 MiB) and 60 s; DXIL sizes before and after go into section 9.
**Risks.** The driver's behaviour is unknown until step 0 runs: A changes the loop shape only, so if array splitting
is the cause, F and U carry the result. U adds state to the lowering; S can attach a block to the wrong construct:
both are covered by running every test in both models and by the mutations above.

### 10.4 Order of work

1. 10.1, then an audit of the diff (soundness: a wrong fact is a wrong picture nobody sees).
2. The neighbours found on the way: descriptor pair moves into `s[104:107]`, 64-bit logic of uniform masks, `vcc`
   literals, spill cells (`v_writelane` / `v_readlane`): about 1,000 pipelines are first refused at one of them.
3. 10.3: step 0, then A, F, S, U.
4. 10.2, then cube lookups: about 850 pipelines together.

### 10.5 Implementation of 10.1 (translator 21, shader8) and the invariants the audit should check

Implemented in `lower.cpp` (lane and quad model only; the wave model is unchanged and a refusal here is a `cross_lane`
refusal, so a compute program falls back to the wave model as before). `XS_FACTS=1` prints the facts after every
instruction and at every block entry, `XS_FACTS=2` also every join (both sides).

**Representation** (`struct State`): `sub` (sorted `a << 8 | b`), `win` (sorted `p << 16 | r << 8 | q`). Names: a scalar
register holding a lane mask (the low register of a wave64 pair) or a uniform mask, VCC (106), EXEC (126), `kZ` (the
empty mask). `p` is a register (a lane mask keeps windows on both registers of its pair; a number per dword), `kScc`,
or `kLb + r`: the lane-bit reading `m<r>` of a uniform mask r, kept apart from its number (wave32 P registers are
uniform masks on one path and any number on another: the number is exact everywhere, the lane bit is not).

**Differences from the design** (each a restriction or a necessity found on the title's code):
- Data (numbers) carry windows too: a number on one path and a descriptor, pointer, entry value or conflict on the other
  is joined as a partial number (the scalar form of the merge, see below). Partial SCC comes from `s_cmp*` /
  `s_bitcmp*` of partial numbers and may only be read by `s_cselect` (result: SCC's windows with the operands').
- Rows added: `s_orn2 d, a, b` (a | ~b) with a partial, b exact: exact if b <= r for a window (r, none) of a (the
  title's `s_orn2_b64 s[60:61], s[62:63], s[60:61]`); `s_cselect`; `v_cndmask` by a partial mask: allowed when EXEC <= r
  for a window (r, none) (no result windows: the lanes that write are exact).
- Copies: `s_mov` and `saveexec` (d = old EXEC) also restate every window naming the source with d in its place
  (`add_copy`), and narrowing writes (`v_cmpx`, a compare into EXEC, `s_and_saveexec`, `s_andn1_saveexec`, the
  andn1 wrexec, `s_and` / `s_andn2` in place) keep the windows whose r is the narrowed name (`keep_narrowed`).
- A uniform mask computed on the number path (both operands uniform masks or 0 / -1) gets its lane bit `m<d>` from
  its number (`set_umask`): the rows run a second time on the operands' lane bits (`rows_lb`), and the lane bit is at
  most as exact as the number.
- Termination: vacuity joins can revive a register an earlier join made a conflict, so entry states are not monotone with
  them. If they have not settled after 12 passes, `run` lowers again from the entry without them (`facts_strict`:
  translator 20's joins). 10 title pipelines take that path (all translated before).
- Skip edges: the trust of `gives_way` (a register whose view differs on an "EXEC empty" edge takes the other path's)
  is kept, and extended to registers that are partial on the skip side only (`skip_partial`; since the audit only
  where the other side holds a number or a mask, never a descriptor word or a pointer): what a conflict there did
  before translator 21. The windows do not replace that trust; they never build on a partial value of a skip side.
  **Measured (audit, F7): the trust carries 494 of the 506 pipelines translator 21 added** (`skip_partial` off: 264
  pipelines lost, 33 of the 506; `gives_way` off for mask and uniform-mask results: 723 lost, 471 of the 506; both:
  1,015 lost, 494 of the 506; 252 pipelines that translated before 21 need the mask trust too). Their title prelude
  (ps ddb47616c265b07c +0x188..+0x258): `s_and_saveexec S, m; s_cbranch_execz R; ...; P1: s_mov P, c; R: s_mov exec, S`:
  at R the skip side holds P undefined and `gives_way` makes it the other side's uniform mask. Right by hand (on the
  skip path EXEC was empty and `s_mov exec, S` restores a mask that holds L, so P's undefined bits lie outside EXEC
  and L), shown on the GPU by `tests\gfx\undefskip.hlsl` (+ `_m2`), but not proven by the windows. A real proof
  (vacuity at the skip join from the skip side's `exec <= 0`; `add_copy` restating windows in the q position too; "q may
  grow" for `s_or_saveexec`) is open.

**Invariants and where each is enforced** (the audit's list):
1. *Every pair of `sub` holds for the console's values.* Added only by `facts_rule` (one row per instruction, from the
   state BEFORE it) and by `skip_edge_state` (EXEC <= 0 and r <= 0 for r <= EXEC on an `s_cbranch_execz` taken /
   `execnz` not-taken edge). Each added pair marks its ends as "after" (a result) or "before" (an operand, or a name copied
   from the pre-state); `facts_after` drops a pair whose "before" end the instruction writes (`NewPair`).
2. *A write kills every fact that names the written register.* `facts_after`: the written registers are the decoded
   destinations (with the full pair for mask and 64-bit kinds, EXEC for `e`/`E`/`X` results) plus every named register
   whose view changed (`fact_snap`, taken in `facts_precheck`); a name is killed by a write of its register or of the high
   register of its pair. `s_swappc_b64` (the fetch routine lowered inside it) clears `sub`. The register's own windows
   go only when it is written itself (`written_p`); a register that loses its last window without being written becomes
   a conflict (`facts_conflict`; for `kLb` keys: no longer a uniform mask), never exact.
3. *Only listed readers see a partial value.* `facts_precheck` refuses any other instruction that reads a partial
   register (sources, a destination that SOPK / `s_cmov` / `s_bitset` read, MIMG addresses, resource, sampler and offset
   registers), both readings where the operand kind does not say which (`M`, `q`, `X`: number and lane bit); `use_scc`
   refuses a partial SCC except in `s_cselect` (`scc_partial_ok`); `vcc_bit` refuses a partial VCC (every lane-mask
   reading of VCC, branches included). `v_interp_*` are skipped (their scalar-looking fields name attributes).
4. *A listed reader's result is exact only where the row proves it.* `facts_rule` computes the result's windows from the
   operands' windows (the lane path reads a uniform mask's lane bit: `valid_op(.., as_mask)`), and `facts_after` drops
   windows whose names the instruction writes; a uniform mask's lane bit is at most as exact as its number (`m<r>` is
   computed from `s<r>`; `facts_after` copies the number's windows onto the lane-bit key, and `rows_lb` applies the row
   to the operands' lane bits, so a uniform mask that was a plain number on some path cannot become exact by a move or
   by logic). A partial result leaves SCC unknown (in the quad model SCC is any lane of the quad).
5. *EXEC is always exact; VCC is exact as a lane mask.* `facts_after` refuses a partial EXEC, a partial VCC that is a lane
   mask, and a partial value in any register other than s0..s105, VCC (as a number) and SCC (M0 above all).
6. *Joins keep only what holds on every path.* `join`: `sub` is the intersection; a register's windows are the common
   ones of both sides (a side where it is exact counts as every window); a lane mask or number on one side and anything
   else on the other keeps the windows of the valid side that are vacuous on the other (`vacuity_join`,
   `vacuous_windows`: (r, q) with r <= q there, (r, none) with r <= 0 there; names that are masks on both sides only);
   a uniform mask on one side and another number on the other keeps its number exact and its lane bit with vacuous
   windows. `facts_sanitize` drops facts naming registers that are no longer masks after the join. Sets only shrink
   over the passes (the fixed point of `run` terminates as before; a conflict revived by a later path is checked against
   the facts of every path joined so far).
7. *The emitted code does not change for the facts:* an undefined path leaves `m<p>` / `s<p>` as they are (variables
   are initialised at entry; DXC sees no undef). Proven on the GPU by `undef_garbage` (the undefined value forced to true:
   the picture does not change).

**Proofs.** `tests\gfx\undefmerge.hlsl` (+ `_m1`, `_m0`: the three kinds of arm) and `w32_undefmerge*`: the title's
merge sequence written by the cook's patch= over an own pixel program (wave64: EXEC = wqm(L & D); wave32: EXEC = L & ~(~D)
after `s_mov exec_lo, L`), all bit-identical. Mutations in `tests\negative.sh`: must fail `undef_arm`, `undef_swap`,
`undef_inexec`, `w32_undef_arm`, `w32_undef_inexec`; must pass `undef_garbage`, `undef_garbage_m0`, `w32_undef_garbage`;
must be refused by the translator `undef_nolive`, `w32_undef_nolive` (the use without `& L`: the undefined bits reach
EXEC). Not done from the design: the checker unit tests in `xshader_test`, `XS_UNDEF` (replaced by the `_garbage`
mutations).

**Soundness audit of shader8 (Fable, 2026-11-30; `xl-scratch\audit-shader8\FINDINGS.md`) and its fixes (translator 22,
shader9).** Five holes, each a sequence translator 20 refused and 21 translated with a false "exact" fact; no title
pipeline relied on any of them (the fixes lose none):
- F1: number-path rows (`s_and` / `s_andn2` / `s_orn2` shortcuts, `nop`) read a register's name as a lane set although
  it is a uniform mask on one path only (U: a uniform mask on one path, another number on the other). Fixed: on the
  number path a uniform mask whose lane-bit key `kLb + r` has windows is no name.
- F2: `s_wqm_b32` reads `m<U>` while its operand kind is a number, so only the number was checked. Fixed: both readings
  are checked for `s_wqm_b32`.
- F3: a join took over the high dword's uniform-mask flag (`umask == 2`) without a window. Fixed (both joins): the pair's
  lane bit `kLb + (i - 1)` must have vacuous windows on the other path and the low dword must still be a uniform mask,
  else the flag is dropped.
- F4: the rule read `vcc_hi` as a number where the lowering (`is_mask`) reads it as a lane mask (32 lanes). Fixed: the
  rule's lane path includes `vcc_hi` holding a lane mask in a 32-lane program.
- F5: a spill slot laundered `m<U>` (slots carry no windows). Fixed: `v_writelane_b32` checks both readings, so a uniform
  mask with a partial lane bit is not spilled.
- F6: `skip_partial` gave way to descriptor words and pointers too (wider than documented). Fixed: numbers and masks only.
Proofs: the five sequences are "must be refused" runs in `tests\negative.sh` (`audit_numshort`, `audit_wqm32`,
`audit_umask_hi`, `audit_vcchi`, `audit_spill`; translated by 21, refused by 22); `tests\gfx\undefskip.hlsl` (+ `_m2`,
the title's narrowing arm behind an execz skip) bit-identical, mutations `undefskip_arm`, `_allt`, `_skip` fail,
`undefskip_garbage` passes. M1: the `_m1` runs use bit pattern 39 (with 165 every quad is mixed and no execz edge is ever
taken in the quad model). Not fixed (minor, documented in the findings): M2 (pair-name facts from 32-bit instructions in
a 64-lane program), M3 (`descriptor_edit` does not end a MaskLo below it), I1 (missing but harmless facts).

**The scalar form ("different things on different paths", 434 gfx + 47 cs at translator 20).** The soundness argument
carries over unchanged: a scalar register is a per-lane variable in the lane model, and the invariant "host equals
console in the lanes of r outside q" is the same statement for a number as for a lane bit; every row is a per-lane
function of its operands. So the same mechanism covers it (partial numbers, partial SCC, `s_cselect`, `s_orn2`), and it
does translate the forms where the number meets a mask before any branch. It does NOT cover the title's main shape
(ps c4c5fff003a31c5b +0x3318): the number (s84, s85, s74: loaded on one path, a heap sampler on the other) is used after
`s_cbranch_scc0` on SCC of `s_andn2_b64 s[60:61], exec, s[60:61]`, where s[60:61] was the path's uniform flag and is
overwritten in place by `s_orn2_b64 s[60:61], s[62:63], s[60:61]`. Proving it needs (a) facts about values rather than
registers (the flag survives its register being reused) and (b) branch-edge facts: SCC = (x != 0) with x <= flag and
the flag uniform gives "flag = all lanes" on the taken edge, which makes every window (flag, none) exact there. Both are
extensions of this mechanism, not a second one; not done.

### 10.6 Cube maps (translator 22, shader9)

Translator 26 refused every cube sampling form. Two face addresses can reconstruct the same edge direction, a heap descriptor can select a cube array, and the sampler can disable wrapping between faces. Translator 54 answers each of the three and translates level and level-0 sampling again (10.8). Separate cube ALU instructions translate (since 54 also in the wave model, behind XS_IMAGES_WAVE). A known IEEE or output-denormal mode suppresses a cube output modifier. A packet with both disabled can scale a face ID exactly because it is an integer from zero to five. Modified coordinates in this mode still refuse.

**Translator 22 history**


**The code.** The console compiler projects a direction itself and hands the texture unit face coordinates: `v_cubeid_f32`,
`v_cubesc_f32`, `v_cubetc_f32`, `v_cubema_f32` of (x, y, z), `v_rcp_f32 abs(ma)`, then u = sc * rcp + 1.5 and
v = tc * rcp + 1.5 (an unfused `v_mad_f32` / `v_mac_f32`), so u, v lie in [1, 2], and `image_sample_* dim:CUBE` takes
(u, v, face). The title's dumped programs (`xl-scratch\shader9\cubescan.txt`, all 21,509 native blobs): 20,284 of each
`v_cube*`, `image_sample_lz` 11,525 and `image_sample_l` 8,225 on cubes, `image_sample_d_cl` 272, `image_sample_d` 64; no
implicit-level, bias, comparison or gather on a cube; 44 with 16-bit addresses, 101 with 16-bit results. Constant
coordinates occur too (a fixed texel of face 5: `[1.995, 1.995, 5.0]`). Vertex and compute programs use `v_cube*` as well
(a hash of a direction in a vertex program; `image_sample_lz` in compute).

**Lowering.** The four instructions are what the instruction set says (`CubeId/Sc/Tc/Ma`, emitted as `xl_cube*`: z is the
major axis when |z| >= |x| and |z| >= |y|, else y when |y| >= |x|, else x; a sign test is `< 0`; ma = 2 * major). A cube
sample becomes the host's `TextureCube` with the direction rebuilt from the face coordinates: s = 2u - 3, t = 2v - 3
(exact for u in [0.5, 4)), and the face's axes with the major component +-1 (`xl_cubedir`, `xl_cubevec`). The host then
computes s / |1| exactly, so its face coordinate (s + 1) / 2 is u - 1 bit for bit: the host's cube unit receives exactly
the console's face coordinates, whatever arithmetic produced them (rcp, rounding, constants). The face is taken as the
integer part of the third coordinate (v_cubeid's values; a non-integral face or a cube array, 8 * slice + face, is not
modelled: cube-array views keep their kind and are refused at the kind check). Forms: level and level 0 only. Refused by
name: gradients, implicit level, bias, comparison, gather, `image_get_lod` and 16-bit addresses on cubes, and every cube
lowering in the wave model (no test material for the compute bench, which has no texture views).

**Gradients refused, measured.** The console compiler's `SampleGrad` on a cube projects each gradient vector with
`v_cube*` of THAT vector (its own major axis), then (|M| sc(g) - sc(d) ma(g) / 2) / (2 M^2) per face coordinate. Mapped
exactly onto the host (gradient (2 du, 2 dv) along the face's axes, no major component), and compared with the host's
2D-array sampling of the same texture at the same face coordinates and the same face derivatives (point within a level,
linear between levels): 252 of 21,005 pixels differ, all on single faces away from edges (LOD 0..5, any anisotropy).
The host's cube level of detail is a different function from its 2D one for the same face derivatives, so the host's
cube unit is no model of the console's there; the 336 instructions stay refused until a measurement of the console
exists. Also found: the host's cube and 2D-array units choose different texels when a point-sampled coordinate lies
exactly on a texel boundary (the bench's vertex directions), which is why the 2D-array reference only checks
interpolated directions and the vertex values are passed flat.

**Found on the way (translator 21 bug, fixed in 22).** The LOD clamp (`_cl`) was dropped by every form except the
plain implicit sample: `image_sample_d_cl`, `_b_cl` and `_c_cl` translated as `SampleGrad` / `SampleBias` /
`SampleCmp` without it. 22 passes it (the clamp argument after a zero offset, none on cubes). Comparison sampling with a
level, bias or gradients and gathers with a level, bias, gradients or clamp were translated without those operands too;
22 refuses them by name (the host has no such forms before SM 6.8).

**Proofs.** `tests\gfx\cube.hlsl` and `w32_cube.hlsl` (wave64 and wave32 pixel programs, container pair and offline):
t0 directions from the pixel position whose projection is exact on the console (|major| a power of two, other
components multiples of |major| / 4, ties among them), sampled trilinear at levels 0..6 and point at level 0, against
the host's own cube with the same directions; t1 (`cubea`: the reference gets a 2D-array view of the same texture)
interpolated directions with arbitrary bits, point sampling at integer levels and point-within / linear-between at
fractional levels, against the reference's own projection from the instruction set's formulas; a vertex program samples
the cube at level 1 (lane model, values passed flat). All four targets x 21,005 pixels, 0 differ, all four forms.
Mutations (`tests\negative.sh`, must fail, they do): `cube_swap` (u and v exchanged) 50,342 + 40,104 + 33,258 + 23,302
values, `cube_face` (+Y face's T inverted) 6,072 + ..., `cube_scale` (s = u - 1.5), `cube_sc` (x-major S sign),
`cube_ma` (no factor 2), `w32_cube_face`. Must pass: `cube_tie` (z no longer wins ties): at a tie the face coordinate
lies on the shared edge, the rebuilt direction is a tie again and the host resolves it itself, so sampling cannot see
the order; it matters only to code that uses `v_cube*` values otherwise (the vertex hash above), where the order is the
instruction set's text, not a measurement.


### 10.7 Implementation of 10.2: whole-wave sections over the solo quad (translator 22, shader9)

Translator 26 replaces the historical solo-quad implementation below. The section must lie in a prefix with no prior conditional branch or possible loop re-entry. A full-width constant section may only move constants, swap registers initialized in the section, take a minimum or maximum of identical known f32 values with a proven bit result, or execute scalar NOPs before restoring the original saved register in the same basic block. Those writes agree in every native lane. A fixed-lane read immediately after restore can therefore use the proven value. Every other body, including the reduction networks, needs a separate packing proof. The reflection count is taken from the final pass.

**Translator 22 history**


Implemented in `lower.cpp` (`ww_*`, `vx_*`, `vac`), quad model only (pixel stage); the lane model of other stages still
refuses `s_or_saveexec -1`, and compute keeps the wave model.

**What the title's sections are** (checked on its listings): `s_or_saveexec_b32/b64 d, -1`; `v_cndmask_b32 v, ident, x, d`
(the identity of the reduction for lanes outside the old EXEC: 0 for OR / MAX / ADD, -1 for MIN / AND); a network of
`v_<op> v, v, v` with DPP `quad_perm:[1,0,3,2] fi:1`, `quad_perm:[2,3,0,1] fi:1`, `row_half_mirror fi:1`, `row_mirror fi:1`
(the SDK compiler's own programs: `dpp8` steps and `row_mirror bound_ctrl:1`); `v_permlanex16_b32 t, v, 0, 0` and
`v_<op> v, v, t`; in wave64 `v_readlane s, v, 0` and `v_<op> v, s, v`; the move of d back into EXEC; `v_readlane s, v, 31`
(wave32) or `v_readlane s, v, 63` (wave64, read inside the NEXT section in the title: ps 01be3cad8b7c2295 +0x2754).
WaveActiveCountBits is not a section (`s_bcnt1` of a compare mask): refused as before ("population count of a lane mask").

**Model.** The console wave is one pixel quad at lanes 0..3 and W - 4 vacant lanes (10.2's decision). Real lanes are lowered
as always (one host thread each, EXEC = every lane of the quad inside a section, helpers included, as the machine does).
Vacant lanes are lowered symbolically: per vector register written in the section, an expression per vacant lane over
constants, values captured at an instruction (a real lane's value as `QuadReadLaneAt(v, k)` at that point, a scalar's
value) and the operation of two expressions (or, and, xor, add, unsigned / signed / float min and max, float add);
integer constants fold, `op(x, x)` of an idempotent op is x, an integer op with its identity is the other operand (no
float folding: `min(NaN, +inf)` is not NaN). Rules:
- `v_cndmask` by d (EXEC from before the section, 0 in every vacant lane: vacant lanes are never in EXEC outside
  sections) gives the vacant lanes the "false" operand; by any other mask: undefined.
- DPP and `v_permlane(x)16` (constant selectors) read operand 0 from the source lane: for a real lane a source lane
  0..3 is `QuadReadLaneAt`, a vacant one is its expression turned into statements (memoised), chosen by the quad lane
  index; for a vacant lane a real source is a capture. An out-of-range DPP source with `bound_ctrl` reads 0; without it
  the lane keeps its value (vacant lanes) or is refused (real lanes).
- Any other vector instruction: real lanes as always, vacant lanes of its destinations undefined. An undefined value that
  reaches a real lane or a scalar is refused ("a vacant lane that holds no defined value ...").
- `v_readlane s, v, n` (n constant) in a block where a section was opened: n < 4 a quad lane, else the expression.
- Inside a section: no branch, no memory access, export or interpolation, no compare or lane-mask write, no EXEC write
  other than the closing move, no `v_writelane`; a section must end in the block it starts in, and the tables are dropped
  at every block boundary (a later read is refused). Scalar instructions and scalar loads are allowed.
- `Reflection::wave_sections` counts the sections, so the device module can log which pipelines rely on the solo-quad
  packing (exact when every quad has its wave to itself; equal to the console under its own packing only when a pixel's
  result does not depend on which pixels share its wave, which the title's light loop has by its data, 10.2).

**Proofs.** `tests\gfx\wavequad.hlsl` (+ `w32_`): BitOr, Min, Max, Sum, BitAnd, float Max, ReadLaneFirst of per-pixel
values, under a branch that differs inside quads, and with discarded pixels (the SDK compiler moves the discard to the
start, so the discarded pixels are out of EXEC for every reduction; the reference follows the listing); the reference
spells each as a quad reduction over the pixels in EXEC (no helpers, no discarded, inside the branch). Pair and offline,
wave64 and wave32, 3 targets x 18,003 pixels: 0 differ. `wavequad_t` / `w32_wavequad_t` (offline): the title's DPP controls
(`quad_perm` + `fi`, `row_half_mirror`, `row_mirror fi`) and readlane lanes (0 then 63 after the restoring move; 31 after it)
written over the first reduction by the cook's `patch=`: 0 differ. Mutations (all fail): `wq_noident` (the MIN identity
select dropped) , `wq_helpers` (old EXEC taken as every lane), `wq_own` (first quad step left out), `wq_vacant` (the vacant
lanes read as 1 instead of OR's identity), `wq_vacant0` (MIN's vacant lanes 0), `wq_quad` (lanes 0 and 1 of quad_perm
exchanged). Not done from 10.2's list: the packing-independent `wavelights.hlsl` and the interpreter unit test.

### 10.8 Cube maps, gather offsets and 16-bit 3D / array images (translator 54, branch images)

**Cube sampling: what is translated.** `image_sample_l` and `image_sample_lz` with `dim:CUBE` (the title's forms: 11,525
and 8,225 instructions; 30 and 975 programs were refused by name under 48), 32-bit addresses, also with d16 results, in
every stage and in both execution models. The lowering is 10.6's: the host's `TextureCube` receives the direction on the
console's face with the major component +-1, s = 2u - 3, t = 2v - 3, so the host's face coordinates are exactly u - 1 and
v - 1 (both subtractions are exact for u, v in [0.5, 4), the host divides by 1). What translator 26 found unproven is now
proven before the sample is lowered (`cube_checks`, `cube_face_proven`):
- **Face and arrays.** The face register's last write in the sample's block must be `v_cubeid_f32` (no output modifier,
  clamp, SDWA or DPP) or a move of the float constant 0..5. Its value is then an integer face of slice 0. A cube-array
  program adds 8 * slice to it (ISA 8.2.4, `face_id = slice * 8 + face`; Mesa `ac_nir_lower_tex_coords.c` builds the
  same `ffma(slice, 8, id)`), so its face is no such value and it is refused ("face is not v_cubeid's"); a face that is
  not an integer has no defined texel and is refused the same way. The translation therefore never addresses a slice
  other than 0, and the declaration is `TextureCube`. The device module binds the title's view: a cube-ARRAY view at a
  `TextureCube` binding would be a view-kind mismatch like any other (section 0, typed resources), and the console reads
  its first cube for these programs too.
- **Wrap.** The host's cube filtering is always seamless; the console's is seamless when S# word 0 bit 28
  (DISABLE_CUBE_WRAP: "disables seamless DX10 cubemaps, allows cubemaps to clamp according to clamp_x and clamp_y") is
  clear. A constant (immediate or static) sampler with the bit set is refused at translation; a cube sample through a
  runtime sampler lookup is refused (its words are not known); heap and table samplers come from `CreateSamplerX`, and the
  device module counts those made with `D3D12XBOX_SAMPLER_FLAG_DISABLE_CUBEMAP_WRAP` (`d3d12_xs samplers with the
  console's cube wrap disabled`, printed at exit; the only way a translated cube sample can differ there).
- **Face selection and ties.** `v_cube*` are the ISA's definitions (z before y before x at ties, a NaN compares false,
  "< 0" makes -0 positive, ma = 2 * major), now also in the wave model. The rebuilt direction is strictly inside the face
  for u, v in (1, 2), where the host must choose the console's face. On an edge (u or v exactly 1 or 2) the rebuilt
  direction is a tie; the host resolves it by D3D's order, which is the ISA's (D3D 11.3, 7.18.7: "In the case of a tie,
  the following precedence should occur: Z, Y, X"). Where the console's face wins that order (Z faces always, Y faces
  against X), the host samples the console's face at the console's coordinates. Where it loses (X faces on all four
  edges, Y faces on their edges with the Z faces), no direction gives the host that face at that coordinate. For
  CONSTANT coordinates this is decided at translation: such a point, and any constant point outside the face, is refused
  ("on an edge the face loses, or outside it"; `wave_cube_checks.py` edge_nx refused, edge_py translated). For computed
  coordinates it can happen only when the console's own rounding of `sc * rcp(|2 ma|) + 1.5` reaches exactly 2.0 or 1.0
  for a direction strictly inside a lower-precedence face, i.e. within about 2^-24 of the edge in relative terms; the
  host then samples the same surface point from the winning face. That is the D3D seamless result of that point, but it
  is not bit-identical in every case: on the 0/0 and 1/1 edges (-X/+Y, +Y/-Z, -Y/-Z and their counterparts) a point
  sample takes the other face's edge texel, and on the edges whose along-edge axes are mirrored (X/Y, Y/-Z) the
  bilinear weights along the edge may differ in the last bit. This is the one place the lowering is not proven; it is
  not reachable from the console's own projection except through that rounding.
- **Seams and corners.** A bilinear footprint within half a texel of an edge spills into the adjacent face on both GPUs
  (D3D 11.3, 7.18.12); the spill and the corner rule (the reference rule or the permitted two-texel split) are the
  hardware's own filtering, like every other filter in this translator, and are not compared with a console.
- **LOD.** Only explicit levels. Gradients, implicit levels, bias, comparison, gather and `image_get_lod` on cubes stay
  refused by name ("only level and level 0 sampling are exact"): the host's cube LOD is a different function of the face
  derivatives than its 2D one (10.6, measured), and the console's (the compiler's face derivatives, then the 2D rule) is
  not reproducible through `TextureCube` without a 2D-array view of the same texels, which the device module does not
  make. 16-bit addresses on cubes (44 instructions) stay refused (no test material).

Proofs: `tests\cubecs.hlsl` (compute, `xshader_gputest --cube-t1`: a 16 x 16 R32_FLOAT cube with 5 levels, texels
distinct per face and level; even threads: directions whose console projection is exact, ties on edges and corners and
-0 among them, against the host's cube with the SAME direction; odd threads: arbitrary bits against the console
compiler's projection; point at integer levels, bilinear, trilinear at fractional levels, all three samplers in every
thread (four results a thread, so the samplers stay constant words); container and ACO cook, lane model and forced wave
model, 4,096 values bit-identical in all four). Two things the test had wrong before it passed, both measured: (1) the
reference's static samplers had the root signature's default maxAnisotropy 16 while the console's words say
MAX_ANISO_RATIO 0 (host MaxAnisotropy 1, `static_sampler_from_words`); the RTX 5080's trilinear result depends on it
although the filter is not anisotropic (11 of 1,024 trilinear samples at fractional levels differed, odd and even threads
alike, none of the point or bilinear ones); with maxAnisotropy=1 in the reference all agree. (2) The ACO cook builds the
point/wrap sampler's word 0 with `s_bitreplicate_b64_b32` of a literal; the translator now folds that instruction's
known value (`set_known`), so such immediate samplers are constant words instead of "holds data" refusals. The face
selection itself was checked against the ISA text (rdna2-isa.txt, V_CUBEID_F32: `abs(z) >= abs(x) && abs(z) >= abs(y)`,
then `abs(y) >= abs(x)`, else x) and Mesa (`ac_nir_lower_tex_coords.c` uses the hardware's `cube_amd`, the same
instruction): z, y, x at ties, as `xl_cubeaxis` and D3D; `tests\cubealu.hlsl` (the four instructions as data: checked patches turn four `v_fma_f32`
into `v_cubeid/sc/tc/ma` of the same operands; 0, -0, +-1, +-2, +-0.5, +-inf, NaN and random operands with forced ties;
reference: the ISA's text in HLSL. Its first version drew operands and forced ties from the bench's input words, which
are mostly below 2,048 (and 0 past the view's 4,096 elements), so nearly every thread had y = |x|, z = |y|, z never
took the infinity or NaN classes, and no thread had a -0 major: the -0 mutation could not fail. The operands now come
from a hash of the thread index and the inputs (74 threads with a -0 major, about 2,300 with a tie), and the forced
signs are set as integers: the ACO
cook made `-abs(x)` / `abs(x)` with `v_mul_f32 -1.0 / 1.0, abs(x)`, and the host's multiply returns its canonical NaN
(0x7fffffff) where the console keeps the payload (0x7fc00001), which failed the wave-model ACO form after the hang4
merge (152 values; the lane forms passed). That is a property of `v_mul_f32` on NaN operands in
every translated program, not of the cube instructions; NaN payloads of float arithmetic are not modelled); `tests\gfx\cube.hlsl`, `w32_cube.hlsl` (10.6's pixel and vertex material, no longer
refused: container pair and offline pipeline, wave64 and wave32). Mutations (`negative.sh`, each must and does fail):
cube_scale, cube_swap (offline), cube_face, w32_cube_face (offline), cubecs_scale, cubecs_face_wave, cubecs_sc_aco,
cubealu_tie, cubealu_tie_wave, cubealu_negzero (ACO), cubealu_ma (ACO, wave). The tie ORDER is invisible to sampling
(at a tie the face coordinate lies on the shared edge and the rebuilt direction is a tie again); cubealu shows it.

**Gather texel offsets** (`image_gather4_lz_o` and the other non-comparison gathers with `_o`, 2D images, 32-bit
addresses; the title's 6 programs pass constant offsets in a VGPR). The offset dword comes first in the address (ISA
8.2.5), X = [5:0], Y = [13:8] six-bit signed; the texture unit adds them to the footprint's integer texel address before
the sampler's address mode. The host's `Gather(s, uv, int2 offset)` with a programmable offset (D3D gather4_po, the same
six-bit range; DXC accepts the computed `int2`) is that operation, so wrap, mirror, clamp and border at the edges are
the texture unit's own on both sides. A coordinate shifted by offset / size (another project's lowering) is the same only
while offset / size is exact and the sum does not round. Proof: `tests\gatheroff.hlsl` (`--sample-t1`; constant
offsets (2, 0), (-1, 1), (1, -1), (-8, 7), (0, 2), (7, -8), (-1, -1), (3, 5) and per-thread offsets -32..31, four samplers
wrap/mirror, mirror/clamp, clamp/mirror and opaque-white border, coordinates from 6 texels before to 6 past the image,
on texel corners, centres and between; every channel of every footprint). Mutations: gatheroff_none (offsets dropped),
gatheroff_xy (X and Y exchanged, wave model), gatheroff_yfield (Y read from bits [11:6], ACO). Reading the six bits
unsigned instead of sign-extending them cannot fail and is no mutation: the host honours only an offset's low six bits
(measured: such a translation gives the same 4,096 values), as D3D's gather4_po and the console do. Gathers with a level
(`image_gather4_l`, `_l_o`; 6 programs, the level is a runtime value) stay refused: the host has no gather at a level, and
emulating one with loads would choose the footprint by our arithmetic instead of the texture unit's fixed-point rounding.

**16-bit (d16) loads and stores of 3D images and 2D arrays** (the title's `image_store dmask:0xf dim:2D_ARRAY d16`
and `dim:3D d16`, 19 programs): the 2D path's packing (two halves a register, low half first; stores widen each half to
f32 exactly, the view's format converts; loads round the view's value to half), now shared by `store_values` and
`image_results`. d16 with 16-bit coordinates on these images stays refused. Proof: `tests\imgd16a.hlsl`
(`--tex2da16`: a 32 x 8 x 8 R16G16B16A16_FLOAT 2D array), `imgd16c.hlsl` (`--tex3d16`, the same as a 3D image),
`imgd16v.hlsl` (`--tex3d16r`: 128 x 8 x 8 R16_FLOAT, the one-channel form); each thread loads its texel (random initial
halves, also NaN and infinity patterns), stores a texel made from its input and the loaded halves (every eighth texel
left alone), and writes the loaded halves out; the texture and the buffer are compared, bit-identical in all four forms
of all three tests. Mutations: imgd16a_store_high, imgd16c_store_high (ACO, wave) (a store's high half taken
unshifted), imgd16v_load_half (a loaded half dropped).

NaN payloads are not modelled (the same holds for the 2D d16 path). Before the tests canonicalised them, 246 of 2,048
loaded texels and 166 stored words differed in every form; a CPU recount of the bench's initial data predicts exactly
the threads whose texel holds a NaN half (247 texels, the first 24 indices identical to the GPU's list; quiet NaNs
differ as well as signalling ones). The host's typed float view converts half -> f32 on a load and f32 -> half on a
store; a NaN stays a NaN, its payload (and sign) is the host's. The tests therefore compare NaN-ness (a loaded NaN half
becomes 0x7e00 before use) and store no NaN halves (exponent 31 with a mantissa becomes infinity). What the console's
texture unit does with a NaN payload on a d16 access of a float format is unknown; exact payloads would need an integer
(R16_UINT) view of the same texels from the device module.

Channel type of d16 loads (3D images and 2D arrays): the registers hold packed halves, and the ACO cook unpacks them
with 32-bit integer instructions (`v_lshlrev_b32`, `v_xor_b32 ... WORD_0`). The generic evidence (`loaded_value_type`:
the first arithmetic use) took that for integer channels and declared the R16_FLOAT view `uint` (imgd16v's ACO form:
every value wrong). `d16_loaded_type` counts only 16-bit arithmetic: a half-float operand says float, a 16-bit integer
one (`_u16` / `_i16` arithmetic) integer; shifts, logic, word selects and packs say nothing, and an unknown type is a
float view, as for d16 stores. (For 2D and 3D views the device module compares the declared channel type with the bound
view's format, `xs_list.cpp`; 2D arrays are not compared there.)
The 2D path keeps its earlier rule.

**Cold recount** (2026-12-02, `xshader pipelines` over the shader4 dump with empty caches, translator 52 on main against
54 here; `cmp.py` in the scratch folder): main translates 21,148 of 27,889 distinct pipelines (counted with
repeats: 21,360 of 28,139; here 22,179), this branch 21,964 (+816, 0 lost) by default, i.e. with every newly enabled program in the
LANE model: 688 programs gained (643 pixel programs with `image_sample_lz` on a cube, 30 + 2 compute programs with
cube level / level-0 sampling, 8 with d16 stores on 3D images or arrays, 5 with gather texel offsets). With
`XS_IMAGES_WAVE=1` the wave-model programs that need these forms are taken as well: 22,015 (+867 against main, +51
against the default; 739 programs, the extra 51 being 34 + 5 + 4 compute programs with `v_cubetc/ma/sc` and 8 with d16
stores on 3D images or arrays, all in the wave model, whose GPU time per dispatch is not measured: they stay behind the
switch). Still refused in scope: 33 `image_sample_d_cl` on cubes (gradients), 6 `image_gather4_l`, 6 cube samples whose
face is not v_cubeid's in the block, 7 1D image stores (branch shader16).

## 11. The hybrid model: a thread per lane, cross-lane values through group memory (design, 2026-12-01)

A design (2026-12-01); implemented in translator 57 (11.11-11.15). It replaces the two sentences that stood for it so far
(5.1 "the hybrid sketched in phase 1", 10.3 "a design of its own") and lifts 10.3's restriction to groups of one console
wave. Material: `xl-scratch\fable-hybrid` (`py\extract.py`, `classify.py`, `loops.py`: the slow programs of
`xl-scratch\codex\hang4` pulled from the warm journal, their lane-model refusals and instruction counts from the
translator's own listings; game data, stays there).

### 11.0 Why, and what is decided

**Measured (hang4).** In the world's first frames about twenty compute programs run in the wave model and take 50 to
670 ms of GPU time per dispatch (table in 11.10); together they pass the host's 2 s GPU timeout (event 153). One program
that turned out to be lane-independent went from the wave model to the lane model and from 0.272 ms to 0.0034 ms at 128
groups: 79 times, with 32-lane waves. The wave model also keeps a register file of 6 to 16 KB per host thread (the
driver's exception in front of event 153 was a failed local-memory size check, `SKEDCHECK05_LOCAL_MEMORY_TOTAL_SIZE`). 18 of the 20 programs have ONE console wave
per group (8 x 8 x 1 and the like), two have two; all 20 are refused by the lane model for wave semantics that are real
(whole-wave reductions by DPP, masks as numbers, `v_mbcnt`, LDS order in loops) or for a register that is a mask on one
path and a number on another.

| decision | chosen | not chosen, and why |
|---|---|---|
| what a host thread is | one console lane; a console wave is `W` consecutive threads of the group (`SV_GroupIndex / W`) | one thread per wave (the wave model: lanes in series) |
| host waves | play no role: no host wave intrinsic is emitted | `WaveReadLaneAt` and friends inside 32-lane halves, as XCL does: D3D12 defines neither which threads share a wave nor that waves are full (10.3) |
| how lanes meet | group-shared slots written before, read after a `GroupMemoryBarrierWithGroupSync` | arrival counters with a spin (XCL's form for several waves): a GPU wait on a value nobody guarantees (CONTRIBUTING.md) |
| which barriers | every barrier stands at a place the whole group passes the same number of times, by the shape of the emitted code alone (11.4) | barriers wherever the wave's own control flow puts them: correct for one wave per group only if nothing ever makes two lanes disagree; with several waves it is the foxhound bug (a group-wide wait in a loop each wave takes on its own) |
| scalar registers | a copy in every lane, kept equal by construction | one copy per wave in LDS: every scalar read a memory read, and its own ordering problem |
| lane masks | the lane's bit (as the lane model), the 64-bit number only where the code reads one (a *ballot*), then kept | the number in every lane after every compare: an exchange per compare |
| partial waves | the host group is padded to whole console waves (*ghost lanes*) | collectors that know which lanes do not exist: a second rule set for the same thing |
| what is recognised | nothing: each cross-lane instruction is the wave model's statements with a different source of the other lane's value | recognising reductions and prefix sums |

**Exactness in one sentence.** For every wave of every group the hybrid executes the statements the wave model executes,
in an order the wave model's results do not depend on, so its results are the wave model's bit for bit (11.6 says what
that sentence leaves out: the lane order INSIDE one instruction of colliding stores and of atomics' return values).

### 11.1 Representation

Group and lanes. `T` = the native group's threads, `W` = native lanes per wave (64 or 32), `K = ceil(T / W)` console
waves. The host shader has the native `numthreads` when `T % W == 0`; otherwise `numthreads(K * W, 1, 1)` with the
thread ids rebuilt from the flat index exactly as the wave model's entry code does (`flat % tx`, `(flat / tx) % ty`,
`flat / (tx * ty)`). `K * W <= 1024` always (1024 is a multiple of 64). Threads `flat >= T` are **ghost lanes**: they
are the lanes the wave model simulates beyond `xl_count`: EXEC bit 0 at entry, registers as the wave model initialises
them, and from then on ordinary lanes (a whole-wave section turns them on, `fi` reads them, as in the wave model). So a
group smaller than a host wave (16 threads, wave32) is 32 host threads, one console wave; nothing below asks how the
host packs them.

    uint xl_flat = SV_GroupIndex;   uint xl_w = xl_flat / W;   uint xl_lane = xl_flat % W;   bool exec = xl_flat < T;

Per thread (plain locals, SSA values for the host compiler; no arrays):

| native state | hybrid | invariant |
|---|---|---|
| vector register `v<n>` | `uint v<n>`: this lane's value | (V) equals the wave model's `v<n>[lane]` |
| lane mask in a scalar pair, EXEC, VCC | `bool m<r>`, `exec`, `vcc`: this lane's bit; **and**, where the lowering holds it, the number in `s<r>`, `s<r+1>` | (M) the bit equals bit `lane` of the console's mask; a held number equals the console's dwords |
| scalar register (a number), SCC | `uint s<r>`, `bool scc`: the WAVE's value, one copy per lane | (S) equal in all `W` lanes of a console wave, and equal to the console's |
| where the wave is | `uint next` (5.3) with two tag forms (11.4) | (S) |
| how many barriers were passed | `uint xl_g`, the *generation* | (G) equal in all threads of the GROUP |

A mask register has one of three forms at each program point, decided by the existing view analysis (5.2) extended by
one bit per register: **Bit** (only `m<r>` is valid), **Num** (only the number is valid: a number was written into it),
**Both**. Conversions: Num to Bit is local and free, `m = (lane < 32 ? s_lo >> lane : s_hi >> (lane - 32)) & 1`; Bit to
Num is a **ballot** (11.3), after which the register is Both until it is written. Mask logic takes the cheapest common
form: two numbers give a number (SCC local), anything else gives bits. A join of Bit and Num is no longer a conflict: the
Bit side is converted on its edge if a number is read after the join, else the Num side (free). An "undefined" register
(10.1) simply holds the number the machine holds. This is why every verdict of the classes "read as a number", "does not
hold one", "holds different things on different paths" becomes expressible, as in the wave model.

(S) is the invariant everything hangs on. Scalars come from: constants and entry values (the same in the group);
scalar instructions on scalars; loads from memory this dispatch does not write (premise P-const: such memory does not
change while the dispatch runs; the lane model has the same premise); and values exchanged through one slot per wave
(11.3), which every lane reads from the same word. Nothing else may write a scalar: a scalar load from memory the program
itself writes (a written binding, the global window) is done by lane 0 and exchanged, because 64 separate loads could
see different values where the console's one load sees one.

### 11.2 The exchange area, generations, the four kinds of slot

    groupshared uint xl_lds[P];            // the program's own LDS, unchanged (5.3)
    groupshared uint xl_xv[2 * K * W];     // value slots      [g & 1][wave][lane]
    groupshared uint xl_xm[3 * K * 2];     // mask accumulator [g % 3][wave][lo, hi]      (W = 32: lo only is used)
    groupshared uint xl_xs[2 * K * 4];     // wave scalars     [g & 1][wave][0: "any" tag, 1..3: one-writer words]
    groupshared uint xl_xa[2];             // group word       [g & 1]: "a wave is still inside this loop" tag
    #define XL_V(g, l) xl_xv[(((g) & 1u) * K + xl_w) * W + (l)]
    #define XL_M(g, h) xl_xm[(((g) % 3u) * K + xl_w) * 2u + (h)]
    #define XL_S(g, i) xl_xs[(((g) & 1u) * K + xl_w) * 4u + (i)]

The area is a set of variables of its own: the program's LDS indices are bounded against `P` and can never reach it, and
no index into the area comes from program data except a lane number masked with `W - 1`. Size: `4 * (2KW + 14K + 2)`
bytes: 576 for one wave64, 2,280 for four, 9,096 for sixteen (1024 threads).

A **phase** is the code a thread runs between two barriers; phase g follows barrier g; phase 0 is the prologue. Every
barrier is the same text (`XL_SYNC`), and `xl_g` counts them:

    // XL_SYNC:
    if (xl_lane == 0u) { XL_M(xl_g + 1u, 0u) = 0u; XL_M(xl_g + 1u, 1u) = 0u; }   // only in programs with ballots
    GroupMemoryBarrierWithGroupSync();
    xl_g++;

In phase g a thread *publishes* generation g and *collects* generation g - 1. Why the buffers are doubled and tripled:
after barrier g + 1 a slow thread still collects generation g while a fast one already publishes generation g + 1, so a
slot written once per generation needs two copies (`g & 1`): generation g is written in phase g, read in phase g + 1,
overwritten in phase g + 2, and a thread enters phase g + 2 only through barrier g + 2, which every reader of phase g + 1
has reached. The mask accumulator is filled by `InterlockedOr` and must be zero first; it is cleared in phase g - 1 (the
`XL_SYNC` text above, by lane 0 of its wave), filled in phase g, read in phase g + 1; with three copies the clear in
phase g - 1 touches the copy last read in phase g - 2. The prologue (phase 0: lane 0 of each wave stores 0 into its two
"any" tags, thread 0 into `xl_xa`, then `XL_SYNC`) makes generation 1 the first one published, so after the prologue no
thread ever reads a word of the area that was not written in this dispatch; tag 0 is never a generation.

| slot kind | publish (phase g, before the barrier) | collect (phase g + 1) | traffic per wave |
|---|---|---|---|
| value | every lane: `XL_V(xl_g, xl_lane) = v;` | any lane j: `XL_V(xl_g - 1u, j)` | W stores, W loads or more |
| ballot | lanes whose bit is set: `InterlockedOr(XL_M(xl_g, xl_lane >> 5), 1u << (xl_lane & 31u));` | `lo = XL_M(xl_g - 1u, 0u); hi = XL_M(xl_g - 1u, 1u);` | up to W atomics, 2 W loads, 2 clears |
| any | lanes whose bit is set: `XL_S(xl_g, 0u) = xl_g;` (all store the same value) | `any = XL_S(xl_g - 1u, 0u) == xl_g - 1u;` | up to W stores, W loads |
| one writer | the one lane that has it: `XL_S(xl_g, i) = x;` | `XL_S(xl_g - 1u, i)` | 1 store, W loads |

A *site* is a place in a block where a barrier is needed. Several publishes may share one site (a value and the ballot
of EXEC; three one-writer words). All `W` lanes of a wave stand at the same site in the same generation, by (S).

### 11.3 Cross-lane operations

The rule for all of them: the statements are the wave model's (`prepare_dpp`, the permlane selector arithmetic,
`MbCnt`, `ReadLane`, `ReadFirst`), and only two IR operations change their meaning. `LaneRead(v, src)` reads
`XL_V(xl_g - 1u, src & (W - 1))` instead of `xl_snap[src]`. `LaneBit(mask, src)` reads bit `src` of a number the lane
holds. So the range tests, `bound_ctrl` and `fi` are one piece of code for both models and cannot drift apart.
"EXEC's number" below is the ballot of EXEC taken at the same site, or nothing when EXEC is Both already (inside a
whole-wave section it is the constant -1, ghost lanes included).

| class | publish | collect | notes on inactive lanes |
|---|---|---|---|
| DPP16 on VOP1/VOP2/VOPC (`quad_perm`, `row_sl`, `row_sr`, `row_rr`, `row_mirror`, `row_half_mirror`: all RDNA2 has), DPP8 | value: the DPP operand `v<src0>`, by EVERY lane of the wave whatever its EXEC bit; EXEC's number unless `fi` | `src` and `ok` (in range) as today; `fi:0`: `ok &= bit src of EXEC's number`; `t = XL_V(.., src)`; `bound_ctrl:1`: operand `= ok ? t : 0`; `bound_ctrl:0`: the lane's write guard `&= ok`; then the plain instruction under `exec` | an inactive SOURCE lane has published its register (needed for `fi:1`); an inactive DESTINATION lane collects nothing it uses. Row and bank masks (refused today in both models) are one more local guard on the destination: `(row_mask >> (lane >> 4)) & (bank_mask >> ((lane >> 2) & 3)) & 1` |
| `v_permlane16_b32`, `v_permlanex16_b32` | as DPP; the selectors are scalars | `src = (lane & ~15) [^ 16 for x16] | nibble(lane & 15)`; OP_SEL bit 0 = `fi`, bit 1 = `bound_ctrl`, as DPP | as DPP |
| `ds_bpermute_b32`, `ds_swizzle_b32` | value; EXEC's number | `src` from this lane's index register; inactive source reads 0 | |
| `v_readlane_b32 s, v, idx` | one writer: `if (xl_lane == (idx & (W - 1))) XL_S(xl_g, 1u) = v;` | every lane: `s = XL_S(xl_g - 1u, 1u);` | EXEC plays no role; a ghost lane can be the writer (it exists) |
| `v_readfirstlane_b32 s, v` | EXEC is Both: one writer, the lane `first = (lo | hi) ? lowest set bit : 0`. Else: value by the lanes in EXEC and by lane 0, plus the ballot of EXEC | (second form) `first` from the ballot, `s = XL_V(.., first)` | EXEC empty: lane 0, as the wave model's `ReadFirst` |
| `v_writelane_b32 v, s, idx` | none | none: `if (xl_lane == (idx & (W - 1))) v = s;` in every lane, whatever EXEC | local because `s` and `idx` are wave scalars |
| a mask read as a number (`s_mov s, exec`, logic with a number, `s_bfm` operands, SDWA scalar sources, ...) | ballot of that mask | the two dwords into the register: it is Both now | lanes outside the mask publish nothing: their bits are 0 |
| `s_bcnt1_i32_b64`, `s_ff1`, `s_flbit`, `s_bitcmp`, 64-bit shifts on a mask | ballot if the mask is Bit | the number arithmetic of the wave model, in every lane | |
| `v_mbcnt_lo/hi_u32_b32 v, mask, add` | ballot if the mask is Bit | `MbCnt` as today: `countbits(dword & below(lane)) + add` | the all-ones case of 5.3 stays local |
| wave-wide tests: `s_cbranch_execz/nz`, `s_cbranch_vccz/nz` on a lane mask, SCC of mask logic and of `s_*_saveexec` when it is read, `src_execz` / `src_vccz` | any of the mask (nothing when the mask is Num or Both: `(lo | hi) != 0`) | `any` | SCC is exchanged only where liveness says it is read |
| a number moved into EXEC or VCC, `s_bitreplicate` into VCC, a carry mask given as a number | none | none: Num to Bit | |
| whole-wave section (`s_or_saveexec d, -1` ... `s_mov exec, d`) | none for the frame: `m<d> = exec; exec = true;` EXEC is Both (-1), SCC true | | ghost lanes run inside the section, as the wave model's do |
| scalar load from memory the program writes | one writer (lane 0 loads) | every lane takes the words | (S) |
| carries (`v_add_co`, `v_addc`), `v_cndmask`, compares into a pair | none: lane bits | | as the lane model |

Spill cells (`v_writelane` / `v_readlane` pairs of scalar registers: `7cd0e87cc2e10a46` has 39 reads, `c46f29c5b3efdda9`
74) keep the lane model's treatment (a scalar cell; proven by `tests\lanespill`): no site.

Example, `v_add_f32 v7, v12, v7 row_ror:8 bound_ctrl:1` (fi:0) in a block that is gated (11.4):

    if (next <= 0x124u) {
        XL_V(xl_g, xl_lane) = v12;                                                // every lane, EXEC or not
        if (exec) InterlockedOr(XL_M(xl_g, xl_lane >> 5), 1u << (xl_lane & 31u)); // absent when EXEC is Both or fi:1
    }
    XL_SYNC
    if (next <= 0x124u) {
        uint e_lo = XL_M(xl_g - 1u, 0u), e_hi = XL_M(xl_g - 1u, 1u);
        uint src = (xl_lane & ~15u) | ((xl_lane - 8u) & 15u);                     // prepare_dpp, unchanged
        bool ok = ((src < 32u ? e_lo >> src : e_hi >> (src - 32u)) & 1u) != 0u;   // a rotate is always in range
        uint t = ok ? XL_V(xl_g - 1u, src) : 0u;                                  // bound_ctrl:1
        if (exec) v7 = asuint(asfloat(t) + asfloat(v7));
    }

### 11.4 Barriers: the group-uniform skeleton

The requirement: `GroupMemoryBarrierWithGroupSync` must be reached by every thread of the group the same number of
times. The console's control flow is uniform per WAVE only, and only as long as (S) holds. The hybrid does not rely on
either. It rests on four rules about the emitted text, checked by a program (11.9), not on anything a register holds:

- **G1.** An `XL_SYNC` stands under no `if` and inside no loop other than a *g-loop*.
- **G2.** A g-loop is `for (;;)` with exactly one exit: `if (xl_xa[(xl_g - 1u) & 1u] != xl_g - 1u) break;` directly after
  an `XL_SYNC` of its own level. No `continue`, no other `break`, no `return` at its level.
- **G3.** Nothing between entry and exit of `main` returns; `s_endpgm` is `next = 0xffffffffu`.
- **G4.** `xl_g` is changed by `XL_SYNC` only; `xl_xa` is written only in the line before an `XL_SYNC` and read only in the
  line after it.

**Theorem U (uniformity).** Under G1 to G4 all threads of a group execute the same sequence of `XL_SYNC`s, whatever the
data, whatever `next` holds in any thread, whether or not (S) holds. Proof, by induction on the barriers passed: let all
threads have passed barrier g with equal `xl_g`. Between barriers the only thing that decides whether a thread reaches
another `XL_SYNC` is a g-loop's exit (G1, G2, G3). The exit compares `xl_g`, equal by induction, with `xl_xa[(g - 1) & 1]`.
That word was last written in phase g - 1, before barrier g (G4); the next writes to the same word happen in phase g + 1,
after barrier g + 1, which no thread passes before every thread has taken this exit decision. So all threads read the
same value and decide alike. QED.

That is the foxhound bug excluded by shape: there a group-wide wait stood in loops that each wave took on its own, so a
wave that left early was waited for (or, on that card, its work was dropped). Here a loop a wave or a lane takes on its
own cannot contain a barrier (G1), and a loop that contains one is taken by the whole group together (G2). It also
means that no input, no translator bug in a view and no stale scalar can hang the GPU at a barrier; the worst a wrong
(S) can do is a wrong result.

**How the native control flow is laid over the skeleton.** 5.3's emission already runs every thread past every block in
layout order (`if (next <= offset)` gates; a forward branch sets `next`). That is kept; three things change.

1. *A site splits its block's gate.* The gate is closed before the barrier and opened again after it (the form 5.3's
   mesh barrier pairs have). A wave that does not execute the block passes the barrier with nothing published. `next`
   cannot change between the two halves (a block's terminator is its last statement).

2. *A native loop that contains a site is a g-loop.* Let its merged block range be `[H, E)` (`E` = offset of the first
   block behind it). A backward branch to `H'` is no `continue`: it sets `next = 0x80000000u | H'` (a tag above every
   offset, so every later gate of this round is closed for the wave). The loop:

        for (;;) {                                               // every thread of the group, the same number of rounds
            if (next >= 0x80000000u && (next & 0x7fffffffu) >= H && (next & 0x7fffffffu) < E)
                next &= 0x7fffffffu;                             // waves that branched back start their next round
            ... gated blocks ...
            if (next <= S0) { ... publish of the first site S0 at this loop's own level ... }
            if (xl_lane == 0u && XL_IN(next, H, E)) xl_xa[xl_g & 1u] = xl_g;     // "my wave is still inside"
            XL_SYNC
            if (xl_xa[(xl_g - 1u) & 1u] != xl_g - 1u) break;                     // no wave is inside: all leave together
            if (next <= S0) { ... collect, rest of the block, terminator ... }
            ... gated blocks, further sites (publish, XL_SYNC, collect) ...
            if (next < E) next = E;                              // fell out of the bottom: the wave has left
        }

   `XL_IN(next, H, E)` is `next < E`, or `next` is a tag whose offset lies in `[H, E)`. A wave that leaves by a forward
   branch has `next >= E`; by `s_endpgm`, `0xffffffff`; by a branch to an outer loop's header, that loop's tag: in all
   three cases every gate of this loop stays closed for it and `XL_IN` is false. A loop whose own level has no site
   (all its sites are in inner loops) gets one for the test, at the top of its body. All live waves store the same
   value into `xl_xa`; lane 0 exists in every wave.

3. *A native loop without a site* (a plain loop) stays as it is (`while (true)`, `continue`, `break`): it contains no
   barrier, the wave runs it inside one phase. Its wave-wide tests are sites, so this is a loop on scalars only (a
   counter), unless an elision of 11.8 applies. As built, a PAIRED program that has a g-loop gives its plain loops
   the g-loop's shape without the barrier (11.16): `do { rearm; gated blocks; if (next < E) next = E; } while (next
   is a tag of [H, E));`, a backward branch is the tag `0x80000000u | H'`, no `break`, no `continue` (with those
   the paired form of `f08d0079ef441f30` did not end on the host).

**Theorem P (projection).** For every wave, the statements its lanes execute and the values of `next` at them are those
of 5.3's emission of the same IR. Proof: a closed gate executes nothing. Round r of a g-loop executes, for a wave
inside, the gated blocks from its `next` on, exactly as one pass of `while (true)` does; a tag stands for `continue`
(the gates after it are closed, the top of the next round restores the offset); the bottom line stands for leaving the
loop by falling out; a wave outside executes nothing in any round. The group leaves a g-loop only when `XL_IN` is false
for every wave at the test, and then no wave has a statement left in this round or a later one: breaking skips only
closed gates. The first round runs for a group in which no wave enters the loop and ends at the test. QED.

**Cost of the structure.** A wave pays a barrier at every site it passes, taken or not, and the group stays in a g-loop
for the rounds of its longest wave plus one. Per round: one compare-and-rewrite of `next`, one store by lane 0 of each
live wave, one group word read. With one wave per group (18 of the 20 programs) there is no idle round except the last
one of each loop.

### 11.5 The program's own barriers, its LDS, and what is impossible

- **`s_barrier`** is a site with no data: an `XL_SYNC` under rule 1 to 3. The console requires every wave of the group to
  reach it equally often; if a title program ever violates that, the wave model's host threads would hang, the hybrid's
  do not (Theorem U). Two sites with no statement between them are one `XL_SYNC`.
- **Order inside a wave.** The console runs instruction n in all lanes before instruction n + 1; the lanes of a hybrid
  wave run a whole phase each on their own. The wave model keeps instruction order for the accesses that end a lane
  run: LDS (loads, stores, atomics, sub-dword forms) and the global window; buffer and image accesses through
  descriptors are fused into lane runs there, so their cross-lane order is free in the wave model too. The hybrid keeps
  exactly that contract: an **order site** (an `XL_SYNC`, no data) before an LDS or global-window access that conflicts,
  by 5.3's rule (read after write or atomic, write after anything, an atomic after a different one), with an earlier one
  on some path since the last site. What changes against 5.3: the site may stand anywhere, also in a loop (the loop
  becomes a g-loop), so "LDS access inside a loop" and "no point between them that every thread passes" are no
  refusals here (`aa12c4f753b1d89c`, `ef012c7e511ff01f`, `febbba2783cc7bda`). A conflict of an access with ITSELF across
  rounds of a loop counts (the previous round's store, this round's load): the data-flow is run to a fixed point over the
  loop. The sub-dword stores (`ds_write_b8/b16`) keep their compare-exchange form.
- **Across waves** the program's own `s_barrier`s order LDS, as on the console; an order site of one wave also holds
  the others, which only removes interleavings the console could have had.
- **No aliasing.** `xl_lds` and the area are different variables. Console LDS reads beyond the program's allocation
  give 0 and stores are dropped (the fix of the clamped index, MANDY-NOTES, is independent of this design but must be in
  before the area exists, so that no test passes by reading a neighbour).
- **Budget.** D3D12 allows 32,768 bytes of group-shared memory per shader. Hybrid if `4 * (P + 2KW + 14K + 2) <= 32768`.
  The wave model's register rows in group memory (hang4's translators 51 and 52: up to 16 KB) are not needed. With `P` at its largest among
  the 20 programs (2,048 dwords) and one wave: 8,768 bytes.

**When the hybrid is not possible** (the program stays in the wave model, with this reason in the census):
1. not a compute program (graphics stages have the quad model, 5.1a);
2. the budget above does not hold (a 1024-thread program with more than 23 KB of LDS);
3. an instruction that has no hybrid lowering yet (each is named; the list starts as the wave model's own refusals);
4. fewer than 8 real threads in the group (11.7: nothing to gain);
5. the measured deny-list (11.7).

### 11.6 What "exact" means here, and the proof

**Claim.** Under P-const, and with the lanes of a group in thread order (the title's own assumption, 5.1), every lane's
registers at `s_endpgm`, every store and every atomic of the hybrid equal the wave model's for every input, except for
two orders the wave model fixes by its lane loop and the hybrid leaves to the host: which lane's value stays when two
lanes of a wave store to the same LDS or global-window address in ONE instruction, and which old value each lane gets
from ONE atomic instruction on a common address. (The lane model leaves both to the host today. The ISA manual we have
does not define them; the wave model's "lowest lane first" is an assumption. `Reflection::collision_sites` counts the
instructions that can be affected: a store or returning atomic whose address is neither a wave scalar with a wave-scalar
value nor proven different per lane. A strict form exists: an election through one ballot plus the value slots, the
highest active lane with the same address wins; it costs W loads per lane and is built only if the census and a title
comparison say it is needed.)

**Proof sketch** (simulation, wave by wave). Relation R at a site and at the end: (V), (M), (S) of 11.1, and memory equal.
- *Inside a phase* a lane runs statements that involve only its own registers, its wave's scalars and memory. Scalar
  statements are functions of (S)-equal operands: (S) is kept. Vector statements are the lane model's per-lane statements
  under the lane's own bit: (V), (M) are kept. Memory: within a phase the accesses of a wave's lanes are free of 5.3
  conflicts on LDS and the global window (an order site would stand between them), so any interleaving gives what
  instruction order gives; descriptor-bound memory as in the wave model's lane runs.
- *At a site* all W lanes of the wave are in the same phase with the same `next` (S), so every publish of generation g is
  complete before barrier g + 1 and no slot of generation g is rewritten before barrier g + 2 (11.2). The collector
  computes: a value slot is (V) of the source lane at the site, which is what `xl_snap[src]` holds in the wave model; the
  ballot is the OR of the bits (M), the console's dwords; "any" is `mask != 0`; a one-writer word is the wave model's
  `ReadLane` / `ReadFirst` / the single scalar load. Every lane computes the scalar result from the same words: (S).
- *The skeleton* changes neither which statements a wave executes nor their order (Theorem P), and every thread reaches
  every barrier (Theorem U), so no collect is skipped and none waits for ever.
- *Ghost lanes* are lanes of the wave model's wave; R covers them.
Hence by induction over the sites a wave passes, R holds at `s_endpgm`. Termination: a g-loop ends when its last wave
leaves it, so the hybrid terminates exactly when every wave of the group does on the console. QED.

What the proof assumes about the host, to be shown by fixtures: `GroupMemoryBarrierWithGroupSync` in a loop whose trip
count is data (but equal in the group) works on this driver; `InterlockedOr` on group-shared words is atomic; a store
before the barrier is visible after it.

### 11.7 Cost model, expectation, and the rule that chooses the model

Unit: one statement for one lane. `N` = instructions a wave executes (`Nv` vector, `Ns` scalar), `X` = sites it passes,
`A` = lanes the wave model's loops visit (active-lane iteration: up to W), `cw` = the wave model's cost per lane step
(array row in group memory in, operation, row out, loop control), `beta` = a barrier in the same unit, `tau` = slot traffic
per lane and site (1 to 4: a store or atomic and one to three loads).

    wave model, per host thread and wave:   Nv * A * cw + Ns
    hybrid, per host thread (a lane):       Nv + Ns + X * (beta + tau) + idle rounds * (beta + 2)
    speed-up per thread  ~  (A * cw) / (1 + x * (beta + tau)),   x = X / N, when Nv dominates

Anchors. The one measured pair (wave32, A = 32, no site): 79 times, so `A * cw` is about 80 for 32 lanes and about 160
for 64 (cw about 2.5). `beta` is NOT measured here; XCL's published numbers for this form on two NVIDIA cards (a loop of 8
to 10 instructions with one exchange costs 1.3 to 2 times the loop without) put an exchange at 3 to 10 statements for a
group of two host waves. Step 0 of 11.10 measures it for 64, 256 and 1024 threads before anything is built. With
`beta + tau = 20` (and 68 as a pessimistic case):

| shape | x (sites per instruction) | 64 lanes | 32 lanes (wave32) |
|---|---|---|---|
| few sites: `670179dee476d72c` (33 sites on 1,660 instructions), `d3c5134efa3ebd81`, `8b18777c200e3c7c` | 0.02 to 0.05 | 80 to 115 (35 to 70) | 40 to 57 (18 to 34) |
| reductions in a row: `32cc43227ea228df` (28 on 162) | 0.17 | 36 (13) | |
| nearly all sites: `f18ca52f61d24c64` (40 on 131) | 0.3 | 23 (7) | |

Per barrier the traffic is at most W stores and 3 W loads per wave on words that stay in the group's memory; the wave
model's alternative is `Nv * A` row loads and stores. The hybrid uses W host threads where the wave model uses one, in
full host waves instead of waves with a single live lane, so in GPU occupancy the gain is half to all of the per-thread
figure. A 256-thread group (K = 4) has the same per-thread figures plus the idle rounds of its shorter waves; `beta` grows
with the host waves that must meet (8 instead of 2; to be measured). **Expectation: 20 to 60 times on the programs of
11.10, 8 times in the worst listed shape; the sum of their medians (about 1.5 s) to well under 100 ms.** Break-even
against the wave model would need `x * (beta + tau) > A * cw`: more than 4 sites per instruction at beta = 20, which no program
can have (at most 2 per instruction); it can only be approached by tiny groups, hence rule 3.

**The translator's rule** (`translate.cpp`, replacing the two-way choice of 5.1):
1. **Lane** if 5.1's rule holds (no site at all is always cheapest).
2. Else **hybrid** if the stage is compute, the lane refusal was a `cross_lane` one or an LDS-order one, the hybrid
   lowering succeeds, the budget of 11.5 holds, the group has at least 8 real threads, and the program's hash is not on
   the deny-list.
3. Else **wave**, with the hybrid's refusal as the recorded reason.
`--model lane|hybrid|wave` forces one (tests run all that apply). The deny-list is data beside the cache, filled only
from `XL_D3D_GPU_TIMING` measurements of both models on the title (a program that is slower as hybrid); it starts empty.
`Reflection` gains `Model::Hybrid`, `sites`, `order_sites`, `g_loops`, `collision_sites`, `area_bytes`; the census
prints them per program, so that a program dominated by sites shows before it is measured.

### 11.8 Second stage: sites that can be proven away

The first stage makes EVERY wave-wide test a site. That is exact and, for the listed programs, cheap enough (their loop
bodies are hundreds of instructions per site). Three elisions remove sites; each is a proof obligation checked by the
translator and falls back to the site when it fails. They are built only after the first stage is measured, one at a
time, each with its test and mutation. All three use one analysis, the **idle run**: an abstract execution of a region
for a lane assumed inactive, over the values {0, 1, entry value of register r, unknown} for each mask bit, with
`v_cmp*` under a 0 EXEC bit giving 0, `v_cmpx` keeping 0, mask logic folded (`x & 0 = 0`, `x | 0 = x`, `x & ~0 = x`,
`0 & ~x = 0`, `x & ~x = 0`, `x op x`), a number moved into a mask or `s_or_saveexec -1` giving unknown, joins keeping
equal values, loops run to a fixed point (the lattice has height 2).

- **E-skip: a skip of an empty region is never taken.** `s_cbranch_execz T` (forward) is dropped, every lane falls into
  the region `R = [branch, T)`, if with EXEC = 0 for the whole wave at the branch: (a) the idle run keeps EXEC's bit 0 at
  every instruction of R and at T; (b) every mask register live at T has its entry value at T; (c) every scalar number
  and SCC written in R is dead at T; (d) R has no `v_writelane`, no `s_barrier`, and no backward branch except tests
  of a mask the idle run shows 0 (a counted loop could run on stale scalars for ever); (e) every exit of R is T. Then
  running R with an empty EXEC changes nothing that is read later, which is what the console's jump does. Exact for
  the non-empty case trivially (the console does not jump either). `8b18777c200e3c7c` has 124 such branches and no loop.
- **E-loop: a loop the lanes may leave one by one.** A native loop all of whose exits are mask tests (directly, or
  `s_cbranch_scc` on the SCC of mask logic) to one target X runs as the lane model runs it (each lane tests its own
  bit, no site, a plain `while (true)`) if: (a) the loop contains no site of 11.3 or 11.5 other than those exit tests,
  and no `v_writelane`; (b) for a lane whose bit says "leave" at an exit test, the idle run from the staying side of that
  test, around the loop, to every exit test shows: EXEC's bit 0 at every instruction, the lane's bit of the tested mask
  "leave" again, and every mask register live at X unchanged; (c) every scalar number and SCC written in the loop is
  dead at X. Then the rounds the console's wave makes after a lane has left do nothing to that lane ((b)), the lanes
  still inside hold the console's scalars round for round (no site, so scalars inside the loop are functions of
  scalars), and nothing of the loop's scalar state is read behind it ((c)). The innermost loop of `670179dee476d72c`
  (+0x16e4: `s_andn2_b32 s87, s87, exec_lo; s_cbranch_scc1`, up to 32 rounds of 300 instructions) passes: s87 is the
  loop mask, the idle run gives `s87 = s87 & ~0`.
- **E-uni: a wave value that travels through a vector register** (10.3's overlay U, here per lane). A vector register
  written from wave scalars, constants, or a load at a wave-scalar address from LDS or from memory the program does not
  write, under EXEC = e, is the pair (value u, mask e); EVERY lane computes u (into a local of its own, not into `v<n>`
  unless its bit is set). `v_readfirstlane` of it under a non-empty EXEC inside e is u: no site. "Non-empty" must be
  known: at entry, or inside a region guarded by a wave-wide test, or inside an E-skip region (where an empty EXEC means
  the result is dead by (c)). This removes the scalar round trips through LDS of the histogram programs (10.3: 401
  `v_readfirstlane` in `78a7916ffecf6bc3`).

Also second stage: several values published at one site when later sites of the block read registers that no statement
in between writes (a second value array per wave: +2KW dwords); no ghost threads when the program provably never
activates or reads a lane beyond the group (`exec <= entry` in 10.1's `sub`, no `fi`, no `v_readlane`).

### 11.9 Proof strategy

**Bit-exact on the GPU** (`tests\bench.cmd`; pairs: the SDK compiler's console program, translated, against the same
HLSL compiled for the host with `-DXL_HOST`, where each wave operation is spelled as a loop over the threads of
`thread >> 6`, as `wave_ops.hlsl` does):
- every existing compute test additionally with `--model hybrid` (the bench loop over `auto wave` gains a third entry);
  the readback must equal the host reference AND the wave model's, word for word;
- `tests\hybrid\reduce.hlsl`: `WaveActiveSum/Min/Max/BitOr/BitAnd`, `WavePrefixSum`, `WavePrefixCountBits`,
  `WaveActiveCountBits`, `WaveActiveBallot` stored as numbers, `WaveReadLaneAt` (uniform and per-lane index),
  `WaveReadLaneFirst`, each under a branch that is empty in some waves; groups 64, 32 (a partial wave64: ghost lanes), 256,
  1024, and wave32 builds with 32 and 16 threads;
- `tests\hybrid\loops.hlsl`: a loop whose trip count differs per LANE (bit scan of an input word) with a reduction
  inside; the same nested in a loop whose trip count differs per WAVE (from `thread >> 6` and data), four waves, with
  the program's own LDS and `GroupMemoryBarrierWithGroupSync` between the loops; a wave that returns early;
- `tests\hybrid\order.hlsl`: LDS read and written in a loop by a one-wave group (the barriers the compiler deleted);
- `xshader_test` with the test's own encoder (no compiler emits them on demand): every DPP control with
  `fi` x `bound_ctrl` x a partial EXEC, DPP8, `v_permlane16/x16` with all four OP_SEL values, `v_readfirstlane` with an
  empty EXEC, `v_writelane` to a ghost lane then `v_readlane` of it, a mask that is a number on one path;
- **differential fuzz**: `xshader_gputest --fuzz-hybrid <seed> <n>`: random straight-line and loop programs over the
  cross-lane classes from the encoder, random inputs, wave model against hybrid on the GPU, every register and the LDS
  compared. This is the proof for forms no hand-written test thought of;
- the title: hang4's replay fixtures with the captured inputs of `29373bee3ab9f068` (128 words) and
  `670179dee476d72c` must match as hybrid.

**The skeleton, checked without a GPU.** `tests\hybridcheck.py` (the pattern of `structcheck.py`) parses every emitted
hybrid shader of the census and asserts G1 to G4, that each `XL_V/XL_M/XL_S` read uses `xl_g - 1u` and each write `xl_g`,
and that every site's two gates carry the same offset. A debug build of the test runner (`XL_HY_CHECK`) lets every thread
write its final `xl_g` to a buffer: all equal per group.

**Negative mutations** (`negative.sh` style: a perl expression over the emitted HLSL; each must FAIL the comparison,
or be rejected by `hybridcheck.py` where running it could hang):

| mutation | what it breaks | must |
|---|---|---|
| `hy_nosync` | one `XL_SYNC` of a reduction removed (collect in the publishing phase) | fail (lanes of the other host wave are read stale) |
| `hy_slot` | collector reads `src + 1` | fail |
| `hy_wave0` | `xl_w` taken as 0 in `XL_V` (waves share slots) | fail with 4 waves |
| `hy_parity` | `XL_V` without the `g & 1` copy | fail in `loops.hlsl` (back-to-back sites) |
| `hy_noclear` | the accumulator clear removed | fail (bits of an older ballot stay) |
| `hy_ownbit` | a wave-wide test on the lane's own bit | fail |
| `hy_fi`, `hy_bc` | `fi` taken as 1; `bound_ctrl` keep instead of 0 | fail in the encoder tests |
| `hy_ghost` | ghost lanes start in EXEC | fail with 32 threads |
| `hy_first0` | `v_readfirstlane` reads lane 0 always | fail |
| `hy_extra` | the bottom line `if (next < E) next = E;` removed: a wave that fell out runs the body again | fail |
| `hy_rearm` | the tag is not turned back into the offset: a wave makes one round too few | fail |
| `hy_order` | an order site removed in `order.hlsl` | fail |
| `hy_break_own` | a g-loop left on the wave's own condition | REJECTED by `hybridcheck.py`; never run on the GPU (it is the foxhound bug and would hang: a reset of the user's desktop) |
| `hy_if_sync` | an `XL_SYNC` moved inside its gate | rejected by `hybridcheck.py`; never run |

Mutations that pass by luck of scheduling are not accepted as controls: each test is built so that the stale or wrong
word differs from the right one in every lane (values change at every site).

**Timing fixture.** `tests\hybrid\cost.hlsl` and `xshader_gputest --time` (GPU timestamps, median of 9, as hang4's
probes): (1) `beta`: a g-loop of n rounds with one site and 200 live values, groups of 64, 256, 1024 threads, against the
same loop without the site; (2) `reduce` and `loops` as wave model and as hybrid at 1 and 1,024 groups; (3) the two
replay fixtures. Accepted: hybrid at least 10 times faster than the wave model on (2) and (3), and no nvlddmkm event.

### 11.10 Rollout

**The slow programs** (medians and maxima per dispatch from hang4's two timelines; counts are static, from the
translator's listing; "in loops" = inside a backward branch's range; every one is in the wave model today):

| program | wave, threads | first lane-model refusal | cross-lane instr. (in loops) | `s_cbranch_exec*/vcc*` (in loops) | LDS ops | ms median / max |
|---|---|---|---|---|---|---|
| `8b18777c200e3c7c` | 64, 64 | DPP | 4 (0) | 124 (0) | 0 | 113 / 1,942 |
| `7cd0e87cc2e10a46` | 64, 64 | mask view (`s[8:9]`) | 39 (34), spill cells | 20 (16) | 0 | 56 / 1,130 |
| `f08d0079ef441f30` | 32, 64 (2 waves) | whole-wave section | 30 (6) | 25 (17) | 25, 2 `s_barrier` | 475 / 668 |
| `c46f29c5b3efdda9` | 64, 64 | mask view (VCC) | 74 (61), spill cells | 18 (16) | 0 | 52 / 722 |
| `38bc0d613998df3c` | 32, 32 | undefined scalar | 5 (2), spill cells | 19 (12) | 0 | 12 / 589 |
| `f18ca52f61d24c64` | 64, 64 | DPP | 40 (0) | 0 | 0 | 0.2 / 225 |
| `670179dee476d72c` | 32, 32 | whole-wave section | 6 (6) | 27 (21) | 2 | 54 / 223 |
| `39d429730ed3212c` | 64, 64 | EXEC written as a number | 2 (0) | 1 (1) | 42 | 192 / 261 |
| `5c7c8b44be2d068c` | 64, 64 | VCC holds data | 20 (0) | 5 (0) | 0 | 6 / 180 |
| `ef012c7e511ff01f` | 64, 64 | LDS order (`ds_write_b16`) | 2 (0) | 0 | 10 | 137 / 534 |
| `2c6531071aae5f20` | 32, 64 (2 waves) | whole-wave section | 7 (0) | 21 (4) | 4, 2 `s_barrier` | 93 / 137 |
| `aa12c4f753b1d89c` | 64, 64 | LDS in a loop | 2 (0) | 13 (0) | 16 | 134 / 569 |
| `d3c5134efa3ebd81` | 64, 64 | EXEC read as a number | 61 (35) | 90 (29) | 2 | 29 / 192 |
| `0c1abc84c891272c` | 64, 64 | whole-wave section | 14 (7) | 9 (0) | 0 | 47 / 172 |
| `340feb34efccb9f6` | 64, 64 | undefined lane mask | 0 | 24 (20) | 0 | 17 / 156 (170 dispatches in 5 frames) |
| `febbba2783cc7bda` | 32, 32 | LDS order, no uniform point | 0 | 32 (0) | 141 | 63 / 151 |
| `32cc43227ea228df` | 64, 64 | DPP | 28 (0) | 1 (0) | 0 | 24 / 137 |
| `c68744cb4d898807`, `bd49818a7ab7fb0d` | 32, 32 | whole-wave section | 31 (25) | 30 (26) | 0 | 0.002 / 2,050 and 147 (indirect, mostly empty) |
| `29373bee3ab9f068` | 64, 64 | whole-wave section | 14 (0) | 2 (0) | 0 | 0.16 to 0.45 in the fixture |

All of them move: every refusal class above has a lowering in 11.3 or 11.5. Four (`7cd0e87cc2e10a46`,
`c46f29c5b3efdda9`, `38bc0d613998df3c`, `340feb34efccb9f6`) have no real cross-lane data flow beyond spill cells and a
view gap; 10.1's step 6 would put them into the lane model, which is cheaper still (no site), and the hybrid takes them
until then. `340feb34efccb9f6` is the one to watch: 34 dispatches per frame.

**Steps, in order** (each ends with the bench green in all models and a commit):
0. *Before any translator code*: `tests\hybrid\cost.hlsl` written by hand in the emitted form (prologue, a g-loop with a
   site, 200 live values): first on WARP in a child process with a time limit, then on the RTX 5080 with a 2 s watchdog
   and small trip counts. Answers: does the driver run a barrier in a data-bounded loop, what is `beta` for 2, 8 and 32 host
   waves, does state that is live across a barrier count against the driver's local-memory check. If the answer to the
   first is no, the design stops here and 10.3's four changes are the remedy instead.
   **Result (2026-12-01, `tests\hybrid\step0.cpp`, `step0.hlsl`, `cost.hlsl`; `build_step0.cmd`, `run_step0.cmd`):** yes.
   One console program (readlane that may hit a ghost lane, `v_cmpx` + execz skip as an "any" slot, DPP `row_shr:1`
   fi:0 bound_ctrl:1 with the ballot of EXEC, VCC ballot read as a 64-bit number, `mbcnt`, a loop with per-wave trip
   counts 0/1/7/1000) in three shapes: hybrid (11.2-11.4 as written), wave model, and the *paired* form (one 32-lane
   host wave per console wave, console lanes l and l + 32 in one host lane, `WaveReadLaneAt`, no barrier; the shape of
   an earlier layer's `paired.rs` and XCL's `wave64-on-wave32.md`). Groups 48, 64, 128, 200, 256, 1000, 1024: every output
   word equal to the C++ reference on WARP and on the RTX 5080 (1000 dispatches per case, submissions <= 200 ms GPU,
   0 driver resets). Negative controls: barrier under a lane-dependent `if` (WARP only), wrong slot, missing generation
   bump, an extra round, no accumulator clear, waves sharing slots, wrong paired lane map: all fail. Barrier + value
   exchange per round, against a loop of NV IMADs per thread (65,536 threads): 13 statements (NV 32; groups of 64,
   256 and 1024 alike), 29 (NV 200, group 64), 50 (NV 200, group 256). A 1024-thread group with 200 live values spills
   with or without the site (20 times slower than at 256 threads; the site adds 3 %). Speed against the wave model, same
   work, 256 groups: hybrid 42-46 times (group 64), 20-28 times (group 256); paired 170-220 and 118-127 times, i.e.
   4-6 times faster than the hybrid here. The paired form rests on host-wave facts D3D12 does not promise (32
   consecutive `SV_GroupIndex` per wave, whole and converged at each read): `step0 probe` finds them true on this
   driver for 1-D groups of 32 to 1024; XCL reports multi-dimensional groups that are not laid out that way. Logs:
   `xl-scratch\hybrid-step0` (warp2, hw-repro, hw2-quick, neg-hw, hw2, time).
1. Emitter: `Model::Hybrid`, the entry code and ghost lanes, the area, `XL_SYNC`, gate splitting, g-loops with tags;
   `hybridcheck.py`. Lowering: only `s_barrier` and order sites (LDS in loops). Tests `order.hlsl`; programs
   `aa12c4f753b1d89c`, `ef012c7e511ff01f`, `febbba2783cc7bda` translate.
2. Mask forms Bit / Num / Both, ballot and "any", wave-wide tests, `s_bcnt1`, `v_mbcnt`, number arithmetic on masks.
3. Value and one-writer slots: DPP, DPP8, permlane, bpermute, swizzle, readlane, readfirstlane, writelane; whole-wave
   sections; scalar loads from written memory. Encoder tests, `reduce.hlsl`, `loops.hlsl`, the mutations.
4. The rule of 11.7, reflection, cache key (translator version), census: all 267 wave-model programs counted as hybrid
   (sites, g-loops, collision sites, area bytes, DXIL size against the wave model's); differential fuzz.
5. A fresh Fable audit of the diff (concurrency, group memory, the proofs of U and P against the emitter as written).
6. Timing fixture; the two replay fixtures; then a warm title run with `XL_D3D_GPU_TIMING`, wave model and hybrid per
   program; the default flips when the table above is reproduced with hybrid times and no event 153.
7. Second stage (11.8), in the order the timing says: E-skip, E-loop, E-uni.

**Risks.**
- *The driver and barriers in loops.* XCL reports NVIDIA hangs with barrier exchanges; ours stand in group-uniform
  loops, which is the legal use, but it is unproven on this driver until step 0. A hang is a display-driver reset for
  the user: step 0 runs on WARP first, and nothing that `hybridcheck.py` rejects is ever run.
- *`beta` at 1024 threads* (32 host waves must meet; the driver may spill live state at each barrier). If it is large, the
  rule of 11.7 gets a thread bound from the measurement; the 20 programs are one or two waves and are not affected.
- *Live state across barriers*: about 190 dwords per thread in the large programs. If that counts against
  `SKEDCHECK05_LOCAL_MEMORY_TOTAL_SIZE`, the scalar copies are the first thing to shrink (E-uni's opposite: scalars that
  are dead across a site are not carried; liveness is already computed).
- *A wrong view* (Bit taken where the number was written, a stale Both) is a silently wrong result. Mitigation: the
  conversions are the only new soundness-relevant code in the lowering; the fuzz compares against the wave model, where a
  mask is its dwords; `XS_FACTS=1` prints the forms.
- *The two open orders* of 11.6 (collisions inside one instruction). Counted by the census before the default flips.
- *P-const*: memory another queue writes during the dispatch would break (S) for scalars loaded per lane. The same
  premise carries the lane model today; if the title ever violates it, the fix is local (such loads become one-writer
  exchanges, as written memory already is).
- *Order through descriptor-bound memory* is free in all three models. mandy's note that this title's heap movers copy
  overlapping blocks relying on the wave's instruction order says some program needs it; when it is found, the remedy
  is an order site per conflicting binding (the mechanism of 11.5), in the lane model too, where the site may now stand
  in a loop.

### 11.11 Implementation (translator 57, branch hybrid): the rule, the representation

Built differently from 11.1-11.3 in one respect: there is no second lowering. Both per-lane forms are emissions of
the WAVE model's IR (`lower_program(.., wave = true)`, `ir::Function::form` 1 paired / 2 hybrid; `emit_hlsl.cpp`,
"per-lane forms"): a lane statement runs once for each console lane the thread holds, a scalar statement runs in
every thread on equal copies, and only the statements that look at other lanes change meaning. So every instruction
class the wave model lowers is lowered by both forms, with the wave model's own range, `bound_ctrl` and `fi`
statements, and the forms cannot drift apart from it.

**The rule (`translate.cpp`).** The lane model if 5.1's rule holds; else, for compute, the **paired** form when the
host-wave layout of its host group (`K * 32` threads, 1-D) is confirmed (`paired_layout_confirmed`, 11.12) and its
emission proves its preconditions; else the **hybrid** form when the group has at least 8 threads and its emission
proves them (group memory included, 11.5); else the wave model (the runtime's refusals by name stay keyed to it).
Each step not taken leaves its reason in `Reflection::model_note` (census `--programs`, third column onwards; the
runtime's log "compute ... in the paired model"; `xshader translate` prints "why this model"). `--model
paired|hybrid` forces a form (tests); `XS_PER_LANE=0` keeps the wave model (part of the cache key).
`Reflection::model` gains `Paired` and `Hybrid`; `sites` and `gloops` count the group barriers and g-loops of the
emitted text; the runtime counts translated compute programs per model (log line "compute programs by model") and the
timing CSV puts the model (0 lane, 1 wave, 2 paired, 3 hybrid) into its `wave_mask` column.

**Masks: own bits instead of Bit / Num / Both.** A forward data flow (`pl_analyse`, to a fixed point over the blocks)
keeps for every scalar dword whether the threads' copies are **Full** (the console's number, equal in every thread)
or **Own(h)**: a lane statement of the wave IR wrote a mask bit into it (`xl_setbit`), so each thread's copy holds the
console's bits of the lanes the thread runs (half h of a wave64 pair) and anything in the others. A lane reading its
own bit (guards, `v_cndmask`, carries) needs nothing; whatever reads the number (a scalar statement, a lane
statement's scalar operand, `LaneBit`, `MbCnt`, `ReadFirst`'s EXEC, `SamplerLookup`, a block's wave-wide test) gets a
**ballot** first, which makes the dword Full. A ballot of a Full dword returns the same number, so an Own that could
be Full costs time only. The other direction must be right, and holds by construction: only scalar statements (all
threads, equal operands) and ballots make a dword Full, and an instruction whose own lane statements set bits it then
reads as a number is refused ("a lane mask read as a number by the instruction that writes it"), because the ballot
can only stand before the instruction. Joins: Full and Own(h) give Own(h), Own0 and Own1 give OwnX (the paired ballot
does not need the half; the hybrid refuses a ballot of OwnX).

**Where exchanges stand.** All of them before the machine instruction (at its `Note`), never inside it: a value
published there is the register before the instruction (the wave model's snapshot), and an instruction's temporaries
never live across a barrier. The emission refuses an instruction that reads two registers across lanes, or reads
across lanes a register it wrote first.

**Order sites** (11.5) by a second part of the same data flow: per memory (LDS; the global window) the access classes
since the last site (read, write, each atomic kind with or without return); an instruction whose access conflicts
with them (a read after a write or atomic, a write after anything, an atomic after anything but the same commutative
atomic without return) gets a site. Sites of every kind clear them (in the paired form only order sites and
`s_barrier` are sites). Around loops the flow reaches its fixed point, so a store at the bottom and a load at the top
of the next round are separated. With the global window `XL_SYNC` is `AllMemoryBarrierWithGroupSync` (UAV memory),
else `GroupMemoryBarrierWithGroupSync`. Sub-dword LDS stores always use the compare-exchange form (lanes of one wave
run in parallel now).

**Scalar loads of memory the program writes** (a written binding; the global window when the program stores to it):
the paired form takes the first lane's value (`WaveReadLaneFirst`), one load for the wave as on the console; the
hybrid form refuses them (to be built as one-writer slots).

**Skeleton.** 11.4 as written: `next` gates, a site splits its block's gate, a loop holding a site is a g-loop
(`[loop] for (;;)`, rearm of its tags at the top, the `XL_IN` test merged into the first site at its own level or a
site of its own at the top, `if (next < E) next = E;` at the bottom); a backward branch inside a g-loop sets the tag
`0x80000000 | target`; a plain loop inside a g-loop turns a branch out of it into a tag. In a paired program with a
g-loop every plain loop is `do { ... } while (its tag)` and every backward branch a tag: no `break`, no `continue`
(11.16; `XS_PER_LANE_BREAK_LOOPS=1` keeps the first shape there, as the control). `End` only sets `next` (no
`return`). The program's `s_barrier` is a site (no statement of its own). `tests\hybridcheck.py` checks G1-G4 and the
slot generations on the emitted text; bench.cmd runs no per-lane translation that fails it.

**DPP row and bank masks** (RDNA2 ISA 13.3.9, all models): on VOP1 / VOP2 with a VGPR destination, the write of lanes in
a disabled row (`lane >> 4`) or bank (`(lane >> 2) & 3`) is dropped; the fetch is not affected. On a lane-mask
destination (VOPC, carries) they stay refused. `row_share` / `row_xmask` (GFX10 in LLVM, not in our ISA manual's
table) stay refused.

### 11.12 The paired form, and why it is exact

**Shape.** `[WaveSize(32)] [numthreads(K * 32, 1, 1)]` (shader model 6.6), `K = ceil(T / W)`. Host thread t: console
wave `w = t >> 5`, host lane `l0 = t & 31`; for W = 64 it runs console lanes `l0` and `l0 + 32` (registers `v<n>_0`,
`v<n>_1`; each lane run of an instruction is emitted twice, half 0 then half 1), for W = 32 lane `l0`. Thread ids
are rebuilt from `w * W + l` as the wave model does; lanes `>= T` are ghost lanes (EXEC bit 0 at entry).

**Exchanges.** Ballot of dword r: `r = WaveActiveBallot(((r >> l0) & 1) != 0).x` (bit l0 of the low dword is lane l0,
of the high dword lane l0 + 32, and this thread holds both). `LaneRead(v, src)`: a snapshot `xl_sn = v` before the
instruction, then `xl_pr(xl_sn_0, xl_sn_1, src)` = `WaveReadLaneAt(src & 32 ? half 1 : half 0, src & 31)` (both reads
in every thread). `ReadLane` / `ReadFirst` the same with a wave-scalar index; `WriteLane` local
(`if ((idx & 31) == l0) v<n>_<(idx >> 5) & 1> = s`).

**Precondition L** (not promised by D3D12; the reason the form is gated): in a 1-D group of `32 k` threads under
`[WaveSize(32)]`, host wave j is the threads `32 j .. 32 j + 31` with `WaveGetLaneIndex() = SV_GroupIndex % 32`, all 32
active at every wave intrinsic that stands in control flow uniform for the wave. `hybrid_step0 probe --pt n` checks
these facts (lane count, lane index, first lane, min / max of the index, whole wave at entry, in and after a
data-bounded uniform loop that follows a lane-divergent branch); 11.15 has the per-size verdicts, which
`kPairedLayoutConfirmed` (lower.cpp) records. Another adapter or driver needs the probe again. The translation does
not know the adapter (stage entries are the same everywhere); what is served does (AUDIT-fable F4,
`xshader_api.cpp` `refuse_unqualified_paired`): a caller that names its running adapter (`Options::single_wave_target`,
d3d12_xs always) gets a paired program, fresh or cached, only on 10de:2c02 with UMD 32.0.16.2114 (`single_wave_adapter`);
elsewhere it is refused by name ("paired form: host-wave layout confirmed only on the probed adapter ..."), the refusal
never written. Taking the hybrid form there instead would make the translation adapter-dependent and needs the
qualification in the stage key; not done while this PC is the only target.

**Proof.** Relation R per console wave at every instruction boundary: (V) `v<n>_h` in host lane l0 is the wave
model's `v<n>[l0 + 32 h]`; (S) a Full dword is the wave model's number in all 32 threads; in an Own dword, bit l0 of
thread l0's copy is the wave model's bit of the console lane that bit names; SCC, `next` and the loop state are
equal in all 32 threads and equal to the wave model's. Induction over the statements of one instruction: a scalar
statement reads only Full dwords (a ballot stands before any other read) and equal temporaries, so it computes the
wave model's value in every thread (S). A lane statement for lane l reads its own registers, Full dwords and its own
mask bits, which are the wave model's in iteration l of its lane loop, so it computes what that iteration computes.
The wave model runs the lanes of a group of instructions in series; here the lanes of one instruction run in
parallel and the two halves of a thread in series. The results agree because inside one instruction lanes meet only
through (a) other lanes' registers: read only by `LaneRead`, from the snapshot taken before the instruction (the wave
model's `xl_snap`); (b) mask numbers: refused when the same instruction wrote them, else Full before it; (c) LDS and
the global window: a conflicting access of an earlier instruction is behind an order site; two lanes of ONE
instruction storing to one address, or taking return values of one atomic on one address, are the two orders 11.6
leaves to the host. Under L a ballot gathers bit l0 of all 32 threads, i.e. the console bits of all 64 (32) lanes of
the wave, ghost lanes included: the wave model's number; `WaveReadLaneAt(x_h, src & 31)` reads host lane `src % 32`,
which holds console lane `src` in half `src / 32`. Every wave intrinsic stands in control flow uniform for the wave:
ballots, snapshots and `ReadLane` at block level inside gates; `LaneRead` writes a temporary and is never guarded;
lane runs are plain `{ }` scopes; gates and plain loops test `next`, SCC and Full dwords, equal in the wave by (S).
Barriers: the skeleton gives Theorem U (all threads pass the same `XL_SYNC`s whatever `next` holds) and Theorem P
(each wave executes the statements of 5.3's emission), so no thread waits for ever and order sites stand between
the accesses they order. Hence R at `s_endpgm`: every store and atomic equals the wave model's, up to the two orders
of 11.6.

### 11.13 The hybrid form, and why it is exact

**Shape.** `[numthreads(K * W, 1, 1)]`, one thread per console lane (`xl_w = t / W`, `xl_lane = t % W`, ghost lanes
as above). The exchange area of 11.2 as designed: value slots `xl_xv[2 K W]` (`XL_V(g, i)`, copy `g & 1`), ballot
words `xl_xm[6 K]` (`XL_M(g, j)`, copy `g % 3`, cleared by lane 0 of each wave inside the `XL_SYNC` that ends phase
g - 1), the g-loop word `xl_xa[2]`. A site publishes (a ballot: every thread whose half matches the dword's and whose
own bit is set ORs it into `XL_M(xl_g, j)`, at most two dwords per site, more take more sites; a value: every thread,
EXEC or not, stores the register into `XL_V(xl_g, xl_lane)`), closes the gate, `XL_SYNC`, reopens the gate, collects
(`XL_M(xl_g - 1, j)` into the dword; `LaneRead` / `ReadLane` / `ReadFirst` read `XL_V(xl_g - 1, src & (W - 1))`). Group
memory: the program's LDS and the area must fit in 32 KiB, else the hybrid is refused.

**Proof.** 11.6, with the representation above. Per console wave the relation is R of 11.12 with one lane per thread.
Inside a phase a thread runs only statements over its own registers, equal scalars, and memory free of 5.3 conflicts
(order sites). At a site all W threads of the wave are in the same phase with the same `next` (S), so every publish of
generation g is complete before barrier g + 1. Generation g writes value copy `g & 1`, next written in phase g + 2,
after barrier g + 2, which every reader of phase g + 1 has passed; it ORs into ballot copy `g % 3`, which was cleared
at the end of phase g - 1 (after its last readers, phase g - 2, had passed barrier g - 1), is read in phase g + 1, and
is cleared next at the end of phase g + 2. The collected ballot is the OR of the console bits (lanes whose bit is
clear, ghost lanes outside EXEC included, add nothing): the wave model's dword. A collected value is the source lane's
register before the instruction: the wave model's snapshot. The skeleton is the paired form's (Theorems U and P). Ghost
lanes are lanes of the wave model's wave. Hence R at `s_endpgm`.

### 11.14 Tests and negative controls

- `bench.cmd`: every compute test in four models (auto, wave, paired, hybrid), container and offline (ACO cook) form; a
  per-lane translation runs only if `hybridcheck.py` passes it.
- New tests (`tests\hybrid\*.hlsli`, wrappers `tests\hy_*.hlsl`): `reduce` (Wave Sum / Min / Max / BitOr / BitAnd,
  PrefixSum, PrefixCountBits, CountBits, Ballot as numbers, ReadLaneAt, ReadLaneFirst under a branch that is empty in
  every third wave) in groups of 64, 256, 48 (16 ghost lanes), 1024 (wave64) and 32, 16, 96 (wave32); `loops` (per-wave
  outer and per-lane inner trip counts with reductions inside, the program's LDS and barrier, lanes and a whole wave
  returning early) in 256, 64 (wave64) and 128 (wave32); `order` (LDS in a loop of a one-wave group whose barriers the
  compiler deleted; and a two-wave group that keeps them) in 64, 32 (wave32) and 128.
- Fixed encodings (`shader_test.cpp`; references `gpu_proofs.hlsli` `dpp_proof` / `lane_proof`, wave64 and wave32,
  emitted for wave, paired, hybrid): 16 DPP cases under a partial EXEC (row_shr / shl / ror, mirror, half mirror,
  quad_perm, with and without `fi` and `bound_ctrl`, row and bank masks, DPP8 with and without `fi`, permlane16 and
  permlanex16 with each OP_SEL), and readfirstlane with a partial and an empty EXEC, readlane (constant and scalar
  index), writelane (constant and scalar index), a compare into a scalar pair read by `s_bcnt1` / `s_ff1`, mbcnt lo /
  hi, `s_and_saveexec` and the restore.
- `negative.sh` (`form_mismatch`; each must give a GPU mismatch): paired lane map (the other half; lane l on l ^ 1),
  hybrid lane map, a ballot from the wrong bit, ballots left out (wave-wide tests on the own bit), one barrier removed,
  every barrier removed (hybrid exchanges; paired order sites), a wrong slot, waves sharing slots, no accumulator clear,
  ghost lanes in EXEC (both forms), readfirstlane from lane 0, an extra round (a wave that fell out of a g-loop leaves
  only on even generations). Not run because they can hang: a g-loop left on the wave's own condition, a tag never
  rearmed. `hybridcheck.py` rejects the first, an `XL_SYNC` under an `if`, a stray barrier and a `continue` of a g-loop
  (checked on hand-made mutations).

### 11.15 Measurements (translator 57, 2026-12-02, RTX 5080, driver 32.0.16.2114)

**Host-wave layout (precondition L).** `hybrid_step0 probe --pt n --groups 256`, n = 32, 64, ..., 1024 (all 32 sizes):
PASS for every size, no thread violating any of the seven checks; 0 driver resets
(`xl-scratch\claude-hybrid-impl\probe\probe_all.log`). `kPairedLayoutConfirmed = 0xffffffff`.

**Tests on the GPU** (`xl-scratch\claude-hybrid-impl\hb.sh`, a subset of bench.cmd run under gpurun: 29 compute tests x
auto / wave / paired / hybrid, and the fixed encodings): 122 runs passed. The 12 fixed-encoding runs (`dpp_proof`,
`lane_proof`, wave64 and wave32, wave / paired / hybrid) all match the ISA reference. `hy_loops64` and `hy_loops256`
failed in the WAVE model only (paired and hybrid matched the host): a translator-52 bug of the wave model, fixed in 57
(a lane group read EXEC as a number in `v_mbcnt_hi` and wrote its bits in a later `v_cmpx`; emit_hlsl `num_read`).
`sccspill` failed in every model in the subset only because the subset does not apply its `// patch-native` (bench.cmd
does). `hybridcheck.py` passes all 666 per-lane translations of the census programs (333 paired, 333 hybrid).

**The two programs refused by name in translator 52** (their translation from the census corpus, `xl-scratch\
claude-hybrid-impl\prog`; fixture `xl-scratch\claude-hybrid-impl\xstime`: every binding of the reflection gets a
synthetic resource, the same fixed-seed contents for every model; GPU timestamps around each dispatch, median of 9; one
group first, then a slice, and a dispatch over the 200 ms budget is measured in slices and scaled):

| program, size | wave model | paired | hybrid | title, wave model (hang4) |
|---|---|---|---|---|
| `670179dee476d72c` (wave32, 2x2x8), 30 x 17 x 16 groups | one group 82 ms (full size not run: about 670 s scaled) | **4.40 ms** (4.40-4.43) | 5.36 ms | 12.6-174.8 ms |
| `f08d0079ef441f30` (wave32, 8x8, two waves), 240 x 135 groups | one group 6.3 ms (full size not run) | hung (below) | **1.95 ms** (1.95-2.33) | 473-549 ms |

The synthetic inputs are far heavier than the title's for 670179dee476d72c (the wave model's one group alone takes
82 ms; the title's whole dispatch took 12.6-175 ms), so the per-lane times above are upper bounds. Exactness on the
same inputs: 670179dee476d72c paired = hybrid (every UAV word, 5 MiB, two input sets); f08d0079ef441f30 wave = hybrid
on the GPU (8 x 3 groups) and on WARP (4 x 3 groups, 15 MiB). Both programs are below the 5 ms gate; the runtime's
refusals by name (xs_pipeline.cpp, ff2af11) are keyed to the wave model and no longer apply to them (they stay as the
guard for `XS_PER_LANE=0`).

**The paired form of f08d0079ef441f30 hung** the GPU (TDR, nvlddmkm 153) at one group, three times in two fixture
runs. Its g-loop holds group barriers and, in plain loops inside it, wave intrinsics, with two host waves. With round
counters in every loop (`xl-scratch\claude-hybrid-impl\instr.py`, `dbg\`) the same program ends in 0.033 ms without any
counter reaching its limit; the hybrid form (three g-loops, no wave intrinsics) runs and matches the wave model; the
bench's paired tests with g-loops and two host waves (`hy_order128`) pass. The DXIL of the hanging translation was
read at the g-loop's exit test (store of the generation, barrier, load, compare: as written). Not understood; until it
is, a program whose per-lane form has g-loops stays in the wave model (`XS_PER_LANE_GLOOPS=1` lifts it): 47 of the
333 programs. A related observation: on WARP the hybrid forms of both programs sometimes do not finish within 5
minutes for one group (the wave model takes 47 ms), and finish in 3.4 s with round counters that never trip: a second
reason to suspect code generation around barriers in loops rather than the skeleton (which `hybridcheck.py` and
Theorem U cover).

**Census** (`xshader pipelines` over `xl-scratch\shader4\dump`, cold cache, 8 threads, 1,258 s; before the g-loop gate):
28,139 pipelines (27,888 distinct), **21,369 translated completely** (translator 52: 21,360). Programs: 15,881
translated of 21,509 (52: 15,872): **0 lost, 9 gained** (7 refused by the host compiler in the wave model, 2 with DPP
row/bank masks). Compute: 836 lane model (unchanged), **333 paired** (324 moved from the wave model, 9 new), 0 hybrid,
**0 left in the wave model**. With the g-loop gate (both forms, after title run 1): 286 paired, 47 wave model.

**Negative mutations on the GPU** (`negative.sh`, `form_mismatch`, run on the mini bench's translations): 13 of 14 give
the required mismatch (pl_lanemap64, pl_lanemap32, pl_ballot, pl_ownbit, hy_nosync, hy_nobarrier, hy_noorder, hy_slot,
hy_wave0, hy_noclear, hy_ghost, pl_ghost, hy_first0). `hy_extra` (a wave that fell out of a g-loop takes extra rounds)
does NOT change the output of `hy_loops256`: the test cannot see it yet (open). A paired order-site removal on a
one-wave group (`hy_order64`, one host wave) also passed: lockstep inside one host wave hides it, so that control now
runs on the hybrid (two host waves). The hybrid's lane-map mutation was dropped: renumbering its threads is a
relabelling, exact by construction.

**Warm title runs** (xswarm into `xl-scratch\claude-hybrid-impl\warm57`, then `xlaunch --seconds 120` under gpurun
--exclusive, ingame.pad). Run 1 (g-loops allowed: hybrid for 47 programs): device hung (TDR) after about 78 s, 30
nvlddmkm 153 events, DRED without breadcrumbs. After that the g-loop gate covers both forms (wave model for programs
whose per-lane form needs barriers inside loops). Run 2 (gate on, DRED on; 863 lane, 297 paired, 49 wave, 0 hybrid
compute programs): device hung again (8 events, frame 1641); DRED's in-flight dispatch on two queues was program
`d639cccd115c67e0` (64-thread groups, 206 / 220 groups). Its model is not in the log (the per-model line is printed for
the first 16 programs only); finding it offline is the next step. No world frame times were measured. Until the cause
is known the per-lane forms must stay behind `XS_PER_LANE` (default on in this branch: the lead should merge with it
off, or after the cause is found).

### 11.16 The paired hang: where it is, the fix, and what the title runs do not show (2026-12-02, Fable escalation)

Material: `xl-scratch\fable-escal` (GPU session scripts and logs `s2\s12.*`, `s3\s3.*`; variants `v\`, `t\`; tools
`cfg.py`, `live.py`, `probe\`; game data, stays there). Two exclusive GPU sessions; driver resets caused: 1.

**What hung.** The paired form of `f08d0079ef441f30` with its plain loops in their first shape, `while (true) { ...
continue; ... break; }`, inside the g-loop. DXC keeps for a `break` whose loop a wave intrinsic depends on its
"dx.break" construct: the loop's exit branch tests a load of the constant `@dx.break.cond`, and its other target is
the loop's latch, a backward edge that is never taken. The two plain loops inside f08's g-loop have that branch as
their ONLY exit (`br i1 %2, label %exit, label %latch`), in a loop that holds four group barriers, two host waves
per group. On the RTX 5080 (driver 32.0.16.2114) that dispatch does not end: a timeout, nvlddmkm 153 with no
"Graphics Exception" record beside it (so not the local-memory check of hang4, not a page fault).

| paired translation of `f08d0079ef441f30` | dx.break exits inside the barrier loop | on the GPU |
|---|---|---|
| as translator 57 emitted it | 2, the loops' only exits | hung, 3 of 3 (11.15) |
| the same, every wave scalar made the first lane's (`WaveReadLaneFirst`, exit word included) | 2, the only exits | hung, 1 of 1 |
| the same with round guards in every loop (11.15's instrumented binary: a second exit per loop), with lane sensors | 2, beside the guards' exits | ran, 3 of 3; UAVs equal to the wave model |
| plain loops without `break` / `continue` (the fix; 6 binaries: alone, with first-lane scalars, with g-loops tested at the bottom, with every lane storing the group word) | 0 | ran, 6 of 6; each equal to the wave model (4 x 3 groups, 15 MiB) |

What it is not, each measured: a host wave that stops being whole (lane-count and lane-index sensors at all 33
ballots of the guarded binary; a hand-made skeleton with sensors at the top of every round, behind every barrier and
in a plain loop, two host waves, 10 variants with wave intrinsics: 32 lanes everywhere); the g-loop's exit test (the
hybrid form has it and runs; so does `hy_order128` paired); a missing proof of wave uniformity (second row); the
driver's local-memory check (no exception record); register pressure (137 values live at most in the hanging DXIL,
141 in the guarded one, 184 in the paired form of `670179dee476d72c`, which runs). It is also not the DXIL shape
alone: the new test below has one plain loop of that shape inside its g-loop and ran in the first shape too. So the
shape is necessary in everything measured, not sufficient; what else f08 brings (two such loops, 800 blocks in the
g-loop, LDS traffic) is not separated, and why the driver does not leave is inside the driver. The round guards of
11.15 never tripped: they changed the loops (a second exit), not the trip counts.

**The fix (emit_hlsl.cpp, `range_pl`, `tag_loops`).** A paired program that has a g-loop emits no `break` and no
`continue` apart from the g-loops' own exit tests. Its plain loops get the g-loop's shape without the barrier:

    if (next <= LAST) {
        do {  // loop +H..+LAST
            if (next is a tag of [H, E)) next &= 0x7fffffffu;     // its next round
            ... gated blocks; a backward branch is next = 0x80000000u | target ...
            if (next < E) next = E;                                // fell out of the bottom
        } while (next is a tag of [H, E));
    }

A tag closes every later gate of the round (it is above every offset): it stands for `continue`; a tag of a loop
further out fails the bottom test: it stands for `break` plus the test behind the loop. Theorem P's argument for
g-loops applies word for word. DXC has no `break` to guard, so the DXIL has no dx.break edge. Programs without
g-loops and the hybrid form (no wave intrinsic, hence never such an edge) keep their text byte for byte (checked: 116
bench translations and both forms of the two programs of 11.15), so nothing that ran before is changed or needs a new
measurement; whether the new shape costs time there was not measured (`670179dee476d72c` paired took 5.13 ms with it
against 4.40 ms in 11.15's session, one group 0.482 against 0.475 ms: different sessions, no A/B), which is why it is
not used there. `XS_PER_LANE_BREAK_LOOPS=1` keeps the first shape (the control; never run it on the GPU). Cache keys:
unchanged unless the g-loop gate is lifted (those keys are new: an old cache made with `XS_PER_LANE_GLOOPS=1` holds
the hanging texts) or the control switch is set.

**Checks.** `tests\hybridcheck.py` G5: a paired translation with a g-loop has no `break` / `continue` in a plain
loop (the control fails it). `tests\dxbreakcheck.py` reads the compiled DXIL: a dx.break branch inside a natural loop
that holds a `dx.op.barrier` call. bench.cmd runs no translation that fails either. On the 47 census programs whose
paired form has g-loops: 11 have the shape in the first form (the 11 with a plain loop inside a g-loop), 0 with the
fix, and with the fix none of the 47 has any dx.break branch (the helpers' compare-exchange loops, which still use
`break`, leave none).

**Tests.** `tests\hybrid\gloop.hlsli` (`hy_gloop128`: two wave64 waves; `hy_gloop_w64`: two wave32 waves, f08's
layout): the program's barriers, reductions under a lane-divergent test and a per-lane inner loop with a reduction
in ONE loop. Its paired form is a g-loop with ballots, lane reads and a plain loop inside: the combination no bench
test had. Equal to the host: wave model and hybrid form on WARP and on the GPU, paired form on the GPU. It is no
control: its first-shape paired form (dx.break exit inside the barrier loop) ran too; the control stays f08's own
translation with `XS_PER_LANE_BREAK_LOOPS=1`, on the GPU only (WARP has 4-lane waves and refuses `[WaveSize(32)]`).

**Measured on the GPU with the fix** (the fixture of 11.15, the same inputs; `s3\s3.log`): `f08d0079ef441f30` paired,
240 x 135 groups: **1.289 ms** (1.288-1.293, 9 dispatches); hybrid 1.95 ms (11.15); wave model 6.6 ms for 12 groups. UAVs of
paired = hybrid = wave model at 4 x 3 groups. `670179dee476d72c` (unchanged text): wave = hybrid = paired for one
group (5 MiB; the wave model was never compared before). The bench subset of 11.15 (28 tests) and the new test in the
shapes tried: 96 runs, 96 passed, no driver reset.

**WARP (11.15's second observation).** The hybrid forms do end on WARP. They are slow and uneven there (one group of
`670179dee476d72c`: 2 s to 100 s of wall time for the same binary, no round guard tripping), because WARP's group
barrier costs time that depends on the load of the CPU, and 11.15's fixture ran three dispatches without the guards
against one with them. One difference stays open: on WARP the wave model of `670179dee476d72c` stores 0 where the
hybrid form stores values (528 dwords of a volume, 2 x 2 groups), while on the GPU the three models agree for the
same program and inputs. WARP runs one of the two differently; which, is not known.

**The two title runs of 11.15 are no evidence against the per-lane forms.** `d639cccd115c67e0` runs in the PAIRED
model (wave64 in 32 host threads, no site, no g-loop, 198 ballots in plain loops; 7 dx.break exits but no barrier at
all, the shape of `670179dee476d72c`, which runs). Run 2's System log has eight records 153 and no exception record
(`xl-scratch\codex\hang5\older-dred-events.csv`): a timeout, not a page fault. The same timeout at the same place
happened with no per-lane form at all: translator 52, `xl-scratch\fable-audit\fix2.log`, frame 1,618. And this stage
is dispatched with three UAV views that are not raw where its reflection needs raw ones (Codex hang5, translator
58). Until a run shows otherwise the hangs of runs 1 and 2 belong to that open problem of the world's first frames:
a loop of this program that does not end on what those views give it fits a timeout in every model; a page fault
does not fit the log. Deciding control: the same warm run with `XS_PER_LANE=0`, and with hang5's stand-in for this
stage.

**`fi:0` (11.3).** AMD's texts: FI "if false, reads ZERO when fetching data from an inactive lane" (machine-readable
ISA; the manual's table 90 calls FI = 1 "read VGPRs even for invalid lanes"), BOUND_CTRL "behaviour when shared data
is invalid: 0 set write-enable to zero, 1 set source data to zero". The translator treats an inactive source as
invalid data: with `bound_ctrl:1` it reads 0 (both readings agree: all 383 DPP16 uses without `fi` in the 333 census
programs), with `bound_ctrl:0` it drops the write, where "reads ZERO" would write `op(0, ...)`. The census has that
case only as DPP8, which has no BOUND_CTRL field: 49 uses in 28 programs, 26 directly behind `s_mov_b64 exec, -1`
(every lane active: no difference), 23 where a source lane can be inactive. Unproven on hardware either way: by the
project's rule those 23 belong refused by name, or read as zero as both texts say; the lead decides.

### 11.17 Translator 62: DPP8 without `fi` reads zero; merge of main 58 and hang5 (2026-12-02)

**DPP8 `fi:0`, decided as the ISA says.** For DPP8 (`src0 = 0xe9`) a source lane outside EXEC reads 0 and the lane's
result is written (`lower.cpp` `prepare_dpp`: `LaneBit(EXEC, src)` then `Select(val, 0)`; before 62 the lane's write
was dropped, the DPP16 `bound_ctrl:0` reading). DPP16 and `v_permlane(x)16` keep 11.16's reading (inactive = invalid,
`bound_ctrl` decides). The change is in the wave IR, so the wave model and both per-lane forms take it; the lane
model never sees DPP8 (cross-lane, refused there as before) and the quad model never takes it (DPP8 is not a quad
permutation). XCL (`refs\xcl`, `gpu\recomp\emit.rs`, DPP arm of the source fetch) reads both forms the same way:
DPP16 folds the inactive source into `_ok` with `bound_ctrl`, DPP8 without fi selects 0 and keeps the write enable.

New refusal, by name with its counter: `v_cmpx_*` (or a compare into EXEC) in DPP form without `fi`
("... into EXEC in DPP form without fi"). The wave model's lane loop writes EXEC lane by lane, so lane l would read
the EXEC bit of a source lane below it after that lane's compare; the per-lane forms already refuse it ("a lane mask
read as a number by the instruction that writes it").

**Test.** `shader_test.cpp` `dpp8_proof` (fixed encodings; reference `gpu_proofs.hlsli` `dpp8_proof`), wave64 and
wave32, in the wave model and both forms (bench.cmd): DPP8 `v_mov_b32` (reversed selectors), `v_sub_nc_u32`
(`0 - old` differs from `old`, so the old dropped write fails), `v_cmp_lt_u32` into VCC read back by `v_cndmask_b32`
(`0 < old` sets the bit where the old rule left it 0), `fi:1` as the control, and a sparse EXEC (one lane of the first
group of eight, empty groups). `dpp_proof`'s DPP8 `fi:0` case now expects 0. Negative (`negative.sh`, "translator
62"): each translation with the select dropped (the inactive lane's value read, the `fi:1` reading) must give a GPU
mismatch, wave model and both forms, wave64 and wave32.

**Hybrid group memory.** Main's `lds_spare` (two cells past the LDS allocation, translator 52) is counted in the
per-lane forms' 32 KiB check, so a program at the limit takes the wave model by name instead of failing in the host
compiler.

**Merge.** Main 58 (unread-on-edge joins, LDS bounds, `s_getpc` tables, 1D image stores, f16 transcendentals,
translator 54's image forms) and hybrid 57 merged without semantic overlap: the forms are emissions of the wave IR,
so main's lowering changes reach them unchanged. Main has no copy of the lane-group fix of 11.11 (v_mbcnt_hi reading
EXEC, then v_cmpx in the same group: hybrid 84d958f); it exists once, in `emit_hlsl.cpp`. Codex's hang5 refusal of
`d639cccd115c67e0` (three host UAVs for four raw UAVs) is in `xs_pipeline.cpp`. The g-loop gate of 11.15 stays on for
both forms: the world's hottest wave-model program, `39d429730ed3212c` (median 217 ms per dispatch in the v58 world
profile), has two g-loops, so it stays in the wave model by default; with `XS_PER_LANE_GLOOPS=1` it takes the hybrid
form (12 sites, 2 g-loops; paired is held back there for its wave intrinsics next to the g-loops).

**Bench and negative suite after the merge.** `bench.cmd`: a test's `// wave refused` expectation now covers the
paired and hybrid forms too (main's `pctable`: the wave model's `s_getpc_b64` refusal is a lowering refusal, which the
forms share). `negative.sh`: `hy_extra` is no longer run. Its parity form is not bounded: with an even number of
`XL_SYNC`s in a round of a g-loop (eight in `hy_loops256`'s inner g-loop at 62), a wave that reaches the bottom on an
odd generation does so every round, and the group never leaves; it hung the GPU once (one nvlddmkm 153, 2026-12-02).
It never gave a mismatch before either (11.15), so it was no working control.

**Census (cold, translator 62, the 27,888 keys of integ1's cold58):** 22,322 pipelines translated completely (58:
22,313), 0 lost, 9 gained (7 the host compiler refused in the wave model, 2 with DPP row / bank masks). Compute: 1,238
programs translated (58: 1,229): 899 lane model, 284 paired, 0 hybrid, 55 wave model (47 held back by the g-loop gate,
8 new since 57). `hybridcheck.py` passes all 284 paired census translations.

### 11.18 Translator 63: no `break` in any paired loop (the a6ddaf8cac41724f hang, 2026-12-02)

**What hung.** The v62 world run with the per-lane forms on (g-loop gate on) lost the device after about 70 s
(DEVICE_HUNG, one nvlddmkm 153, no page fault in DRED). In flight: `a6ddaf8cac41724f`, 2 x 1 x 1 groups of 64 (81 items),
in the PAIRED model ("exec read as a number": a wave-aggregated append, `s_ff1` / `s_bcnt1` of EXEC, one lane's
`buffer_atomic_add ... glc`, `v_readfirstlane`, `v_mbcnt`). It has no group barrier and no g-loop: two nested loops
with per-lane trip counts (outer: bytes 2 + 3 of a record, inner: byte 2 of another times a constant), each left by
`v_cmpx_eq` + `s_andn2_wrexec` + `s_cbranch_scc1`. The same run with `XS_PER_LANE=0` ran 240 s; in other runs the
program runs every frame in the wave model at 6.6 ms per dispatch (21 groups, `codex\dark` profiles).

**The shape.** Its paired translation, compiled by DXC, has the "dx.break" construct of 11.16 on both loops: the inner
loop's ONLY exit is a dx.break branch (`br i1 %dxbreak, %exit, %latch`), and the outer loop is left through one as well.
There is no barrier, so `dxbreakcheck.py` (barrier loops only) passed it.

**Reproduced and separated (fixture `xl-scratch\claude-a6dd\fix`, the program's own code, inputs modelled on the DRED
bindings: 81 records, per-lane trip counts 1..6 outer and 1..11 inner, 2 groups; one exclusive GPU session).**

| a6ddaf8cac41724f, same inputs | dx.break exits | on the GPU |
|---|---|---|
| wave model | 0 | ran, 5.4 ms |
| paired, plain loops as `do { } while (tag)` (the fix) | 0 | ran, 0.062 ms; the appended words and the counter equal to the wave model |
| paired, translator 62 text | 2 (inner: its only exit) | **hung** (DXGI_ERROR_DEVICE_HUNG, 1 nvlddmkm 153) |

Three more input sets on the fixed form (zero inner trips on some lanes, the matrix path): ran (0.08-0.47 ms against
8-56 ms in the wave model), counters and appended words equal to the wave model, each wave's appends in the same order
(only the interleaving of the two waves' atomics differs, the host's order of 11.6). The two texts differ only in the
loop shape, so the shape is the trigger here as in 11.16; it is again not sufficient alone: `670179dee476d72c` (paired,
nested loops left only through dx.break) runs, and so does the new test's first-shape control below. Why the driver
does not leave such a loop is inside the driver.

**The fix (`emit_hlsl.cpp` `tag_loops`).** 11.16's loop shape for EVERY paired program, not only those with g-loops:
no plain loop has a `break` or a `continue`; a backward branch is a tag and the loop is `do { } while (tag)`. DXC then
has no break to guard and emits no dx.break edge. The hybrid form keeps its text (no wave intrinsic). Translator 63:
every paired text with a plain loop changes, so the version (part of every cache key) changes; a cache of 62 holds the
texts that hung. `XS_PER_LANE_BREAK_LOOPS=1` keeps the first shape: the control, never for the GPU.

**Checks.** `hybridcheck.py` G5 now covers every paired translation (a `break` / `continue` of a plain loop fails;
the control fails it). `dxbreakcheck.py` now fails on any dx.break branch that is an exit of a natural loop
(`--barrier-only` is the rule of 11.16); bench.cmd runs both on every translation it runs.

**Test.** `tests\hy_append64.hlsl` (`tests\hybrid\append.hlsli`): a6ddaf8cac41724f's shape in own code: lanes leaving
at entry, per-lane outer and inner trip counts (the inner one may be 0), an append per taken round through
`WaveActiveCountBits` / `WavePrefixCountBits` / one lane's `InterlockedAdd` with return / `WaveReadLaneFirst`; the host
recounts every earlier round. Auto (paired), wave, paired and hybrid equal to the host (298 words, 8 counters). Its
first-shape paired translation has exactly a6dd's DXIL shape (inner loop left only by dx.break, outer by one dx.break
and one plain exit) and ran too (equal to the host): it is a test of the fixed forms, not a control. The control stays
the program's own translation with `XS_PER_LANE_BREAK_LOOPS=1` in the fixture (hung, 1 of 1); it is not run again.

**Cost.** `670179dee476d72c` paired, 30 x 17 x 16 groups, same session, A/B/A: 5.129 / 5.004 / 5.129 ms (the tag shape
is 2.5 % slower there; the wave model took 82 ms for ONE group). Not measured on other programs (the timing fixture
cannot bind heap-indexed resources).

**Census.** The 284 paired programs of the v62 census (`xl-scratch\claude-a6dd\skel63`): at 62, 117 had a dx.break
branch on a loop exit, 54 of them a nested loop left ONLY through dx.break (a6ddaf8cac41724f's class; 670179dee476d72c
is one of them). At 63: 127 texts change (every paired program with a plain loop), 157 are byte-identical, and none of
the 284 has a dx.break exit; `hybridcheck.py` passes all 284.

**Verification.** `build.cmd` passed (797 s, 0 driver resets); `bench.cmd`: all 748 runs passed (740 + `hy_append64` in
four models, container and offline), 0 resets; every translation the bench ran passes the stricter `dxbreakcheck.py`.
GPU hangs caused by this work: 1 (the a6dd first-shape binary in the fixture, by design; not run again).

### 11.19 Translator 70 single-wave loop exits

The three measured offline compute pipelines have an 8 × 8 × 1 group and native
wave64. The paired form gives the group exactly one 32-thread host wave. Host
lane `i` owns console lanes `i` and `i + 32`. The full 128-bit key covers the
code, metadata, and state packet. Layout confirmation and the normal wave-IR
emission checks still apply.

* In `d329b67d0505e02d`, the eight 64-bit LDS stores start at +884 and end
  at +3228. The second tile starts at byte 2048. The first load at +3236
  reads a pair there using the local x coordinate. Lanes 0 and 8 read the
  same pair. Since preceding stores populate that tile, assigning each lane
  private storage would lose other lanes' writes.
* `c660b9c0b4592bc4` has the same two LDS tiles. Its stores run from +416
  through +1356 and the first shared read is at +1364. Both programs read
  the tiles repeatedly and reuse the allocation on the loop back edge.
* `39d429730ed3212c` initializes 128 bytes per lane. Its histogram adds
  at +1464 and +1472 commute modulo 2³² and return no value. The add phase
  must follow initialization and finish before the subsequent reads. At
  +1568 lane 1 reads byte 4 of the segment initialized by lane 0.

All three retain nine group barriers from the access-class analysis. For
the two tile programs these precede the eight stores and first read, including
the read-to-write transition around the loop. For the histogram they precede
the seven later clear stores, the first add, and the first histogram read.
The single-wave specialization changes how the group leaves loops. The
paired ballot reconstructs the full scalar condition before branching, so
all 32 threads have the same scalar PC. Entry, back edge, and exit of each
tagged loop therefore agree across the entire group. A site inside the loop
is reached equally often by every thread. The translator can use the v63
tagged exit without a generation counter, a shared continuation flag, or a
barrier to poll another wave. Groups with a second console wave retain the
existing group-wide termination test.

An archived world frame records direct tensor dispatches with one through five
groups in X and one in Y and Z. The title descriptors request R16_UINT for
`d329` and R16G16B16A16_UINT for `c660`. A synthetic packed row needs a
multiple of four columns if each group is to own its output texels. At stride
94, row 64 column 92 and row 65 column 0 both map to packed texel 1527.
Different groups can then update the same texel. The exposure dispatch has
40 × 23 × 1 groups and writes a 40 × 23 × 32 R16G16_FLOAT volume.

On the RTX 5080, for X group counts 1 through 5 with a synthetic reduction
length of 67, median dispatch times were 9.627–9.725 ms wave and
0.314–0.316 ms paired for `d329`, and 8.650–8.733 ms wave and 0.321–0.322 ms
paired for `c660`. Every UAV matched between the two forms on all ten grids.
The paired exposure dispatch took 0.144 ms and all 117,760 output bytes
matched the wave oracle run in bounded strips. Replaying the histogram
reads against the LDS values from before publication changed 68,043 bytes.

Two 250-second warm world runs retired all three programs. Pairing 103
frames by the three dispatch counts gave 8,536 samples of each tensor and
103 of exposure per version. The per-program GPU milliseconds per paired
frame went from 291.212 to 10.115 (`d329`), 236.970 to 9.818 (`c660`)
and 208.302 to 0.337 (`39d4`). Median GPU milliseconds per dispatch were
3.055 to 0.115, 2.714 to 0.112 and 206.179 to 0.330, respectively.
These intervals can overlap across queues. The cold stage comparison,
782-run shader bench and 242-section negative suite passed. The two world
runs recorded zero NVIDIA driver resets.

### 11.20 Translator 73 paired UAV order and target qualification

The three full compute keys in 11.19 may use single-wave loop exits only on
PCI device `10de:2c02` with UMD `32.0.16.2114`, the target measured in 11.15.
The device module checks the selected adapter at startup. A failed query or
different target leaves the ordinary loop gate in effect. `XS_HOT3=0` turns
off admission for these programs for a paired-versus-wave timing comparison.
Offline tools use `--target-rtx5080-62114` to cross-compile for the same
target without initializing DXGI. The stage key includes an admission tag,
PCI IDs and UMD for an admitted program. The fixture admission option also
has a distinct key. Reflection counts loops containing barriers separately
from loops that need the inter-wave termination protocol.

For an admitted group the access analysis keeps read and write bits for each
IR binding that the program both reads and writes. An instruction containing
a store conflicts with any prior access to its binding. A load conflicts
with a prior write. An atomic counts as both. The analysis joins dirty bits
across control flow, including loop back edges. A group site clears them and
orders UAV memory using `AllMemoryBarrierWithGroupSync` whenever a read/write
binding is tracked. For the three programs in the order in 11.19, the emitted
site counts are 40, 16 and 9. They contain one, one and two loops with sites.
All three use scalar PC exits.

The bench runs the own-code wave64 LDS loop through both container paths.
In the packed UAV fixture, four odd-row writers and four even-row readers
share four texels at width 30. The independent host shader uses an explicit
all-memory barrier. A second run delays stores until their next publication
point, so the missing-site control can expose stale data even on a host
which happens to publish the ordinary stores immediately. The negative
suite also checks the two-host-wave and divergent-loop-exit mutants on the CPU.

### 11.21 Single-wave 10 by 10 tile fills (translator 74)

`aa12c4f753b1d89c` and `ef012c7e511ff01f` each dispatch an 8 by 8
group per output tile. The pair of prefix-count instructions gives each
thread its console lane number. The tile fill visits indices 0 through 63
on the first iteration and 64 through 99 on the second. Only lanes 0
through 35 remain active on that iteration.

The first program writes the first tile at dword
`10 * (i % 10) + i / 10` and the second at dword `100 + i`.
Both mappings give each of the 100 producers its own cell. The reads
cross lanes. For example, the first tile lookup at local (0, 1) reads
cell 1, which producer 10 wrote. The second program writes halfword
`i`. Adjacent writers own different halves of the same host dword.
The paired store merges each write with an atomic compare-exchange and
retries with the observed dword. The first output lane can read the
second lane's halfword.

Both programs use the adapter check and scalar loop exits from 11.20.
The first emits 12 ordering sites and the second emits two. The
`half_tile` regression checks a two-round fill against direct reads
from the source buffer. Its negative control swaps the two halfword
destinations of every dword.

On recorded frame 1450 inputs, swapping the aa12 LDS dword address changed
381,200 bytes. Swapping the ef01 LDS halfword address changed 461,898 bytes.
Each comparison used 117,964,800 bytes of full-precision UAV output.
The full shader bench passed all 809 runs, including both half-tile forms.
The negative suite preserved all 250 translator 73 outcomes. The
swapped-halfword fixture changed all 64 written words.

Merged onto main 81 as translator 87 (branch integ87, 2026-12-03). The content keys, the fixture and
the measurements above are unchanged; translator numbers 82-86 belong to other branches.

### 11.23 Single-wave 4 x 4 x 4 volume tile fill (translator 108, branch wave45)

`45b32d6f6b6449bf` (full key `45b32d6f6b6449bf19e3b1ab249ba466`: code, metadata and state packet; offline stage
`f5e0f31038247f5f`, packet `ef0fdafc14b9a144`) is a 4 x 4 x 4 group, native wave64, one console wave per group, one
dispatch of 8 x 4 x 16 groups per gameplay frame on the direct queue. In the wave model it took 10.4 ms per dispatch
(perf106 ranking, lever 1), over the 5 ms wave gate. Its paired form needs sites inside its two 5 x 5 neighbourhood
loops, which the g-loop gate held back. Like aa12c4f7 / ef012c7e (11.21) the group is one host wave, so it is admitted by
its full key for the single-wave loop exits of 11.19-11.20, on the qualified target only (elsewhere the DXIL is byte for
byte the forced wave model's). Paired: 17 sites, 0 g-loops, 4 loops containing sites; `hybridcheck.py` and
`dxbreakcheck.py` pass. The text equals the one wave2's general shape rule (11.22, not merged) emits for this program.

**The two obligations a per-lane form has here, and why the paired form meets them.**
- *64-lane prefix count* (+0x58 `v_mbcnt_lo_u32_b32 v6, -1, 0`, +0x70 `v_mbcnt_hi_u32_b32 v6, -1, v6`). The mask is the
  constant -1, so v6 is the console lane number 0..63. The paired form runs the wave IR's statement for the CONSOLE lane
  each half holds (`l = l0` and `l = l0 + 32`): `mbcnt_lo` gives `countbits(-1 & ((1 << l) - 1))` for `l < 32` and
  `countbits(-1) = 32` for `l >= 32`, and `mbcnt_hi` adds `countbits(-1 & ((1 << (l - 32)) - 1))` for `l > 32`. The upper
  half thus adds the population count of the lower half's mask, exactly as the machine; no host wave intrinsic is
  involved (a host `WavePrefixCountBits` would count only 32 lanes: the `prefix32` control below).
- *LDS addresses* (+0xe8 `ds_write_b32 v7, v8` and the 14 other fill stores). The paired form keeps the program's LDS as
  ONE group array (nothing is made lane-private), so no address has to be proven private; what it needs is that (a)
  accesses of different instructions keep the wave model's order: an order site stands before every store after a
  store and before the first read (14 + 1 sites in the fill, 2 in the loops), and (b) no two lanes of ONE store
  instruction write the same dword (the order 11.6 leaves to the host). (b) holds: the fill is unrolled into five rounds
  r = 0..4, round r's producer for console lane l is cell `i = l + 64 r` (v7 = `((i >> 6) << 3 | (i >> 3) & 7) << 3 | i & 7
  = i` for i < 320), stored at dword `i` (the +0xe8 zero for cells outside the volume, or the packed image value at
  +0x178, under complementary EXEC) and at dword `320 + i` (+0x1dc, all lanes): a bijection per instruction, all below
  640 dwords of the 768 allocated (the bound check never trips).
- The reads cross lanes and halves: the centre read at +0x7f0 (`ds_read2st64_b32`, cells `64 (z + 1) + 8 (y + 2) + x + 2`
  and `+ 320`) reads round z + 1's producer `(8 (y + 2) + x + 2) mod 64` for thread (x, y, z): another lane for all 64
  threads, the other half for 32. They stand behind the site after the last fill store.

**Fixture** (`xl-scratch\claude-wave45\fix\w45fix.cpp`, from wave2's swfix: synthetic resources from the reflection,
float volumes as RGBA32F so all four channels are compared; `--set` fixes buffer dwords, `--special` puts NaN, the
infinities, -1, 32768, ±0 and 1 into 1/16 of the texels). Title size 8 x 4 x 16 groups, every run its own gpurun job:

| inputs | wave model | paired | UAV words differing (of 2,097,152; written ~262 k) |
|---|---|---|---|
| A: seed 7, buffers random | 4.324 ms | 0.067 ms | 0 |
| B: volume 32 x 16 x 64 (t20 +1004..1012), branch words set (t8 +536 = 0, +92 = 1.0, t94 +2352, t7 +200), specials | 4.585 ms | 0.075 ms | 0 |
| C: as B, seed 11, t8 +536 = 1 (the other branch), specials | 4.604 ms | 0.077 ms | 0 |

Negative controls on B (the paired text mutated, compiled by the fixture, same inputs): `prefix32` (console lanes
32..63 count 0 below them in the low dword) 206,987 words differ; `collide` (the upper half stores to the lower half's
cell in all 15 fill stores) 248,947; `swap` (every fill store at dword `i ^ 1`) 216,813. The unmutated text through
the same path: 0. Census against main 106 (`recount_incremental.py`, qualified target, typed views): 0 pipelines added,
lost or changed; exactly one program and one stage form changed, this one (wave -> paired, 17 sites; its stage
fingerprint `18ed066c...` equals wave2's). `XS_HOT3=0` turns the admission off again (with the other five keys) for a
paired-versus-wave comparison. Full `build.cmd` passed (test phase 978 s, 0 driver resets); `bench.cmd` all 918 runs
passed (as main 106; 0 resets); `negative.sh` 325 of 325 sections with main 106's outcome (0 resets); fixtures 0 resets.
Real title inputs were not captured (no world run in this branch); the world run should show the
program at well under 1 ms per dispatch (synthetic: 60x) and the image unchanged.

Merged as translator 112 (branch train112, 2026-12-04, with ctwins 107 and black107 111). With the compute twins in,
the program's Texture3D reads are channel-class twins (class dword bits `00000003` for the paired form, `0000000f` for
the wave form in the fixture), so the stage fingerprint is `83354b3c...` instead of `18ed066c...`. Fixture rerun on
the merged tree (the class dword set from the bound views; `xl-scratch\claude-train112\fix`): A 4.327 / 0.068 ms,
B 4.596 / 0.077 ms, C (no specials) 4.626 / 0.075 ms, C with specials 4.617 / 0.075 ms, wave / paired, 0 words differ in
each; mutations on B: `prefix32` 206,747, `collide` 242,384, `swap` 216,813 words differ; unmutated 0. Census of 112
against 106: this program is the only change beyond ctwins' 41 pipelines and 37 programs.

### 11.25 The GI / lighting filter in the hybrid form (translator 113, branch gifilter)

`c1e17366c670a0f1` (full key `c1e17366c670a0f1e687e941622809a2`: stage `a89dd96ca5782181`, packet `853e7672231292df`;
the world's GI / lighting filter, one ExecuteIndirect a frame) and its sibling `1764c76cf5041f3c` (full key
`1764c76cf5041f3c2903b3c8a5f6e20e`: stage `0e24234942c87930`, packet `af16877009b8af71`) are offline compute programs
with an 8 x 8 x 1 group, native wave64: ONE console wave per group, a 1D grid of four groups per 16 x 16 tile of a
typed tile list (`x0 | y0 << 16`, entry `group >> 2`, quarter `group & 3`). Translator 107 gave them channel-class
twins (mixed textures), which left them in the wave model, refused by name as an unmeasured software-wave dispatch.

**The loop and the barriers.** The native code has no `s_barrier` (one wave per group). Each program has ONE loop, an
LDS fill (`c1e`: +0x2e8..+0x49c, `1764`: +0x1e4..+0x358): every lane loads its texel of the neighbourhood (image loads,
an id texture compared with -1), stores three dwords at `12 i + 4` (`c1e`; `12 i` in `1764`) and one packed half pair
at `772 + 4 i` (`768 + 4 i`), `i` = the lane's transposed index (a bijection of 0..63: no two lanes of one store meet),
then `v_add_nc_u32 v1, 64, v1` on the back edge. The only exit is `v_cmpx_ge_u32 exec, 0xffffffbf, v1`;
`s_andn2_b64 s[a:a+1], s[a:a+1], exec`; `s_cbranch_scc1` (loop again while some lane has `v1 > 0xffffffbf`). The
branch reads SCC, a scalar: the loop is wave-uniform by construction, and with one wave per group it is group-uniform.
Its trip count is also data-independent: `v1 = 8 tid.y + tid.x` is 0..63 and EXEC is all 64 lanes at the entry (`c1e`
sets `exec = -1` at +0x19c; `1764` writes EXEC nowhere before the loop), so every lane leaves after round 1 (the
compiler's `for (i = tid; i < 64; i += 64)`). The per-lane forms need sites in the loop because the wave model orders
the fill's store instructions (5.3: a store after a store, and across rounds the store after itself), which makes it a
g-loop; the reads of the filled tiles come after the loop.

**Why the general gate does not apply.** 11.15 held back g-loops after two hangs: (a) a paired program whose two host
waves left loops through DXC "dx.break" edges inside a barrier loop (11.16, 11.18), and (b) a world run with 47 hybrid
g-loop programs, cause not isolated (11.15). Here: the hybrid form's skeleton is G1-G4 by construction (Theorem U: every
thread passes the same `XL_SYNC`s whatever any register holds; `hybridcheck.py` passes both texts); `dxbreakcheck.py`
finds no dx.break exit in either DXIL; and the program's own exit is uniform with a constant trip count (above), so the
g-loop makes exactly two rounds for every group (the fill round and the round whose test finds no wave inside).

**The form: hybrid, not paired.** With the paired single-wave loop exits of 11.19 (the first attempt of this branch:
9 / 5 sites, no g-loop) the GPU results differed from the wave model in rare output halves on realistic inputs (`c1e`:
168 of 2,088,960 written words at 960 x 544; 64 at 1280 x 720; `1764`: 12 at 1280 x 720), deterministic run to run.
Not the LDS (every cell preset to 0 or to a NaN pattern: same results), not the denormal mode (DXC `-denorm ftz` for
both forms: same 168), not the shader model (the hybrid text compiled for 6.6 gives the hybrid's results). The same
paired TEXT matches the wave model bit for bit once it carries probes (a store per instruction for one lane), and also
once every `mad` is computed in double precision: the text is right, and the host compiler's code for the plain paired
DXIL rounds some float step differently (most likely a `mad` it does not fuse; DXIL's precise FMad does not promise
fusing). The hybrid form (71 / 27 sites, 1 g-loop each) matched the wave model on every input set below, and costs
5-12 % more than paired. So the two keys skip the paired form (`translate.cpp`, `Program::gi_hybrid`), their g-loop
passes the 11.15 hold-back, and the admission is folded into the stage key (`GIHYBRD1`); `XS_GI_HYBRID=0` refuses them
again. Neither program reads and writes a binding (the two UAVs are stored only), so 11.20's UAV order sites are not
needed. No adapter qualification: the hybrid form uses no host wave intrinsic.

**Fixture** (`xl-scratch\claude-gifilter\fix\gffix.cpp`, from wave45's w45fix: resources from the reflection; every
2D texture W x H with four 32-bit channels (float or uint by the bound class) so every channel read or stored is
distinct and compared; raw constant buffers floats in [0, 1) with the screen size, its reciprocal, the half-resolution
size and the exposure set at the offsets the programs read; the tile list covering the screen in raster, shuffled or
edge order (tiles partly outside); one dispatch, both UAVs dumped whole). Wave model against the admitted hybrid form,
0 differing words in all ten comparisons:

| data set | screen, groups | c1e: written words, distinct values | 1764: written words, distinct values |
|---|---|---|---|
| A real, raster, float arms | 960 x 544, 8,160 | 2,088,960 / 463,737 | 2,088,960 / 481,205 |
| B 1/64 specials (NaN, inf, -1, max, denormal), shuffled, UAV 17 path | 960 x 544, 8,160 | 2,087,640 / 934,608 | 2,088,085 / 1,229,637 |
| C edge tiles, every twin on its uint arm | 960 x 544, 8,160 | 1,816,552 / 198 | 1,801,195 / 294 |
| D every twin on its float arm (tile list too) | 1280 x 720, 14,400 | 3,686,400 / 811,085 | 3,686,400 / 878,099 |
| E 1/16 specials | 960 x 544, 8,160 | 2,082,449 / 230,131 | 2,083,239 / 267,661 |

Controls on A (the hybrid text mutated, compiled by the fixture): every ballot gathering the bit of lane ^ 1 (wrong lane
map of the mask exchange) changes 582,404 / 291,648 words; the order site between `c1e`'s one-lane `ds_or` of the quad
mask and every lane's read of it removed, host wave 0 delayed before the `ds_or`: 920 words; `1764`'s first value
exchange (`v_readfirstlane`) without its barrier, host wave 0 delayed: 243,188 words; the same delays with the barriers
kept: 0 and 0. A value-slot lane map (`src ^ 32`) changes nothing in either program: their value exchanges are an OR
reduction over the wave and reads of wave-uniform values, which no lane map can see. The fill -> read order of the LDS
tiles is kept by the g-loop's own exit barrier; removing it breaks G2 (a mutant that can hang): not built.

GPU time per dispatch (RTX 5080, driver 32.0.16.2114, data A, median of 9; the wave model of 3):

| program | 8,160 groups (960 x 544) | 14,400 (1280 x 720) | 57,600 (2560 x 1440) |
|---|---|---|---|
| `c1e17366c670a0f1` wave model | 26.27 ms | 40.28 ms | not run (one group 1.38 ms; over the 240 ms fixture budget) |
| `c1e17366c670a0f1` hybrid (admitted) | **0.252 ms** | **0.454 ms** | **1.795 ms** |
| `c1e17366c670a0f1` paired single-wave (not taken) | 0.241 ms | 0.421 ms | 1.620 ms |
| `1764c76cf5041f3c` wave model | 14.50 ms | 24.57 ms | 93.43 ms |
| `1764c76cf5041f3c` hybrid (admitted) | **0.171 ms** | **0.302 ms** | **1.134 ms** |
| `1764c76cf5041f3c` paired single-wave (not taken) | 0.156 ms | 0.281 ms | 1.013 ms |

These inputs keep most lanes on the filter's main path: the wave model takes 1.4 ms for ONE group of `c1e` here
against 0.2 ms with ctwins' inputs (constant buffers of small integers), whose 3.3 / 5.7 / 22.6 ms were therefore an
underestimate. Real title inputs were not captured (the frame dumps list the dispatch as left out, without bindings).

Census against translator 111 (`recount_incremental.py`, qualified target, typed views; translator 111 = census107b,
0 changes): exactly these two pipelines and programs change (refused -> hybrid, 71 / 27 sites, 1 g-loop each), 0 lost.

Merged as translator 117 (branch train117, 2026-12-05, with gbcull 109 and vol32 114 on main 115). Audit S1 of
gifilter: the key no longer bypasses the 11.15 hold-back for any hybrid text; `translate.cpp` admits the g-loop only
when the emitted text has the measured structure (one g-loop and `Program::gi_hybrid_sites` order sites: 71 for
`c1e17366`, 27 for `1764c76c`), else the program is held back with the note "the GI filter's text is not the measured
one (...)". The merged texts are not byte-identical to the measured `c1e.113h.hlsl` / `w1764.113h.hlsl`: besides the
version line, exactly vol32's d16 float arm differs (the helper `xl_half_bits` / `xl_half_to_float` is added and the
six (c1e) / four (1764) d16 stores of UAVs 17 and 19 widen their halves with `xl_half_to_float` instead of
`f16tof32`); everything else, sites and g-loops included, is unchanged. gffix rerun on the merged tree
(`xl-scratch\claude-train117\gffix`, data sets A-E of the table above, wave model against the admitted form): 0
differing words in all ten comparisons, the same written words and distinct values as on 113, and the admitted
form's output equals 113's word for word; 0 driver resets.
### 11.24 The f16 tensor tile programs: short f16 helpers and the hybrid form (translator 110, branch chain1; 120 on main 115)

`c660b9c0b4592bc4` and `d329b67d0505e02d` (11.19) are f16 matrix products: an 8 by 8 group (one console wave64)
computes a 32 by 32 output tile, every lane a 4 by 4 block, as 16 f16 accumulators (`v_fma_f16` / `v_fmac_f16` with
op_sel halves), over a K slice of at most 256 in rounds of 32; both stage the two input tiles in LDS each round and
add their tile to the output (read-modify-write) at the end. c660 reads and writes R16G16B16A16_UINT views, d329
R16_UINT views. The title dispatches each as one group, 66 times a frame (perf106: 115 us per call, 15 ms of q0 per
frame).

**Why they were slow.** One round is 512 f16 fmas per lane. The exact emulation (`xl_fma16`, then `xl_f16_rne`) is
about 45 host instructions per fma, and the paired form runs both halves of the wave on ONE 32-thread host wave: the
whole dispatch is a single host wave issuing about 46,000 instructions per round per thread. Measured with the fixture
below (one group, K = 32, i.e. one round, which reproduces the title's 115 us): 111.6 us. A timing-only variant with
an inexact native `mad` and `f32tof16` (not usable) ran in 14.6 us, so the arithmetic, not the barriers, LDS or memory,
was the cost; 8 rounds (K = 256) took 852 us, 106 us per round.

**Change 1: the same helpers, shorter (`short_f16`, XS_SHORT_F16=0 keeps the long bodies).**
- `xl_f16_rne` (every f32 to f16 rounding of these programs): clamp the magnitude to 65536 (larger values and the
  infinity become the infinity), take `E' = max(E, -14)` from its exponent, add `K = 2^(E' + 13)` in f32. The sum lies in
  [K, 2K), where the f32 spacing is 2^(E' - 10), the half's spacing at E' (subnormals included), and the f32 add
  rounds to nearest even, so the sum is K plus the correctly rounded value; its mantissa field is the half's
  significand counted from that binade, and `mantissa + ((E' + 14) << 10)` is the half's bit pattern (a carry into the
  next binade, 65520 and above into the infinity, included). NaN keeps the long form's mapping. No branches.
- `xl_fma16`'s round-to-odd step: `if (|e| > 0) u = (u - sign(e) != sign(s)) | 1` in place of the long condition.
  A finite sum has a finite exact error (the product of two halves is exact and below 2^33); an infinite or NaN sum
  has a NaN error (inf - inf in the TwoSum), and a NaN compares false, which is what the long form's exponent test did.
- Proof, on the GPU through the translator's own compile path (`xl-scratch\claude-chain1\proof`, f16proof.exe, the
  helper text cut from the two translations): `xl_f16_rne` long vs short on all 2^32 f32 inputs: 0 differences; the
  round-to-odd statements on all 2^32 sums times 16 error classes (+-0, +-2^-48, +-1, +-2^20, +-denormal, +-inf, NaNs),
  restricted to the pairs the TwoSum can produce: 0 differences in 68,719,476,736; the whole half fma (long vs short)
  on all 2^32 (a, b) half pairs for 18 values of c (+-0, +-1, +-min subnormal, max subnormal, min normal, +-max, +-inf,
  two NaNs, and four ordinary values): 0 differences. Negative controls of the harness (each must differ): the clamp
  at 65504, the subnormal threshold one binade off, the round-to-odd without direction.

**Change 2: the hybrid form (`tile_hybrid`, XS_TILE_HYBRID=0 keeps the paired single-wave form).** One console lane per
host thread (11.13): 64 threads, two host waves, half the statements per thread. For these two keys the paired form is
skipped, their one g-loop is not held back (11.15's gate: the programs are measured; `hybridcheck.py` G1-G4 and
`dxbreakcheck.py` pass on their text and DXIL), and 11.20's read-write binding order applies to the hybrid form too:
a site before every access of the output binding that conflicts with an earlier one (the loads and stores of the
read-modify-write), and `XL_SYNC` is `AllMemoryBarrierWithGroupSync`. Sites: c660 20 (paired 16), d329 60 (paired 40);
1 g-loop each. The hybrid form needs no host-wave layout (no adapter qualification).

**Fixture** (`xl-scratch\claude-chain1\fix\chfix.cpp`, title formats R16G16B16A16_UINT / R16_UINT, shape in the raw SRV:
M, K, N, slice; f16 data sets: real (2^-8..4), tie (small integers times powers of two: exact products, many ties),
wide (every finite exponent), special (wide plus 1 in 8 of +-0, +-inf, NaNs, +-max, subnormals); a chain of 3 dispatches
with UAV barriers (the output accumulates), every UAV dumped).
Translator 110 (hybrid, short helpers) against main 106's paired text and against translator 110 with
XS_TILE_HYBRID=0 (paired, short helpers): both programs x 4 data sets x 4 shapes (M 32 K 32 N 32; M 30 K 67 N 30, partial
rows, columns and K; M 32 K 256 N 32; M 32 K 300 N 32 slice 1): 64 comparisons, 0 differing halves (every output half
of the chain changed: 894 to 1,024 per run). Negative controls (c660, K 256, tie and special data, against the
candidate): the y lane map (977 / 889 halves differ), the rounding clamp at 65504 (1,024 / 0), the site between the last tile store and the first tile read without its barrier, with the lower host wave delayed before that store (147 / 0; the same delay with the barrier: 0 / 0; without the delay the race did not show: 0 / 0).
The round-to-odd without direction changed no half on these data (the exhaustive proof above covers that case).

GPU time per dispatch, one group, chains of 66 dispatches with UAV barriers (median of 7 chains; RTX 5080, driver
32.0.16.2114; K 32 is one round, the title's cost):

| program | K | main 106 (paired) | 110 paired + short helpers | 110 hybrid + short helpers (default) |
|---|---|---|---|---|
| c660b9c0b4592bc4 | 32 | 110.97 us | 53.11 us | **32.13 us** |
| d329b67d0505e02d | 32 | 112.77 us | 57.20 us | **38.14 us** |
| c660b9c0b4592bc4 | 256 | 851.82 us | 406.30 us | 233.48 us |
| d329b67d0505e02d | 256 | 847.68 us | 411.66 us | 248.82 us |

At the title's 66 + 66 calls a frame: 14.8 ms to 4.6 ms of serial q0 time (-10.1 ms). The 66 dispatches are a dependent
chain (each reads what the previous layers wrote, with other programs between them; perf106 frame dump): they are not
merged. Not taken: a native f16 `mad` (14.6 us in the timing-only variant), because neither D3D12 nor DXIL promises a
fused, correctly rounded f16 multiply-add, and the compiled program could not be checked against the 2^48 inputs.

Census against main 106 (`claude-gtwins\census106`, incremental): pipelines 0 added, 0 lost, 0 changed; programs and
stage forms: exactly these two changed (paired 16 / 40 sites to hybrid 20 / 60 sites, 1 g-loop each). Full build passed
(xshader_test 3,190 checks), shader bench 918 of 918, negative suite 325 of 325 sections with main 106's outcome
(XS_RESULT_CACHE unset). 0 driver resets in every run of this branch.

**Merged onto main 115 as translator 120 (2026-12-05), with the audit's fixes.** After 107-115 the typed buffer views of
both programs are channel-class twins; the hybrid text keeps 20 / 60 order sites and one g-loop, `hybridcheck.py` and
`dxbreakcheck.py` pass on the hybrid and the paired text of both. With XS_SHORT_F16=0 XS_TILE_HYBRID=0 the text equals
main 115's but for the version line.
- M1: the hybrid form is taken only for the measured text: `Program::tile_hybrid_sites` (20 for c660, 60 for d329) and
  exactly one g-loop (translate.cpp); any other hybrid text of these keys is not taken, with the note "the f16 tile
  program's text is not the measured one (n g-loops, m sites; measured 1 and k)". The admitted text has the note
  "admitted to the hybrid form (README 11.24)".
- M2: these programs try the hybrid form first and then the paired form with all its own gates, so a held-back or
  failed hybrid text keeps the measured paired form (the same text as XS_TILE_HYBRID=0), never the wave model.
- S1: `tile_hybrid` needs the single-wave admission (qualified adapter and UMD, folded into the stage key); elsewhere
  the paired path with its own refusal.
- S2: the four helper texts are named constants of `emit_hlsl.cpp` (`xs::f16_helper_hlsl`); `xshader_gputest
  --f16-short-proof` (in `bench.cmd`) proves short = long on them: xl_f16_rne all 2^32 inputs, the round-to-odd step
  2^32 sums x 16 errors, the half fma 2^32 (a, b) x 18 addends, 0 mismatches; controls `--negative clamp | subn | rto`
  1,879,056,386 / 1,895,809,026 / 2,122,317,824 mismatches. shader_test: an own-code wave64 loop with LDS and two
  barriers: with the measured site count hybrid (1 g-loop), with n + 1 or n - 1 paired, byte-identical to the
  program without `tile_hybrid`, the note names both counts.

Fixture on 120 (`xl-scratch\claude-chain1\fix\chfix120.cpp`, the twins bound to the same UINT views): the 64
comparisons against main 115's paired text, 0 differing halves (894 to 1,024 halves changed per run); controls (tie /
special): lane map 974 / 888, clamp 1,024 / 0, missing barrier with delay 151 / 0, delay with barrier 0 / 0. Times per
dispatch (chain of 66, median of 7): K 32: c660 111.41 us (115) / 53.57 (paired, short) / **32.24** (hybrid), d329
114.59 / 58.29 / **38.49**; K 256: c660 852.83 / 406.96 / 233.60, d329 851.80 / 414.61 / 250.46.
Census of 120 against main 106 (`claude-gtwins\census106`): 0 pipelines lost; against train112's census (112) exactly
six programs differ: grow112's four d16 programs (115) and these two (paired 16 / 40 sites to hybrid 20 / 60, 1 g-loop).
Full build passed (xshader_test 3,199 checks, test phase 1,014 s), shader bench 922 of 922 (with the proof and its three
controls), negative suite 325 of 325 sections with 112's outcome, 0 driver resets. World run (`claude-chain1\fix\w1`:
warm cache, exclusive, DRED on, 300 s, ended by xlaunch, exit 0, 0 driver resets): both keys logged "admitted to the
hybrid form", 10,813 dispatches each, 53 a frame; GPU time median c660 40.8 us, d329 45.3 us (3 of 10,813 each above
500 us, at most 2.3 ms), 4.8 ms a frame together; translator 115's world run (`claude-site4\fix\w1`, no DRED): 119.0 /
119.9 us, 12.8 ms a frame. Not done: an in-world image A/B against XS_TILE_HYBRID=0 (the fixture compares the outputs).

## Guarded scalar reads and half medians (translator 71)

The scalar demand proof follows forward branches through a join. It carries
known bits through scalar moves, compares, selects and logic. An SCC branch
supplies its flag value on each edge. When a guard is undecided, the proof
visits both forward edges and keeps the bits they agree on at the next join.
An exact zero in EXEC or VCC can decide a mask test. A nonempty mask alone
leaves both edges possible in the lane and quad models. The guarded retry
is restricted to these models.

Each value carries the set of incoming SGPRs and SCC it can depend on.
Scalar logic can eliminate a dependency, for example by ANDing with zero.
A branch, a memory operation, or any other unmodelled reader demands the
values it observes. Back edges use ordinary liveness, and an opaque operation
or an exhausted proof budget can leave the original refusal. The lowerer
uses a predecessor's register view or validity windows only when the proof
shows that execution from the other predecessor cannot observe its input.
The scalar read and descriptor checks still run at the instruction that uses
the value. Inverted native guards fail on the reachable invalid load, numeric
descriptor read, or SCC use. Refusal fixtures also cover a nonuniform mask,
VCC and EXEC rewrites, a changed mask at a back edge, disagreeing masks at a
join, and a VCC rewrite in whole-quad mode. The proof emits no runtime code.

`v_med3_f16` uses the RDNA2 selection order on half encodings. A NaN selects
the ordered `MIN3_F16` path. For finite values and infinities, the first
operand numerically equal to the maximum is removed, and the greater of
the remaining operands is selected. We read RDNA2's comparison against the
maximum as numerical equality, so both zero encodings compare equal when
identifying the operand to remove. This mixed-zero rule is an assumption.
The final selection uses the ordered half maximum to retain the zero sign.
Source sign modifiers, half selection,
denormal modes and clamp use the existing half extrema rules. Active half
output scaling retains its named refusal.

The fixtures exercise all six operand orders, quiet and signaling NaNs,
infinities, both zero signs, subnormals, ABS, NEG and clamp. The guarded
pixel fixture also compares six material targets and depth with and without
the scalar load.

The 28,139-call CPU recount compiled 23,827 complete pipelines, up 108 from
translator 65 with zero losses. It added 101 pixel and 84 mesh program blobs.
All 1,258 previously translating compute programs kept their execution models.
One existing mesh-stage fingerprint changed in a newly complete pipeline.
The mesh stage now exports the per-primitive `XLPACK` key required by its
pixel partner's packed whole-wave section. The archived world candidate labels
include 22 newly translating R4 stages, 23 R11 stages by label, all 12 R13
stages, and 59 R15 stages. Several labels have more than one stage blob or
pipeline state in the dump.

## Translator 88 typed view bindings

A full-width unsampled compute Texture2D load can use the float or unsigned
declaration regardless of how later instructions use the result. A
full-width Texture2D store with no fixed channel evidence can use the same
pair of declarations. The branch selects the actual host view class and
preserves the source register bits until the view converts them. The binding
uses the existing one-dword channel constant and an aliased range in the
derived root signature. The translator leaves d16 packing and atomics with
their fixed element types.

The device classifies descriptors when publishing them, using two additional
bits per descriptor. The format classifier recognizes both depth-plane SRV
formats as float and the two stencil-plane formats as unsigned. Copies carry
the class, and each bind-ring copy keeps its own class bits. Command recording
checks the used slots in 64-entry masks. The queue rechecks the masks of
volatile direct views before each execution. Incompatible, signed and unknown
fixed-table typed bindings have named refusals. Dynamically indexed typed
bindings (outside a fixed root table) have no class proof: by default they are
issued as in translator 81, counted and named once per program, an open
exactness gap; `XL_TYPED_INDEXED=refuse` refuses them by name (README.md
"Translator 88 typed views"). The typed check is the last gate before a command
is recorded. The d16 scalar UAVs retain their width, backing and identity checks.

`xshader pipelines --typed-views <path>` exports the compile-time declarations
for offline compute and graphics stages. `tools/census_typed_views.py` joins
those declarations with archived native descriptor observations and counts
the resulting outcomes by direction and element class. Pipeline dumps alone
contain no execution-time view formats. The three `viewtype_*.hlsl` fixtures
cover the UNORM store, an R32_UINT load with a floating-point consumer, and a
cleared D32_FLOAT_S8X24 depth plane. Their mutations mark the selected arm
while keeping its view format valid.

The CPU recount kept all 28,139 call verdicts and all compute model choices
from translator 81. Among 101 distinct typed-view observations from archived
logs, 83 lacked a matching declaration or a refusal on translator 81.
Translator 88 selects the compatible declaration for 45 of those
observations and requires a named refusal for the other 38. Typed heap
indexing still needs a descriptor class proof; until then those commands run
unchecked by default (`XL_TYPED_INDEXED`).

On the RTX 5080 the three fixtures matched every written word. Their
mutations changed 4,096 UNORM texels, 3,052 unsigned-read results, and
4,096 depth-plane results. The build and all 867 shader bench runs passed.
The negative suite preserved all 269 v81 outcomes and detected all three
new mutations. Each validation job reported zero driver resets.

## Translator 85 pixel depth

The Xbox compiler's annotated native listing gives the register word alongside the decoded fields.
On the same synthetic PS, enabling discard adds 0x40. Adding the early-depth attribute changes
0x0010 to 0x1010 and 0x0050 to 0x1050. An early UAV writer with discard produces 0x1450.
The four SDK Z-order defines in declaration order (late, early then late, ReZ, early then ReZ)
produce 0x00, 0x10, 0x20 and 0x30 on a shader with no exports except color.
A plain late UAV writer produced 0x0200. The SDK describes bit 9 as execution on hierarchical
test failure and bit 10 as execution when the output merger has no work. The latter allows a shader
to write its UAV even with zero render targets. A failing explicit depth test can still prevent execution.
If bit 10 is clear, a console shader can skip its memory writes on a no-op draw that would execute
the host shader. Such programs receive `pixel program with memory stores without EXEC_ON_NOOP`.
The SDK listing identifies coverage-to-mask (bit 7), alpha-to-mask disable (11), dual-quad disable
(15), primitive ordering and overlap execution (16 and 17), POPS sample count (20–22), and pre-shader
depth coverage (23). These fields and reserved bits outside `0x7777` receive
`DB_SHADER_CONTROL bit not modelled`.

Observed control words from distinct graphics calls with a PS in the 28,139-call dump follow.
Depth/stencil enable, comparison, write mask, stencil operations and depth bias remain PSO state.

| DB_SHADER_CONTROL | Depth and execution contract |
|---|---|
| 0010, 0050, 0150 | Ordinary color, optionally with discard. Host depth/stencil updates use surviving coverage. |
| 0011, 0051, 0151 | Unrestricted depth output. A surviving fragment uses its exported depth. |
| 0070 | Early then ReZ preference and discard. Leave host early rejection to hardware. A discarded fragment cannot commit a depth write. |
| 0400, 0440 | Late order and execution on a no-op, optionally with discard. `EXEC_ON_HIER_FAIL` is clear, so the console can skip hierarchical rejects that the host still executes. UAV effects on those rejects remain unverified. |
| 1010, 1050 | Force depth/stencil first, optionally with discard. Failed samples do not execute observable shader writes. Later discard can suppress color while a passing sample retains its depth/stencil update. |
| 1410, 1450, 1550 | Same forced order, plus execution on a no-op. The depth-tested UAV-only draw uses this form. 1410 also occurs with depth and stencil writes enabled. |
| 2061 | ReZ preference, discard and a promise that exported depth is at most raster depth. Emit `SV_DepthLessEqual`. |
| 4151, 4441 | Promise that exported depth is at least raster depth. Emit `SV_DepthGreaterEqual`. `4441` requests execution on a no-op with late order. |

With depth writes disabled, forcing early tests still filters UAV writes, and stencil still follows its own
write mask and operations. With writes enabled, forcing early tests also commits depth before discard.
The Xbox SDK's pixel shader option documentation and its own HLSL compiler agree on that distinction.
The mask-enable flag in 0150, 0151, 1550 and 4151 can be set without a mask channel. The sampled
programs export no mask data, and the existing refusal still covers an actual unsupported mask channel.
The table describes native PS state even when another stage or instruction prevents translation.

Conservative mode 1 and 2 add 0x2000 and 0x4000 respectively. The SDK's HLSL direction probes produce
0x2011 and 0x4011. DXIL requires centroid or sample interpolation on a consumed position for these
outputs. Container PS records identify the position location at +0x140 in the stage-specific record.
In a single-sample packet center and centroid coincide. A multisample offline PS with an unproved
position location receives a named refusal when it consumes raster position. Forced early mode with
an unproved order, hierarchy override or Z/stencil export also receives a named refusal.
Both APIs assume the shader keeps its conservative-depth promise. The translator emits the depth value
unchanged. D3D leaves the outcome undefined if the shader breaks the promise. The title's offset and
interpolation arithmetic could break it at rounding boundaries. The GPU bench deliberately breaks the
promise in a 2061 fixture with discard, three color targets, and depth and stencil writes. It checks
observed RTX 5080 behavior. `GREATER_EQUAL` rejects samples where raster depth fails, even if the
export would pass. `LESS_EQUAL` accepts samples where raster depth passes, even if the export would
fail. Both write the raw exported depth on surviving samples.
The SDK compiler inserted a minimum against raster depth in the synthetic shader. A checked native
instruction patch replaces that minimum with a move of the original depth literal in the offline fixture.

Set `XS_PIXEL_DEPTH=0` before starting a process to select the v81 depth mapping for comparison.
The stage cache distinguishes both settings, including container lookup with an unspecified stage.
Host pipeline cache keys include the resulting DXIL. The graphics fixtures read every D32 sample
and use 256 UAV counters across a split-depth full-screen triangle. They measure GPU time around
the draw itself. The forced-early stencil fixture also reads every stencil sample, including those
updated before the shader discards the color.

Runtime stand-ins from recognized pixel options appear by name in `d3d12_xs verdict` counts and in
the skipped-draw counts when used. Packet census results exclude runtime overrides. The world run
still needs to quantify these stand-ins. `PerSampleIteration` remains open because changing shading
frequency requires a matching shader variant. Forced early depth with the quad model and MSAA
also remain open fixture cases.
## Translator 96 wave32 scalar moves

The Scarlett GPU can run a native wave32 shader. AMD's RDNA 2 ISA manual
§2.1 describes that execution width and the SOP1 definition of `S_MOV_B64`
specifies a 64-bit scalar copy. In wave32 a vector predicate instruction
writes one dword. A scalar pair that starts at that dword can contain a second
wave32 predicate or ordinary data in the following SGPR.

The lane lowering copies the two proven views and their values independently.
It orders overlapping moves so both reads see the source before the move.
At a control-flow join the validity of each dword follows its own source.
A predicate can feed another lane operation. Reading its packed bits as a
number still requires a proof. Projected writes with an unrepresented second
word invalidate that word and a subsequent read receives a named refusal.

`predicate_pair32` exercises two predicates in a 64-thread group comprising two
console wave32s, including a select and an EXEC rewrite through the saved second
word. `pixel_pair32` uses a root-dependent scalar flag after both a direct pair
copy and a save/restore. The host references compute the expected words and
colors directly. Mutations suppress each of the three high-word assignments
and compare readback against those references.

Translator 97 refuses pair moves into either VCC word when the source is a
uniform mask whose lane bit is valid only in part of EXEC. VCC readers lack
the separate lane-bit validity proof that SGPR readers use. The unit fixtures
cover a VCC round trip, a direct VCC_HI read, and an SGPR pair copy followed
by a self-copy with reads inside and outside the saved EXEC window.


## Translator 115: d16 stores of both widths through one typed buffer view (branch grow112)

`buffer_store_format_d16_x` and `buffer_store_format_d16_xyzw` through the SAME typed buffer view were refused by name
("d16 stores of different widths through one typed buffer view") since the d16 store lowering (3f7f81e), only because
`Binding::d16_store_components` holds one width. The lowering itself never depended on it: every `FmtStore` carries its
own four channels, the x form's omitted ones zero (as the GFX10 formatted store fills them, the premise the device's
RGBA16_UINT d16 proof already rests on, `xs_device.cpp` d16_uint_bits), and on a one-channel view (R8/R16/R32_UINT)
only channel x reaches memory for either form. The binding now reports the widest form (4), so nothing reads a mixed
view as scalar-only; the device's d16 proof (`d16_views_proven`) is unchanged.

Four compute programs translated by this alone (census): all are the title's indirect-argument resets, Dispatch(1,1,1)
programs of constant stores (the SDK compiler writes a `RWBuffer<uint>` element of 1 as a replicated d16_xyzw). The one
that mattered: `83fd257ba394ced7` resets, before the screen-space tile classification, the DrawInstanced arguments at
0x1200001c30 (4 vertices, 0 instances, 5 dwords each) and the dispatch arguments at 0x121376f7d0 (0, 1, 1). The
classifiers `2d787386a6ea0025` / `4f4b696be69a2b5e` append tiles with `InterlockedAdd` into both (their raw UAV aliases
run since aliasring, translator 112); the consumer is the ExecuteIndirect draw `36652096a24441a0` (vertex
c1b1e88703aee975, pixel 5a3b7a7802ae3eef). With the reset refused and the appends running, the instance count grew
every frame: the draw took ~0.5 ms more GPU time per gameplay frame (1.7 ms -> 110 ms in 230 frames, 3 fps).

Proof: GPU fixture `d16_mixed_width` (shader_test, fixed encodings; tests\bench.cmd): lane i stores the low half with
d16_x at i and the four halves with d16_xyzw at i + 64; against `gpu_proofs.hlsli` on R16_UINT, RGBA16_UINT and R32_UINT
views (`xshader_gputest --typed-uav` accepts R32_UINT now): 128 elements written, 0 differ on each. A mutation that
writes a nonzero second channel for the x form fails on RGBA16_UINT (and, as it must, passes on R32_UINT, where only x
is stored). Unit expectation: the mixed program translates with `d16_uint_view` and `d16_store_components == 4`.
## Root views past their run (132)

(branch rootfar, 2026-12-05; design `xl-scratch\rootfar\SPEC-fable.md`, stage S1.) The title's G-buffer mesh programs
(b6da325d and ten more, xl-scratch\claude-spikes2\REPORT.md) read vertex data through a root SRV whose descriptor they
build themselves: the root address in words 0 and 1, NUM_RECORDS -1 in word 2 (4 GiB), a raw-buffer control word in
word 3 (OOB_SELECT 3). They read up to +32 MiB from the root address. The host root view reads only what the bind
resolved: a page-mapped (PAGED, ALIAS) run ends at its last page, and the host buffer behind it continues with other
pages of the home, which the title mapped elsewhere (the G-buffer fan spikes; open point D7).

**The route.** A root SRV whose every access proves the console form reads inside its room through the host root view
(as before) and past it by title address through the raw-window directory (`xl_lookup`, `xl_homes[]`, the global
window's rows: zero copies, the mapping at submission). Per routed root parameter i the program declares three root
constants `cbuffer xl_rf<i>_cb : register(b<i>, space94) { xl_rf<i>_lo, _hi, _room }` and reads each dword through
`xl_rf<i>(o)`:
- o > 0xfffffffb: 0 (the dword ends past NUM_RECORDS; the manual's reading, which translator 74 follows);
- b = o & ~3 inside the room (room >= 4 and b <= room - 4): `xl_p<i>_t0[b >> 2]`, the direct path;
- otherwise `xl_root_far(address + b)`: one directory search per new row, then the lane's memo (`xl_rfm_base`,
  `xl_rfm`: home slot, offset, bytes left); a title page with no row reads 0 (the console would fault).

**Which views (lower.cpp note_root_far, translate.cpp root_far_route).** Provenance marks on `View::Ptr`: which half of
the root address a register holds (`ptr_half`) and whether it was edited (`ptr_edited`: s_bitset1, s_or / s_and, s_bfe
on it). At every descriptor use the four words must be: words 0 / 1 the unedited halves, word 2 known -1, word 3 known
with TYPE 0, OOB_SELECT 3, ADD_TID 0, FORMAT != 0. Then every access must be a dword buffer load (`BufLoad`) at element
0 (no idxen), never written, class SRV, a kind-11 dword buffer, in a mesh, vertex or pixel stage (`Options::root_far`
1, the default; 2 also compute; 0 off: the text before 132, no trace of the route). The first failing reason sticks and
is reported in `Binding::root_far` (xshader.h `RootFar`, `root_far_name`): NUM_RECORDS, controls, address words edited,
indexed, structured, root UAV, stage, root CBV, access form. The marks never change a verdict: a join of two
pointers that differ only in their marks merges them to the weaker claim, and the reason keeps the direct path.
`Options::root_far` is folded into the stage key ("ROOTFAR1"). The device side: src\d3d12_xs\README.md "Root views
past their run (translator 132)".

**Exactness, and what is assumed.** The direct part reads the mapping at bind time (the layer's rule for every bind),
the far part the mapping at submission (the directory's rule, closer to the console). One execution reads one
immutable directory copy, so the memo is exact. Assumed, as elsewhere: the bound at 0xfffffffc (README review S3; Mesa
differs only at o = 0xfffffffc), an unmapped page reads 0. Offsets the IR sums in 32 bits before the load (soffset +
voffset, the unaligned tbuffer path) wrap at 32 bits as before 132 (open, S2).

**Proofs.**
- T1 (shader_test, no GPU): one fixture program in 13 forms: routed (option 2; the text declares b0 space94, the room
  test and the directory read, and sets global_window), option 1 in a compute program (Stage), option 0 (no xl_rf, no
  space94, no global window), and one form per reason: NUM_RECORDS 0x1000, ADD_TID, OOB_SELECT 0, FORMAT 0, s_or on
  the high word, idxen, stride 16, a store (root UAV), a scalar load before the address, a root CBV.
- T2 (`tests\rootfar.hlsl`, bench.cmd; `xshader_gputest --root-far`): the room is 40 bytes of buffer A, A's bytes after
  it are foreign, the next title page lies in two rows of two homes (the second home starts at another offset), the
  page after has no row, and 32 bytes at 4 GiB - 16 past the view have a row. 13 rows of 64 lanes: dword, dwordx2 and
  dwordx4 across the edge, offset:8, the memo across rows, the unmapped page (0), o = 0xfffffffc (0). The offline
  (ACO) form, the title's form, PASSes in all four models (lane, wave, paired, hybrid). The SDK's native compile builds
  this descriptor with the stride bit ORed into word 1 and OOB_SELECT 1: the translator keeps it on the direct path by
  name ("address words edited"), the bench does not run it, and `xshader_gputest --root-far` refuses any translation
  without the route (its direct reads go up to 4 GiB past the bench's buffer: the first run of this test without that
  guard cost 12 driver resets). Negative controls (negative.sh): `rootfar_room` (every read direct) 736 differ,
  `rootfar_addr_hi` (the high dword dropped) 672, `rootfar_bound` (no bound at 0xfffffffc) 64, `rootfar_memo` (the
  spec's `d + 4 > z`, which wraps for an address 4 bytes before the memo's base) exactly 1, the predicted lane.
- T3 (`xmem_vram_test --root-far build\obj\xs\root_far.cdxil`, build.cmd; d3d12_xs README).
- Census (tools\recount_incremental.py --root-far, against main 127): verdicts unchanged (0 pipelines or programs
  added, lost or changed); 11,674 stage forms changed DXIL, exactly the 11,674 that report a routed root view (11,073
  mesh, 601 vertex; 7,455 distinct blobs); every other stage form identical. Of 11,720 root SRV bindings of translated
  stages 11,674 are routed and 46 compute ones keep the direct path (stage not routed); no graphics root SRV of the
  title fails a check.
- Open (the offline path, not the route): in a first version of T2 the offline translation read the rows addressed
  `c - x` at `x - c` (the native compile has v_sub / s_sub there; the offline listing has v_add of -c and
  s_lshl2_add). The test now uses additions only.

### Saved exclusion windows (picture127, translator 136)
The final lane-only retry copies a validity window's exclusion as well as its positive mask, preserving exact set differences when EXEC is saved. Compute/mesh W64 partial VCC is permitted only from s_andn2_b64 proven inside EXEC; only an explicit vector select may read it in a still-proven window. Scalar, VCCZ and widened-EXEC consumers refuse; SCC global nonzero is unknown. Existing successful translations are unchanged. CPU 3532 checks, two GPU references 128 words each exact, negative mutations 16/32 differences. Corpus 24915/28139 complete (+15 graphics, no losses); three mesh stage fingerprints change only in newly complete PS-linked pipelines. CCB advances to its second accumulator but remains refused. No wave admission.

### Restored VCC table pointers (picture127, 150 on rootfar 139)
A scalar fixed-table load through VCC accepts only the unedited low pointer half marked by rootfar, and either its matching high half of the same two-user-dword root or a proven zero high for a one-user-dword root. Full validity required; numerical VCC loads remain their existing independent path, arbitrary mask/numeric writes stay refused. CPU 3564 checks, four GPU references 64 words each exact, wrong reference 64 differences. Qualified corpus +1 lane compute (48f04902...), 15 refusal advances, no lost/changed retained forms. Actual DS_APPEND 691f7850... now fully lowers paired wave32 9 sites/2 g-loops; default gate until its 3600-group dispatch is measured.

### Uniform scalar PC tables and ordered raw FMIN (picture127, 138)
A W32 compute program's scalar-only bounded multiply/shift is captured before s_getpc overwrites its source. A backward all-predecessor proof traces exact saved EXEC masks and nonempty branches; adjacent low/high readfirstlane and scalar load must name the same native PC pair, no pointer escapes, all bytes in the immutable program. Exact suffix de-duplicates adjacent table fields. A later raw vector address may die only on all paths by full overwrite covering every originally tagged lane, with exact saved-mask containment; otherwise reads refuse. Native wave/paired forms are test-only until dispatch timing. Global atomic FMIN follows the RDNA2 strict ordered src < old comparison using integer keys and CAS, preserving NaN/zero/denormal bits and GLC's old value; new waves gated. CPU 3554 checks, four PC GPU cases 256 exact words each, wrong record 256 differences. FMIN six exact GPU cases (three models x two windows), direction/NaN/zero controls 193/192/64 differences. Qualified 28139 pipeline census 24915 complete, no changes to any retained stage fingerprint. Actual middleware 55f29cd3 fully lowers paired wave32 (12 sites, no g-loops), 485520 bytes DXIL, unmeasured 53572-group real dispatches, so default refused and all-or-none jobs remain intact.

### Pending picture127 exact proof port onto main c98c13f (161)

Port the verified source from f0a8213 -> 31460d1 (picture127-pending-all.bundle, plus upstream 159/153 proofs). Keep the main 161 fan correction: native v_readfirstlane must still select a proved lane-0 shadow. A min-waterfall's synthetic final read is explicitly marked as its *own* lane index, not a native readfirstlane. Folded scalar mask permutations cannot establish constant-mask facts in 161's lane0 model; clear their old constant-mask facts conservatively. All other 161 handling retained. Old-base qualification: 25,626/28,139 complete, 3830 CPU checks, zero lost/changed accepted stage forms across every isolated proof; new-base corpus, GPU fixture identity and world required independently. Full proofs and measured controls are in the originating bundle's module README. No new translator number assigned: this private port retains 161 only with a separate empty stage cache, not the user's production launcher.

Final new-base qualification (2026-12-06): 3,836 CPU checks, zero failures;
149 common fixture HLSL bodies identical to individually qualified source,
apart from the version comment. RTX5080 typed-views/rootfar census against
main c98c13f (161): 25,626/28,139 complete vs 24,916 (+710 occurrences),
709 distinct newly complete/changed verdicts, 770 added stage forms, no
previously accepted form lost or fingerprint changed. 192.5 s at eight
threads, 66 DXC invocations; 11 stage-cache writes failed, verdicts and
fingerprints complete. No new software-wave compute admission. Quick
shader/D3D build passes, not a full merge build. Keep stage cache isolated
until an actual translator number is assigned.
New-base focused RTX controls: min scheduler 64 exact outputs, wrong
threshold six differences; formatted pixel-store RGBA16_UINT, R16_UINT
and R32_UINT each 65,536 exact pixels and exact color output. All five
GPU runs zero NVIDIA resets.

Private changed-only warm on copied downstream cache: 28,258 pipeline
records processed, 704 built, 24,761 reused, 2,793 stand-ins, zero not
usable; 458.8 s, eight Idle threads, cache saved, zero driver resets.

### Round 3: bounded native loop nonobservation (no translator bump)
A late lane-only proof uses a bounded monotone fixed point of scalar
known bits and one candidate taint at native loop headers: intersection
of known bits, union of taint, max 32 headers / 4096 visits. A later
iteration reader is not presumed dead. This changes compile-time proof
only, not native runtime loops or wave execution. CPU 3894/0; both
scalar paths of the RTX fixture pass 29,165 pixels bit-exact, one
iteration and missing valid word negatives each differ by 29,165.
Qualified typed-views/rootfar census: 25,693/28,139 complete (+21),
46 new stage forms, zero previously translated forms changed/lost.
Changed-only warm: 21 new PSOs, zero unusable, 332 s, zero resets.
Exclusive 240-s albedo run: 3,302 captured presents, zero resets and
XMem audit mismatches. A real six-target mesh record formerly refused
for partial scalar data now ran at full scissor. Last capture black
fractions compared with round-3 baseline: 12.701 -> 11.290% whole,
35.239 -> 29.851% portal, 8.435 -> 7.004% lower portal. Four late capture
medians 11.158/28.502/6.514%; different poses prevent a causal area
claim. Remaining six-target exclusions include dynamic stores, cube
derivatives, partial FMA and computed image views.

### Round 3: independent mesh scalar beside a dead mask half
A final lane-only mesh retry permits a discarded orphan dword adjacent
to a fully valid independent numeric source. Native dword liveness
still includes the orphan for any pair observer on any successor.
No partial, uniform-projected or conflicting live neighbor is allowed.
Combined CPU 3901 checks, zero failures. Exact HLSL identity with the
independent RTX mesh proof (8,128 bit-exact pixels; dropping either
the mask or the number gives 8,128 differences). Qualified census
25,698/28,139 complete (+5), six new stage forms, no old forms lost or
changed, one further refusal advanced. Changed-only warm: six built,
zero unusable, 589.2 s with a concurrent external warm, zero resets.
Exclusive 240-s albedo walk, 2,839 presents, zero resets and XMem audit
mismatches. All three previously missing six-target records ran in its
captured frame; none of these five new records was seen. Final RGB0
10.788/28.443/5.236% (whole/portal/lower); late medians
10.989/27.379/5.284%. Different poses and absent new records prohibit
causal attribution. No wave dispatch admitted, no translator bump.

### Round 3: native W64 pixel scalar-mask permutations
Apply the already proven complete-word permutation to a refused
lane-model W64 pixel program only. All intermediate observers, SCC
and pair liveness are checked; an independent live neighbor of a
dead mask half remains an exact scalar. CPU 3917/0, both high-/low-first
RTX pixel fixtures 29,165 bit-exact pixels, missing mask 3,169 different
red channels, missing number 29,165 different green channels.
Qualified census 25,727/28,139 (+29), two further typed-view refusals
advanced, 31 new stage forms, zero losses. Nine raw companion stage
fingerprints change only for formerly refused pipelines newly made
complete: HLSL audit shows eight mesh XLPACK declarations/initializers
and one VS instance-key declaration/assignment, no other difference.
No previously complete pipeline or stage changed. Quick shader build
passes. Changed-only warm 29 built, zero unusable, 464.9s, zero resets.
Exclusive 240s albedo test 2,632 presents, zero driver resets/XMem
audit errors. Three earlier six-target admissions all ran in the
captured frame; no newly completed permutation record observed.
Last black fractions 11.076/29.469/4.832%, late medians
12.190/32.330/7.623%; different poses, no causal image or speed claim.

### Round 3: guarded scalar FMA in native mesh programs
A final W64 MS lane retry permits a partially valid ordinary scalar
FMA/FMAC source only where its complete native validity mask is known.
A bounded forward taint walk follows its numeric result, including
implicit MAC destination reads, through lane-local arithmetic and
selects. A full overwrite under a proven covering EXEC kills the
candidate; nonlocal or unclean observers refuse. No FMA is replaced,
and no runtime instructions or software wave model are added.
At a Data/Data join, a window already established on either arm may
survive where the other arm has no lane in that region (including
partial/partial fixed-point revisits).
For the two-native-wave mesh pattern, prove the primitive export
region is a subset of an earlier full-word initialization region.
The initial wave-zero lane-zero LDS broadcast, exact wave-number and
group-index definitions, group-uniform bounded count under P-const,
complete waits, and final wave-zero count-or-zero publication are
checked. Reject additional LDS operations, shader writes to source
memory, modified count/index/EXEC sources, alternate publication
entry/bypass, re-entry, and unsupported observers. This is a
compile-only implication; actual native loads, barriers and count
selection remain. The proof is bounded and falls back to refusal.
CPU 3,934 checks, zero failures. Two 128-thread synthetic mesh
fixtures deliberately draw only primitive64 from the sibling wave:
two and four root values, each 8,128 bit-exact pixels. A stale
ordinary-number selection gives 8,128 differing channels, a wrong
primitive full-word overwrite gives 32,512; the original missing
primitive and valid-color controls give 32,512 / 8,128.
Qualified census 25,741/28,139 complete (+14), 14 added MS forms,
zero old complete pipeline or stage changes/loss; no companion
form changes. Final stricter proof diff identical to preliminary,
171.3 s on eight Idle workers. No new translator number.
Quick shader build passed (not a merge build).
Changed-only warm: 14 new real PSOs, zero unusable, 239.2 s,
zero driver resets. Exclusive 240 s albedo world (245.2 s actual):
2,393 captured presents, zero driver resets and XMem audit mismatches.
All five earlier omitted six-target draws of the real FMA record
now ran, together with all three previously admitted six-target
records. Each newly enabled mesh stage is lane-model. Final black
fractions 12.831/31.824/7.428% (whole/portal/lower); four late
capture medians 12.670/30.645/6.371%. Compared with baseline
12.701/35.239/8.435% last capture; differing simulation/pose
prevents causal image or performance claims. Still 35 dynamic
image stores, 18 cube-gradient and two computed-view related
omissions across six-target lists.

### Round 3: exactness gates still open in six-target geometry
* Cube gradients with a LOD clamp: the existing host comparison
  measured 252 of 21,005 pixels different for cube versus projected
  2D-array gradient sampling even on one face, away from seams.
  No console derivative/filter oracle is available. All observed
  variants load the view and sampler dynamically and have nonconstant
  derivatives. There is no proof of a fixed one-level/filter-degenerate
  class. Retain the exact refusal; neither reconstructing a guessed
  SampleGrad direction nor treating each face as a 2D texture qualifies.
* Dynamic image stores: a captured R32_UINT UAV at the observed
  computed index is not a proof for the actual GPU-time read.
  The index is loaded beyond a declared root range; its source and
  the native descriptor heap are writable title memory. The GPU can
  itself alter native descriptors, while host typed descriptors
  cannot be republished directly by the shader. A CPU snapshot or
  independent GPU precheck can observe a different descriptor from
  the invocation; skipping an individual store would not be whole
  draw refusal. Need coherent, producer-side publication of class,
  format, bounds and mapping identity tied to the actual native read,
  or a proven exact descriptor-independent execution model including
  all native formats. Do not infer UAV class from the observed frame,
  mirror/scan title memory, or admit an unverified partial draw.
* The two remaining computed-view records have a native image
  descriptor reached through numeric VCC / a dynamic scalar offset
  and lack exact root-heap provenance. Resolving an independent
  scalar-liveness refusal is not sufficient to create an actual
  Texture2D view. Keep the computed binding refused.

### Round 3: independent scalar OR in a native W64 pixel spill gap
A final lane-only PS retry allows a full native mask WRITELANE pair
with an independent ordinary scalar OR between its halves, within
the existing eight-instruction bound. WRITELANE ignores EXEC and
does not read or write SCC; the OR itself remains in native order.
All source/destination/slot aliases, SCC readers, EXEC changes,
branch entries and unknown observers are excluded. Only a proved
complete pair can use it. CPU 3,942 combined checks, zero failures.
The varying RTX pixel fixture matches 29,165 pixels; missing restore
3,169 different red channels, missing OR 13,154 green channels.
Combined HLSL identical to its independent GPU-qualified form (both
earlier mesh FMA fixture hashes also identical). Qualified corpus
25,742/28,139 (+1), one new PS form, no previous complete pipeline or
stage lost or changed, no linked companion changes. Exact diff
identical to standalone; 151.0 s, eight Idle threads. Quick shader
build passed, changed-only warm one new PSO, zero unusable, 219.8 s
and zero driver resets. No runtime reorder or wave admission.
Exclusive 240 s albedo world ended normally (245.2 s, 542 s
external queue, 2,228 captured presents), zero resets and XMem
audit mismatches. The newly translated zero-target record was
observed, but still omitted by the independent integer UAV /
float-channel view conflict. All eight earlier six-target draw
admissions ran together. Final black shares 11.062/28.427/5.573%;
four late medians 11.252/29.893/5.766%. No causal visual gain
claimed (different poses and no newly executed draw in this class).

### Round 3: byte conversion and complementary mixed-half overwrite windows
A final lane-only PS retry proves that an old opaque scalar-to-vector
copy is unobserved when an ordinary v_cvt_f32_ubyte0/1 defines the
entire dword, or two adjacent opposite mixed-FMA f16 writes define
both halves. The latter must have identical destination and EXEC,
no explicit read of that destination or unclean source, and no
control-flow entry at the second instruction. Keep the native
arithmetic, overwrite regions, and all actual observers; no
partial-dword kill, guessed descriptor data or wave fallback.
CPU 3,962 combined checks/0; three varying RTX PS fixtures with
two root values each match 29,165 pixels bit-exact. Each of four
incorrect byte/half writes differs in 3,169 red channels.
Qualified combined census 25,744/28,139 (+2), four additional PS
forms, 0 previously complete pipeline/stage changes or loss.
The two other PS forms advance their independent MS refusals.
Final strict diff identical to standalone, 158.6s/8 Idle workers.
Direct aggregate comparison with base 657e91d: 25,626 -> 25,744
complete occurrences (25,390 -> 25,508 distinct); 150 new stage
forms, 13 companion raw fingerprints only in newly complete
pipelines (the audited link/interface key changes), zero previous
complete verdict/fingerprint changes/loss. Quick shader build passed.
Changed-only warm two built, zero unusable, 237.9s, zero resets.
Exclusive 240 s albedo world (248.5s), 3,786 captured presents,
zero NVIDIA resets and XMem audit mismatches. Different simulation
progression: the frame dump caught a different scene, neither newly
completed record observed, one earlier direct loop record ran and
the independent zero-target OR record still hit its typed UAV gate.
All eight prior direct draws had run together in the preceding
qualified world. Final RGB0 fractions 12.734/32.739/9.011%; late
medians 12.471/31.288/8.120% span different scenes. No causal
picture or performance gain claimed. Remaining exactness gates
unchanged; neither dynamic store nor cube approximation admitted.
