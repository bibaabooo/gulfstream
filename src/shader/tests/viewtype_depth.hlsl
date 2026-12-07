// dispatch 64 1 1
// gpu --tex-t1 21
#define RS "DescriptorTable(SRV(t1), UAV(u0))"
Texture2D<float4> Depth : register(t1);
RWStructuredBuffer<uint> Output : register(u0);

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    Output[id.x] = asuint(Depth.Load(int3(id.x & 63, id.x >> 6, 0)).x);
}
