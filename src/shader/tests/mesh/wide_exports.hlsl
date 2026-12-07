// A 128-thread mesh shader with sparse exports and both flat and interpolated parameters.
// mesh 1
#define RS "CBV(b0)"
#define PARAMETERS(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13)
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct V {
    float4 pos : SV_Position;
#define PARAM(n) float3 color##n : TEXCOORD##n;
    PARAMETERS(PARAM)
#undef PARAM
    nointerpolation float weight : TEXCOORD14;
    float2 bias : TEXCOORD15;
};

[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void ms_main(uint tid : SV_GroupThreadID, out vertices V v[3], out indices uint3 t[1])
{
    SetMeshOutputCounts(3, 1);
    if (tid < 3) {
        float2 p = float2(tid == 1 ? 0.875 : -0.875, tid == 2 ? 0.875 : -0.75);
        v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
#define PARAM(n) v[tid].color##n = tint.xyz * (n + 1) + float3(tid, tid + n, tid * (n + 1));
        PARAMETERS(PARAM)
#undef PARAM
        v[tid].weight = tid + 1;
        v[tid].bias = p;
    }
    if (tid == 0) t[0] = uint3(0, 1, 2);
}

[RootSignature(RS)]
float4 ps_main(V i) : SV_Target0
{
    float3 color = 0;
#define PARAM(n) color += i.color##n;
    PARAMETERS(PARAM)
#undef PARAM
    return float4((color + float3(i.bias, i.weight)) * (1.0 / 256.0), 1);
}
