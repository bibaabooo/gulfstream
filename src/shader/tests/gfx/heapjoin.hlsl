// own graphics test (translator 55): a sampler of the sampler heap loaded on two paths into the same registers with
// two loads whose kinds each load's first use decides (the records name no load: unname=1, as in the title's recorded
// pipelines), the paths joining before a third sample with the register's sampler. The heap index differs by path
// (root constants 0 and 1: linear and point), so the join is exact only if the host index variable of the register
// follows the path that ran. The title's pixel programs reload a sampler into s[60:63] before waterfall loops: 862
// of 1,242 graphics pipelines of the cold journal were refused as "immediate sampler word is not a constant (it holds
// different things on different paths)" because the two decided loads met as two descriptors.
// cook unname=1
// gfx --srv 2d,2d --samplers lin,point --targets f,f --consts 0,1
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | SAMPLER_HEAP_DIRECTLY_INDEXED), CBV(b0), RootConstants(num32BitConstants=2, b1), DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(Sampler(s0, numDescriptors=2))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
cbuffer K : register(b1) { uint k0, k1; };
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
    PSOut o;
    Texture2D<float4> A = ResourceDescriptorHeap[0];
    Texture2D<float4> B = ResourceDescriptorHeap[1];
    uint j;
    [branch] if (tint.x > 0.5) {
        j = k1;
        SamplerState S = SamplerDescriptorHeap[j];
        o.a = A.SampleLevel(S, i.uv, 0.5);
    } else {
        j = k0;
        SamplerState S = SamplerDescriptorHeap[j];
        o.a = B.SampleLevel(S, i.uv * 0.75, 1.0);
    }
    SamplerState S3 = SamplerDescriptorHeap[j];
    o.b = A.SampleLevel(S3, i.uv * 1.25, 0.25) * tint + B.SampleLevel(S3, i.uv * 0.5, 0.0);
    return o;
}
