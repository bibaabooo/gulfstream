// own graphics test: CalculateLevelOfDetail / CalculateLevelOfDetailUnclamped (image_get_lod: clamped LOD in channel
// 0, unclamped in channel 1) of a 2D texture with two samplers (arrays are refused: the SDK's compiler fills the
// unused slice with a rounded entry register, which the translator does not model), at coordinates whose derivatives vary
// across the target (so that the levels go below 0, between levels and beyond the last one)
// gfx --srv 2d --samplers lin,point --targets f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(SRV(t0, numDescriptors=1)), DescriptorTable(Sampler(s0, numDescriptors=2))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
Texture2D<float4> T : register(t0);
SamplerState S : register(s0);
SamplerState P : register(s1);
struct VIn { float3 pos : POSITION; float4 color : COLOR; float2 uv : TEXCOORD; };
struct VOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
VOut vs_main(VIn i)
{
    VOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1);
    o.color = i.color;
    o.uv = i.uv;
    return o;
}
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VOut i)
{
    // a coordinate scale that grows across the target: derivatives from tiny to huge
    float2 uv = i.uv * exp2(i.color.x * 12.0 - 4.0) * float2(1.0, 0.25 + i.color.y);
    PSOut o;
    o.a = float4(T.CalculateLevelOfDetail(S, uv), T.CalculateLevelOfDetailUnclamped(S, uv),
                 T.CalculateLevelOfDetail(P, uv * 3.0), T.CalculateLevelOfDetailUnclamped(P, uv.yx));
    o.b = float4(T.CalculateLevelOfDetail(S, uv * 0.5), T.CalculateLevelOfDetailUnclamped(P, uv * 7.0), T.CalculateLevelOfDetail(S, uv.yx * 40.0), 1);
    return o;
}
