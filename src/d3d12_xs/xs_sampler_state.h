#pragma once

#include <cstdint>
#include <windows.h>

namespace xs {

enum class SamplerClass : uint8_t { Ordinary, AnisoApiEquivalent, VolumeSdk };
struct SamplerStateCheck {
    const char* refusal = nullptr;
    SamplerClass kind = SamplerClass::Ordinary;
};

inline bool sampler_aniso_equiv_enabled() {
    static const bool enabled = [] {
        char value[2]{};
        return GetEnvironmentVariableA("XS_SAMPLER_ANISO_EQUIV", value, sizeof value) != 1 || value[0] != '0';
    }();
    return enabled;
}

inline SamplerStateCheck check_immediate_sampler(const uint32_t w[4], bool samples_3d, bool comparison) {
    const uint32_t min_filter = w[2] >> 22 & 3, mag = w[2] >> 20 & 3;
    const uint32_t mip = w[2] >> 26 & 3, z = w[2] >> 24 & 3;
    const bool aniso = min_filter >= 2 || mag >= 2;
    // SDK cook of MIN_MAG_MIP_POINT, clamp on U/V/W, LOD 0..12.
    // Z_FILTER=0 uses the ordinary API filter along the third axis too.
    const bool point_volume = !comparison && w[0] == 0x92 && w[1] == 0x00c00000 &&
                              w[2] == 0x14000000 && w[3] == 0;
    if (samples_3d && !point_volume && (z || min_filter != 1 || mag != 1 || (mip != 1 && mip != 2)))
        return {"constant Texture3D sampler uses unproven Z or XY/mip filtering"};
    if (w[0] & (1u << 15)) return {"constant sampler uses unnormalized coordinates"};
    if (w[0] & (3u << 29)) return {"constant sampler uses unproven reduction mode"};
    if (w[0] & ((1u << 20) | (1u << 31))) return {"constant sampler uses console degamma controls"};
    if (w[0] & ((1u << 19) | (1u << 27))) return {"constant sampler uses console coordinate truncation"};
    if (w[2] & 0x000fc000u) return {"constant sampler uses secondary LOD bias"};
    if (w[2] & (1u << 30)) return {"constant sampler uses sparse-texture zero blending"};
    if (w[2] & (1u << 29)) return {"constant sampler uses unproven anisotropic override"};
    // The ordinary SDK and recorded profiles use linear XY and mip filtering.
    // The recorded threshold/performance settings tune anisotropic selection,
    // which the D3D12 sampler leaves to the implementation.
    uint32_t word0_mask = 0x100071ffu;
    uint32_t word1_mask = 0x00ffffffu;
    if (aniso) {
        const uint32_t ratio = w[0] >> 9 & 7, threshold = w[0] >> 16 & 7;
        const uint32_t perf_mip = w[1] >> 24 & 15;
        if (min_filter != 3 || mag != 3 || mip != 2 || ratio > 4 ||
            (threshold && threshold != (ratio >> 1)) || (perf_mip && perf_mip != ratio + 6))
            return {"constant sampler uses unproven anisotropic filter or tuning"};
        word0_mask |= 0x00070e00u; // MAX_ANISO_RATIO and ANISO_THRESHOLD
        word1_mask |= 0x0f000000u; // anisotropic PERF_MIP profile
    }
    if (w[1] & ~word1_mask) return {"constant sampler uses unproven mip or Z performance controls"};
    if ((w[0] & ~word0_mask) || (w[2] & ~0x1ff03fffu))
        return {"constant sampler uses unproven RDNA tuning or reserved flags"};
    // Bit 28 of word 0 (DISABLE_CUBE_WRAP) only matters to cube samples, and the
    // translator refuses a cube sample through a constant sampler that sets it
    // (translator 54). Non-volume samples ignore Z_FILTER. The volume form above
    // is the SDK's ordinary D3D12 mapping.
    for (unsigned shift = 0; shift <= 6; shift += 3) {
        const uint32_t address = w[0] >> shift & 7;
        if (address > 3 && address != 6) return {"constant sampler uses unproven RDNA address mode"};
    }
    if ((w[3] >> 30) == 3) return {"constant sampler uses a custom border colour table"};
    if (w[3] & 0x3ffff000u) return {"constant sampler uses unproven border word flags"};
    const uint32_t min_lod = w[1] & 0xfff, max_lod = w[1] >> 12 & 0xfff;
    const float bias = (float)((int32_t)(w[2] << 18) >> 18) / 256.0f;
    if (mip == 3) return {"constant sampler uses unproven RDNA mip filter"};
    if (min_lod > max_lod || max_lod == 0xfff || (!mip && min_lod))
        return {"constant sampler uses unproven RDNA LOD bounds"};
    if (mip == 1 && !(w[2] & (1u << 28)) && ((min_lod | max_lod) & 0xff))
        return {"constant sampler needs a point-mip clamp ordering proof"};
    if (bias < D3D12_MIP_LOD_BIAS_MIN || bias > D3D12_MIP_LOD_BIAS_MAX)
        return {"constant sampler LOD bias exceeds the host range"};
    if (aniso && !sampler_aniso_equiv_enabled())
        return {"constant sampler anisotropic API equivalence disabled (XS_SAMPLER_ANISO_EQUIV=0)"};
    return {nullptr, aniso ? SamplerClass::AnisoApiEquivalent :
                     samples_3d ? SamplerClass::VolumeSdk : SamplerClass::Ordinary};
}

inline const char* sampler_class_name(SamplerClass kind) {
    switch (kind) {
    case SamplerClass::AnisoApiEquivalent: return "anisotropic_api_equivalent";
    case SamplerClass::VolumeSdk: return "volume_sdk";
    default: return "accepted";
    }
}

}  // namespace xs
