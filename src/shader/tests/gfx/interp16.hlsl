// own graphics test: 16-bit pixel inputs (half interpolants). The console's compiler interpolates them with
// v_interp_p1ll_f16 / v_interp_p2_f16 after setting the f16 rounding mode to "toward zero" (s_setreg MODE 2..3);
// the translation reads the three vertices' halves of a flat copy (GetAttributeAtVertex) and interpolates them with
// SV_Barycentrics. The vertex values are multiples of 1/64 (exact halves however they are rounded).
// offline only (the containers' 16-bit interpolation is not translated: the pair path refuses it)
// console -enable-16bit-types
// gfx --targets f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
#ifdef XL_HOST
// the reference: the vertices' values (exact halves) interpolated as the instruction set defines v_interp_p1ll_f16 /
// v_interp_p2_f16 (P0 + I (P1 - P0) + J (P2 - P0), I and J the weights of vertices 1 and 2), truncated to half by
// the host's own f32tof16 (interp16n.hlsl: the same program with the rounding left at nearest even, as in the
// title's programs, against the host's own (half) conversion)
#define H4 nointerpolation float4
#define T4 float4
#define T2 float2
#define H2 nointerpolation float2
#define HL2 nointerpolation float2
#define IN4(v) h(float4(at(v.x, i.b), at(v.y, i.b), at(v.z, i.b), at(v.w, i.b)))
#define IN2(v, b) h(float2(at(v.x, b), at(v.y, b)))
#define at(v, b) mad(b.z, GetAttributeAtVertex(v, 2) - GetAttributeAtVertex(v, 0), mad(b.y, GetAttributeAtVertex(v, 1) - GetAttributeAtVertex(v, 0), GetAttributeAtVertex(v, 0)))
#ifdef XL_RNE
float4 h(float4 v) { return (float4)(half4)v; }  // the host's own conversion, to nearest even
float2 h(float2 v) { return (float2)(half2)v; }
#else
float4 h(float4 v) { return f16tof32(f32tof16(v)); }  // the host's f32tof16 truncates
float2 h(float2 v) { return f16tof32(f32tof16(v)); }
#endif
#define BARY float3 b : SV_Barycentrics0; noperspective float3 bl : SV_Barycentrics1;
#else
#define H4 half4
#define T4 half4
#define T2 half2
#define H2 half2
#define HL2 noperspective half2
#define IN4(v) (float4)v
#define IN2(v, b) (float2)v
#define BARY
#endif
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut {
    float4 pos : SV_Position;
    H4 color : COLOR0;
    H2 uv : TEXCOORD0;
    HL2 l : L0;
    float f : F0;
};
struct PSIn {
    float4 pos : SV_Position;
    H4 color : COLOR0;
    H2 uv : TEXCOORD0;
    HL2 l : L0;
    float f : F0;
    BARY
};
float4 q(float4 v) { return round(v * 64.0) / 64.0; }
float2 q(float2 v) { return round(v * 64.0) / 64.0; }
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    // w differs between the vertices: perspective and noperspective barycentrics differ
    float w = 1.0 + 1.5 * i.color.y;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0) * w;
    o.color = (T4)q(i.color * tint * 3.0 - 1.0);
    o.uv = (T2)q(i.uv * 17.0 - 3.0);
    o.l = (T2)q(i.uv.yx * 30.0);
    o.f = i.uv.x * 2.0;
    return o;
}
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(PSIn i)
{
    PSOut o;
    o.a = IN4(i.color);
    o.b = float4(IN2(i.uv, i.b), IN2(i.l, i.bl)) + i.f;
    return o;
}
