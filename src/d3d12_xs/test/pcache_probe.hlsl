// pcache_probe: what static samplers do in a pipeline compiled now, loaded from a pipeline library, or created from a
// cached blob (src\d3d12_xs\test\pcache_probe.cpp). Every pixel samples a 3D table (a colour-grading lookup: the case
// reported to come out posterised when loaded from a library on NVIDIA), a mip-mapped 2D texture (filter, LOD bias,
// anisotropy, LOD clamps) and a depth texture through a comparison sampler: static samplers s0 and s1. The compute
// form does the same into a UAV.
Texture3D<float4> lut : register(t0);
Texture2D<float4> mips : register(t1);
Texture2D<float> depth : register(t2);
SamplerState s : register(s0);
SamplerComparisonState c : register(s1);
RWTexture2D<float4> image : register(u0);

float4 shade(float2 uv) {
    float3 at = float3(uv.x, uv.y, frac(uv.x * 0.7 + uv.y * 0.3)) * 1.3 - 0.15;   // outside [0,1]: address modes
    float4 graded = lut.SampleLevel(s, at, 0);
    float g = 0.002 + uv.x * uv.x * 0.08;                                           // LOD 0 .. 4 across the image
    float4 texel = mips.SampleGrad(s, uv * 3.0 - 1.0, float2(g, 0), float2(0, g * (0.1 + uv.y)));
    float shadow = depth.SampleCmpLevelZero(c, uv * 1.2 - 0.1, uv.y);
    return float4(graded.rgb * 0.7 + texel.rgb * 0.3, shadow * 0.5 + graded.a * 0.5);
}

struct V {
    float4 position : SV_Position;
    float2 uv : UV;
};
V vs(uint id : SV_VertexID) {
    V v;
    v.uv = float2((id << 1) & 2, id & 2);
    v.position = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return v;
}
float4 ps(V v) : SV_Target { return shade(v.uv); }

[numthreads(8, 8, 1)] void cs(uint2 id : SV_DispatchThreadID) { image[id] = shade((id + 0.5) / 128.0); }
