// Shaders of the d3d12_xs test title: plain host DXIL (the layer passes host shaders through as they are).
// They declare their resources by the translator's binding rule (src\shader\xs_rootsig.h: descriptor k of the
// table in root parameter i at register k, space 100 + i): the module's host root signature is always the derived one.
struct V { float4 position : SV_Position; float4 color : COLOR; };
V vs(float3 position : POSITION, float4 color : COLOR) {
    V v;
    v.position = float4(position, 1);
    v.color = color;
    return v;
}
// The table's constant buffer: read as dwords, as translations read constant buffers of tables (the module writes every
// constant buffer view as a dword view of the same bytes, translator 118; src\shader\README.md section 0).
StructuredBuffer<uint> Tint : register(t0, space100);
float4 ps(V v) : SV_Target { return v.color * asfloat(uint4(Tint[0], Tint[1], Tint[2], Tint[3])); }

RWStructuredBuffer<uint> depth_result : register(u0, space100);
Texture2DArray<float> depth_first : register(t0, space101);
Texture2DArray<float> depth_second : register(t1, space101);

[numthreads(1, 1, 1)] void depth_array_cs() {
    const int4 texel = int4(1, 2, 0, 0);
    depth_result[0] = uint(round(depth_first.Load(texel) * 65535.0));
    depth_result[1] = uint(round(depth_second.Load(texel) * 65535.0));
}
