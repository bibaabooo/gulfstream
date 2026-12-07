// own graphics test: image sampling with 16-bit addresses (a16: two half coordinates in one register, the level as a
// half too): implicit LOD, level, bias and level 0 of a 2D texture and a 2D array with half coordinates
// console -enable-16bit-types
// gfx --srv 2d,2darray --samplers lin,point --targets f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(Sampler(s0, numDescriptors=2))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
Texture2D<float4> T : register(t0);
Texture2DArray<float4> A : register(t1);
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
    o.uv = i.uv * 3.0 - 1.0;
    return o;
}
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VOut i)
{
    half2 uv = (half2)i.uv;
    half2 uv2 = (half2)(i.uv.yx * 0.7);
    PSOut o;
    o.a = T.Sample(S, uv) + T.SampleLevel(P, uv2, (half)(i.color.z * 4.0)) * 0.5;
    o.b = A.Sample(P, half3(uv2, 2)) + A.SampleBias(S, half3(uv, 1), (half)(i.color.w * 3.0 - 1.0)) * 0.25 + T.SampleLevel(S, uv * (half)1.5, 0) * 0.125;
    return o;
}
