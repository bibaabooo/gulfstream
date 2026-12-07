// own graphics test 1: a vertex and a pixel shader with a constant buffer and interpolated attributes
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0);
    o.color = i.color * tint;
    o.uv = i.uv;
    return o;
}
[RootSignature(RS)]
float4 ps_main(VSOut i) : SV_Target0
{
    float2 g = frac(i.uv * 8.0);
    float check = (g.x < 0.5) != (g.y < 0.5) ? 1.0 : 0.25;
    return float4(i.color.rgb * check, i.color.a);
}
