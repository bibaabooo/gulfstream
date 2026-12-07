// own test program: 64-bit and 16-bit vector compares in the wave model (WaveActiveBallot forces the wave model;
// ballots die at the compares so the compiler may overlap destination and source SGPRs). Covers unsigned/signed 64-bit
// and unsigned/signed/float 16-bit compares across low and high halves and scalar negation.
// console -enable-16bit-types
// target cs_6_2
#define RS "RootConstants(num32BitConstants=4, b0), DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
cbuffer K : register(b0) { uint k0, k1, k2, k3; };
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);

half safe_h16(uint bits) { return asfloat16((uint16_t)((bits & 0xdbffu) | 0x0400u)); }

[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    uint a = A[i];
    uint b = B[i];
    uint2 m0, m1, m2, m3;
#ifdef XL_HOST
    uint base = i & ~63u;
    m0 = uint2(0u, 0u);
    m1 = uint2(0u, 0u);
    m2 = uint2(0u, 0u);
    m3 = uint2(0u, 0u);
    for (uint j = 0u; j < 64u; j++) {
        uint aj = A[base + j], bj = B[base + j];
        uint bit = 1u << (j & 31u);
        if ((aj & 3u) != 0u) { if (j < 32u) m0.x |= bit; else m0.y |= bit; }
        if ((bj & 5u) == 1u) { if (j < 32u) m1.x |= bit; else m1.y |= bit; }
        if (aj < bj)         { if (j < 32u) m2.x |= bit; else m2.y |= bit; }
        if (((aj ^ bj) & 7u) > 2u) { if (j < 32u) m3.x |= bit; else m3.y |= bit; }
    }
#else
    m0 = WaveActiveBallot((a & 3u) != 0u).xy;
    m1 = WaveActiveBallot((b & 5u) == 1u).xy;
    m2 = WaveActiveBallot(a < b).xy;
    m3 = WaveActiveBallot(((a ^ b) & 7u) > 2u).xy;
#endif
    // 64-bit unsigned and signed compares consuming dead ballot masks
    uint64_t us0 = ((uint64_t)m0.y << 32) | (uint64_t)m0.x;
    uint64_t uv0 = ((uint64_t)b << 32) | (uint64_t)a;
    bool c64_lt = us0 < uv0;

    int64_t ss1 = (int64_t)(((uint64_t)m1.y << 32) | (uint64_t)m1.x);
    int64_t sv1 = (int64_t)(((uint64_t)(a ^ k0) << 32) | (uint64_t)(b + k1));
    bool c64_ge = ss1 >= sv1;

    uint64_t us2 = ((uint64_t)m2.y << 32) | (uint64_t)m2.x;
    uint64_t uv2 = ((uint64_t)m2.y << 32) | (uint64_t)(a & 0xffu);
    bool c64_eq = us2 == uv2;

    // 16-bit unsigned, signed, and float compares (low and high halves, plus negated scalar half)
    uint16_t su_lo = (uint16_t)(m3.x & 0xffffu);
    uint16_t su_hi = (uint16_t)(m3.x >> 16);
    int16_t  si_lo = (int16_t)(uint16_t)(m3.y & 0xffffu);
    int16_t  si_hi = (int16_t)(uint16_t)(m3.y >> 16);
    half sf_lo = safe_h16(m3.x ^ k2);
    half sf_hi = safe_h16((m3.x >> 16) ^ k3);

    uint16_t vu_lo = (uint16_t)(a & 0xffffu);
    uint16_t vu_hi = (uint16_t)(a >> 16);
    int16_t  vi_lo = (int16_t)(uint16_t)(b & 0xffffu);
    int16_t  vi_hi = (int16_t)(uint16_t)(b >> 16);
    half vf_lo = safe_h16(a);
    half vf_hi = safe_h16(a >> 16);

    bool c16_u_lo = su_lo < vu_lo;
    bool c16_u_hi = su_hi >= vu_hi;
    bool c16_i_lo = si_lo <= vi_lo;
    bool c16_i_hi = si_hi > vi_hi;
    bool c16_f_lo = sf_lo < vf_lo;
    bool c16_f_hi = (-sf_hi) >= vf_hi;

    // Ballot the 64-bit and 16-bit compare results too (exercises overlapping ballot/compare chains)
    uint2 r64, r16;
#ifdef XL_HOST
    r64 = uint2(0u, 0u);
    r16 = uint2(0u, 0u);
    for (uint j2 = 0u; j2 < 64u; j2++) {
        uint aj = A[base + j2], bj = B[base + j2];
        uint bit = 1u << (j2 & 31u);
        bool b64 = (us0 < (((uint64_t)bj << 32) | (uint64_t)aj)) != (ss1 >= (int64_t)(((uint64_t)(aj ^ k0) << 32) | (uint64_t)(bj + k1)));
        bool b16 = ((su_lo < (uint16_t)(aj & 0xffffu)) != (sf_lo < safe_h16(aj))) != ((-sf_hi) >= safe_h16(aj >> 16));
        if (b64) { if (j2 < 32u) r64.x |= bit; else r64.y |= bit; }
        if (b16) { if (j2 < 32u) r16.x |= bit; else r16.y |= bit; }
    }
#else
    r64 = WaveActiveBallot(c64_lt != c64_ge).xy;
    r16 = WaveActiveBallot((c16_u_lo != c16_f_lo) != c16_f_hi).xy;
#endif
    uint flags = (c64_lt ? 1u : 0u) | (c64_ge ? 2u : 0u) | (c64_eq ? 4u : 0u) |
                 (c16_u_lo ? 8u : 0u) | (c16_u_hi ? 16u : 0u) | (c16_i_lo ? 32u : 0u) |
                 (c16_i_hi ? 64u : 0u) | (c16_f_lo ? 128u : 0u) | (c16_f_hi ? 256u : 0u);
    O[i] = (r64.x ^ (r64.y * 3u)) ^ (flags * 0x01010101u) ^ a;
    P[i] = (r16.x ^ (r16.y * 5u)) ^ ((flags << 12) ^ b);
}
