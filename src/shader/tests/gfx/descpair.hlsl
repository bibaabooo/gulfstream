// own graphics test: buffer descriptors copied into s[104:107], whose upper half is VCC (the title's vertex and pixel
// programs: `s_mov_b64 vcc, s[42:43]` + `s_mov_b64 s[104:105], s[40:41]`, then `s_buffer_load_dword s26, s[104:107], ..`,
// a word copied out with `s_mov_b32 s60, s104` and word 3 edited from VCC, `s_and_b32 s63, vcc_hi, lit(0xcfffffff)`;
// 378 pipelines were refused for "a lane mask" there), and a pair of a descriptor word and a number moved together
// (`s_mov_b64 s[104:105], s[28:29]`, then the number read as s105). Offline only: the cook's patch= builds these forms:
//   0x30   the load of D's descriptor becomes `s_mov_b64 vcc, s[18:19]`, `s_mov_b64 s[104:105], s[16:17]` (E's descriptor,
//          loaded just before into s[16:19]; D and E are views of the same constants in the bench), and D's two loads
//          read through s[104:107] (0x6c, 0x74);
//   0xfc   s21 = n, s20 = word 2 out of VCC, `s_mov_b64 s[22:23], s[20:21]` (a descriptor word and a number), and
//          mrt0.w = float(s23) (the number moved with the pair);
//   0x114  s[12:15] built from s[104:105], vcc_lo and `s_and_b32 s15, vcc_hi, lit(0xcfffffff)`;
//   0x12c  `s_buffer_load_dword s24, s[12:15], 0x34` and mrt2.w = s24 (bits of d3.y).
// The host reference says what the patched program computes (XL_HOST).
// offline only
// cook patch=ps:0x30:F4080205:BEEA0412,ps:0x34:FA000000:BEE80410,ps:0x6c:F42C0004:F42C0034,ps:0x74:F4240204:F4240234,ps:0xfc:BF800000:BE950314,ps:0x100:BF800000:BE94036A,ps:0x104:BF800000:BE960414,ps:0x108:BF800000:7E0E0C17,ps:0x114:BF800000:BE8C0468,ps:0x118:BF800000:BE8E036A,ps:0x11c:BF800000:870FFF6B,ps:0x120:BF800000:CFFFFFFF,ps:0x12c:BF800000:F4200606,ps:0x130:BF800000:FA000034,ps:0x134:BF800000:7E220218
// gfx --targets f,f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(CBV(b1, numDescriptors=2))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
cbuffer D : register(b1) { float4 d0; float4 d1; uint4 d2; float4 d3; };
cbuffer E : register(b2) { float4 e0; float4 e1; uint4 e2; float4 e3; };
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0);
    o.color = i.color * tint;
    o.uv = i.uv;
    return o;
}
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; };
[RootSignature(RS)]
PSOut ps_main(VSOut i)
{
    PSOut o;
    uint n = d2.x * 3u + (d2.y >> 2);
    o.a = i.color * d0 + e1 * i.uv.x + (float)n;
    o.b = float4(i.uv, 0, 1) * e0 + d1;
    o.c = i.color.yzwx * e3;
#ifdef XL_HOST
    o.a.w = (float)n;
    o.c.w = d3.y;
#endif
    return o;
}
