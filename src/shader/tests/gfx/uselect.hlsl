// own graphics test: per-pixel values chosen by uniform conditions (root constants compared with 0: the compiler
// makes s_cmp + s_cselect of a whole lane mask, -1 or 0, then v_cndmask), with and without wave32 (w32_uselect)
// gfx --targets f,f --consts 0,1
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), RootConstants(num32BitConstants=2, b1)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
cbuffer K : register(b1) { uint k0, k1; };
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
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VOut i)
{
    float s = i.uv.x * 7.0 - 2.0, c = i.uv.y * i.uv.y * 5.0;  // (no transcendentals: those are not bit-exact)
    PSOut o;
    float x = k0 == 0 ? s * i.color.x : c + i.color.y;
    float y = k1 == 0 ? s - i.color.z : c * i.color.w;
    bool m = (k0 == 0) && (i.color.x > 0.5);
    o.a = float4(x, y, m ? s : c, (k1 != 0 || i.uv.y > 0.3) ? 1.0 : 0.25);
    o.b = float4(k0 == 0 ? i.uv : i.uv.yx, k1 == 0 ? s : x * y, 1.0);
    return o;
}
