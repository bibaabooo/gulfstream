// own graphics test: a pixel program with more wave-uniform values live across a uniform loop than there are scalar
// registers, so that the SDK's compiler spills scalar registers into lanes of a vector register (v_writelane_b32 /
// v_readlane_b32 with constant lanes; the title's pixel and vertex programs do this, 489 pipelines were refused for
// it). Per-pixel conditions (lane masks) and a texture's descriptor are live across the loop too. The values come from
// 8 root constants (the bench's default 0x1000 + index); the results are integers, written to an integer target.
// The 32-lane variant is w32_lanespill.
// gfx --targets u,u --srv 2d --samplers point
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), RootConstants(num32BitConstants=8, b1), DescriptorTable(SRV(t0)), DescriptorTable(Sampler(s0))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
cbuffer K : register(b1) { uint4 k[2]; };
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
struct VIn { float3 pos : POSITION; float4 color : COLOR; float2 uv : TEXCOORD; };
struct VOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
VOut vs_main(VIn i)
{
    VOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1);
    o.color = i.color;
    o.uv = i.uv;
    return o;
}
#define N 100
struct PSOut { uint4 a : SV_Target0; uint4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VOut i)
{
    uint acc[N];
    [unroll] for (uint q = 0; q < N; q++) acc[q] = (k[q % 2][(q / 2) % 4] * (q + 1u)) ^ (q * 0x9e3779b9u);
    uint v = asuint(i.uv.x * 1000.0) ^ asuint(i.color.y);
    bool b0 = i.color.x > 0.5, b1 = i.uv.y < 0.75, b2 = i.color.z > i.color.w, b3 = (v & 1u) != 0;
    uint n = (k[0].x & 7u) + 2u;
    for (uint it = 0; it < n; it++) {
        [unroll] for (uint q = 0; q < N; q++) acc[q] = acc[q] * 3u + k[(q + it) % 2][(q + 1) % 4] + acc[(q + 7) % N];
        if ((v >> (it & 31)) & 1u) v = v * 5u + acc[5];
        else v ^= acc[3] + it;
    }
    uint s = 0;
    [unroll] for (uint q = 0; q < N; q++) s += acc[q] * (v + q);
    float4 t = tex.SampleLevel(smp, i.uv, 0);
    PSOut o;
    o.a = uint4(s, v, b0 ? acc[1] : acc[2], b1 ? s ^ acc[4] : v + acc[6]);
    o.b = uint4(b2 ? acc[7] : acc[8], b3 ? s : acc[9], (b0 != b2) ? v : s, asuint(t.x) ^ (b1 && b3 ? acc[10] : acc[11]));
    return o;
}
