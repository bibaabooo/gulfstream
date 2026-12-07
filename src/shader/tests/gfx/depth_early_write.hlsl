// gfx --depth-counter write
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT),DescriptorTable(UAV(u0))"
RWByteAddressBuffer runs : register(u0);

[RootSignature(RS)]
float4 vs_main(float3 position : POSITION) : SV_Position { return float4(position, 1.0); }

[RootSignature(RS)]
[earlydepthstencil]
float4 ps_main(float4 position : SV_Position) : SV_Target {
    runs.InterlockedAdd(4 * (uint)position.x, 1);
    if (((uint)position.y & 1) != 0) discard;
    return float4(1, 0, 1, 1);
}
