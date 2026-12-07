// dispatch 64 1 1
// gpu --tex-t1 42
#define RS "DescriptorTable(SRV(t1), UAV(u0))"
Texture2D<uint4> Input : register(t1);
RWStructuredBuffer<uint> Output : register(u0);

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint bits = Input.Load(int3(id.x & 63, id.x >> 6, 0)).x;
    // The consumer is float arithmetic. The view still returns integer bits.
    Output[id.x] = asuint(asfloat(bits) + 0.125f);
}
