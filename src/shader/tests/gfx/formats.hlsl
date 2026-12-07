// own graphics test: render target formats (for the offline pipeline: the export formats SPI_SHADER_COL_FORMAT
// gives each target, packed 16-bit exports). Values are multiples of 1/1024 in [0, 1) and integers, so that
// the console's float16 rounding (toward zero) and the host's (to nearest) agree.
// gfx --targets 10,28,41,12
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
float4 q(float4 v) { return floor(frac(v) * 1024.0) / 1024.0; }
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; uint4 d : SV_Target3; };
[RootSignature(RS)]
PSOut ps_main(VSOut i)
{
    PSOut o;
    o.a = q(i.color * 3.7 + float4(i.uv, 0, 0));
    o.b = q(i.color.zyxw * 1.3);
    o.c = float4(i.uv.x * 3.25 - 1.0, 5.0, 6.0, 7.0);  // R32_FLOAT: only the first channel exported
    o.d = uint4(i.uv * 1000.0, i.color.xy * 60000.0);
    return o;
}
