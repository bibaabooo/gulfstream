// own test program: fused half multiply-adds (v_fmac_f16, v_pk_fma_f16; the ACO cook: v_pk_fmac_f16) on values that hit
// the cases where a 32-bit fma rounded once more to half is wrong: odd lanes compute 1.5 * (0.667 * 2^k) + (+-2^(k-24)),
// whose product lies exactly halfway between two halves and whose tiny addend decides the rounding. The reference
// (XL_HOST) computes the exact value in double and rounds it to float by "round to odd" before the half conversion; the
// translation does the same in 32 bits with TwoSum (xl_fma16). Even lanes: random finite halves below 2.
// console -enable-16bit-types
// target cs_6_2
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
half h(uint x) { return asfloat16((uint16_t)(x & 0xbbffu)); }  // finite, |x| < 2
#ifdef XL_HOST
half fma16(half a, half b, half c) {
    double d = (double)(float)a * (double)(float)b + (double)(float)c;  // exact for these magnitudes
    float f = (float)d;
    uint u = asuint(f);
    double r = d - (double)f;
    if (r != 0.0 && (u & 1u) == 0u) u = (r > 0.0) == (f > 0.0) ? u + 1u : u - 1u;
    return (half)asfloat(u);
}
half2 fma16(half2 a, half2 b, half2 c) { return half2(fma16(a.x, b.x, c.x), fma16(a.y, b.y, c.y)); }
#define FMA fma16
#else
#define FMA mad
#endif
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x, x = A[i], y = B[i];
    half a = (i & 1u) ? (half)1.5 : h(x);
    half b = (i & 1u) ? asfloat16((uint16_t)(0x3956u + ((i >> 1) & 3u) * 0x400u)) : h(x >> 16);
    half c = (i & 1u) ? asfloat16((uint16_t)(((y & 1u) << 15) | (1u << ((i >> 1) & 3u)))) : h(y);
    half r = FMA(a, b, c);
    half2 p = FMA(half2(a, c), half2(b, a), half2(c, b));
    half s = h(y >> 16);
    s = FMA(r, s, s);
    O[i] = (uint)asuint16(r) | ((uint)asuint16(s) << 16);
    P[i] = (uint)asuint16(p.x) | ((uint)asuint16(p.y) << 16);
}
