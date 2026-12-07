// own mesh test: more outputs (64 vertices, 100 primitives) than threads (32): the group has 100 lanes
// mesh 3
#define RS "CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct V { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(32, 1, 1)]
void ms_main(uint tid : SV_GroupThreadID, uint3 gid : SV_GroupID, out vertices V v[64], out indices uint3 t[100])
{
    SetMeshOutputCounts(64, 100);
    if (tid < 3) {
        float2 p = float2(tid == 1 ? 0.9 : -0.9, tid == 2 ? 0.9 : -0.8) + gid.xy * 0.125;
        v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
        v[tid].color = tint * (tid + 1) * 0.3;
        v[tid].uv = p;
    }
    if (tid == 0) t[0] = uint3(0, 1, 2);
}
[RootSignature(RS)]
float4 ps_main(V i) : SV_Target0 { return i.color + float4(i.uv, 0, 0); }
