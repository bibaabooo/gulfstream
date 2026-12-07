// Castable formats of GPU-written textures (translator 66 / hdrprod; shared by d3d12_xs and xshader_gputest, which
// proves the list on the GPU: --r9e5-proof).
//
// The console views a texture's bytes in any format of the same size per texel. The host only within a format family,
// or in the formats listed when the resource is made (format list casting: CreatePlacedResource2 /
// CreateReservedResource2 / CreateCommittedResource3, NumCastableFormats; across families it needs
// D3D12_OPTIONS12.RelaxedFormatCastingSupported). The title writes R9G9B9E5_SHAREDEXP texels with integer stores into
// R32_UINT textures (the HDR producer e7c9a221c8ed1615, root 1 entry 19, packs them with integer instructions) and reads
// them back through R9G9B9E5_SHAREDEXP views: without a list those views were null (xs_texture.cpp texture_view,
// "targets in another format"). So an R32-family texture with unordered access is made castable to the R32 formats
// and R9G9B9E5_SHAREDEXP (exact: the view decodes the same 32 bits; the proof decodes all 2^32 of them).
// Plain unsigned numbers (the DXGI_FORMAT values): the module's host:: names and the system header's are the same.
#pragma once

namespace xs_cast {

constexpr unsigned kR32Typeless = 39, kR32Float = 41, kR32Uint = 42, kR32Sint = 43, kR9G9B9E5 = 67;
constexpr unsigned kMaxCastable = 4;

inline bool r32_family(unsigned format) {
    return format == kR32Typeless || format == kR32Float || format == kR32Uint || format == kR32Sint;
}

// The castable list of a host texture: its count (0: none). dimension: D3D12_RESOURCE_DIMENSION (2..4 textures);
// flags: the host's D3D12_RESOURCE_FLAGS (0x2 depth-stencil, 0x4 unordered access).
inline unsigned castable_list(unsigned format, unsigned flags, unsigned dimension, unsigned out[kMaxCastable]) {
    if (dimension < 2 || dimension > 4 || !(flags & 0x4) || (flags & 0x2) || !r32_family(format)) return 0;
    out[0] = kR32Float, out[1] = kR32Uint, out[2] = kR32Sint, out[3] = kR9G9B9E5;
    return 4;
}

// May a view of format `view` show a texture of format `own` that was made with castable_list's formats?
inline bool castable_view(unsigned view, unsigned own) { return view == kR9G9B9E5 && r32_family(own); }

}  // namespace xs_cast
