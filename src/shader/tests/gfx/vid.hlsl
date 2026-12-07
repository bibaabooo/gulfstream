// own graphics test 7: a vertex program without vertex inputs, from SV_VertexID alone (the hardware's v0)
// gfx --targets f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct VSOut { float4 pos : SV_Position; float4 color : COLOR0; };
[RootSignature(RS)]
VSOut vs_main(uint id : SV_VertexID)
{
    VSOut o;
    float2 p = float2((id % 3) * 0.6 - 0.8 + (id / 3) * 0.15, ((id + 1) % 3) * 0.55 - 0.7 - (id / 3) * 0.1);
    o.pos = float4(p * offset_scale.zw + offset_scale.xy, 0.25 * (id % 4), 1.0);
    o.color = float4(id * 0.1, 1.0 - id * 0.05, (id & 1) ? 0.75 : 0.25, 1.0) * tint;
    return o;
}
[RootSignature(RS)]
float4 ps_main(VSOut i) : SV_Target0
{
    return i.color;
}
