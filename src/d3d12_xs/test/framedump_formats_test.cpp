#include "xs_framedump_formats.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>

using xs::dump_format::half;
using xs::dump_format::r11g11b10;
using xs::dump_format::rgb9e5;

// Evaluate the definitions in double. Tables keep the independent formula out
// of the hot loop, but the production unpacker receives every packed word.
template<unsigned MantissaBits>
static double reference(unsigned code) {
    const unsigned radix = 1u << MantissaBits;
    const unsigned exponent = code / radix, fraction = code % radix;
    if (exponent == 31)
        return fraction ? std::numeric_limits<double>::quiet_NaN() : std::numeric_limits<double>::infinity();
    if (!exponent)
        return std::ldexp(double(fraction) / radix, -14);
    return std::ldexp(1.0 + double(fraction) / radix, int(exponent) - 15);
}

static uint32_t bits(float value) { return std::bit_cast<uint32_t>(value); }

static bool matches(float actual, uint32_t expected) {
    const uint32_t word = bits(actual);
    return expected == 0x7fc00000u ? (word & 0x7fffffffu) > 0x7f800000u : word == expected;
}

int main() {
    const auto start = std::chrono::steady_clock::now();
    uint32_t rgb[32][512], rg[2048], b[1024];
    for (unsigned e = 0; e < 32; ++e)
        for (unsigned m = 0; m < 512; ++m)
            rgb[e][m] = bits(float(std::ldexp(double(m), int(e) - 24)));
    for (unsigned i = 0; i < 2048; ++i)
        rg[i] = bits(float(reference<6>(i)));
    for (unsigned i = 0; i < 1024; ++i)
        b[i] = bits(float(reference<5>(i)));

    for (uint64_t code = 0; code < (1ull << 32); ++code) {
        const auto word = uint32_t(code);
        const auto* row = rgb[code / 134217728];
        float out[4];
        rgb9e5(word, out);
        if (bits(out[0]) != row[code % 512] || bits(out[1]) != row[(code / 512) % 512] ||
            bits(out[2]) != row[(code / 262144) % 512] || bits(out[3]) != bits(1.0f)) {
            std::printf("RGB9E5 mismatch at %08x\n", word);
            return 1;
        }
        r11g11b10(word, out);
        if (!matches(out[0], rg[code % 2048]) || !matches(out[1], rg[(code / 2048) % 2048]) ||
            !matches(out[2], b[code / 4194304]) || bits(out[3]) != bits(1.0f)) {
            std::printf("R11G11B10 mismatch at %08x\n", word);
            return 1;
        }
    }
    for (unsigned code = 0; code < 65536; ++code) {
        const double magnitude = reference<10>(code % 32768);
        const float expected = float(code < 32768 ? magnitude : -magnitude);
        if (!matches(half(uint16_t(code)), std::isnan(expected) ? 0x7fc00000u : bits(expected))) {
            std::printf("binary16 mismatch at %04x\n", code);
            return 1;
        }
    }
    std::printf("framedump formats: 4294967296 encodings each for RGB9E5 and R11G11B10, 65536 binary16, passed in %.2f s\n",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
}
