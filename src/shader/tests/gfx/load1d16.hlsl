// own graphics test: 16-bit loads (d16: two halves a register) of a 1D texture in the vertex and the pixel program,
// three and four channels, levels 0..2 (the title's vertex programs load 1D textures so: image_load dim 1D d16,
// dmask 0x7). The translation loads at 32 bits and rounds to half to nearest even (for the RGBA8 texture of the bench
// that is the direct rounding: checked for all 256 values); the host reference loads into halves itself.
// console -enable-16bit-types
// gfx --srv 1d --targets f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(SRV(t0))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
Texture1D<half4> t1 : register(t0);
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; float4 l : L0; };
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0);
    o.color = i.color * tint;
    o.uv = i.uv;
    int vid = (int)(i.uv.x * 64.0) & 7;  // (no SV_VertexID: a container vertex program with inputs does not model it)
    half3 a = t1.Load(int2(vid * 13 + 5, 0)).xyz;
    half4 b = t1.Load(int2(vid * 3 + 1, 1));
    o.l = float4((float3)a * (float)b.w, (float)b.x + (float)b.y);
    return o;
}
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VSOut i)
{
    PSOut o;
    int x = (int)(i.uv.x * 120.0);  // past the 100 texels for some pixels: zeros
    half3 c = t1.Load(int2(x, 0)).xyz;
    o.a = float4((float3)c, 1.0) + i.l;
    o.b = (float4)t1.Load(int2(x & 15, 2)) * i.color;
    return o;
}
