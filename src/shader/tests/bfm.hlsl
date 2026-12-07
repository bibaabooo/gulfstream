// own test program: s_bfm with register operands (bit-field masks of uniform counts and offsets) as numbers in the lane
// model (the container: one s_bfm_b32 in a loop; the ACO cook unrolls it: 40)
// target cs_6_2
#define RS "RootConstants(num32BitConstants=4, b0), DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
cbuffer K : register(b0) { uint n, s, n2, s2; };
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID, uint li : SV_GroupIndex)
{
    uint i = id.x;
    // uniform counts and offsets (the root constants are 0x1000 + index): s_bfm_b32 with register operands, also
    // counts and offsets of 0 and 31 and every in between across the loop
    uint acc = 0;
    [loop] for (uint k = 0; k < 40; k++) {
        uint c = (n * 13u + 7u + k * 5u) & 31u, o = (s * 5u + k * 3u) & 31u;
        acc = acc * 3u + ((A[i] ^ k) & (((1u << c) - 1u) << o));
    }
    uint c2 = (n2 * 9u + 20u) & 63u, o2 = (s2 * 3u) & 63u;
    uint64_t m64 = ((1ull << c2) - 1ull) << o2;
    O[i] = acc ^ (uint)(m64 >> 20) ^ (uint)(m64 >> 40);
    uint lane = li & 63;
    uint r = B[i];
    if (lane >= o2 && lane < o2 + c2) r = r * 3 + 1;
    P[i] = r;
}
