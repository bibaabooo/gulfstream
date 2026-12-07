// Wave32 still writes a complete SGPR pair for s_mov_b64. The high dword clears a live scalar.
// dispatch 64 1 1
// console -D__XBOX_ENABLE_WAVE32=1
// patch-native 90:B0021111:BE820480,98:8502FF02:8502FF03,9c:00002222:00000000
// patch-offline 68:F4200486:F4200446,7c:BF0AA007:BF8CC07F,80:B1131111:BE920480,b4:93128312:93128311
#define RS "CBV(b0), DescriptorTable(UAV(u0))"
cbuffer Constants : register(b0) { uint4 values; }
RWStructuredBuffer<uint> output : register(u0);

[RootSignature(RS)]
[numthreads(32, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    uint b = values[group.x & 3];
    uint a = values[(group.x + 1) & 3];
#ifdef XL_HOST
    uint select = 0;
#else
    uint select = group.x < 32 ? 0x1111 : 0x2222;
#endif
    output[id.x] = id.x + a * 3 + b * select;
}
