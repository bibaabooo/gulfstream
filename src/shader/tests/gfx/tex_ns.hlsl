// own graphics test (as tex.hlsl, with the cook's nostatic=1: its one static sampler is taken by the words the code
// builds, as in the title's recorded pipelines):
// cook nostatic=1
// own graphics test 2: texture sampling with mip levels, every sampler source (table, heap, static), all the
// sampling forms the console compiler emits (implicit LOD, level, bias, gradients, comparison, gather, arrays, 3D)
// gfx --srv 2d,2darray,r32,3d --samplers lin,point,cmp --consts 1,0 --targets f,f,f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | SAMPLER_HEAP_DIRECTLY_INDEXED), CBV(b0), DescriptorTable(SRV(t0, numDescriptors=4)), DescriptorTable(Sampler(s0, numDescriptors=3)), RootConstants(num32BitConstants=2, b1), StaticSampler(s4, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_MIRROR, addressV=TEXTURE_ADDRESS_MIRROR)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
cbuffer K : register(b1) { uint sidx; uint pad; };
Texture2D<float4> tex0 : register(t0);
Texture2DArray<float4> tarr : register(t1);
Texture2D<float> tdepth : register(t2);
Texture3D<float4> t3 : register(t3);
SamplerState s0 : register(s0);
SamplerState s1 : register(s1);
SamplerComparisonState sc : register(s2);
SamplerState sp : register(s4);
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct PSOut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; float4 c2 : SV_Target2; float4 c3 : SV_Target3; };
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0);
    o.color = i.color * tint;
    o.uv = i.uv;
    return o;
}
[RootSignature(RS)]
PSOut ps_main(VSOut i)
{
    SamplerState sh = SamplerDescriptorHeap[sidx];
    float2 uv = i.uv * 4.0;
    PSOut o;
    float4 a = tex0.Sample(s0, uv);
    float4 b = tex0.SampleLevel(s1, uv, i.color.x * 4.0);
    float4 c = tex0.SampleBias(s0, uv, i.color.y * 2.0 - 1.0);
    float4 d = tex0.SampleGrad(s0, uv, float2(i.color.z * 0.1, 0.01), float2(0.02, i.color.w * 0.1));
    float e = tdepth.SampleCmpLevelZero(sc, i.uv, i.color.x);
    float4 g = tex0.GatherGreen(s0, i.uv);
    float4 h = tarr.Sample(s0, float3(uv, 2.0));
    float4 k = t3.SampleLevel(s0, float3(i.uv, i.color.z), 0);
    float4 m = tex0.Sample(sh, uv * 0.5);
    float4 n = tex0.Sample(sp, uv.yx * 3.0);
    o.c0 = a + m * 0.5;
    o.c1 = b + c * 0.5;
    o.c2 = d + n * 0.5 + e;
    o.c3 = g + h * 0.5 + k * 0.25;
    return o;
}
