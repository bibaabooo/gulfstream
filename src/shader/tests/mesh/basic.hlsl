// own mesh test: one wave, one triangle; GS_ALLOC_REQ, position and parameter exports, a primitive export (the offline
// mesh pipeline: a mesh shader runs as the hardware geometry stage)
// mesh 1
#define RS "CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct V { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(32, 1, 1)]
void ms_main(uint tid : SV_GroupThreadID, out vertices V v[3], out indices uint3 t[1])
{
    SetMeshOutputCounts(3, 1);
    if (tid < 3) {
        float2 p = float2(tid == 1 ? 0.9 : -0.9, tid == 2 ? 0.9 : -0.8);
        v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
        v[tid].color = tint * (tid + 1) * 0.3;
        v[tid].uv = p;
    }
    if (tid == 0) t[0] = uint3(0, 1, 2);
}
[RootSignature(RS)]
float4 ps_main(V i) : SV_Target0 { return i.color + float4(i.uv, 0, 0); }
