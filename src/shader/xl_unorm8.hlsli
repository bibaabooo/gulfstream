// The float arm of a translated volume store on an 8-bit UNORM view (translator 114, vol32): the console's conversion
// of binary32 to UNORM8 (NaN 0, clamped to [0, 1], the exact product x * 255 rounded to nearest, ties to even; measured
// on the PC Radeon 1002:13c0 for every one of the 2^32 words, unormstore_test) selected in the shader, and returned as
// the value q / 255, which the host's typed store converts back to q (measured on the RTX 5080 for every input,
// unormstore_test --emulated). The selection: base = floor(x * 255) is the exact floor or one above it (the product
// rounds); x * 256 is exact (a power of two) and the subtraction of base + 0.5 is exact near a transition (Sterbenz), so
// residual >= x says exactly whether x * 255 >= base + 0.5 (a tie, only x = 0.5, rounds up to 128: even). Checked for
// all 2^32 inputs in binary32 arithmetic on the CPU (xl-scratch claude-vol32\cpu\unorm8_formula.cpp: 0 differences).
// ONE source for both users: src\shader\emit_hlsl.cpp includes it with XL_HLSL_TEXT stringizing its argument (the text
// the translator emits), src\d3d12_xs\test\unormstore_test.hlsl with XL_HLSL_TEXT passing it through.
XL_HLSL_TEXT(
float4 xl_unorm_8888(float4 value) {
    float4 x = saturate(value);
    float4 base = floor(x * 255.0f);
    precise float4 residual = x * 256.0f - (base + 0.5f);
    return (base + float4(residual >= x)) / 255.0f;
}
)
