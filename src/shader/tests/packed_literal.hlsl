// console -enable-16bit-types
// target cs_6_2
#define RS "DescriptorTable(SRV(t0), UAV(u0))"
StructuredBuffer<uint> input : register(t0);
RWStructuredBuffer<uint> output : register(u0);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint word = input[id.x];
    half2 x = half2(asfloat16((uint16_t)(word & 0x3bff)),
                    asfloat16((uint16_t)((word >> 16) & 0x3bff)));
    half2 c = x.yx;
#ifdef XL_HOST
    // The multipliers are small dyadic rationals. FP64 represents the exact sums.
    half2 r = half2((half)((double)x.x * 0.3125 + (double)c.x),
                    (half)((double)x.y * -0.8125 + (double)c.y));
#else
    half2 r = mad(half2(0.3125h, -0.8125h), x, c);
#endif
    output[id.x] = (uint)asuint16(r.x) | ((uint)asuint16(r.y) << 16);
}
