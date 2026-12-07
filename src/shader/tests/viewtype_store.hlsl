// dispatch 64 1 1
// gpu --tex2d-format 28 --raw t0,u0
#define RS "DescriptorTable(SRV(t0), UAV(u1), UAV(u0))"
ByteAddressBuffer Input : register(t0);
RWTexture2D<float4> Output : register(u1);
RWByteAddressBuffer Witness : register(u0);

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint index = id.x & 1023;
    // An untyped load has no producer type. The view converts these register bits.
    Output[uint2(id.x & 63, id.x >> 6)] = asfloat(Input.Load4(index * 16));
    Witness.Store(id.x * 4, id.x);
}
