// own graphics test: two neighbouring samplers of the sampler heap at constant indices, which the title's compiler loads
// with one 8-dword load (s_load_dwordx8 of samplers i and i + 1; the title's pixel programs do this, 280 pipelines were
// refused for "a descriptor from a heap used both as a sampler and as a resource"), each used to sample a texture
// from the resource heap. The SDK's compiler loads the two samplers with two 4-dword loads, so the offline variant's cook
// merges them into the title's form: the first load becomes s_load_dwordx8 s[24:31], the second two s_nop, and the two
// samples with the second sampler take it from s[28:31]; the records lose their code offsets as the title's do
// (unname=1). The pair translates the unmerged code (two 4-dword loads, proven before).
// cook unname=1 patch=ps:0x30:F4080601:F40C0601,ps:0x38:F4080201:BF800000,ps:0x3c:FA000010:BF800000,ps:0x90:00400F04:00E00F04,ps:0xa4:00400808:00E00808
// gfx --srv 2d --samplers lin,point --targets f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | SAMPLER_HEAP_DIRECTLY_INDEXED), CBV(b0), DescriptorTable(SRV(t0)), DescriptorTable(Sampler(s0, numDescriptors=2))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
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
    SamplerState S0 = SamplerDescriptorHeap[0];
    SamplerState S1 = SamplerDescriptorHeap[1];
    Texture2D<float4> T = ResourceDescriptorHeap[0];
    PSOut o;
    o.a = T.Sample(S0, i.uv);
    o.b = T.SampleLevel(S1, i.uv * 1.3, 1.5) + T.Sample(S1, i.uv * 0.7);
    return o;
}
