// own graphics test 3: derivatives (coarse and fine, of interpolated and computed values) and implicit-LOD
// sampling of computed coordinates, also under a branch that differs between quads
// gfx --srv 2d --samplers lin --targets f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(SRV(t0)), DescriptorTable(Sampler(s0))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
Texture2D<float4> tex0 : register(t0);
SamplerState s0 : register(s0);
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct PSOut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };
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
PSOut ps_main(VSOut i)
{
    PSOut o;
    float2 uv = i.uv * 8.0;
    o.c0.x = ddx(uv.x * uv.y);
    o.c0.y = ddy(uv.x + uv.y * uv.y);
    o.c0.z = ddx_fine(i.color.x * uv.y);
    o.c0.w = ddy_fine(i.color.y) + fwidth(uv.x) + ddx_coarse(i.color.z) * ddy_coarse(uv.y);
    float2 w = frac(uv * 0.37) * float2(3.0, 5.0);
    float4 s = tex0.Sample(s0, w * w);
// a branch every pixel of a quad takes the same way (a derivative under a branch that splits a quad is
    // undefined in HLSL, and the console compiler does compute such coordinates in the branch only)
    if ((((uint)(i.pos.x * 0.5) + (uint)(i.pos.y * 0.5)) & 1) != 0)
        s += tex0.Sample(s0, uv * i.color.y) * 0.5;
    o.c1 = s;
    return o;
}
