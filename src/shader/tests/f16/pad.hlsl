// own test program: plain.hlsl with every result zero-extended into a dword of its own (thread i: ten dwords at byte
// 40 i + 8 fn + 4 half; xshader_f16test --split checks that the high words are zero). The console compilers write such
// a half with SDWA dst_sel:WORD_0 and a zero high word (UNUSED_PAD), from the low or the high word of the operand (the
// ACO cook; the container compiler writes the whole dword, dst_sel:DWORD, whose high word the ISA does not define).
// console -enable-16bit-types
// target cs_6_2
// f16test --split
// container refused with SDWA: a result select other than one word
#define RS "UAV(u0)"
RWByteAddressBuffer O : register(u0);
uint zx(half v) { return (uint)asuint16(v); }
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x, w = i | ((i ^ 0xffffu) << 16);
    half lo = asfloat16((uint16_t)w), hi = asfloat16((uint16_t)(w >> 16));
    O.Store2(i * 40u + 0u, uint2(zx(rcp(lo)), zx(rcp(hi))));
    O.Store2(i * 40u + 8u, uint2(zx(sqrt(lo)), zx(sqrt(hi))));
    O.Store2(i * 40u + 16u, uint2(zx(rsqrt(lo)), zx(rsqrt(hi))));
    O.Store2(i * 40u + 24u, uint2(zx(log2(lo)), zx(log2(hi))));
    O.Store2(i * 40u + 32u, uint2(zx(exp2(lo)), zx(exp2(hi))));
}
