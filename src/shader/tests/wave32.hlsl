// dispatch 128 1 1
// console -D__XBOX_ENABLE_WAVE32=1
// own test program 8: a program compiled for 32-lane waves (lane masks are single registers), with a branch,
// wave intrinsics and group-shared memory. The host gets the wave results spelled out (XL_HOST).
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);
groupshared uint g_or;
[RootSignature(RS)]
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID, uint3 tid : SV_GroupThreadID)
{
    uint i = id.x;
    uint a = A[i];
    bool pick = (a & 1) != 0;
    uint pc, ts;
#ifdef XL_HOST
    uint base = i & ~31u;
    pc = 0; ts = 0;
    for (uint j = 0; j < 32; j++) {
        uint aj = A[base + j];
        ts += aj & 0xff;
        if (j < tid.x && (aj & 1) != 0) pc++;
    }
#else
    pc = WavePrefixCountBits(pick);
    ts = WaveActiveSum(a & 0xff);
#endif
    uint r;
    if (pick) r = a * 3 + pc; else r = a ^ 0x5555;
    if (tid.x == 0) g_or = 0;
    GroupMemoryBarrierWithGroupSync();
    InterlockedOr(g_or, 1u << (a & 31));
    GroupMemoryBarrierWithGroupSync();
    O[i] = r + (ts << 16);
    F[i] = g_or ^ pc;
}
