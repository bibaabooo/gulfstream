// own test program: the five f16 transcendentals of every half (thread i: half bits i in the low half, i ^ 0xffff in the
// high half; outputs at byte 20 i + 4 fn, fn 0 rcp, 1 sqrt, 2 rsq, 3 log2, 4 exp2). Not a host comparison: bench.cmd runs
// the translations through xshader_f16test (all 65,536 inputs against a correctly rounded reference; README.md 6).
// console -enable-16bit-types
// target cs_6_2
#define RS "UAV(u0)"
RWByteAddressBuffer O : register(u0);
uint pk(half2 v) { return (uint)asuint16(v.x) | ((uint)asuint16(v.y) << 16); }
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    half2 x = half2(asfloat16((uint16_t)i), asfloat16((uint16_t)(i ^ 0xffffu)));
    O.Store(i * 20u + 0u, pk(rcp(x)));
    O.Store(i * 20u + 4u, pk(sqrt(x)));
    O.Store(i * 20u + 8u, pk(rsqrt(x)));
    O.Store(i * 20u + 12u, pk(log2(x)));
    O.Store(i * 20u + 16u, pk(exp2(x)));
}
