// LDS read and written in a loop by a group of ONE console wave (src\shader\README.md 11.9, order): the console
// compiler deletes the group barriers (one wave runs each instruction in all lanes before the next), so the per-lane
// forms must put the order back (order sites, 11.5), inside the loop and across its rounds. The host keeps the barriers.
#ifndef XW
#define XW 64u
#endif
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);
groupshared uint xl_shared[T];

[RootSignature(RS)]
[numthreads(T, 1, 1)]
void main(uint3 tid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint t = tid.x, g = gid.x, i = g * T + t;
    xl_shared[t] = A[i];
    GroupMemoryBarrierWithGroupSync();
    uint n = (A[g * T] & 7u) + 2u;  // the same for the group
    for (uint k = 0; k < n; k++) {
        uint x = xl_shared[(t + k + 1u) % T];
        GroupMemoryBarrierWithGroupSync();
        xl_shared[t] = x * 3u + k + (B[i] & 0xffu);
        GroupMemoryBarrierWithGroupSync();
        if ((B[i] & 0x1000u) != 0u) InterlockedAdd(xl_shared[(t * 7u) % T], 1u);
        GroupMemoryBarrierWithGroupSync();
    }
    O[i] = xl_shared[t];
    F[i] = xl_shared[T - 1u - t];
}
