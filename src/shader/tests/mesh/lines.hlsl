// own mesh test: lines (output topology line: two indices per primitive), 32 vertices and 24 lines per group
// mesh 2
#define RS "CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct V { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
[outputtopology("line")]
[numthreads(32, 1, 1)]
void ms_main(uint tid : SV_GroupThreadID, uint3 gid : SV_GroupID, out vertices V v[32], out indices uint2 t[24])
{
    SetMeshOutputCounts(32, 24);
    // positions from integer arithmetic (no sine or cosine: the console's v_sin/v_cos differ from the host's in the last bits)
    float2 p = float2((float)((tid * 5 + gid.x * 3) & 31) / 16.0 - 1.0, (float)((tid * 11) & 31) / 16.0 - 1.0) * 0.9;
    v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
    v[tid].color = tint * (tid + 1) * 0.03;
    v[tid].uv = p;
    if (tid < 24) t[tid] = uint2(tid, (tid * 7 + 9) & 31);
}
[RootSignature(RS)]
float4 ps_main(V i) : SV_Target0 { return i.color + float4(i.uv, 0, 0); }
