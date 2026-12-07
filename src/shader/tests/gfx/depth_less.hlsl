// gfx --depth-compare less
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT)"

[RootSignature(RS)]
float4 vs_main(float3 position : POSITION) : SV_Position { return float4(position, 1.0); }

struct Output {
    float4 color : SV_Target;
#ifdef DEPTH_GREATER
    float depth : SV_DepthGreaterEqual;
#else
    float depth : SV_DepthLessEqual;
#endif
};

[RootSignature(RS)]
Output ps_main(noperspective centroid float4 position : SV_Position) {
    Output o;
    o.color = float4(0, 1, 0, 1);
#ifdef DEPTH_GREATER
    o.depth = 0.9375;
#else
    o.depth = 0.0625;
#endif
    // Exercise the position ABI with a varying output as well.
    o.color.z = position.z;
    return o;
}
