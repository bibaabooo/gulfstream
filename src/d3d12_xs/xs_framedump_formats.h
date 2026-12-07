#pragma once
#include <bit>
#include <cstdint>

namespace xs::dump_format {

// Construct binary32 directly. All powers of two and products used by RGB9E5
// are exactly representable, including the smallest nonzero value, 2^-24.
inline void rgb9e5(uint32_t word, float out[4]) {
    const float scale = std::bit_cast<float>(((word >> 27) + 103u) << 23);
    out[0] = float(word & 511) * scale;
    out[1] = float((word >> 9) & 511) * scale;
    out[2] = float((word >> 18) & 511) * scale;
    out[3] = 1.0f;
}

template<unsigned MantissaBits>
inline float unsigned_float(uint32_t word) {
    const uint32_t exponent = word >> MantissaBits;
    const uint32_t mantissa = word & ((1u << MantissaBits) - 1);
    if (exponent == 0) {
        const float scale = std::bit_cast<float>((113u - MantissaBits) << 23);
        return float(mantissa) * scale;
    }
    // Preserve the distinction between infinity and every nonzero NaN payload.
    return std::bit_cast<float>(((exponent == 31 ? 255u : exponent + 112u) << 23) |
                                (mantissa << (23 - MantissaBits)));
}

inline void r11g11b10(uint32_t word, float out[4]) {
    out[0] = unsigned_float<6>(word & 2047);
    out[1] = unsigned_float<6>((word >> 11) & 2047);
    out[2] = unsigned_float<5>(word >> 22);
    out[3] = 1.0f;
}

inline float half(uint16_t word) {
    const uint32_t exponent = (word >> 10) & 31, mantissa = word & 1023;
    const uint32_t sign = uint32_t(word & 0x8000) << 16;
    if (!exponent) {
        const float value = float(mantissa) * 0x1p-24f;
        return std::bit_cast<float>(std::bit_cast<uint32_t>(value) | sign);
    }
    return std::bit_cast<float>(sign | ((exponent == 31 ? 255u : exponent + 112u) << 23) | (mantissa << 13));
}

}  // namespace xs::dump_format
