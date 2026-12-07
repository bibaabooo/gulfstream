// Store the low half to R16_FLOAT and both packed words to R16G16B16A16_FLOAT.
// The offline cook widens the float halves before the stores. Replace those widenings with explicit packs.
// target cs_6_2
// console -enable-16bit-types
// gpu --typed-uav 0 54 --typed-uav 1 10
// patch-native 9c:E21C2000:E2102000
// patch-offline b0:E01C2000:E2102000,b4:80040800:80040200,b8:7E0C0304:7E0C0302,c4:7E0A1703:D7110004,c8:7E0E1702:00020706,cc:E01C2000:D7110005,d0:80020400:00020506,d4:BF810000:E21C2000,d8:BF9F0000:80020400,dc:BF9F0000:BF810000

#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
RWBuffer<half> O : register(u0);
RWBuffer<half4> F : register(u1);
[RootSignature(RS)]
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint a = A[id.x];
    half x = (half)((float)(a & 255) * (1.0 / 256.0));
    O[id.x] = x;
    F[id.x] = half4(x, x * (half)0.5, x, (half)1 - x);
}
