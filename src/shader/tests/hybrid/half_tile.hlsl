#define RS "DescriptorTable(SRV(t0,numDescriptors=2),UAV(u0,numDescriptors=2))"
StructuredBuffer<uint> values : register(t0);
RWStructuredBuffer<uint> observed : register(u0);
groupshared uint16_t tile[100];

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint lane : SV_GroupIndex, uint3 local : SV_GroupThreadID) {
    uint index = 10 * local.y + local.x;
#ifdef XL_HOST
    uint lo = values[index + 1] & 65535u;
    uint hi = values[index + 22] & 65535u;
#else
    [loop] for (uint i = lane; i < 100; i += 64)
        tile[i] = (uint16_t)values[i];
    GroupMemoryBarrierWithGroupSync();
    uint lo = tile[index + 1];
    uint hi = tile[index + 22];
#endif
    observed[lane] = lo | (hi << 16);
}
