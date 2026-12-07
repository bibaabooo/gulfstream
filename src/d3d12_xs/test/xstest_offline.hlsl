// xstest --offline: an offline graphics pipeline (vertex + pixel) and an offline mesh pipeline (mesh + pixel) of our
// own, drawn through d3d12_xs twice: once as the console title passes them (DeserializeGraphicsPipelineStateX with the
// blobs the SDK's PC driver cooked from these programs, xstest_cook.cmd) and once as the same HLSL compiled for the
// host (-DXL_HOST: the resources at the binding rule's spaces, src\shader\README.md section 0). Both pictures must be
// identical bit for bit.
#ifdef XL_HOST
#define XL_SPACE , space100
#define XL_RS_SPACE ", space = 100"
#else
#define XL_SPACE
#define XL_RS_SPACE ""
#endif

// ---- vertex + pixel: a root CBV, three inputs, interpolation, a checker pattern --------------------------------------
#define RS_VP "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0" XL_RS_SPACE ")"
cbuffer C : register(b0 XL_SPACE) { float4 offset_scale; float4 tint; };
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS_VP)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0);
    o.color = i.color * tint;
    o.uv = i.uv;
    return o;
}
[RootSignature(RS_VP)]
float4 ps_main(VSOut i) : SV_Target0
{
    float2 g = frac(i.uv * 8.0);
    float check = (g.x < 0.5) != (g.y < 0.5) ? 1.0 : 0.25;
    return float4(i.color.rgb * check, i.color.a);
}

// ---- mesh + pixel: several groups (DispatchMesh(3, 1, 1)), a grid of triangles per group, the group's number used -----
#define RS_M "CBV(b0" XL_RS_SPACE ")"
struct MV { float4 pos : SV_Position; float4 color : COLOR0; };
[RootSignature(RS_M)]
[outputtopology("triangle")]
[numthreads(32, 1, 1)]
void ms_main(uint tid : SV_GroupThreadID, uint3 gid : SV_GroupID, out vertices MV v[32], out indices uint3 t[21])
{
    SetMeshOutputCounts(32, 21);
    float2 p = float2((tid % 8) / 8.0 - 0.9 + gid.x * 0.6, (tid / 8) / 4.0 - 0.6);
    v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
    v[tid].color = float4(tint.x * (tid % 8) / 7.0, tid / 32.0, gid.x / 2.0, 1);
    if (tid < 21) t[tid] = uint3(tid, tid + 1, tid + 8);
}
[RootSignature(RS_M)]
float4 msps_main(MV i) : SV_Target0 { return i.color * float4(1, 1, 1, 0.5) + float4(0, 0, 0, 0.5); }
