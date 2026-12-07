// own mesh test: 96 threads (two waves), group-shared memory with a barrier, SV_GroupID, 32 triangles from 96 vertices
// mesh 3
#define RS "CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct V { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
groupshared float sh[96];
[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(96, 1, 1)]
void ms_main(uint tid : SV_GroupThreadID, uint3 gid : SV_GroupID, out vertices V v[96], out indices uint3 t[32])
{
    sh[tid] = (float)(tid * 3 + gid.x);
    GroupMemoryBarrierWithGroupSync();
    SetMeshOutputCounts(96, 32);
    float a = sh[(tid + 5) % 96];
    float2 p = float2((tid % 12) / 6.0 - 1.0, (tid / 12) / 4.0 - 1.0 + gid.y * 0.01);
    v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
    v[tid].color = tint * a * 0.01;
    v[tid].uv = p + gid.xy;
    if (tid < 32) t[tid] = uint3(tid, tid + 1, tid + 12);
}
[RootSignature(RS)]
float4 ps_main(V i) : SV_Target0 { return i.color + float4(i.uv, 0, 0); }
