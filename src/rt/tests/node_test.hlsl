// node_test.hlsl: xl_bvh_test on the host GPU for a list of cases, for the bit comparison with the C++ mirror
// (bvh_gputest.exe). Case i (192 bytes at i * 192): the node (128 bytes), descriptor (4 dwords), node pointer
// (2 dwords), extent, origin, direction, inverse direction. Node addresses carry a high dword (g_hi) that the loader
// checks, so the descriptor-base and 64-bit pointer arithmetic is exercised.
// Mode "bench" (g_reps > 0): every thread runs g_reps tests over the case list and stores a checksum.
#define RS "DescriptorTable(SRV(t0), UAV(u0)), RootConstants(num32BitConstants=4, b0)"
ByteAddressBuffer Cases : register(t0);
RWByteAddressBuffer Out : register(u0);
cbuffer C : register(b0) { uint g_count; uint g_hi; uint g_reps; uint g_pad; };

uint4 XL_BVH_LOAD4(uint2 a) { return Cases.Load4(a.x) ^ (a.y != g_hi ? 0xFFFFFFFFu : 0u); }
#include "xl_bvh.hlsli"

uint4 run_case(uint i, uint4 prev) {
    uint b = i * 192u;
    uint4 desc = Cases.Load4(b + 128);
    uint2 ptr = Cases.Load2(b + 144);
    float extent = asfloat(Cases.Load(b + 152));
    float3 o = asfloat(Cases.Load3(b + 156));
    float3 d = asfloat(Cases.Load3(b + 168));
    float3 inv = asfloat(Cases.Load3(b + 180));
    return xl_bvh_test(desc, ptr, extent, o, d, inv, prev);
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint id : SV_DispatchThreadID) {
    if (g_reps == 0u) {
        if (id >= g_count) return;
        uint4 prev = uint4(0xA5A5A5A5u, id, ~id, 0x5A5A5A5Au);
        Out.Store4(id * 16u, run_case(id, prev));
        return;
    }
    uint4 acc = uint4(id, 0, 0, 0);
    uint i = (id * 2654435761u) % g_count;
    for (uint k = 0; k < g_reps; ++k) {
        acc ^= run_case(i, acc);
        i = (i + 1u + (acc.x & 7u)) % g_count;
    }
    Out.Store(id * 4u, acc.x ^ acc.y ^ acc.z ^ acc.w);
}
