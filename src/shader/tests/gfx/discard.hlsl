// own graphics test 4: discard (by an interpolated value, then by a sampled one after implicit-LOD sampling)
// gfx --srv 2d --samplers lin --targets f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(SRV(t0)), DescriptorTable(Sampler(s0))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
Texture2D<float4> tex0 : register(t0);
SamplerState s0 : register(s0);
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
    if (g.x < 0.3) discard;
    float4 c = tex0.Sample(s0, i.uv * 2.0);
    if (c.r > 0.7) discard;
    return c * i.color;
}
