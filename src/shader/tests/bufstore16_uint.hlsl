// The same packed stores with unsigned integer channels.
// target cs_6_2
// console -enable-16bit-types
// gpu --typed-uav 0 57 --typed-uav 1 12
// patch-native a8:E21C2000:E2102000
// patch-offline ac:E21C2000:E2102000

#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
RWBuffer<uint16_t> O : register(u0);
RWBuffer<uint16_t4> F : register(u1);
[RootSignature(RS)]
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint a = A[id.x];
    uint16_t x = min((uint16_t)a, (uint16_t)513);
    O[id.x] = x;
    F[id.x] = uint16_t4(x, x ^ (uint16_t)0x102, x, x + (uint16_t)7);
}
