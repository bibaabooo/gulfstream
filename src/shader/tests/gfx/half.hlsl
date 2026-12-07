// own graphics test: 16-bit sampling results (d16: two halves a register). The translation samples at 32 bits and
// rounds to half to nearest even; the host reference samples into halves itself (Texture2D<half4>).
// console -enable-16bit-types
// gfx --srv 2d --samplers lin,point --targets f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(SRV(t0)), DescriptorTable(Sampler(s0, numDescriptors=2))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
Texture2D<half4> tex : register(t0);
SamplerState s_lin : register(s0);
SamplerState s_point : register(s1);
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
half4 h(half4 v) { return v; }
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VSOut i)
{
    PSOut o;
    half4 a = h(tex.SampleLevel(s_lin, i.uv * 1.3, 1.5));
    half4 b = h(tex.SampleLevel(s_point, i.uv, 0.0));
    o.a = (float4)a;
    o.b = (float4)b;
    return o;
}
