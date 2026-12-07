// own graphics test: more render target formats (UNORM16, R16G16 UNORM, R32_UINT, R10G10B10A2_UNORM): packed
// UNORM16 exports and one-channel exports
// gfx --targets 11,35,42,24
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
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; uint4 c : SV_Target2; float4 d : SV_Target3; };
[RootSignature(RS)]
PSOut ps_main(VSOut i)
{
    PSOut o;
    // UNORM16: values (k + 1/4) / 1024, whose 16-bit form (x * 65535 rounded) is never a tie, so that the console's
    // packing instruction and the host's target conversion can be compared bit for bit (at a tie, 0.5 * 65535, the
    // host's conversion gives 32767 and the packing instruction, rounding to nearest even, 32768)
    o.a = (floor(saturate(i.color * 1.7 - 0.2) * 1023.0) + 0.25) / 1024.0;
    o.b = float4((floor(frac(i.uv * 2.5) * 1023.0) + 0.25) / 1024.0, 0.25, 0.75);
    o.c = uint4(i.uv.x * 70000.0, 1, 2, 3);
    o.d = float4(floor(frac(i.color.xyz * 2.0) * 1024.0) / 1024.0, 0.5);
    return o;
}
