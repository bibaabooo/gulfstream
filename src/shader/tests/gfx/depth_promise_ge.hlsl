// gfx --depth-promise greater-equal --targets f,f,f
// console -D__XBOX_FORCE_PS_ZORDER_RE_Z=1
// offline only
// The SDK emits v_min_f32 v0, 0.75, rasterZ. Keep the literal and export it directly.
// cook patch=ps:0x44:1E0006FF:7E0002FF
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT)"

[RootSignature(RS)]
float4 vs_main(float3 position : POSITION) : SV_Position { return float4(position, 1.0); }

struct Output {
    float4 red : SV_Target0;
    float4 green : SV_Target1;
    float4 blue : SV_Target2;
    float depth : SV_DepthLessEqual;
};

[RootSignature(RS)]
Output ps_main(noperspective centroid float4 position : SV_Position) {
    if (((uint)position.y & 1) != 0) discard;
    Output o;
    o.red = float4(1, 0, 0, 1);
    o.green = float4(0, 1, 0, 1);
    o.blue = float4(0, 0, 1, 1);
    o.depth = 0.75; // Deliberately above the .5 raster depth everywhere.
    return o;
}
