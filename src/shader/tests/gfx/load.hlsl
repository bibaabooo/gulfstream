// own graphics test: texel loads by the pixel position (the console compiler reads the position as integers,
// POS_FIXED_PT, and loads with 16-bit coordinates), loads of other mip levels, of a 2D array slice and of a 3D
// texture, and the texture's size (image_get_resinfo)
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(SRV(t0, numDescriptors = 3))"
// gfx --srv 2d,2darray,3d --targets f,f
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
Texture2D<float4> t2 : register(t0);
Texture2DArray<float4> ta : register(t1);
Texture3D<float4> t3 : register(t2);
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
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VSOut i)
{
    PSOut o;
    o.a = t2.Load(int3(i.pos.xy, 0));  // outside the 64x64 texture for most pixels: zeros
    uint w, h, levels;
    t2.GetDimensions(1, w, h, levels);
    int2 p = (int2)i.pos.xy & 31;
    o.b = t2.Load(int3(p >> 1, 1)) + ta.Load(int4(p, (int)(i.uv.x * 3.0) & 3, 0)) * 0.5 + t3.Load(int4(p & 15, 7, 0)) * 0.25;
    o.b.x += (float)w + (float)h * 0.01 + (float)levels * 100.0;
    return o;
}
