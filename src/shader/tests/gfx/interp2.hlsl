// own graphics test: clip and cull distances, and inputs of different interpolation that the console compiler may
// pack into one row (a centre and a centroid value, flat values next to interpolated ones)
// gfx --targets f,u
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut {
    float4 pos : SV_Position;
    float3 a : A0;
    nointerpolation float b : B0;
    float2 c : C0;
    nointerpolation uint d : D0;
    centroid float2 e : E0;
    float clip0 : SV_ClipDistance0;
    float clip1 : SV_ClipDistance1;
    float cull0 : SV_CullDistance0;
};
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0);
    o.a = i.color.rgb * tint.rgb;
    o.b = i.color.a * 3.0;
    o.c = i.uv;
    o.d = asuint(i.uv.x) ^ 0x5a5a5a5a;
    o.e = i.uv * 3.0;
    o.clip0 = i.pos.x + 0.6;      // clips the left part
    o.clip1 = 0.8 - i.pos.y;      // and the top
    o.cull0 = i.pos.z - 0.2;      // culls primitives wholly in front
    return o;
}
struct PSOut { float4 f : SV_Target0; uint4 u : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VSOut i)
{
    PSOut o;
    o.f = float4(i.a, i.b + i.c.x);
    o.u = uint4(i.d, asuint(i.c.y), asuint(i.e.x), asuint(i.e.y));
    return o;
}
