// Unsampled packed integer coordinates for a 3D texture and a 2D array.
// console -enable-16bit-types
// gfx --srv 3d,2darray --targets f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), DescriptorTable(SRV(t0, numDescriptors=2))"
Texture3D<float4> Volume : register(t0);
Texture2DArray<float4> Layers : register(t1);

struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
VOut vs_main(float3 pos : POSITION, float2 uv : TEXCOORD)
{
    VOut o;
    o.pos = float4(pos, 1);
    o.uv = uv;
    return o;
}

struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VOut i)
{
    uint16_t2 xy = (uint16_t2)(i.uv * float2(13, 11)) & (uint16_t)15;
#ifdef XL_A16_NSA
    uint16_t z = (xy.x | (xy.y << 1)) & (uint16_t)15;
    uint16_t slice = (xy.x + xy.y) & (uint16_t)3;
    uint16_t level = (xy.x ^ xy.y) & (uint16_t)1;
#else
    uint16_t z = (uint16_t)(i.uv.x * 7.0 + i.uv.y * 5.0) & (uint16_t)15;
    uint16_t slice = (uint16_t)(i.uv.x * 4.0) & (uint16_t)3;
    uint16_t level = (uint16_t)(i.uv.y * 2.0) & (uint16_t)1;
#endif
    PSOut o;
    o.a = Volume.Load(uint16_t4(xy, z, 0));
    o.b = Layers.Load(uint16_t4(xy, slice, level));
    return o;
}
