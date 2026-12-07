// xshader: the translator's public interface (what the device module links: build\obj\xshader.lib).
//
//   xs::Result r = xs::translate(container_bytes, xs::HwStage::CS, options);
//   r.ok ? r.dxil (host DXIL, ready for CreateComputePipelineState) : r.error (the first thing not handled)
//   r.refl: where each resource of the host shader comes from in the TITLE's root signature, thread-group
//   size, wave size, the 16-byte hash.
//
// Rules of use (project rule: nothing is compiled inside a frame):
// - translate() may take tens of milliseconds (it runs the HLSL compiler in-process on a cache miss). Call it
//   ahead: when a pipeline is created, or for a whole folder with `xshader batch`.
// - The cache is a folder the caller names. Entries are named by translation inputs, stage, translator version,
//   model option and the selected DXC binaries. A compiler's shader hash is only a diagnostic label.
//   Failures are cached too (a program we cannot translate yet is not retried until the translator changes).
// - Thread-safe: any number of threads may call translate() at once (each gets its own compiler instance).
//
// Binding rule for the consumer (README.md, "Binding"): the host shader declares every resource at
// register <descriptor index in its table> in space <100 + root parameter index>; a host root signature
// derived mechanically from the title's (xs_rootsig.h) then takes the title's root arguments unchanged.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "xs_container.h"

namespace xs {

// Bump when translation output, reflection, or cache identity changes.
// 38 adds the bounded raw-address window to translator 36; 37 (shader13) adds FP16 extrema, rolled large wave32
// lane loops and compiler-budget verdicts (39 = both); 42 (global2) adds PC-relative tables, numeric scalar
// addresses, the physical address directory and raw atomic sub / float max (43 = merged); 41 (shader14) adds
// sub-dword software-wave LDS, bounded lane-loop expansion and the proven R16_UINT scalar d16 store. 44 = all.
// 46 (hang3): nested-loop exit target, required compute view tables; 45 (sampler) separates pixel and
// pre-raster immediate sampler registers. 47 = both merged. 48 (shader15): embedded tables, computed raw reads.
// 52 (hang4) on main; shader16 also numbered itself 52: LDS accesses past the group's allocation read 0 and have no
// effect (the array has the allocation's size), unread-on-edge joins, s_getpc tables through vector registers,
// 1D image stores. 56 (f16): v_rcp/sqrt/rsq/log/exp_f16 through the host's functions (the one documented
// approximation, CONTRIBUTING.md), Reflection::f16_host_transcendentals, and the XL_F16_TRANSCENDENTAL_EXACT switch in the
// cache key. 54 (images): cube level / level-0 sampling with a proven face, v_cube* in the wave model, gather texel
// offsets, d16 loads and stores of 3D images and 2D arrays. 58 (integ1) = main 52 + shader16 + f16 (56) + images (54)
// merged. 59 adds descriptor provenance and d16 store proofs. 60 selects the float4 or uint4
// declaration for ambiguous compute Texture2D reads from the bound view at dispatch. 61 combines both.
// 57 (hybrid): paired and hybrid per-lane forms of the wave model for cross-lane compute (README.md 11.11-11.16).
// 62 (hybrid) = main 58 + hybrid 57 + hang5 + DPP8 fi:0 (inactive source lanes read 0). 63 (hybrid): every paired
// program emits its plain loops without break / continue (README.md 11.18: the nested loops of a6ddaf8cac41724f
// hung without any barrier). 64 belongs to Codex's shader17. 65 (integ5) = integration 4's 61 + hybrid's 63 merged: the
// per-lane forms and the channel-class twins in one emitter (its output differs from 61, 63 and 64 alike).
// 71 (gbuf): guarded scalar read and SCC provenance in the lane model, including pixel quads, and v_med3_f16.
// 72 = 65 + gbuf(71) + hot3(70), including paired loop exits for three measured compute pipelines.
// 73 orders read/write UAV bindings in admitted paired loops and qualifies them on the measured driver.
// 74 (vecbuf, merged onto main 73 as integ74): MUBUF dword loads through descriptor words read from memory
// (runtime FORMAT / TYPE / swizzle / ADD_TID, each dword range-checked on its own, offsets aligned through waterfall
// loops), and 32-bit tbuffer loads at an aligned byte offset through raw-edited heap descriptors; 74 includes 73.
// 76 (hdrfix, from 73) integrates TG_SIZE and typed HDR stores from 66 with the paired-loop ordering and driver checks in 73.
// Wave32 pixel programs can save a defined SCC into their independent VCC_HI word.
// 79 (hdrfix) materializes the relative instance ID for scalar-data adds in offline vertex shaders.
// 80 belongs to branch shader18.
// 81 (integ79) = 74 (vecbuf) + 79 (hdrfix: 76, 78, 79) merged onto main 74; includes both. Not 79: caches built
// by hdrfix alone hold _v79 entries without vecbuf.
// 74 (hot4f) admits the two single-wave 10x10 tile producers on the qualified target.
// 82 = 81 + vecbuf2. It recognizes a wave32 lane-model query of a 1D view's width through its descriptor prefix.
// A compute UAV table load may use a scalar register proven to contain its fixed byte offset.
// 83-86 are reserved by other branches.
// 85 (earlyz) maps the pixel depth contract of both container and serialized shaders.
// 87 = main 81 + hot4 (74): admits content keys aa12c4f753b1d89c and ef012c7e511ff01f as paired single-wave tile
// fills on the qualified target; includes 81 and hot4's 74. Not 74 or 81: their caches lack the other half.
// 88 (viewtype2) matches typed shader accesses to the bound view class (typed SRV/UAV twins, class checks at
// draw and dispatch).
// 90 = 87 (main) + vecbuf2 (82) + viewtype (88)
// 91 = 90 (main) + earlyz (85, with audit fixes)
// 92 (colorchain2) selects volume packing from bound views; 93 (vccmask) tracks both dwords of wave32 scalar mask
// writes. Neither number is used on main: the shared cache holds _v92 entries built by colorchain2 without earlyz.
// 94 = 91 (main) + colorchain (92) + vccmask (93)
// 95 (widevol) qualifies integer Texture3D store formats at binding; generated code and reflection are unchanged.
// 96 (hiword) preserves both tracked words of a wave32 scalar move.
// 97 = 94 (main) + widevol (95) + hiword (96, audit B1 fixed)
// 80 (shader18) preserves the four channels of conditional UINT d16 buffer stores (a verified R16G16B16A16_UINT
// view is admitted) and lets pending pixel-shader paths at the guarded-read analysis limit demand their own live
// inputs. 86 (integ86) = 81 + shader18 (80) + syncsplit; not on main.
// 98 = 97 (main) + shader18 (80); syncsplit (d3d12_xs list cuts) is merged with it but changes no translation.
// 99 (pathsens) proves guarded scalar reads across repeated comparisons of unchanged SGPRs, splits short scalar
// joins per predecessor, and keeps the demand of every pending edge at the analysis limit on the correlated retry.
// Not used on main as a merge number: pathsens alone (on 97) built _v99 entries without shader18.
// 100 (descproof, on 97) preserves all formatted d16 store channels on verified UINT views (shader18's lowering
// again), checks up to 256 volatile d16 entries per recording at submission, and proves fixed image table views
// for computed selectors, packed R32G32_UINT loads beside 64-bit image atomics, and mixed integer/float use.
// 101 and 102 are reserved by parallel branches (gtwins, aliasring).
// 103 (train103) = 98 (integ98: main 97 + shader18 80 + syncsplit) + pathsens (99) + descproof (100), with the
// runtime-only memguard and capfix merged; includes 98, 99 and 100. Not 99 or 100: their caches lack the others.
// 104 and 105 are reserved by parallel branches (ctwins, wave2).
// 106 (gtwins on main 103) gives pixel, vertex and mesh programs channel-class twins for fixed-table Texture2D and typed
// buffer loads (translate.cpp graphics_channel_classes, README.md "Graphics channel-class twins"); compute output is
// unchanged. Not 101: the branch's _v101 entries were built on 97 and lack shader18, pathsens and descproof.
// 107 (ctwins on main 106; built as 104 on 101) gives compute programs channel-class twins for every exact fixed-table
// typed access: stores and loads with evidence, d16 image stores, read-write UAVs, 1D / arrays / 3D reads / typed
// buffers, textures used both as floats and as integers, programs with heap-indexed typed views (translate.cpp
// channel_classes, README.md "Compute channel-class twins"). Not 104: its _v104 entries lack main 103 / 106.
// 108 (wave45, on main 106) admits content key 45b32d6f6b6449bf (a 4x4x4 volume tile fill, one console wave64 per
// group) as a paired single-wave program on the qualified target (README.md 11.23); every other output is unchanged.
// 109 (gbcull on main 106) gathers at a level (image_gather4_l / _l_o on 2D images: four texel Loads at the console's
// level, footprint by the host unit's measured rule), s_flbit_i32_b64, the guarded scalar proof also in the wave model,
// and the lane model's retry reaching a cross-lane refusal as its verdict (needs_wave); forms new in 109 run in the
// wave IR only in a per-lane form (the software wave model refuses them by name). README.md "Gathers at a level".
// 110 is reserved by a parallel branch (chain1).
// 111 (black107 on 107): a volume twin (Texture3D store) reflects the class of its stored words' evidence
// (Binding::volume_evidence); the device serves such a slot on a view of that class without the exact packing proof,
// as 106 served the single declaration. 107 refused the grading LUT bakes' RGBA16F stores (every frame black).
// 112 (train112: fix106 + aliasfix + black107 111 + wave45 108 on main 106): the union of 107, 108 and 111; with the
// 107 twins in, 45b32d6f's Texture3D reads become channel-class twins, so its text and fingerprint differ from 108's.
// 113 (gifilter on 111): the GI / lighting filter c1e17366c670a0f1 and its sibling 1764c76cf5041f3c (wave64 8x8 groups,
// one console wave per group, one LDS fill loop) are admitted by full key to the hybrid form with their g-loop
// (README.md 11.25); before they were refused as unmeasured wave-model dispatches. XS_GI_HYBRID=0 refuses them again.
// 114 (vol32 on f16vol): the float arm of a d16 image store widens its halves bit for bit (emit_hlsl.cpp
// xl_half_to_float) instead of f16tof32, whose NaN results the RTX 5080 canonicalises (sign and payload lost).
// 115 (grow112 on 112): d16 typed buffer stores of both widths (d16_x and d16_xyzw) through one view translate; four
// compute programs were refused for that alone, among them the title's indirect-argument reset 83fd257ba394ced7 whose
// append passes ran from 112 on (the tile draw grew by ~0.5 ms a frame). README.md "Translator 115".
// 120 (chain1 on main 115; built as 110 on 106) gives the two f16 tensor tile programs c660b9c0b4592bc4 /
// d329b67d0505e02d shorter bodies of the f16 fma and rounding helpers (the same functions, XS_SHORT_F16=0 off) and the
// hybrid form with UAV order sites on the qualified target (XS_TILE_HYBRID=0 keeps the paired form), admitted only for
// the measured text (one g-loop, the measured site count; README.md 11.24). Every other output is unchanged.
// 117 (train117 on main 115): the union of 115, gbcull 109, gifilter 113 and vol32 114.
// 118 (nullview: vol32 114 merged on main 115): the union of 114 and 115, and DWORD BUFFERS: every raw, structured
// and table/heap constant buffer is declared (RW)StructuredBuffer<uint> (<int> with signed min/max) and read at dword
// (byte address >> 2); the device writes those views as structured views of stride 4 at the title's exact byte
// (README.md 0 "Buffers are read as dwords"). Signed min/max on structured buffers translate (int elements);
// "signed and unsigned min/max atomics on one buffer" is refused by name.
// 120 (chain1 on main 115) and 123 (chain2: typed-buffer atomics, title-null d16 proof, on nullview 118) were
// branches; 116, 119, 121, 122, 124-126 are reserved by other branches (2026-12-05).
// 127 (train127 on main 117 = fix117): the union of 117, site4 (no translator change), chain2 123 (with nullview 118,
// vol32 114) and chain1 120.
// 128-131 are reserved by other branches (2026-12-05).
// 132 (rootfar on main 127): ROOT VIEWS PAST THEIR RUN (README.md "Root views past their run (132)"): a graphics root SRV
// whose descriptor is proven raw (NUM_RECORDS -1, raw controls, unedited address words) reads past the bytes its bind
// resolved through the raw-window directory (xl_rf<i>; Binding::root_far, Options::root_far). Every other output is
// unchanged.
// 128 (picture127): scalar address loads through a proven numerical VCC pair.
// 151: tested rootfar 139, VCC table 150 and gated PC/FMIN 138.
// 160 (integ): main 132 + rootfar2 merged with Sol's 151; above both so cache names cannot collide.
// 161 (fans on gview): native lane-0 copies, the G-buffer fan fix. 162 is the m162 branch (not in main).
// 163 (m163 on main 161): Sol's picture127-c98-all port: D16 pixel outputs, the min-waterfall wave64 mesh form,
// the pending scalar classes (88d71f2), texture-block compaction tie/no-fit fix (d676f5b, no translator effect).
// 166 (m166 on main 712f4aa): Sol's picture127 round 3 (6df4b1b): lane-mask spill pairs, SDWA high half,
// READLANE restores, PS permutation, mesh FMA group bound, scalar OR spill, mixed-half overwrite. 165 = branch hdr165 (not in main).
constexpr uint32_t kTranslatorVersion = 166;
bool pixel_depth_enabled(); // XS_PIXEL_DEPTH=0 reproduces v81 for A/B

// First register space of derived bindings: root parameter i lives in space kRootSpace + i.
constexpr uint32_t kRootSpace = 100;
// Static samplers: number n of the title's root signature is declared at register s<n>, space kStaticSamplerSpace.
constexpr uint32_t kStaticSamplerSpace = 99;
// Samplers the code builds from constants when the program alone does not say which static sampler they are (the
// root layout lists several, or the code builds different words): number k at register s<k>, space 98; the
// Binding's sampler_words are the console's 4-dword hardware sampler, for the device module to make a static
// sampler of the host root signature from (as it converts the console's sampler descriptors).
constexpr uint32_t kImmediateSamplerSpace = 98;
constexpr uint32_t kImmediateStageSamplers = 16;
// Root views past their run (translator 132, README.md "Root views past their run (132)"): root parameter i's three
// root constants (title address low, high, room) at register b<i>, space kRootFarSpace (xs_rootsig.h append_root_far).
constexpr uint32_t kRootFarSpace = 94;
constexpr uint32_t kImmediateTableSamplers = 2 * kImmediateStageSamplers;
// Channel class (translator 60, README.md 0): a compute Texture2D read whose loaded values the code uses only in ways
// that do not reveal the view's channel class (bit tests, moves, stores) is declared twice, float4 at the binding rule's
// register and uint4 at the same register in space kUintTwinSpace + root parameter (an aliasing SRV range of the same
// table entries), and one root constant (b0, space kChannelClassSpace) says per dispatch which one matches the view:
// bit Binding::channel_class - 1 set = the bound view has float channels (UNORM / SNORM / FLOAT).
constexpr uint32_t kUintTwinSpace = 200;
constexpr uint32_t kChannelClassSpace = 95;
constexpr uint32_t kMaxChannelClasses = 32;
// Volume format selectors occupy the high end of the same root dword, in table order.
constexpr uint32_t first_volume_format_bit(uint32_t count) { return kMaxChannelClasses - count; }
static_assert(first_volume_format_bit(2) == 30);
// The 8-bit UNORM selectors (translator 114, vol32) sit right below them, in the same order, only when every volume of
// the program gets one (all or none; given after every other twin, so they never take a bit another twin had).
constexpr uint32_t first_volume_unorm8_bit(uint32_t count) { return kMaxChannelClasses - 2 * count; }
// Graphics (translator 106): the vertex or mesh stage and the pixel stage of one pipeline share the one root dword, and
// each stage is translated on its own (a program serves many pipelines). So each stage owns a fixed band of the dword:
// the pixel stage bits [0, 16), the vertex / mesh stage bits [16, 32). Compute keeps the whole dword (base 0, 32 bits).
constexpr uint32_t kGraphicsClassBand = 16;
constexpr uint32_t channel_class_base(HwStage stage) {
    return stage == HwStage::VS || stage == HwStage::MS ? kGraphicsClassBand : 0;
}
constexpr uint32_t channel_class_limit(HwStage stage) {
    return stage == HwStage::CS ? kMaxChannelClasses : kGraphicsClassBand;
}
static_assert(channel_class_base(HwStage::VS) + channel_class_limit(HwStage::VS) == kMaxChannelClasses);

// Pixel and pre-raster programs can use the same ordinal for different states.
// Compute shares the lower half since a compute pipeline has no pixel stage.
constexpr uint32_t immediate_sampler_register(HwStage stage, uint32_t ordinal) {
    return ordinal + (stage == HwStage::PS || stage == HwStage::CS ? 0 : kImmediateStageSamplers);
}

enum class Model : uint8_t {
    Lane = 0,    // one host thread per native lane (fast path)
    Wave = 1,    // one host thread per native WAVE, lanes in loops (exact for cross-lane code, slower)
    Paired = 2,  // compute, cross-lane code: a 32-lane host wave runs one native wave (wave64: two lanes per host lane),
                 // lane reads by wave intrinsics; needs the host-wave layout the probe confirmed (README.md 11.12)
    Hybrid = 3,  // compute, cross-lane code: one host thread per native lane, lanes meet in group memory at group
                 // barriers of a group-uniform skeleton; no assumption about host waves (README.md 11.13)
};
const char* model_name(Model m);

enum TypedViewProof : uint8_t { TypedUsesMixedBits = 1, TypedComputedImage = 2 };
// D16UintR32 (translator 123): a typed buffer changed by buffer atomics (ir::Resource::typed_atomic), which needs
// exactly an R32_UINT buffer UAV (the console's atomic is 32 bits at index * stride, whatever the view's format).
enum D16UintView : uint8_t { D16UintNone, D16UintWide, D16UintFits8, D16UintR32 };

struct Binding {
    uint8_t cls = 0;         // 0 SRV, 1 UAV, 2 CBV, 3 sampler
    uint8_t kind = 0;        // DXIL resource kind (1 Texture1D, 2 Texture2D, 4 Texture3D, 6/7 1D/2D arrays, 10 typed buffer,
                             // 11 dword buffer (translator 118: (RW)StructuredBuffer<uint>, a stride-4 view at the title
                             // view's byte; every raw, structured and table/heap constant buffer), 12 structured (none
                             // after raw_buffers), 13 cbuffer, 14 sampler)
    uint8_t root_param = 0;  // the title's root parameter index
    uint8_t root_type = 0;   // 0 root constants, 1 root descriptor, 3 descriptor table, 4 static sampler,
                             // 5 resource heap, 6 sampler heap (as in the container)
    uint32_t table_index = 0;  // descriptor index inside the table (0 for root descriptors and constants); static
                               // sampler: its number in the root signature; heaps: the code offset of the load
    uint32_t host_register = 0, host_space = 0;  // where the host shader declares it
    uint32_t stride = 0;       // structured buffers: element bytes the code assumes
    uint32_t count = 1;        // root constants: number of dwords
    uint8_t written = 0;       // the shader writes to it
    uint8_t float_typed = 0;   // typed buffer / texture declared with float channels (else uint)
    uint8_t compare = 0;       // sampler declared as SamplerComparisonState
    uint8_t pad = 0;           // (free for the caller: the device module marks the stage here)
    uint8_t typed_proof = 0;   // TypedViewProof flags. A marked Texture2D needs an exact R32_UINT view.
    uint8_t atomic = 0;        // texture the code changes with image atomics (README.md 0). 1: declared RWTexture2D<uint>
                               // (one 32-bit integer channel), the view the title binds must be R32_UINT or R32_SINT;
                               // 2: declared RWTexture2D<uint64_t> (64-bit atomics, shader model 6.6), the view must be
                               // R32G32_UINT and the device must report AtomicInt64OnTypedResourceSupported (and
                               // AtomicInt64OnDescriptorHeapResourceSupported when the view comes from the heap)
                               // 3: same 64-bit declaration, also read as packed R32G32_UINT with an exact table proof
    uint8_t d16_store_components = 0;  // typed buffer store packs this many 16-bit inputs
    D16UintView d16_uint_view = D16UintNone;  // requires a compatible typed UINT UAV at this table entry
    uint8_t checked_float_view = 0; // at dispatch verify a float Texture2D input or a float RWTexture3D output
    uint8_t sampler_3d = 0;     // sampler used by a Texture3D operation
    uint8_t channel_class = 0;  // 1 + the bit of the channel-class constant that says whether the bound view has float
                                // channels (compute Texture2D access declared both ways; kChannelClassSpace; 0: none)
    uint8_t volume_format = 0;   // 1 + the RGB10A2 selection bit, zero for other bindings
    uint8_t volume_evidence = 0; // a volume twin whose stored words carry evidence (translator 111): 1 integers, 2 floats;
                                 // the device serves it without the exact packing proof on a view of that class
    uint8_t volume_unorm8 = 0;   // 1 + the 8-bit UNORM selection bit of a volume twin (translator 114, vol32), zero when
                                 // the program had no room for it: the device then refuses RGBA8_UNORM volumes as before
    uint8_t root_far = 0;        // root descriptors (translator 132): RootFar, how reads past the bound bytes are served
    uint8_t reserved[1] = {};    // (explicit, so that the serialized bytes hold no padding)
    uint32_t sampler_words[4] = {};  // static sampler: the hardware sampler words the native code builds (to check
                                     // against the title's D3D12_STATIC_SAMPLER_DESC)
};

// Binding::root_far (translator 132, README.md "Root views past their run (132)"). A root view's descriptor reads 4 GiB
// of title memory on the console (NUM_RECORDS -1); the host's root view reads the region the bind resolved, which for a
// paged run ends where the title mapped its next page elsewhere. RootFarRouted: every read at or past the bind's room
// goes by title address through the raw-window directory (emit_hlsl.cpp xl_rf<i>; the device passes address and room
// in kRootFarSpace). Other values: the direct path (as before 132), by reason; 0: not a root view, or Options::root_far 0.
enum RootFar : uint8_t {
    RootFarNone = 0,
    RootFarRouted = 1,
    RootFarNumRecords,   // descriptor word 2 not proven -1
    RootFarControls,     // word 3 not proven raw (TYPE 0, OOB_SELECT 3, ADD_TID 0, FORMAT not 0)
    RootFarAddress,      // words 0 / 1 not the unedited address halves (stride or swizzle bits, or an edit)
    RootFarIndexed,      // an access with an element index (idxen)
    RootFarStructured,   // a structured root view (element size above 4)
    RootFarWritten,      // a root UAV
    RootFarStage,        // a stage the option does not route (Options::root_far 1: compute)
    RootFarCbv,          // a root constant buffer view
    RootFarAccess,       // an access form 132 does not route (a negative scalar immediate, a non-dword access)
    RootFarCount
};
inline const char* root_far_name(uint8_t v) {
    static const char* const names[RootFarCount] = {"none", "routed", "NUM_RECORDS not proven -1", "controls not proven raw",
        "address words edited or not proven (stride or swizzle bits)", "indexed access", "structured root view",
        "root UAV (written)", "stage not routed (compute)", "root constant buffer view", "access form not routed"};
    return v < RootFarCount ? names[v] : "?";
}

inline bool typed_view_kind(uint8_t kind) {
    return (kind >= 1 && kind <= 9) || kind == 10;
}

// Offline vertex programs (README.md, 2b): one element of the host input layout the translated program reads.
// The device module puts these into D3D12_INPUT_ELEMENT_DESC as they are (semantic + index, DXGI format, input
// slot, byte offset, per-instance with step rate); the vertex buffers the title binds stay as they are.
struct VertexInput {
    char semantic[24] = {};
    uint32_t semantic_index = 0;
    uint32_t format = 0;          // DXGI_FORMAT
    uint32_t slot = 0, offset = 0;
    uint32_t per_instance = 0, step_rate = 0;
};

struct Reflection {
    uint8_t hash[16] = {};      // compiler's shader label (DXBC digest if no HASH part)
    HwStage stage = HwStage::Unknown;
    Model model = Model::Lane;
    uint8_t native_wave = 64;       // lanes per wave of the native program
    uint32_t threads[3] = {0, 0, 0};       // the title's thread-group size (dispatch arguments stay the title's)
    uint32_t host_threads[3] = {0, 0, 0};  // numthreads of the host shader (differs in the wave model)
    std::vector<Binding> bindings;
    // pixel stage and heaps (README.md, section 0)
    bool resource_heap = false, sampler_heap = false;  // the host root signature needs the *_HEAP_DIRECTLY_INDEXED flags
    bool runtime_samplers = false;  // requires the table and counter from runtime_sampler.h
    bool quad_model = false;    // helper lanes and quad reads (shader model 6.6)
    bool kills = false;         // the pixel shader can discard (independent of forced early depth/stencil)
    bool global_window = false;
    bool writes_depth = false;  // SV_Depth (or a conservative form)
    uint32_t wave_sections = 0;  // packing-independent whole-wave sections in the final program
    uint32_t light_sections = 0; // native integer light reductions using raster quad packing
    // f16 transcendentals (v_rcp/sqrt/rsq/log/exp_f16) whose core value is the HOST's function: the translator's one
    // documented approximation (CONTRIBUTING.md; README.md 6, "f16 transcendentals"). 0 under XL_F16_TRANSCENDENTAL_EXACT=1.
    uint32_t f16_host_transcendentals = 0;
    uint8_t f32_convert = 0;  // bits 0..2: reachable native log2, exp2, reciprocal
    std::vector<VertexInput> vertex_inputs;  // offline vertex programs: the host input layout (empty otherwise)
    // compute in a per-lane form or the wave model: why the faster models were not taken (README.md 11.11), and the
    // form's group barriers (sites) and g-loops (static counts)
    std::string model_note;
    uint32_t sites = 0, gloops = 0, barrier_loops = 0;
};

// The fixed-function state of an offline graphics pipeline, read back from its state packet and metadata, in
// D3D12 terms (every value is the D3D12 enum's number; xs_pso.h copies it into a D3D12 description).
struct GraphicsState {
    struct Target {
        uint8_t blend = 0, logic = 0;  // BlendEnable, LogicOpEnable
        uint8_t src = 2, dst = 1, op = 1, src_alpha = 2, dst_alpha = 1, op_alpha = 1;  // D3D12_BLEND / _BLEND_OP
        uint8_t logic_op = 4, write_mask = 0xf;
    };
    uint8_t alpha_to_coverage = 0, independent_blend = 0;
    Target rt[8];
    uint32_t sample_mask = ~0u;
    // rasterizer
    uint8_t fill = 3, cull = 1, front_ccw = 0, depth_clip = 1, multisample = 0, aa_lines = 0, conservative = 0;
    int32_t depth_bias = 0;
    float depth_bias_clamp = 0, slope_scaled_depth_bias = 0;
    // depth / stencil
    uint8_t depth = 0, depth_write = 0, depth_func = 2, stencil = 0, stencil_read = 0xff, stencil_write = 0xff;
    uint8_t front[4] = {1, 1, 1, 8}, back[4] = {1, 1, 1, 8};  // fail, depth fail, pass (D3D12_STENCIL_OP), func
    uint8_t depth_bounds = 0;
    // formats, topology, samples (pipeline metadata)
    uint32_t num_rt = 0, rt_format[8] = {}, dsv_format = 0, topology = 3, strip_cut = 0, samples = 1;
    std::vector<VertexInput> input_layout;  // the title's input layout (the translated vertex program's is in its reflection)
    bool has_meta = false;  // false: the pipeline metadata was not given (formats, topology, samples unknown)
    uint8_t mesh_topology = 0;  // D3D12 output topology from the mesh packet, independent of input assembly
};

// One offline graphics pipeline as the title passes it (D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE): the state
// packet, the pipeline metadata, and code + metadata of each stage (empty spans for absent stages).
struct OfflineStage {
    std::span<const uint8_t> code, meta;
};
struct OfflineGraphics {
    std::span<const uint8_t> packet, meta;
    OfflineStage ps, vs, gs, es, hs, ls, fs;
};


// A measured descriptor table for a diagnostic offline compute translation.
struct FloatTable {
    unsigned parameter = 0;
    uint64_t slots = 0;
};
bool parse_float_table(const char* text, FloatTable& table);

// Layout probe in README 11.12/11.15. Only this adapter and UMD passed the probe.
constexpr uint64_t kSingleWaveUmd = 0x0020000000100842ull;
constexpr bool single_wave_adapter(uint32_t vendor, uint32_t device, uint64_t umd) {
    return vendor == 0x10de && device == 0x2c02 && umd == kSingleWaveUmd;
}

struct Options {
    // Called only for a potentially admitted CS. The CPU-only CLI can name a cross-compilation target.
    // Also the running adapter's qualification for the paired form (AUDIT-fable F4): when set and false, a paired
    // result, fresh or cached, is refused by name. A caller that runs the DXIL on a device must set it (d3d12_xs does).
    bool (*single_wave_target)() = nullptr;
    bool test_single_wave_loops = false;  // allow an own-code fixture through the same target and shape checks
    FloatTable float_table{};
    bool require_cached_table = false;
    bool runtime_samplers = false;  // caller supplies the runtime_sampler.h binding contract
    std::wstring cache_dir;    // empty: no cache
    std::wstring dxc_dll;      // empty: XL_DXC, then dxcompiler.dll beside the program, then the SDK folder
    bool compile = true;       // false: stop after HLSL (result has no DXIL; nothing is cached)
    bool keep_source = false;  // return the HLSL text too
    int force_model = -1;      // -1 automatic, else a Model (for tests: any compute program may run in the wave model,
                               // the paired or the hybrid form)
    // Tests and measurements of cross-version reuse (README.md "Incremental recounts"). test_version_salt != 0 stands
    // for a translator version bump: it is folded into the stage key only (like kTranslatorVersion), so every stage
    // entry misses while the content cache and the host pipeline names (keyed by bytes) still hit for unchanged output.
    // XS_TRANSLATOR_SALT=<n> sets it for every caller of the process. test_hlsl_mutation stands for a change of the
    // translator's code: it rewrites the HLSL before compilation and is deliberately NOT in any key (a code change is
    // announced by the version alone; the cache test's control shows the stale entry served without a bump).
    // test_mutate stands for XS_TEST_MUTATE (empty: the variable): unlike test_hlsl_mutation it IS folded into the
    // stage key and its translations are never written to the stage cache, so a mutant is never served to a run
    // without it (audit F1).
    uint32_t test_version_salt = 0;
    void (*test_hlsl_mutation)(std::string& hlsl, const uint8_t hash[16]) = nullptr;
    std::string test_mutate;
    // Root views past their run (translator 132, Binding::root_far): 0 off (the output before 132), 1 graphics stages
    // (mesh, vertex, pixel; the default), 2 every stage (tests; S2). Folded into the stage key.
    uint8_t root_far = 1;
};

struct Result {
    bool ok = false;
    bool from_cache = false;
    std::string error;          // empty when ok
    std::vector<uint8_t> dxil;  // signed DXIL container
    std::string hlsl;           // when keep_source or !compile
    Reflection refl;
    double translate_ms = 0, compile_ms = 0;
};

// Process totals for offline tooling. Time is summed across workers, in microseconds.
struct CompileProfile {
    uint64_t translated, translate_us, dxc_calls, dxc_us;
    uint64_t content_hits, content_misses, content_writes, content_write_failures, content_us;
    uint64_t stage_writes, stage_write_failures;
    uint64_t early_pixel, less_pixel, greater_pixel;
};
CompileProfile compile_profile();

struct GraphicsResult {
    bool ok = false;
    std::string error;    // the first stage's or the state's
    Result vs, ps;        // the translated stages (vs: the vertex stage, or the mesh stage of a mesh pipeline: its
                          // reflection's stage says which; a vertex stage's reflection has the input layout)
    GraphicsState state;  // valid when ok or when only a stage failed (state_ok)
    bool state_ok = false;
};
// Reads the fixed-function state only (no translation; microseconds).
bool read_graphics_state(const OfflineGraphics&, GraphicsState&, std::string& error);
// Translates each offline graphics stage under a key that includes its native instructions, binding metadata
// and the graphics ABI derived from packet and pipeline metadata. Blend-only changes share the translation.
GraphicsResult translate_offline_graphics(const OfflineGraphics&, const Options&);

// Hardware stages a container holds programs for (unpacks the native blob).
std::vector<HwStage> container_stages(std::span<const uint8_t> container, std::string* error = nullptr);

// stage Unknown = the container's first program.
Result translate(std::span<const uint8_t> container, HwStage stage, const Options&);

// An offline compute pipeline (the title's Deserialize*PipelineStateX path): the stage's native code, its metadata
// and the pipeline's state packet, as the title passes them. All three blobs are inputs to the cache key.
Result translate_offline(std::span<const uint8_t> code, std::span<const uint8_t> meta, std::span<const uint8_t> packet, const Options&);

// HLSL -> DXIL with the in-process compiler; false with the compiler's message otherwise.
bool compile_hlsl(const std::string& hlsl, const char* profile, const Options&, std::vector<uint8_t>& dxil, std::string& error);
// The text the emitter writes for one f16 helper (fma: xl_fma16, else xl_f16_rne), long or short (README.md 11.24); for
// the exhaustive proof that both forms are the same function (xshader_gputest --f16-short-proof).
const char* f16_helper_hlsl(bool fma, bool short_form);
// Where the compiler was loaded from ("" before the first compile or when it failed to load).
std::wstring dxc_location();

}  // namespace xs
