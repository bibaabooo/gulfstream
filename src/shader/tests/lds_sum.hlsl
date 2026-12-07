// dispatch 128 1 1
// own test program 4: group-shared memory in a group that fits one native wave. The console compiler drops the
// barriers (all 32 threads are lanes of one wave); the translation has to put the order back.
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);
groupshared uint g_sum;
groupshared uint g_max;
[RootSignature(RS)]
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID, uint3 tid : SV_GroupThreadID)
{
    uint i = id.x;
    uint a = A[i];
    if (tid.x == 0) { g_sum = 7; g_max = 0; }
    GroupMemoryBarrierWithGroupSync();
    InterlockedAdd(g_sum, a & 0xffff);
    InterlockedMax(g_max, a);
    GroupMemoryBarrierWithGroupSync();
    uint s = g_sum, m = g_max;
    O[i] = s + i;
    F[i] = m ^ (a << 1);
}
