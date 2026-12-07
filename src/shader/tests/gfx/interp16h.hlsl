// own graphics test: 16-bit interpolation of the HIGH half of packed f16 parameters (operand bit 8 of
// v_interp_p1ll_f16 / v_interp_p2_f16). The vertex shader packs two exact halves into each 32-bit parameter word
// itself (low half a, high half b); the pixel shader declares the same parameters as halves, so the
// SDK's compiler interpolates their low halves with FP16_INTERP_MODE; the cook (pshigh=1) then sets the high bit of
// every 16-bit interpolation, so that the cooked program interpolates the high halves. The host reference reads the
// three vertices' words with GetAttributeAtVertex, takes bits 16..31, and interpolates them by the instruction set's
// formula P0 + I (P1 - P0) + J (P2 - P0) with its own SV_Barycentrics, rounded to half toward zero as the SDK's
// compiler sets the mode (host f32tof16). The low halves differ from the high ones everywhere, so reading the
// wrong half shows.
// offline only (the containers' 16-bit interpolation is not translated: the pair path refuses it)
// console -enable-16bit-types
// gfx --targets f,f
// cook pshigh=1 vsswap=0:2,1:3
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
#ifdef XL_HOST
struct VSOut { float4 pos : SV_Position; nointerpolation uint4 p : P0; nointerpolation uint4 l : L0; };
#else
// the SDK's driver wants the same types on both sides, so the console vertex shader exports halves of no use in P0
// and L0 and the packed words in K0 and K1; the cook (vsswap=0:2,1:3) exchanges the parameter numbers of those
// exports, so that the pixel shader's P0 and L0 receive the packed words
struct VSOut { float4 pos : SV_Position; half4 p : P0; noperspective half4 l : L0; nointerpolation uint4 k0 : K0; nointerpolation uint4 k1 : K1; };
#endif
float q(float v) { return round(v * 64.0) / 64.0; }  // exact in half
uint pack(float lo, float hi) { return f32tof16(q(lo)) | f32tof16(q(hi)) << 16; }
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    float w = 1.0 + 1.5 * i.color.y;  // w differs between the vertices: the two barycentrics differ
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0) * w;
    uint4 p = uint4(pack(i.color.x * 9.0 - 2.0, i.uv.x * 17.0 - 3.0), pack(i.color.z * 5.0, i.uv.y * 11.0 + 1.0),
                    pack(i.uv.y * 4.0 - i.color.x, i.color.w * 13.0), pack(i.uv.x * i.uv.y, 2.0 - i.color.z * 6.0));
    uint4 l = uint4(pack(i.color.w * 7.0, i.uv.y * 30.0 - 7.0), pack(i.color.y, i.uv.x * 3.0),
                    pack(i.color.x * 21.0, i.uv.y - i.uv.x), pack(i.color.y * 10.0 - 5.0, i.color.z * 2.0));
#ifdef XL_HOST
    o.p = p, o.l = l;
#else
    o.p = (half4)i.color, o.l = (half4)i.color.wzyx, o.k0 = p, o.k1 = l;
#endif
    return o;
}
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
#ifdef XL_HOST
struct PSIn {
    float4 pos : SV_Position;
    nointerpolation uint4 p : P0;
    nointerpolation uint4 l : L0;
    float3 b : SV_Barycentrics0;
    noperspective float3 bl : SV_Barycentrics1;
};
float hi(uint w) { return f16tof32(w >> 16); }
float at(uint4 v[3], uint c, float3 b) {
    float p0 = hi(v[0][c]), p1 = hi(v[1][c]), p2 = hi(v[2][c]);
    return f16tof32(f32tof16(mad(b.z, p2 - p0, mad(b.y, p1 - p0, p0))));
}
[RootSignature(RS)]
PSOut ps_main(PSIn i)
{
    uint4 p[3] = {GetAttributeAtVertex(i.p, 0), GetAttributeAtVertex(i.p, 1), GetAttributeAtVertex(i.p, 2)};
    uint4 l[3] = {GetAttributeAtVertex(i.l, 0), GetAttributeAtVertex(i.l, 1), GetAttributeAtVertex(i.l, 2)};
    PSOut o;
    o.a = float4(at(p, 0, i.b), at(p, 1, i.b), at(p, 2, i.b), at(p, 3, i.b));
    o.b = float4(at(l, 0, i.bl), at(l, 1, i.bl), at(l, 2, i.bl), at(l, 3, i.bl));
    return o;
}
#else
// K0 and K1 are read so that the driver keeps their exports (after the swap they carry P0's and L0's halves, never
// the value compared with)
struct PSIn { float4 pos : SV_Position; half4 p : P0; noperspective half4 l : L0; nointerpolation uint4 k0 : K0; nointerpolation uint4 k1 : K1; };
[RootSignature(RS)]
PSOut ps_main(PSIn i)
{
    PSOut o;
    o.a = (float4)i.p, o.b = (float4)i.l;
    if (i.k0.x == 0xdeadbeefu || i.k1.y == 0xdeadbeefu) o.a = 0;
    return o;
}
#endif
