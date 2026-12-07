// own test program: 16- and 64-bit compares (v_cmp_*_i16/u16/f16, v_cmp_*_u64/i64), integer helpers (24-bit
// high products, floor to int, ldexp, 16-bit mads, the scalar carry); outputs one bit per compare
// console -enable-16bit-types
// target cs_6_2
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    uint a = A[i] * 2654435761u, b = B[i] * 40503u + (i & 7);
    int16_t sa = (int16_t)a, sb = (int16_t)(b >> 3);
    uint16_t ua = (uint16_t)(a >> 16), ub = (uint16_t)b;
    half ha = (half)((float)(a & 0xffff) / 512.0 - 64.0), hb = (half)((float)(b & 0xfff) / 64.0 - 32.0);
    uint64_t la = ((uint64_t)a << 17) ^ b, lb = ((uint64_t)b << 15) ^ a;
    int64_t ia = (int64_t)la - (int64_t)(1ull << 40), ib = (int64_t)lb - (int64_t)(1ull << 38);
    if ((i & 15) == 3) lb = la, ib = ia;
    uint r = 0;
    r |= (sa < sb ? 1u : 0u) << 0;
    r |= (sa >= sb ? 1u : 0u) << 1;
    r |= (ua > ub ? 1u : 0u) << 2;
    r |= (ua == (uint16_t)(ub ^ 1) ? 1u : 0u) << 3;
    r |= (ha < hb ? 1u : 0u) << 4;
    r |= (ha >= hb ? 1u : 0u) << 5;
    r |= (ha != hb ? 1u : 0u) << 6;
    r |= (la < lb ? 1u : 0u) << 7;
    r |= (la >= lb ? 1u : 0u) << 8;
    r |= (la == lb ? 1u : 0u) << 9;
    r |= (la != lb ? 1u : 0u) << 10;
    r |= (ia < ib ? 1u : 0u) << 11;
    r |= (ia > ib ? 1u : 0u) << 12;
    r |= (ia <= ib ? 1u : 0u) << 13;
    r |= (la > 0x123456789ull ? 1u : 0u) << 14;
    r |= (ia < -5 ? 1u : 0u) << 15;
    O[i] = r;
    float fa = asfloat((a & 0x807fffffu) | 0x41000000u);
    int fl = (int)floor(fa), ex = (int)(b % 61) - 30;
    P[i] = (uint)fl ^ asuint(ldexp(fa, (float)ex)) ^ ((a & 0xffffff) * (uint64_t)(b & 0xffffff) >> 32);
}
