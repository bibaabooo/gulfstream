// gfx --srv 2d --targets f,f --samplers borderblack,borderwhite,borderclear --imm-window
// cook nostatic=1
// offline only
#define VIEWS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), DescriptorTable(SRV(t0))"
#ifdef XL_HOST
// The PC reference supplies explicit D3D12 sampler descriptors. The driver's
// static sampler path returned mip 1 alone for the fractional LOD probe.
#define RS VIEWS ", DescriptorTable(Sampler(s0, numDescriptors=3))"
#else
#define RS VIEWS ", StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_BORDER, addressV=TEXTURE_ADDRESS_BORDER, borderColor=STATIC_BORDER_COLOR_OPAQUE_BLACK, maxLOD=12.0), " \
    "StaticSampler(s1, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_BORDER, addressV=TEXTURE_ADDRESS_BORDER, borderColor=STATIC_BORDER_COLOR_OPAQUE_WHITE, maxLOD=12.0), " \
    "StaticSampler(s2, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_BORDER, addressV=TEXTURE_ADDRESS_BORDER, borderColor=STATIC_BORDER_COLOR_TRANSPARENT_BLACK, maxLOD=12.0)"
#endif
Texture2D<float4> image : register(t0);
SamplerState black : register(s0);
SamplerState white : register(s1);
SamplerState transparent : register(s2);

struct VSIn { float3 pos : POSITION; float4 color : COLOR; float2 uv : TEXCOORD; };
struct VSOut { float4 pos : SV_Position; float4 sample_value : COLOR; float2 uv : TEXCOORD; };
struct PSOut { float4 vertex_and_border : SV_Target0; float4 filtered : SV_Target1; };

[RootSignature(RS)]
VSOut vs_main(VSIn input) {
    VSOut output;
    output.pos = float4(input.pos, 1.0);
    output.sample_value = image.SampleLevel(black, float2(-0.5, input.uv.y), 0.0);
    output.uv = input.uv;
    return output;
}

[RootSignature(RS)]
PSOut ps_main(VSOut input) {
    PSOut output;
    float4 white_border = image.SampleLevel(white, float2(-0.5, input.uv.y), 0.0);
    float4 clear_border = image.SampleLevel(transparent, float2(-0.5, input.uv.y), 0.0);
    output.vertex_and_border = float4(white_border.x, input.sample_value.a, clear_border.a, white_border.a);
    output.filtered = image.SampleLevel(white, float2(0.3515625, 0.6015625), 1.25);
    return output;
}
