// own test program: f16 instructions with SDWA operand and result selects, as the ACO cook writes them when it
// builds vectors of halves in one register: an inline constant into one word of a register, the other word kept
// (v_add_f16 v1, 1.0, 0 dst_sel:WORD_1 dst_unused:UNUSED_PRESERVE; the title's vertex and pixel programs do this for
// a half3 default of (1, 1, 1)), the high words of two registers added into a high word, a max into a low word with
// the high word zeroed (dst_unused PAD), a product into a high word. The bench's root constant is 0x1000: c takes the
// constant path, e the computed one. Only the offline (ACO) form has these instructions.
// console -enable-16bit-types
// target cs_6_2
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2)), RootConstants(num32BitConstants=1, b0)"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
cbuffer K : register(b0) { uint k; };
uint pk(half2 v) { return (uint)asuint16(v.x) | ((uint)asuint16(v.y) << 16); }
half3 h3(uint a, uint b) { return half3(asfloat16((uint16_t)a), asfloat16((uint16_t)(a >> 16)), asfloat16((uint16_t)b)); }
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    half3 c, e;
    [branch] if (k & 1) c = h3(A[i] & 0x5bff5bff, B[i] & 0x5bff);
    else c = half3(1, 1, 1);
    [branch] if (k & 0x1000) e = h3(B[i] & 0x5bff5bff, A[i] & 0x5bff);
    else e = half3(-2, 0.5, 2);
    half s = (half)((float)(A[i] & 15) * 0.25);
    half3 d = c * s;
    half y2 = c.y + e.y;
    half x2 = e.x * c.y - s;
    O[i] = pk(d.xy) ^ (pk(half2(x2, y2)) * 3);
    P[i] = pk(half2(d.z, c.z)) ^ pk(half2(e.z, max(e.y, c.x)));
}
