// Host reference for the fixed RDNA2 instruction sequences in shader_test.cpp.
#define RS "RootConstants(num32BitConstants=4, b0), DescriptorTable(UAV(u0))"
cbuffer K : register(b0) { uint k0, k1, k2, k3; };
RWStructuredBuffer<uint> O : register(u0);
RWBuffer<uint4> O16 : register(u0);

[RootSignature("RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), RootConstants(num32BitConstants=4,b0), DescriptorTable(UAV(u0), SRV(t0,numDescriptors=2))")]
[numthreads(64, 1, 1)]
void heap_width(uint lane : SV_GroupIndex)
{
    O[lane] = (lane & 1u) ? 17u : 0u;
}

Texture2D<uint4> HeapPairImage : register(t1);
Texture2D<uint4> HeapPairMip : register(t3);
[RootSignature("RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), RootConstants(num32BitConstants=4,b0), DescriptorTable(UAV(u0), SRV(t1,numDescriptors=3))")]
[numthreads(64, 1, 1)]
void heap_pair_image(uint lane : SV_GroupIndex)
{
    O[lane] = HeapPairImage.Load(int3(3, 2, 0)).x + HeapPairMip.Load(int3(3, 2, 0)).x;
}

[RootSignature("RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), RootConstants(num32BitConstants=4,b0), DescriptorTable(UAV(u0), SRV(t1,numDescriptors=3))")]
[numthreads(64, 1, 1)]
void heap_swap_image(uint lane : SV_GroupIndex)
{
    O[lane] = HeapPairImage.Load(int3(3, 2, 0)).x + HeapPairMip.Load(int3(3, 2, 0)).x + 7u + 1u;
}

// Independent wide integer reference, with modulo wrap to choose inputs
// on either side of both saturation boundaries.
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void clamp_u32(uint l : SV_GroupIndex) {
    uint a = 0xffffffe0u + l;
#ifdef XLP_NO_CLAMP
    O[l] = a+16u; O[64+l] = a-16u; O[128+l] = 16u-a;
#else
    uint64_t sum = (uint64_t)a+16ull;
    int64_t difference = (int64_t)a-16ll, reverse = 16ll-(int64_t)a;
    O[l] = (uint)min(sum,0xffffffffull);
    O[64+l] = (uint)max(difference,0ll);
    O[128+l] = (uint)max(reverse,0ll);
#endif
    O[192+l] = a-16u;
}

[RootSignature(RS)]
[numthreads(32, 1, 1)]
void mask_swap_lane(uint lane : SV_GroupIndex)
{
    O[lane] = lane == 0u ? 10u : 8u;
    O[lane + 32u] = lane == 0u ? 9u : 7u;
}

[RootSignature(RS)]
[numthreads(32, 1, 1)]
void empty_join(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    uint at = group.x * 32u + lane;
    O[at] = group.x == 0u ? 0xffffffffu : 0u;
    O[at + 64u] = group.x == 0u ? 1u : 0u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void swept_vcc(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    if (group.x == 0u && lane == (k1 & 255u)) O[lane] = 7u;
    if (lane > 0u) O[128u + group.x * 64u + lane] = 42u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void vcc_pair32(uint lane : SV_GroupIndex)
{
    O[lane] = 0x55667788u - 0x11223344u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void predicate_pair32(uint lane : SV_GroupIndex)
{
    O[lane] = lane == 0u ? 48u : ((lane & 48u) != 0u ? 30u : 11u);
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void register_bank(uint3 id : SV_DispatchThreadID)
{
    O[id.x] = id.x * 64u + 2016u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void high_mask(uint lane : SV_GroupIndex)
{
    O[lane] = (lane % 32 == 29 || lane % 32 == 31) ? 29 : 11;
}

// s_flbit_i32_b64 by its definition (RDNA2 ISA 12.3): the first one from bit 63, -1 if none
uint flbit64_ref(uint hi, uint lo)
{
    for (uint i = 0; i < 64; i++)
        if (((i < 32 ? hi >> (31 - i) : lo >> (63 - i)) & 1u) != 0u) return i;
    return 0xffffffffu;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void flbit64(uint lane : SV_GroupIndex)
{
    const uint a = flbit64_ref(k1 >> 4, k0 << 3), b = flbit64_ref(0u, k2), c = flbit64_ref(0u, 0u), d = flbit64_ref(0x80000001u, k3),
               e = flbit64_ref(k3, 0u);
    O[lane] = (a | (b << 7) | (d << 14) | (e << 21)) ^ c;
}

[RootSignature(RS)]
[numthreads(8, 8, 2)]
void tg_size(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
    O[group.x * 128 + thread] = thread / 32;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void d16_uint_view(uint lane : SV_GroupIndex)
{
    O16[lane] = uint4(0xf180u, 0u, 0u, 0u);
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void d16_uint_four(uint lane : SV_GroupIndex)
{
    O16[lane] = uint4(0xf180u, 0xa596u, 0x7531u, 0x1234u);
}

// d16_x then d16_xyzw through one view (translator 115): the x form's omitted channels are zero
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void d16_mixed_width(uint lane : SV_GroupIndex)
{
    O16[lane] = uint4(0xf180u, 0u, 0u, 0u);
    O16[lane + 64u] = uint4(0xf180u, 0xa596u, 0x7531u, 0x1234u);
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void pc_buffer(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    const uint first = 0x93ab0010u;
    O[id.x] = lane < 3u ? first + 71u * (lane + 1u) : 0u;
    O[256 + id.x] = group.x < 3u ? first + 71u * (group.x + 1u) : 0u;
    O[512 + id.x] = group.x < 2u ? first + 71u * (group.x + 2u) : 0u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void scc_proof(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    O[id.x] = (group.x < 1u ? 1u : 2u) | 4u | 32u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void cmp_proof(uint3 id : SV_GroupThreadID)
{
    uint lane = id.x;
    O[lane] = ((lane << 8) < k2 ? 1u : 0u) |
              (lane < 16u ? 2u : 0u) |
              (lane < 32u ? 4u : 0u) |
              (lane == 0u ? 8u : 16u);
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void lds_sub_proof(uint lane : SV_GroupIndex)
{
    O[0 * 64 + lane] = 0x80bf80bfu;
    O[1 * 64 + lane] = 0xffff81d1u;
    O[2 * 64 + lane] = 0x7654ffd3u;
    O[3 * 64 + lane] = 0x81d1ffd3u;
    O[4 * 64 + lane] = 0x81d1u;
}

// Sub-dword LDS accesses at the end of the 1 KiB allocation: past it reads give 0 and writes nothing.
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void lds_sub_bounds(uint lane : SV_GroupIndex)
{
    O[0 * 64 + lane] = lane == 0u ? 0x5aefu : 0u;
    const uint bytes[4] = {0x01u, 0xffu, 0xefu, 0x5au};
    O[1 * 64 + lane] = lane < 4u ? bytes[lane] : 0u;
    O[2 * 64 + lane] = lane < 11u ? ((lane & 1u) ? 0xffffddeeu : 0xffffff01u) : lane == 11u ? 0x5aefu : 0u;
    O[3 * 64 + lane] = lane == 0u ? 0xff011234u : 0x1234u;
}

// The light-record shape (translator 52, unread_on_edge): groups 0 and 1 load the record and store it shifted, groups
// 2 and 3 take the other arm, whose guard skips the store.
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void unread_proof(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    if (group.x < 2u && (k1 | k2) != 0u && k2 != 0u) O[id.x] = k1 << 5;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void guarded_table(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    if (group.x < 2u) O[id.x] = 0x1234abcdu;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void guarded_number(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    if (group.x < 2u) O[id.x] = k1 ^ (group.x == 1u ? 31u : 17u);
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void guarded_scc(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    if (group.x < 2u && k1 != 0u) O[id.x] = 49u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void pathsens_number(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    O[id.x] = group.x < 2u ? k1 : 49u;
}

// (translator 109) pathsens_number, then the population count of EXEC (64 lanes) added to each lane's value
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void pathsens_popcount(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    O[id.x] = (group.x < 2u ? k1 : 49u) + 64u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void pathsens_table(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    O[id.x] = group.x < 2u ? 0x1234abcdu : 49u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void pathsens_split(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    O[id.x] = group.x < 2u ? 0x1234abcdu : k1;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void pathsens_duplicate(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    O[id.x] = (group.x < 2u ? 0x1234abcdu : 0x4567def0u) + 0x4567def0u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void pathsens_masked_field(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint field = k1 & 255u;
    if (group.x < 2u && (field == 255u || field == lane)) O[id.x] = k1;
}

// Host oracle for the synthetic GLOBAL program. The underlying allocation extends beyond
// the 3072-byte guest window. Check those canaries through the normal readback comparison.
RWStructuredBuffer<uint> window : register(u1);
uint pattern(uint word) { return 0x8183f71du ^ (word * 2654435761u); }
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void computed_buffer(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    // x2 at byte offset lane * 4 below a 20-byte bound: each dword is range-checked on its own (ISA 8.1.8, note 4)
    O[id.x] = lane < 5u ? pattern(lane) : 0u;
    O[512 + id.x] = lane < 4u ? pattern(lane + 1u) : 0u;
    O[1024 + id.x] = 0u;
    for (uint j = 0; j < 4; ++j) {
        uint word = group.x + 1u + j;
        O[(3 + j) * 512 + id.x] = word < 5u ? pattern(word) : 0u;
    }
}

// Host oracle for the synthetic vecbuf program (translator 74): dword loads x1 (offset 0), x2 (8), x3 (4), x4 (12)
// at byte offset (lane & 31) * 4 through a descriptor per group, after the cook's raw edit (stride 0, NUM_RECORDS
// times the raw stride, OOB_SELECT 3). As the ISA says: FORMAT 0 reads 0; each dword o is in range when o + 4 <=
// NUM_RECORDS; swizzled, its address is ((o >> 2) * index_stride + index_lsb) * 4 with index = ADD_TID ? lane : 0.
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void vecbuf(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    const uint bound[6] = {100u, 3072u, 2800u, 3000u, 120u, 64u};
    const uint g = group.x;
    const bool valid = g != 1u, swizzled = g == 3u || g == 4u;
    const uint stride = g == 4u ? 16u : 8u, tid = g == 4u ? lane % 16u : 0u;
    const uint offset[4] = {0u, 8u, 4u, 12u};
    uint row = 0u;
    for (uint l = 0u; l < 4u; ++l)
        for (uint k = 0u; k <= l; ++k, ++row) {
            uint o = (lane & 31u) * 4u + offset[l] + 4u * k, v = 0u;
            if (valid && o + 4u <= bound[g]) v = pattern(swizzled ? (o >> 2) * stride + tid : o >> 2);
            O[row * 384u + id.x] = v;
        }
}

[RootSignature("RootConstants(num32BitConstants=4,b0),DescriptorTable(UAV(u0,numDescriptors=2))")]
[numthreads(64,1,1)]
void raw_cost(uint3 id : SV_DispatchThreadID) {
    uint v=id.x;
    [unroll] for (uint k=0;k<16;++k) v=window[(v & 1020u)>>2];
    O[id.x]=v;
}
[RootSignature("RootConstants(num32BitConstants=4,b0),DescriptorTable(UAV(u0,numDescriptors=2))")]
[numthreads(64,1,1)]
void global_proof(uint lane : SV_GroupIndex) {
    uint at = lane * 4;
    uint w = pattern(at);
    O[0 * 64 + lane] = w >> 24;
    O[1 * 64 + lane] = (uint)((int)w >> 24);
    O[2 * 64 + lane] = w >> 16;
    O[3 * 64 + lane] = (uint)((int)w >> 16);
    O[4 * 64 + lane] = w;
    O[5 * 64 + lane] = pattern(at + 1);
    O[6 * 64 + lane] = pattern(at + 2);
    O[7 * 64 + lane] = pattern(at + 3);
    O[8 * 64 + lane] = pattern(767);
    O[9 * 64 + lane] = O[10 * 64 + lane] = O[11 * 64 + lane] = O[12 * 64 + lane] = 0;
    O[13 * 64 + lane] = pattern(7);
    O[14 * 64 + lane] = pattern(512 + lane);
    window[512 + lane] = pattern(512 + lane) + 7;
    if (lane == 0) window[640] = pattern(640) + 64;
    O[15 * 64 + lane] = pattern(19);
    O[16 * 64 + lane] = lane < 15 ? 0xba000807u + (lane+1)*147u : 0u;
    O[17 * 64 + lane] = 0xba000807u + 2*147u;
    O[18 * 64 + lane] = pattern(6);
    // Independent expected bits from the ISA's strict ordered comparison.
    const uint initial[] = {0x80000000,0,0x7fc12345,0x3f800000,0x80000001,0x807fffff,0xff800000,0x7fc12345};
    const uint maximum[] = {0x80000000,0,0x7fc12345,0x3f800000,1,0x80000001,0x7f800000,0x7fc12345};
    for (uint j=0;j<8;++j) {
        O[(19+2*j)*64+lane]=initial[j];
        O[(20+2*j)*64+lane]=maximum[j];
    }
    O[35*64+lane]=1;
    O[36*64+lane]=3;
    O[37*64+lane]=0x3f800000;
    O[38*64+lane]=pattern(15);
    O[39*64+lane]=0;
    O[40*64+lane]=pattern(7);
    window[672+lane]=0x7fc12345;
    if (!lane) {
        window[650]=pattern(650)-64;
        window[651]=pattern(651)-64*3;
        window[648]=0x7f800000;
        window[649]=pattern(649)-1;
    }
#ifdef GLOBAL_WORDS
    for (uint i = 0; i < GLOBAL_WORDS; ++i) window[256 + at + i] = lane;
#endif
}

// ---- the cross-lane classes of the wave IR in all forms (shader_test.cpp dpp_proof / lane_proof, README.md 11.14).
// One group of 64 threads; XLP_W lanes per console wave (64, or 32 for the wave32 fixtures). An independent reading of
// the RDNA2 ISA (13.3.9 DPP16, 13.3.10 DPP8, V_PERMLANE16/X16 with OP_SEL[0] = fetch inactive and OP_SEL[1] =
// bound_ctrl, V_READFIRSTLANE / V_READLANE / V_WRITELANE, V_MBCNT, S_BCNT1, S_FF1, S_AND_SAVEEXEC). An inactive source
// lane without fetch-inactive: DPP16 and permlane count it as out of range (bound_ctrl decides); DPP8, which has no
// bound_ctrl, reads 0 for it and writes the lane's result (ISA 13.3.9 FI; translator 62, dpp8_proof below).
#ifndef XLP_W
#define XLP_W 64u
#endif
uint xlp_v1(uint t) { return (t * 0x9e3779u) ^ 0x5a5a1234u; }
bool xlp_exec(uint lane) {
    return lane < 32u ? ((0xF0F0FF3Eu >> lane) & 1u) != 0u : (XLP_W == 64u && ((0x7FFE0FF1u >> (lane - 32u)) & 1u) != 0u);
}
uint xlp_dpp(uint k, uint t) {
    const uint kinds[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 2, 3, 2, 3};
    const uint ctrls[16] = {0x111, 0x113, 0x102, 0x125, 0x140, 0x141, 0x027, 0x111, 0x123, 0x11f,
                            (0u << 0) | (1u << 3) | (2u << 6) | (3u << 9) | (4u << 12) | (5u << 15) | (6u << 18) | (7u << 21), 0, 0, 0, 0, 0};
    const uint fis[16] = {0, 0, 1, 1, 0, 1, 0, 0, 1, 0, 0, 1, 0, 1, 0, 1};
    const uint bcs[16] = {0, 1, 1, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1};
    const uint rms[16] = {15, 15, 15, 15, 15, 15, 15, 0xa, 0x6, 15, 15, 15, 15, 15, 15, 15};
    const uint bms[16] = {15, 15, 15, 15, 15, 15, 15, 0x5, 0xb, 0x9, 15, 15, 15, 15, 15, 15};
    uint lane = t % XLP_W, base = t - lane, old = 0x55555555u;
    if (!xlp_exec(lane)) return old;
    uint kind = kinds[k], ctrl = ctrls[k], fi = fis[k], bc = bcs[k], src = lane;
    bool valid = true;
    if (kind == 0u) {
        uint r = lane & 15u, row = lane & ~15u;
        if (ctrl < 0x100u) src = (lane & ~3u) | ((ctrl >> ((lane & 3u) * 2u)) & 3u);
        else if (ctrl <= 0x10fu) { uint n = ctrl & 15u; valid = r < 16u - n; src = lane + n; }
        else if (ctrl <= 0x11fu) { uint n = ctrl & 15u; valid = r >= n; src = lane - n; }
        else if (ctrl <= 0x12fu) { uint n = ctrl & 15u; src = row | ((r - n) & 15u); }
        else if (ctrl == 0x140u) src = row | (15u - r);
        else src = (lane & ~7u) | (7u - (lane & 7u));
        bool ok = valid && (fi != 0u || xlp_exec(src));
        bool wen = (((rms[k] >> (lane >> 4)) & (bms[k] >> ((lane >> 2) & 3u))) & 1u) != 0u;
        if (!wen) return old;
        if (bc != 0u) return ok ? xlp_v1(base + src) : 0u;
        return ok ? xlp_v1(base + src) : old;
    }
    if (kind == 1u) {
        const uint mix[8] = {1, 1, 0, 7, 3, 3, 4, 2};
        uint sel = k == 10u ? 7u - (lane & 7u) : mix[lane & 7u];
        src = (lane & ~7u) | sel;
        return (fi != 0u || xlp_exec(src)) ? xlp_v1(base + src) : 0u;
    }
    uint p = lane & 15u, words = p < 8u ? 0x0f1e2d3cu : 0x8a9b7c6du;
    uint row = lane & ~15u;
    if (kind == 3u) row ^= 16u;
    src = row | ((words >> ((p & 7u) * 4u)) & 15u);
    bool act = fi != 0u || xlp_exec(src);
    if (bc != 0u) return act ? xlp_v1(base + src) : 0u;
    return act ? xlp_v1(base + src) : old;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void dpp_proof(uint t : SV_GroupIndex)
{
    for (uint k = 0; k < 16u; k++) O[k * 64u + t] = xlp_dpp(k, t);
}

// The operands share exponent 15; their sum has exponent 16. Compute
// the lost mantissa bit's nearest-even rounding in integers; host f32tof16
// is not the reference for ties. The high destination word and EXEC are
// independently checked as well as the permutations and fetch-inactive.
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void dpp_half_proof(uint t : SV_GroupIndex)
{
    uint lane = t % XLP_W;
    const uint masks[4] = {1u, 2u, 7u, 15u};
    for (uint k = 0; k < 4u; ++k) {
        uint src = t ^ masks[k];
#ifdef XLP_DPP_SELF
        src = t;
#endif
        uint old = 0x55553c80u + t;
        uint mantissa = 128u + src + t;
        uint sum = 0x4000u + (mantissa >> 1) + ((mantissa & 3u) == 3u ? 1u : 0u);
        O[k * 64u + t] = xlp_exec(lane) ? (old & 0xffff0000u) | sum : old;
    }
}

// DPP8 without fi (shader_test.cpp dpp8_proof): 0 from an inactive source lane, written, in a move, in v_sub_nc_u32
// (0 - old), in v_cmp_lt_u32 into VCC read back by v_cndmask_b32 under a full EXEC; fi = 1 as the control; a sparse EXEC.
bool xlp_exec8(uint k, uint lane) {
    if (k != 4u) return xlp_exec(lane);
    return lane < 32u ? ((0xF0F00F08u >> lane) & 1u) != 0u : (XLP_W == 64u && ((0x0000FF00u >> (lane - 32u)) & 1u) != 0u);
}
uint xlp_dpp8(uint k, uint t) {
    const uint mix[8] = {1, 1, 0, 7, 3, 3, 4, 2};
    uint lane = t % XLP_W, base = t - lane, old = 0x55555555u;
    uint sel = (k == 0u || k == 2u || k == 4u) ? 7u - (lane & 7u) : mix[lane & 7u];
    uint src = (lane & ~7u) | sel;
    uint x = (k == 3u || xlp_exec8(k, src)) ? xlp_v1(base + src) : 0u;
    if (k == 2u) return (xlp_exec8(k, lane) && x < old) ? xlp_v1(t) : old;
    if (!xlp_exec8(k, lane)) return old;
    return k == 0u ? x : x - old;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void dpp8_proof(uint t : SV_GroupIndex)
{
    for (uint k = 0; k < 5u; k++) O[k * 64u + t] = xlp_dpp8(k, t);
}

// (translator 161, README.md 5.1b) shader_test.cpp lane0_proof64_lane: the lane model with constant lane masks. Lane 0
// alone shifts 0x1234 into v2; v_readfirstlane under EXEC -1 and under the known EXEC 1 give every lane 0x123; the
// scalar s14 = 60 behind a branch on the known EXEC 1 runs for the wave; v2 itself stays the old value in lanes 1..63.
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void lane0_proof(uint t : SV_GroupIndex)
{
    O[0 * 64 + t] = 0x123u;
    O[1 * 64 + t] = 0x123u;
    O[2 * 64 + t] = 60u;
    O[3 * 64 + t] = t == 0u ? 0x123u : 0x55555555u;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void lane_proof(uint t : SV_GroupIndex)
{
    uint lane = t % XLP_W, base = t - lane;
    uint s12 = xlp_v1(base + 1u);  // the first lane of 0xF0F0FF3E
    uint s13 = xlp_v1(base);       // EXEC empty: lane 0
    uint s14 = xlp_v1(base + (XLP_W == 64u ? 45u : 29u));
    uint s16 = XLP_W == 64u ? 37u : 21u;
    uint s15 = xlp_v1(base + s16);
    uint v2 = lane == 7u ? s12 : lane == s16 ? s14 : 0x55555555u;
    uint lo = 0u, hi = 0u;
    for (uint j = 0; j < XLP_W; j++)
        if (xlp_exec(j) && 0x80000000u > xlp_v1(base + j)) {
            if (j < 32u) lo |= 1u << j;
            else hi |= 1u << (j - 32u);
        }
    uint s22 = countbits(lo) + countbits(hi);
    uint s23 = lo != 0u ? firstbitlow(lo) : hi != 0u ? 32u + firstbitlow(hi) : 0xffffffffu;
    uint v3 = lane < 32u ? countbits(lo & ((1u << lane) - 1u)) : countbits(lo) + countbits(hi & ((1u << (lane - 32u)) - 1u));
    bool m = lane < 32u ? ((lo >> lane) & 1u) != 0u : ((hi >> (lane - 32u)) & 1u) != 0u;
    if (xlp_exec(lane) && m) v3 += 1000u;
    if (xlp_exec(lane)) v3 += 20000u;
    O[0 * 64 + t] = s12;
    O[1 * 64 + t] = s13;
    O[2 * 64 + t] = s14;
    O[3 * 64 + t] = s15;
    O[4 * 64 + t] = s22;
    O[5 * 64 + t] = s23;
    O[6 * 64 + t] = v2;
    O[7 * 64 + t] = v3;
}

// Independent count/oracle: a native append is one atomic per EXEC,
// not one add per active lane (which produces distinct return values).
[RootSignature(RS)]
[numthreads(64,1,1)]
void lds_append_proof(uint lane : SV_GroupIndex)
{
    const bool sparse = lane == 0u || lane == 2u || lane == 63u;
    O[lane] = 0xffffffe0u;
    O[64u + lane] = sparse ? 32u : 0x13579bdfu;
    O[128u + lane] = 0x2468ace0u;
#ifdef XLP_APPEND_ONE
    O[192u + lane] = 0xffffffe2u;
#else
    O[192u + lane] = 35u;
#endif
}

[RootSignature(RS)]
[numthreads(64,1,1)]
void copied_exclusion(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
#ifdef XLP_WRONG_EXCLUSION
    O[group.x * 64u + lane] = group.x != 0u && lane >= 16u ? 1u : 0u;
#else
    O[group.x * 64u + lane] = group.x != 0u && lane >= 32u ? 1u : 0u;
#endif
}

[RootSignature(RS)]
[numthreads(64,1,1)]
void local_vcc_exclusion(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    O[group.x * 64u + lane] = lane >= 48u ? 0x13579bdfu :
        (group.x != 0u && lane >= 32u ? 1u : 0u);
}

[RootSignature(RS)]
[numthreads(64,1,1)]
void vcc_table_ref(uint lane : SV_GroupIndex)
{
#ifdef XLP_WRONG_VCC_TABLE
    O[lane] = 46u;
#else
    O[lane] = 45u;
#endif
}

[RootSignature(RS)]
[numthreads(64,1,1)]
void pc_scalar_table(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    uint i = (group.x & 63u) * 9u;
#ifdef XLP_PC_WRONG_RECORD
    uint second = 0x9e3779b9u * (i + 8u);
#else
    uint second = 0x9e3779b9u * (i + 9u);
#endif
    O[group.x * 64u + lane] = (0x9e3779b9u * (i + 1u)) & ~second;
}
[RootSignature(RS)]
[numthreads(64,1,1)]
void pc_scalar_dead(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    O[group.x * 64u + lane] = 17u;
}
[RootSignature("RootConstants(num32BitConstants=4,b0),DescriptorTable(UAV(u0,numDescriptors=2))")]
[numthreads(64,1,1)]
void global_fmin(uint lane : SV_GroupIndex)
{
    const uint initial[] = {0x80000000,0,0x7fc12345,0x3f800000,1,0x80000001,0x7f800000,0x7fc12345};
    const uint minimum[] = {0x80000000,0,0x7fc12345,0x3f800000,0x80000001,0x807fffff,0xff800000,0x7fc12345};
    for (uint j=0;j<8;++j) { O[(2*j)*64+lane]=initial[j]; O[(2*j+1)*64+lane]=minimum[j]; }
    window[672+lane]=0x7fc12345;
    if (!lane) window[648]=0xff800000;
}

[RootSignature(RS)]
[numthreads(64,1,1)]
void mask_permutation(uint lane : SV_GroupIndex)
{
#ifdef XLP_WRONG_MASK_HALF
    O[lane] = (lane < 16u || lane >= 32u) ? 1u : 0u;
#else
    O[lane] = lane < 48u ? 1u : 0u;
#endif
}


[RootSignature(RS)]
[numthreads(64,1,1)]
void mask_numeric_or(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
#ifdef XLP_WRONG_NUMERIC_MASK
    O[group.x*64u+lane] = (lane < 16u || (group.x!=0u && lane==24u)) ? 1u : 0u;
#else
    O[group.x*64u+lane] = (lane < 16u || lane==63u || (group.x!=0u && (lane==24u || lane==32u))) ? 1u : 0u;
#endif
}

[RootSignature(RS)]
[numthreads(64,1,1)]
void mask_permutation_conflict(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    O[group.x*64u+lane] = lane < 48u ? 1u : 0u;
}

[RootSignature(RS)]
[numthreads(64,1,1)]
void loop_accumulator_restore(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    O[group.x*64u+lane] = lane >= 48u ? 0x13579bdfu :
        ((lane < 4u || (group.x == 0u && lane >= 16u && lane < 32u)) ? 1u : 0u);
}
[RootSignature(RS)]
[numthreads(64,1,1)]
void loop_accumulator_changed_outer(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    uint limit = group.x == 0u ? 16u : 48u;
    O[group.x*64u+lane] = lane >= limit ? 0x13579bdfu :
        (lane < 4u ? 1u : 0u);
}

[RootSignature(RS)]
[numthreads(64,1,1)]
void mask_spill_gap_narrow(uint lane : SV_GroupIndex)
{
    O[lane] = lane < 32u ? 1u : 0u;
}

[RootSignature(RS)]
[numthreads(64,1,1)]
void numeric_spill_low(uint lane : SV_GroupIndex, uint3 group : SV_GroupID) {
    O[group.x*64u+lane] = group.x==0u ? 0xffffffffu : 5u;
}
[RootSignature(RS)]
[numthreads(64,1,1)]
void numeric_spill_high(uint lane : SV_GroupIndex, uint3 group : SV_GroupID) {
#ifdef XLP_WRONG_NUMERIC_SPILL
    O[group.x*64u+lane] = group.x==0u ? 0xffffffffu : 5u;
#else
    O[group.x*64u+lane] = group.x==0u ? 0xffffffffu : 7u;
#endif
}
[RootSignature(RS)]
[numthreads(64,1,1)]
void pc_vcc_table(uint lane : SV_GroupIndex) {
#ifdef XLP_WRONG_PC_VCC
    O[lane]=0x12345678u+17u*((lane+1u)&63u);
#else
    O[lane]=0x12345678u+17u*lane;
#endif
}
