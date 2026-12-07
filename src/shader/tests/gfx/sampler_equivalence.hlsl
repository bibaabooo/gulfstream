// gfx --srv 3d,2d --targets f,f --samplers volume-linear,aniso-wrap --imm-window
// cook nostatic=1
// offline only
#define VIEWS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), DescriptorTable(SRV(t0, numDescriptors=2))"
#ifdef XL_HOST
#define RS VIEWS ", DescriptorTable(Sampler(s0, numDescriptors=2))"
#else
#define RS VIEWS ", StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, comparisonFunc=COMPARISON_NEVER, maxLOD=12.0), " \
    "StaticSampler(s1, filter=FILTER_ANISOTROPIC, maxAnisotropy=4, addressU=TEXTURE_ADDRESS_WRAP, addressV=TEXTURE_ADDRESS_WRAP, addressW=TEXTURE_ADDRESS_WRAP, comparisonFunc=COMPARISON_NEVER, maxLOD=12.0)"
#endif
Texture3D<float4> volume : register(t0);
Texture2D<float4> image : register(t1);
SamplerState linear_volume : register(s0);
SamplerState anisotropic : register(s1);

struct VSIn { float3 pos : POSITION; float4 color : COLOR; float2 uv : TEXCOORD; };
struct VSOut { float4 pos : SV_Position; float4 sample_value : COLOR; float2 uv : TEXCOORD; };
struct PSOut { float4 volume_color : SV_Target0; float4 anisotropic_color : SV_Target1; };

[RootSignature(RS)]
VSOut vs_main(VSIn input) {
    VSOut output;
    output.pos = float4(input.pos, 1.0);
    output.sample_value = volume.SampleLevel(linear_volume, float3(0.375, 0.375, 0.390625), 0.0);
    output.uv = input.uv;
    return output;
}

[RootSignature(RS)]
PSOut ps_main(VSOut input) {
    PSOut output;
    output.volume_color = input.sample_value;
    output.anisotropic_color = image.Sample(anisotropic, input.uv * float2(16.0, 1.0));
    return output;
}
