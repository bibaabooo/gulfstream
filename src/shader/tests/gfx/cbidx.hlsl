// own graphics test 6: a constant buffer indexed by a per-vertex value (the console compiler reads it with
// buffer_load_dword idxen through the constant-buffer descriptor), from a table and as a root descriptor
// gfx --targets f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(CBV(b1))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; float4 rows[8]; };
cbuffer D : register(b1) { float4 more[12]; };
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    uint k = (uint)(i.color.x * 7.0), j = (uint)(i.color.y * 11.0);
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0);
    o.color = i.color * tint + rows[k] * 0.25 + more[j] * 0.125;
    o.uv = i.uv + more[(j + 3) % 12].xy;
    return o;
}
[RootSignature(RS)]
float4 ps_main(VSOut i) : SV_Target0
{
    return float4(i.color.rgb, i.uv.x + i.uv.y);
}
