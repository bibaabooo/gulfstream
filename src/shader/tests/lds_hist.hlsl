// dispatch 32 1 1
// own test program 5: group-shared memory in a group of two native waves (128 threads): the console program
// keeps its barriers, and each wave is its own host thread in the wave model.
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);
groupshared uint g_hist[16];
[RootSignature(RS)]
[numthreads(128,1,1)]
void main(uint3 id : SV_DispatchThreadID, uint3 tid : SV_GroupThreadID)
{
    uint i = id.x;
    uint a = A[i];
    if (tid.x < 16) g_hist[tid.x] = 0;
    GroupMemoryBarrierWithGroupSync();
    InterlockedAdd(g_hist[a & 15], 1);
    GroupMemoryBarrierWithGroupSync();
    uint h = g_hist[tid.x & 15];
    O[i] = h * 31 + (a & 15);
    if (tid.x == 5) g_hist[0] = h + 1000;
    GroupMemoryBarrierWithGroupSync();
    F[i] = g_hist[0] + i;
}
