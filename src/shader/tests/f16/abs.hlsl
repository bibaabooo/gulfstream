// own test program: plain.hlsl with a source modifier on the operand (layout and run: see plain.hlsl);
// the operand taken from the high word of a packed register (SDWA src0_sel:WORD_1), abs variant.
// console -enable-16bit-types
// target cs_6_2
// f16test --pre abs
#define RS "UAV(u0)"
RWByteAddressBuffer O : register(u0);
uint pk(half2 v) { return (uint)asuint16(v.x) | ((uint)asuint16(v.y) << 16); }
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x, w = i | ((i ^ 0xffffu) << 16);
    half2 x = half2(asfloat16((uint16_t)w), asfloat16((uint16_t)(w >> 16)));
    half2 a = abs(x);
    O.Store(i * 20u + 0u, pk((rcp(a))));
    O.Store(i * 20u + 4u, pk((sqrt(a))));
    O.Store(i * 20u + 8u, pk((rsqrt(a))));
    O.Store(i * 20u + 12u, pk((log2(a))));
    O.Store(i * 20u + 16u, pk((exp2(a))));
}
