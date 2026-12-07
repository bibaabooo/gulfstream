// own mesh test: output counts computed per group (M0 built by arithmetic for GS_ALLOC_REQ), vertices and
// triangles written under divergent branches (the cooker skips them with s_cbranch_execz when no lane is active)
// mesh 3
#define RS "CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct V { float4 pos : SV_Position; float4 color : COLOR0; };
[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(64, 1, 1)]
void ms_main(uint tid : SV_GroupThreadID, uint3 gid : SV_GroupID, out vertices V v[64], out indices uint3 t[40])
{
    uint nv = 64 - gid.x * 12, nt = 40 - gid.x * 9;
    SetMeshOutputCounts(nv, nt);
    if (tid < nv) {
        float2 p = float2((tid % 8) / 4.0 - 1.0 + gid.x * 0.05, (tid / 8) / 4.0 - 1.0);
        float k = (tid & 4) != 0 ? tint.x : tint.y;
        v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
        v[tid].color = float4(k, tid / 64.0, gid.x / 3.0, 1);
    }
    if (tid < nt) t[tid] = uint3(tid, tid + 1, tid + 8);
}
[RootSignature(RS)]
float4 ps_main(V i) : SV_Target0 { return i.color; }
