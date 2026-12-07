// own graphics test: views of different kinds taken from the descriptor heap one after the other (the title's pixel
// programs load a 2D texture and later a 2D array into the same registers): implicit-LOD sampling, gradients and
// level 0 of a 2D texture and of a 2D array from ResourceDescriptorHeap, each in its own block, samplers from
// SamplerDescriptorHeap; the indices are root constants (--consts), so the compiler cannot fold them
// gfx --srv 2d,2darray --samplers lin,point --consts 0,1 --targets f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | SAMPLER_HEAP_DIRECTLY_INDEXED), CBV(b0), DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(Sampler(s0, numDescriptors=2)), RootConstants(num32BitConstants=2, b1)"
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
    SamplerState S = SamplerDescriptorHeap[k0];
    SamplerState P = SamplerDescriptorHeap[k1];
    PSOut o;
    Texture2D<float4> T = ResourceDescriptorHeap[k0];
    float4 c = T.Sample(S, i.uv);
    // (implicit LOD only in uniform control flow: inside a divergent branch the host's derivatives are undefined)
    Texture2DArray<float4> A = ResourceDescriptorHeap[k1];
    float4 ca = A.Sample(P, float3(i.uv * 0.7, 2));
    if (i.color.x > 0.3) c += ca;
    o.a = c;
    float4 d = 0;
    if (i.color.y > 0.4) {
        Texture2D<float4> T2 = ResourceDescriptorHeap[k0];
        d = T2.SampleGrad(S, i.uv * 1.5, ddx(i.uv) * 2, ddy(i.uv));
    } else {
        Texture2DArray<float4> A2 = ResourceDescriptorHeap[k1];
        d = A2.SampleGrad(S, float3(i.uv, 3), ddx(i.uv), ddy(i.uv) * 3);
    }
    if (i.color.z > 0.5) {
        Texture2DArray<float4> A3 = ResourceDescriptorHeap[k1];
        d += A3.SampleLevel(P, float3(i.uv.yx, 1), 0);
    } else {
        Texture2D<float4> T3 = ResourceDescriptorHeap[k0];
        d += T3.SampleLevel(P, i.uv.yx, 0);
    }
    o.b = d;
    return o;
}
