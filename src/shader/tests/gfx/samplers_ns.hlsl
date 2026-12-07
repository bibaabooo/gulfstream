// own graphics test (as samplers.hlsl, with the cook's nostatic=1: the stage metadata names no static sampler, as in
// the title's recorded pipelines, so the offline translation takes every sampler by the words the code builds):
// cook nostatic=1
// own graphics test: several static samplers in one program (the code builds each one's hardware words from
// constants; which static sampler they are is not in the program: the translation declares one sampler per set of
// words, space 98, and the host signature gets them from the words)
// gfx --srv 2d,r32 --targets f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(SRV(t0, numDescriptors=2)), StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_MIRROR, addressV=TEXTURE_ADDRESS_MIRROR), StaticSampler(s1, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, mipLODBias=0.5, maxLOD=3.0), StaticSampler(s2, filter=FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT, comparisonFunc=COMPARISON_GREATER, addressU=TEXTURE_ADDRESS_BORDER, addressV=TEXTURE_ADDRESS_BORDER, borderColor=STATIC_BORDER_COLOR_OPAQUE_WHITE), StaticSampler(s3, filter=FILTER_ANISOTROPIC, maxAnisotropy=8, addressU=TEXTURE_ADDRESS_WRAP, addressV=TEXTURE_ADDRESS_MIRROR_ONCE)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
Texture2D<float4> tex : register(t0);
Texture2D<float> depth : register(t1);
SamplerState s_point : register(s0);
SamplerState s_lin : register(s1);
SamplerComparisonState s_cmp : register(s2);
SamplerState s_aniso : register(s3);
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
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VSOut i)
{
    PSOut o;
    float2 uv = i.uv * 1.7 - 0.3;
    o.a = tex.SampleLevel(s_point, uv, 1.0) + tex.SampleLevel(s_lin, uv * 0.6, 2.5) * 0.5;
    o.b = tex.SampleLevel(s_aniso, uv, 0.0) * 0.25 + depth.SampleCmpLevelZero(s_cmp, uv, i.color.x);
    return o;
}
