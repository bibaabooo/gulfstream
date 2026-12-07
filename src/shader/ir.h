// xshader: the translator's intermediate representation.
//
// A Function is the native program in one of two models (README.md, "Lanes and waves"):
//
//   lane model  one host thread is one native lane. Vector registers are plain 32-bit values, lane masks
//               (EXEC, VCC, compare results kept in scalar register pairs) are this lane's bit as a boolean,
//               branches on "no lane left" test the lane's own bit.
//   wave model  one host thread is one native WAVE. Scalar registers and masks are what the machine has
//               (32-bit dwords; a 64-lane mask is two of them), vector registers are arrays over the lanes,
//               and a statement marked `lane` runs once per lane (the back end groups them into loops).
//               Cross-lane instructions and wave-wide tests are then exactly the machine's.
//
// Machine instructions are expanded into simple statements here, so a back end (HLSL text today) prints
// about 90 operations and never looks at an encoding.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace xs::ir {

enum class VK : uint8_t {
    None,
    V,     // vector register dword n (the current lane's value)
    S,     // scalar register dword n (106/107 VCC, 126/127 EXEC in the wave model)
    M,     // lane mask in the scalar pair starting at n (106 VCC, 126 EXEC): THIS LANE'S BIT, a boolean
    Scc,   // the scalar condition code, a boolean
    T,     // 32-bit temporary n (lives inside one machine instruction)
    B,     // boolean temporary n (same)
    Imm,   // 32-bit constant n
    BImm,  // boolean constant n
    Lane,  // the lane's index inside its wave (0..63); pixel model: 0..3 in a quad or 0..7 in a packed pair
    Q,     // 4-dword temporary n (the result of one image instruction)
    D,     // descriptor index n (n = code offset of the load that took it): a heap or array index the code computed
};

struct Val {
    VK k = VK::None;
    uint32_t n = 0;
    bool neg = false, abs = false;  // float modifiers of the machine operand
    static Val v(uint32_t n) { return {VK::V, n}; }
    static Val s(uint32_t n) { return {VK::S, n}; }
    static Val m(uint32_t n) { return {VK::M, n}; }
    static Val scc() { return {VK::Scc, 0}; }
    static Val t(uint32_t n) { return {VK::T, n}; }
    static Val b(uint32_t n) { return {VK::B, n}; }
    static Val imm(uint32_t n) { return {VK::Imm, n}; }
    static Val bimm(bool n) { return {VK::BImm, n}; }
    static Val lane() { return {VK::Lane, 0}; }
    static Val q(uint32_t n) { return {VK::Q, n}; }
    static Val d(uint32_t n) { return {VK::D, n}; }
    bool none() const { return k == VK::None; }
    bool is_imm(uint32_t v) const { return k == VK::Imm && n == v; }
};

enum class Opc : uint8_t {
    Copy,
    // integer (32-bit)
    Add, Sub, Mul, MulHiU, MulHiS, And, Or, Xor, Not, Shl, LShr, AShr, UMin, UMax, SMin, SMax,
    BfeU, BfeS,     // bitfield extract: a = value, b = offset, c = width
    PopCnt,         // number of set bits
    FindLsb,        // index of the lowest set bit, 0xffffffff if none
    PermB,          // v_perm_b32: bytes of {a,b} chosen by the selector bytes of c
    // float (bit patterns in 32-bit values)
    FAdd, FSub, FMul, FMulLegacy /* 0 * x = 0 */, FMa /* a*b+c fused */, FMa16 /* a*b+c of halves, rounded to odd at 32 bits */, FMin, FMax,
    FSqrt, FRsq, FRcp, FFloor, FCeil, FTrunc, FRoundEven, FFract, FSat,
    FLog2, FExp2, FSinRev, FCosRev /* sin/cos of a * 2 pi (the GPU takes revolutions) */,
    CubeId, CubeSc, CubeTc, CubeMa /* v_cube*_f32 of the direction (a, b, c): face, S, T, 2 * major axis */,
    Ldexp /* a * 2^b, b a signed integer */,
    F16ToF32 /* low 16 bits of a as a half */, F32ToF16 /* round to nearest even */, F32ToF16Rtz /* round toward 0 (MODE) */, PackF16Rtz /* two halves, rounded toward 0 */,
    FExtrema3Half /* ordered min3, max3 or med3 on half bits */,
    // f16 transcendental on the half bits a, the result's half bits: aux the function (0 rcp, 1 sqrt, 2 rsq, 3 log2,
    // 4 exp2). THE ONE DOCUMENTED APPROXIMATION of the translator (CONTRIBUTING.md; lower.cpp half_transcendental)
    F16Transc,
    NormU16, NormS16 /* float a as UNORM16 / SNORM16: clamped, times 65535 / 32767, rounded to nearest even exactly */,
    NormToF /* integer a of aux bits as UNORM (imm 0: a / (2^n - 1)) or SNORM (imm 1: max(a / (2^(n-1) - 1), -1)), correctly rounded */,
    BitRev, Ffbh /* leading zero count, 0xffffffff for 0 */, FfbhS /* signed: redundant sign bits, 0xffffffff for 0 or -1 */,
    AlignBit /* ({a,b} >> c) low dword */, Bfi /* (a & b) | (~a & c) */,
    Shift64,        // half imm (0 low, 1 high) of the 64-bit value {b high, a low} shifted by c: aux 0 left, 1 logical right, 2 arithmetic
    BitRep,         // each of the low 16 bits of a twice (s_bitreplicate)
    CmpClass16, CmpClass32,  // boolean: the class of the f16/f32 value a (0 sNaN 1 qNaN 2 -inf ... 9 +inf) is a set bit of b
    UToF, SToF, FToU, FToS,
    Select,         // dst = c(bool) ? a : b
    // compares: boolean result
    CmpEq, CmpNe, CmpLtU, CmpLeU, CmpGtU, CmpGeU, CmpLtS, CmpLeS, CmpGtS, CmpGeS,
    FCmpLt, FCmpEq, FCmpLe, FCmpGt, FCmpLg, FCmpGe,        // ordered
    FCmpNge, FCmpNlg, FCmpNgt, FCmpNle, FCmpNeq, FCmpNlt,  // unordered or ...
    FCmpO, FCmpU,
    // booleans
    BCopy, BAnd, BOr, BXor, BAndNot /* a & ~b */, BOrNot, BNot,
    BSelect,        // dst = c ? a : b, all booleans
    // lanes (wave model, or the lane model where the lane index is known)
    MbCnt,          // dst = popcount(a & bits below this lane in dword imm (0 low, 1 high)) + b
    ReadLane,       // scalar dst = vector register a at lane b
    WriteLane,      // wave model: vector register dst at lane b = scalar a
    ReadFirst,      // scalar dst = vector register a at the first lane of EXEC (lane 0 if none)
    LaneRead,       // dst = vector register a, as it was before this instruction, at lane b
    LaneBit,        // boolean dst = bit of lane b in the mask whose dwords are scalar registers a, a+1
    // memory
    BufLoad,        // dst = buffer res, element a, byte offset b + imm (one dword)
    BufStore,       // buffer res, element a, byte offset b + imm  <-  c
    BufAtomic,      // buffer res, element a, byte offset b + imm: aux = Atomic, value c, compare d; dst = old value or none
    FmtLoad,        // dst = typed buffer res, element a, channel imm
    FmtStore,       // typed buffer res, element a  <-  (c, d, e, f)
    CbLoad,         // dst = constant buffer res at byte offset a + imm
    ImgLoad,        // dst = texture res at (a, b), mip c, channel imm
    ImgStore,       // texture res at (a, b)  <-  (c, d, e, f); aux 1: a 1D texture at a; imm kStoreHalves: d16 halves
    ImgAtomic,      // texture res at (a, b) or x[0..2]: aux = Atomic, value c, compare d; dst = old value or none
    ImgAtomic64,    // the same on a 64-bit texel: value (c lo, e hi), compare (d lo, f hi); dst = Q (old lo, hi) or none
    LdsLoad,        // dst = LDS dword at byte address a + imm
    LdsStore,       // LDS at a + imm  <-  c
    LdsSubLoad,     // dst = byte or halfword at a + imm if b; aux is the number of bytes
    LdsSubStore,    // store the low aux bytes of c at a + imm
    LdsAppend,      // scalar temporary = old LDS dword at imm; add popcount of EXEC a:b once per native wave
    LdsAtomic,      // LDS at a + imm: aux says which; value c, compare d; dst = old value when given
    SamplerLookup,  // dst = sampler heap slot for four exact data words a..d, imm: comparison class
    ImgSample,      // dst (Q) = sample/gather of texture res with sampler `samp`; operands x[] in the machine's
                    // address order; imm = ImgFlags; aux = dimension (MIMG dim); ri/si: heap indices or none
                    // samp == -1 takes the sampler slot directly from a SamplerLookup result in si
    DescWord,       // dst = word imm of a synthetic descriptor of the view res (aux: its dwords; ri: heap index), README 2c
    ImgInfo,        // dst (Q) = size of texture res at mip level a: width, height, depth or slices, mip levels; aux = MIMG dim
    GlobalLoad, GlobalStore, GlobalAtomicAdd, GlobalAtomicSub, GlobalAtomicFmax, GlobalAtomicFmin,  // a:b = low:high base, c = vector offset, imm = displacement, aux = width and sign
                                                                                 // e = optional raw buffer byte bound
                                                                                 // f = with e: descriptor word 3, x[0] the lane (a MUBUF load, README.md
                                                                                 // "Computed vector buffer loads"; b is then the whole word 1)
    ProgramLoad,    // immutable program_tables[imm], dword at ((a + aux) aligned down) + b
    ScalarAddressLoad, // a:b address, c unsigned register offset, d optional byte bound, imm displacement, x destinations
    Extract,        // dst = component imm of Q a
    QuadAny,        // quad model: dst = a holds in any lane of the pixel quad
    PackedAny,      // any represented lane of the selected pixel wave
    LightReduce,    // integer MIN, MAX, OR over the represented lanes (identity selected by native EXEC)
    QuadRead,       // quad model: dst = a (as it is in this instruction) at quad lane b (0..3)
    QuadBit,        // quad model: boolean dst = boolean a at quad lane b
    Live,           // pixel stage: the pixel survives iff a holds at the last export with the valid-mask bit
    MeshCounts,     // mesh stage: GS_ALLOC_REQ, a = M0 (vertices | primitives << 12): SetMeshOutputCounts
    WaveId,         // dst = the wave's number in its group (thread index / wave size)
    StageIn,        // dst = a stage input: imm = signature row | channel << 8; aux = how (StageInKind)
    StageOut,       // a stage output <- (c, d, e, f): imm = signature row, or the render target; aux = enabled channels
    Barrier,        // group barrier with sync
    Note,           // nothing: marks where a machine instruction's statements begin (a comment in the output)
    End,            // the lane (or wave) ends here (s_endpgm)
};

// How a stage input is obtained (pixel stage: which barycentrics the code interpolated with).
enum class StageInKind : uint8_t { Plain, Center, Centroid, Sample, LinearCenter, LinearCentroid, LinearSample, Flat, Position, Face,
                                   PixelCoord /* integer x | y << 16 (POS_FIXED_PT) */,
                                   MeshGroupBase /* mesh stage: the group's number times its lanes (v5 at entry) */,
                                   Half16 /* 16-bit interpolation (v_interp_p1ll/p2_f16): the f32 value from the three
                                             vertices' halves of a flat row; imm = row | channel << 8 | high << 10,
                                             a = Imm(the barycentrics' StageInKind) */ };
constexpr uint32_t kOutPosition = 0x1000;  // StageOut::imm of the vertex position; pixel targets are 0x2000 + n
constexpr uint32_t kOutTarget = 0x2000;
constexpr uint32_t kOutDepth = 0x3000;   // pixel stage: SV_Depth (channel 0 of the mrtz export)
constexpr uint32_t kOutPrim = 0x4000;    // mesh stage: the lane's primitive (packed vertex indices, bit 31 culled)
constexpr uint32_t kOutClip = 0x5000;    // vertex/mesh stage: clip/cull distances 4 n .. 4 n + 3 (kOutClip + n)

// ImgLoad::imm for an R32G32_UINT load sharing the packed atomic declaration.
constexpr uint32_t kPackedAtomicLoad = 4;

// ImgSample::imm
enum ImgFlags : uint32_t {
    kImgLod = 1, kImgBias = 2, kImgLz = 4, kImgDeriv = 8, kImgCompare = 16, kImgOffset = 32, kImgClamp = 64,
    kImgGather = 128,            // gather4: the component is dmask's bit, in bits 8-9
    kImgCoarse = 1u << 10,
    kImgGetLod = 1u << 11,       // image_get_lod: x the clamped, y the unclamped level (no texels read)
};

enum class Atomic : uint8_t { Add, Sub, RSub, MinU, MaxU, MinS, MaxS, And, Or, Xor, Xchg, CmpXchg };

// ImgStore imm (translator 104): c..f are d16 halves zero-extended; a float declaration stores f16tof32 of them
constexpr uint32_t kStoreHalves = 1;

struct Stmt {
    Opc op = Opc::Copy;
    bool lane = false;     // wave model: runs once per lane
    Val guard;             // runs only where this boolean holds (EXEC's bit, or a temporary); None: always
    Val dst;
    Val a, b, c, d, e, f;
    uint32_t imm = 0;
    uint8_t aux = 0;
    int res = -1;          // index into Function::resources
    int samp = -1;         // image sampling: the sampler's resource
    Val ri, si;            // heap or array index of the resource / sampler when the code computed it (VK::D)
    std::vector<Val> x;    // further operands (image addresses)
    uint32_t code_offset = 0;  // the machine instruction it comes from
};

enum class TermK : uint8_t { Fall, Jump, Branch /* if cond(==sense) goto target */, End };

struct Block {
    uint32_t offset = 0;
    std::vector<Stmt> stmts;
    TermK term = TermK::Fall;
    Val cond;  // lane model: the lane's bit; wave model: M(n) reads "any lane of the mask", Scc as is
    bool sense = true;
    uint32_t target = 0;
    uint32_t term_offset = 0;  // code offset of the branch instruction
    bool reachable = true;
};

struct Resource {
    uint8_t cls = 0;   // 0 SRV, 1 UAV, 2 CBV, 3 sampler
    // root_type: 0 root constants, 1 root descriptor, 3 table, 4 immediate (static) sampler, 5 resource heap,
    // 6 sampler heap (kinds 5/6: one Resource per load; the index is a D value)
    uint8_t kind = 0;  // DXIL resource kind; 0 until a use decides
    uint8_t root_param = 0, root_type = 3;
    uint32_t table_index = 0;
    uint32_t stride = 0;      // bytes of one element of a structured buffer (0: raw)
    uint32_t cb_bytes = 0;    // highest byte of a constant buffer the code reads, rounded up
    bool written = false;
    int8_t is_float = -1;     // typed resources: channel type the code treats the values as (-1 undecided)
    bool narrow_image = false; // d16 packing/unpacking already selected a channel type in the IR
    bool mixed = false;       // used both as integers and as floats: a typed buffer is declared uint (README.md section 0),
                              // a texture needs twins (translator 104, translate.cpp mixed_texture_refusal)
    int8_t volume_format_bit = -1;  // accompanies a dual full-width Texture3D store
    int8_t volume_unorm8_bit = -1;  // its 8-bit UNORM selector (translator 114), when the program had room for all of them
    int8_t class_bit = -1;    // compute Texture2D read whose channel class the code leaves open: declared twice
                              // (float4 and uint4), bit `class_bit` of the channel-class constant picks one per
                              // dispatch from the bound view (translator 60, README.md 0 "Channel class")
    uint8_t d16_store_components = 0;  // packed input halves in a formatted d16 store
    bool d16_uint_view = false;       // uncertain source bits, needs a verified UINT table entry
    bool computed_image = false;    // constant register offset into a recorded image table
    bool atomic_load = false;        // packed R32G32_UINT load alongside a 64-bit typed atomic
    bool mixed_uint_proof = false;   // mixed Texture2D that translator 100's exact R32_UINT proof covers (lower.cpp
                                     // check_exact_uint_textures): it keeps that proof, no twin (translator 107)
    bool d16_fits_uint8 = true;       // every d16 store's first channel is representable by R8_UINT
    bool lds_texture_input = false;  // channel bits cross LDS before their arithmetic use
    bool float_fallback = false;      // alternate arm supplies a floating-point sentinel
    bool other_fmt_access = false;    // excludes the store-only scalar view contract
    // A typed buffer load by tbuffer_load_format (MTBUF): the console converts by the INSTRUCTION's format, not the
    // view's, so the view may not pick the class: no channel-class twin (translate.cpp, audit F3).
    bool instruction_format = false;
    // A dword buffer (kind 11, translator 118) changed by signed min/max atomics: declared (RW)StructuredBuffer<int>, so
    // that InterlockedMin/Max are signed (a uint element makes DXC emit UMin/UMax); every other access casts.
    bool signed_dwords = false;
    // A typed buffer (kind 10) changed by 32-bit buffer atomics (translator 123, lower.cpp buffer_atomic): declared
    // RWBuffer<uint>, read in channel x only, bound only to a proven R32_UINT view (Binding D16UintR32).
    bool typed_atomic = false;
    // A root descriptor (translator 132): xs::RootFar. While lowering, the first access site that does not prove the
    // routed form's descriptor words leaves its reason here (lower.cpp note_root_far); translate.cpp root_far_route
    // decides the rest (RootFarRouted or a reason) and clears it under Options::root_far 0.
    uint8_t root_far = 0;
    uint32_t count = 1;      // root constants: dwords
    bool compare = false;     // sampler used for depth comparisons (SamplerComparisonState)
    bool sampled = false;     // texture read through a sampler (declared with float channels)
    bool sampler_3d = false;  // sampler used by a Texture3D operation
    uint32_t words[4] = {};   // immediate sampler: the hardware words the code builds
    uint8_t atomic = 0;       // a texture the code changes with image atomics: one integer channel of 1: 32 bits
                              // (RWTexture2D<uint>), 2: 64 bits (RWTexture2D<uint64_t>)
    uint8_t heap_shift = 0;   // a heap found by its use: the index value is a byte offset, shifted by this (4 / 5)
    uint32_t load_offset = 0; // ... and the code offset of its load
};

// Offline vertex stage: one input-assembler element the translated program reads (README.md, 2b).
struct VertexInput {
    std::string semantic;
    uint32_t index = 0;
    uint32_t format = 0;  // DXGI format of the host element
    uint32_t slot = 0, offset = 0;
    bool per_instance = false;
    uint32_t step_rate = 0;
    uint8_t comp_type = 3;  // 1 uint, 2 int, 3 float
};

struct Function {
    uint8_t stage = 6;          // xs::HwStage of the program (6 compute)
    bool wave = false;          // model
    uint8_t form = 0;           // wave IR (wave = true) emitted as: 0 the wave model, 1 paired, 2 hybrid (README.md 11.11)
    bool mixed_resolved = false;   // a texture used both ways got a twin or a float declaration (translator 104)
    uint32_t wave_size = 64;    // native lanes per wave
    std::vector<Block> blocks;
    std::vector<Resource> resources;
    std::vector<std::vector<uint32_t>> program_tables;
    uint32_t ntemps = 0, nbtemps = 0;
    uint32_t threads[3] = {1, 1, 1};
    uint32_t lds_dwords = 0;
    uint32_t lds_sub_bytes = 0;     // the LDS allocation in bytes when sub-dword forms address it (lower.cpp lds_allocation)
    // entry values: which registers hold which system value
    int tid_reg[3] = {-1, -1, -1};   // vector registers with SV_GroupThreadID.xyz
    int gid_reg[3] = {-1, -1, -1};   // scalar registers with SV_GroupID.xyz
    bool compute_wave_number = false;
    bool needs_paired_cube = false;
    // translator 109 forms in the wave IR (a gather with texel offsets or a level, s_flbit_i32_b64): a per-lane form
    // only; the software wave model refuses them (GPU time per dispatch not measured) unless XS_IMAGES_WAVE=1
    bool needs_per_lane_form = false;
    // (translator 109) the wave IR was reached or translated only through the scalar proof's retries (a guarded read in
    // the wave model, or the lane model's retry reaching a cross-lane refusal: lower.h RetryOrder): before 109 such a
    // program was refused, so it runs only in a per-lane form; translate.cpp refuses it in the software wave model
    // (GPU time per dispatch not measured; AUDIT-fable M1 of gbcull)
    bool wave_by_path_proof = false;
    bool compute_group_base = false;
    bool packed_fmac_literal = false;
    bool dpp_f16_add = false;   // new cross-lane half add: only its measured paired text runs by default
    bool vcc_table_pointer = false; // exact restored table pointer; newly enabled waves need dispatch timing
    bool pc_scalar_table = false; // exact uniform PC table addressing; wave dispatches require timing
    bool lds_append = false; // newly lowered collective LDS atomic; runtime requires measured dispatch
    bool unsigned_nc_clamp = false; // new saturating NC arithmetic; wave forms still need timing
    bool wave_heap_width = false; // a uniform query in a wave waterfall, not timed at material EI sizes yet
    struct RootConst {
        uint32_t sreg, res, dword;   // scalar register <- dword of root-constant resource
    };
    std::vector<RootConst> root_consts;
    bool global_window = false;
    bool buffer_address_loads = false;  // GlobalLoad with descriptor controls (f): the xl_buffer_dword helper
    bool uses_lane = false;
    bool runtime_samplers = false;
    uint32_t wave_sections = 0;  // pixel stage: packing-independent whole-wave sections in the final lowering pass
    uint32_t light_sections = 0;
    uint32_t bary16 = 0;  // pixel stage: barycentric kinds (bit per StageInKind) the 16-bit interpolation reads
    bool quad = false;          // pixel stage, quad model: one host thread per lane, a pixel quad is the wave
    bool kills = false;         // pixel stage: pixels die whose valid mask is clear at the export (DB_SHADER_CONTROL kill)
    bool early_depth = false;
    uint8_t conservative_depth = 0; // native export mode, 1 <= raster depth, 2 >=
    bool helper_exec = false;   // quad model: EXEC starts without the helper lanes (IsHelperLane)
    std::vector<VertexInput> vertex_inputs;  // offline vertex stage: StageIn rows index this list
    size_t statements = 0;
};

}  // namespace xs::ir
