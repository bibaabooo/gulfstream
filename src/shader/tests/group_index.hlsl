// dispatch 16 1 1
// The offline Scarlett compiler requests TG_SIZE for this flattened index.
// Four native waves per group exercise wave bases 0, 64, 128 and 192.
#ifndef GX
#define GX 16
#define GY 16
#define GZ 1
#endif
#define RS "DescriptorTable(UAV(u0))"
RWStructuredBuffer<uint> result : register(u0);
[RootSignature(RS)]
[numthreads(GX,GY,GZ)]
void main(uint index : SV_GroupIndex, uint3 group : SV_GroupID)
{
    result[group.x * (GX * GY * GZ) + index] = index;
}
