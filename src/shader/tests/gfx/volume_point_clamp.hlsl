// gfx --srv 3dmips --samplers point --targets f,f --imm-window
// cook nostatic=1
// offline only
#define VIEWS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), DescriptorTable(SRV(t0))"
#ifdef XL_HOST
#define RS VIEWS ", DescriptorTable(Sampler(s0))"
#else
#define RS VIEWS ", StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, borderColor=STATIC_BORDER_COLOR_TRANSPARENT_BLACK, comparisonFunc=COMPARISON_NEVER, maxLOD=12.0)"
#endif
Texture3D<float4> volume : register(t0);
SamplerState point_clamp : register(s0);

[RootSignature(RS)]
float4 vs_main(float3 pos : POSITION) : SV_Position {
    return float4(pos, 1);
}

struct Samples { float4 base : SV_Target0; float4 mip : SV_Target1; };
[RootSignature(RS)]
Samples ps_main(float4 pos : SV_Position) {
    uint2 p = uint2(pos.xy);
    // Quarter-texel positions on both sides of slice boundaries and all six faces.
    int3 quarter = int3(p.x & 127, p.y & 127, (p.x + 3 * p.y) & 127) - 32;
    int half_level = int(p.x & 15) - 2;
    Samples result;
#ifdef XL_HOST
    int3 texel = clamp(quarter, 0, 63) / 4;
    int level = clamp((half_level + 1) / 2, 0, 4);
    result.base = volume.Load(int4(texel, 0));
    result.mip = volume.Load(int4(texel >> level, level));
#else
    float3 uvw = float3(quarter) / 64.0;
    result.base = volume.SampleLevel(point_clamp, uvw, 0.0);
    result.mip = volume.SampleLevel(point_clamp, uvw, half_level * 0.5 + 0.25);
#endif
    return result;
}
