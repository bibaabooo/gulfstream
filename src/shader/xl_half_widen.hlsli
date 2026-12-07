// The float arm of a translated d16 image store (translator 114, vol32): a half (bits 0..15 of a word; the bits above
// are ignored) widened to the binary32 of the same value, bit for bit, with integer operations only. The sign is kept;
// inf and NaN keep their payload (NaN: sign | 0x7f800000 | payload << 13, so a signalling NaN stays signalling); a
// normal half is rebiased; a denormal half m (value m * 2^-24, at most 10 significant bits) is normalised exactly.
// Not f16tof32: on the RTX 5080 (driver 32.0.16.2114) it returns the canonical NaN 0x7fff for 2,045 of the 2,046 NaN
// halves (sign and payload lost); every other half it widens exactly.
// ONE source for both users: src\shader\emit_hlsl.cpp includes it with XL_HLSL_TEXT stringizing its argument (the text
// the translator emits), src\d3d12_xs\test\f16store_test.hlsl with XL_HLSL_TEXT passing it through (the kernel that
// proves it on the GPUs). So the proof runs exactly the emitted text.
XL_HLSL_TEXT(
uint xl_half_bits(uint h) {
    uint s = (h & 0x8000u) << 16;
    uint m = h & 0x7fffu;
    if (m >= 0x7c00u) return s | 0x7f800000u | ((m & 0x3ffu) << 13);
    if (m >= 0x400u) return s | ((m << 13) + 0x38000000u);
    if (m == 0u) return s;
    uint e = firstbithigh(m);
    return s | ((e + 103u) << 23) | ((m << (23u - e)) & 0x7fffffu);
}
float xl_half_to_float(uint h) { return asfloat(xl_half_bits(h)); }
float4 xl_half_to_float(uint4 h) { return asfloat(uint4(xl_half_bits(h.x), xl_half_bits(h.y), xl_half_bits(h.z), xl_half_bits(h.w))); }
)
