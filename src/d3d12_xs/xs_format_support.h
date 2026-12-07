#pragma once
#include "xs_headers.h"

namespace xs {
enum ViewKind { V_SRV, V_UAV, V_RTV, V_DSV };
inline uint8_t view_support(const host::D3D12_FEATURE_DATA_FORMAT_SUPPORT& f) {
    const unsigned s = (unsigned)f.Support1;
    uint8_t bits = 0;
    if (s & (host::D3D12_FORMAT_SUPPORT1_SHADER_LOAD | host::D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE |
             host::D3D12_FORMAT_SUPPORT1_BUFFER))
        bits |= 1 << V_SRV;
    if ((s & host::D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) &&
        (f.Support2 & host::D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
        bits |= 1 << V_UAV;
    if (s & host::D3D12_FORMAT_SUPPORT1_RENDER_TARGET)
        bits |= 1 << V_RTV;
    if (s & host::D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL)
        bits |= 1 << V_DSV;
    return bits;
}
// Classify the host view's typed channels, including the typed component of
// a depth/stencil plane. Signed formats require an int declaration.
// Float views whose load result D3D bounds but does not fix to the bit: the sRGB decode (0.5 ULP on the sRGB side)
// and the BC1-5 decoders (BC7 only in its sRGB form, for the sRGB step; audit N1). Loaded through a graphics channel-class twin's float arm they are served and counted as the
// conversion "sRGB or BC1-5 decode not bit-exact" (XL_UNEMULATED_CONVERT=refuse refuses them by name; audit F4).
inline bool decoded_float_format(host::DXGI_FORMAT format) {
    switch (format) {
    case host::DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case host::DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case host::DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case host::DXGI_FORMAT_BC1_UNORM: case host::DXGI_FORMAT_BC1_UNORM_SRGB:
    case host::DXGI_FORMAT_BC2_UNORM: case host::DXGI_FORMAT_BC2_UNORM_SRGB: case host::DXGI_FORMAT_BC3_UNORM:
    case host::DXGI_FORMAT_BC3_UNORM_SRGB: case host::DXGI_FORMAT_BC4_UNORM: case host::DXGI_FORMAT_BC4_SNORM:
    case host::DXGI_FORMAT_BC5_UNORM: case host::DXGI_FORMAT_BC5_SNORM: case host::DXGI_FORMAT_BC7_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}
inline int known_float_channels(host::DXGI_FORMAT format) {
    switch (format) {
    case host::DXGI_FORMAT_R32G32B32A32_FLOAT:
    case host::DXGI_FORMAT_R32G32B32_FLOAT:
    case host::DXGI_FORMAT_R16G16B16A16_FLOAT:
    case host::DXGI_FORMAT_R16G16B16A16_UNORM:
    case host::DXGI_FORMAT_R16G16B16A16_SNORM:
    case host::DXGI_FORMAT_R32G32_FLOAT:
    case host::DXGI_FORMAT_R10G10B10A2_UNORM:
    case host::DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case host::DXGI_FORMAT_R11G11B10_FLOAT:
    case host::DXGI_FORMAT_R8G8B8A8_UNORM:
    case host::DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case host::DXGI_FORMAT_R8G8B8A8_SNORM:
    case host::DXGI_FORMAT_R16G16_FLOAT:
    case host::DXGI_FORMAT_R16G16_UNORM:
    case host::DXGI_FORMAT_R16G16_SNORM:
    case host::DXGI_FORMAT_R32_FLOAT:
    case host::DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case host::DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case host::DXGI_FORMAT_R8G8_UNORM:
    case host::DXGI_FORMAT_R8G8_SNORM:
    case host::DXGI_FORMAT_R16_FLOAT:
    case host::DXGI_FORMAT_R16_UNORM:
    case host::DXGI_FORMAT_R16_SNORM:
    case host::DXGI_FORMAT_R8_UNORM:
    case host::DXGI_FORMAT_R8_SNORM:
    case host::DXGI_FORMAT_BC1_UNORM:
    case host::DXGI_FORMAT_BC1_UNORM_SRGB:
    case host::DXGI_FORMAT_BC2_UNORM:
    case host::DXGI_FORMAT_BC2_UNORM_SRGB:
    case host::DXGI_FORMAT_BC3_UNORM:
    case host::DXGI_FORMAT_BC3_UNORM_SRGB:
    case host::DXGI_FORMAT_BC4_UNORM:
    case host::DXGI_FORMAT_BC4_SNORM:
    case host::DXGI_FORMAT_BC5_UNORM:
    case host::DXGI_FORMAT_BC5_SNORM:
    case host::DXGI_FORMAT_BC6H_SF16:
    case host::DXGI_FORMAT_BC6H_UF16:
    case host::DXGI_FORMAT_BC7_UNORM:
    case host::DXGI_FORMAT_BC7_UNORM_SRGB:
    case host::DXGI_FORMAT_B8G8R8A8_UNORM:
    case host::DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case host::DXGI_FORMAT_B8G8R8X8_UNORM:
    case host::DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case host::DXGI_FORMAT_A8_UNORM:
    case host::DXGI_FORMAT_R1_UNORM:
    case host::DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    case host::DXGI_FORMAT_B5G6R5_UNORM:
    case host::DXGI_FORMAT_B5G5R5A1_UNORM:
    case host::DXGI_FORMAT_B4G4R4A4_UNORM:
        return 1;
    case host::DXGI_FORMAT_R32G32B32A32_UINT:
    case host::DXGI_FORMAT_R32G32B32_UINT:
    case host::DXGI_FORMAT_R16G16B16A16_UINT:
    case host::DXGI_FORMAT_R32G32_UINT:
    case host::DXGI_FORMAT_R10G10B10A2_UINT:
    case host::DXGI_FORMAT_R8G8B8A8_UINT:
    case host::DXGI_FORMAT_R16G16_UINT:
    case host::DXGI_FORMAT_R32_UINT:
    case host::DXGI_FORMAT_R8G8_UINT:
    case host::DXGI_FORMAT_R16_UINT:
    case host::DXGI_FORMAT_R8_UINT:
    case host::DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case host::DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return 0;
    default:
        return -1;
    }
}
inline bool exact_volume_format(host::DXGI_FORMAT f) {
    switch (f) {
    case host::DXGI_FORMAT_R32_UINT: case host::DXGI_FORMAT_R32G32_UINT: case host::DXGI_FORMAT_R32G32B32A32_UINT:
    // Typed UINT narrowing saturates in D3D (functional spec 3.2.3.13, 22.4.9) and on PC GFX10.3 (1002:13c0).
    // The Scarlett conversion still needs a console measurement.
    case host::DXGI_FORMAT_R8_UINT:
    case host::DXGI_FORMAT_R32_FLOAT: case host::DXGI_FORMAT_R32G32_FLOAT:
    case host::DXGI_FORMAT_R32G32B32_FLOAT: case host::DXGI_FORMAT_R32G32B32A32_FLOAT:
    case host::DXGI_FORMAT_R11G11B10_FLOAT: case host::DXGI_FORMAT_R10G10B10A2_UNORM:
    // binary32 -> half by the view (f16vol): every one of the 2^32 words gives the same half on the RTX 5080 and on PC
    // GFX10.3 (1002:13c0, IMAGE_STORE with the descriptor's conversion, the console's path), Texture3D and Texture2D:
    // toward zero (functional spec 3.2.2), finite overflow to +-65504, NaN payload truncated (test\f16store_test.cpp).
    // The Scarlett conversion itself still needs a console measurement.
    case host::DXGI_FORMAT_R16G16B16A16_FLOAT:
    // R16_FLOAT (nullview fix, 2026-12-05): the same conversion through a one-channel view (the translator's float4 store,
    // channel 0 kept): all 2^32 words give the same half on the RTX 5080 and on PC GFX10.3, Texture3D and Texture2D, and
    // every d16 half comes back (f16store_test --format r16f; build.cmd runs the listed set and the RNE control). The
    // deferred lighting's volume stores (keys 23645965ef1c8696 and five more) bind it.
    case host::DXGI_FORMAT_R16_FLOAT: return true;
    default: return false;
    }
}
inline const char* volume_format_name(unsigned format) {
#define XS_DXGI(name) case host::DXGI_FORMAT_##name: return "DXGI_FORMAT_" #name
    switch (format) {
    XS_DXGI(UNKNOWN);
    XS_DXGI(R32G32B32A32_FLOAT); XS_DXGI(R32G32B32A32_UINT); XS_DXGI(R32G32B32A32_SINT);
    XS_DXGI(R32G32B32_FLOAT); XS_DXGI(R32G32B32_UINT); XS_DXGI(R32G32B32_SINT);
    XS_DXGI(R16G16B16A16_FLOAT); XS_DXGI(R16G16B16A16_UNORM); XS_DXGI(R16G16B16A16_SNORM);
    XS_DXGI(R16G16B16A16_UINT); XS_DXGI(R16G16B16A16_SINT);
    XS_DXGI(R32G32_FLOAT); XS_DXGI(R32G32_UINT); XS_DXGI(R32G32_SINT);
    XS_DXGI(R10G10B10A2_UNORM); XS_DXGI(R10G10B10A2_UINT); XS_DXGI(R11G11B10_FLOAT);
    XS_DXGI(R8G8B8A8_UNORM); XS_DXGI(R8G8B8A8_UNORM_SRGB); XS_DXGI(R8G8B8A8_SNORM);
    XS_DXGI(R8G8B8A8_UINT); XS_DXGI(R8G8B8A8_SINT);
    XS_DXGI(R16G16_FLOAT); XS_DXGI(R16G16_UNORM); XS_DXGI(R16G16_SNORM); XS_DXGI(R16G16_UINT); XS_DXGI(R16G16_SINT);
    XS_DXGI(R32_FLOAT); XS_DXGI(R32_UINT); XS_DXGI(R32_SINT);
    XS_DXGI(R8G8_UNORM); XS_DXGI(R8G8_SNORM); XS_DXGI(R8G8_UINT); XS_DXGI(R8G8_SINT);
    XS_DXGI(R16_FLOAT); XS_DXGI(R16_UNORM); XS_DXGI(R16_SNORM); XS_DXGI(R16_UINT); XS_DXGI(R16_SINT);
    XS_DXGI(R8_UNORM); XS_DXGI(R8_SNORM); XS_DXGI(R8_UINT); XS_DXGI(R8_SINT); XS_DXGI(A8_UNORM);
    XS_DXGI(R9G9B9E5_SHAREDEXP); XS_DXGI(B8G8R8A8_UNORM); XS_DXGI(B8G8R8X8_UNORM);
    case 252: return "a null view the layer wrote for a title resource";   // (kLayerNullUav, xs_float_views.h)
    default: return "DXGI_FORMAT";
    }
#undef XS_DXGI
}
inline bool unorm_store_format(host::DXGI_FORMAT f) {
    switch (f) {
    case host::DXGI_FORMAT_R8_UNORM: case host::DXGI_FORMAT_R8G8_UNORM:
    case host::DXGI_FORMAT_R8G8B8A8_UNORM: case host::DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case host::DXGI_FORMAT_R16_UNORM: case host::DXGI_FORMAT_R16G16_UNORM:
    case host::DXGI_FORMAT_R16G16B16A16_UNORM: case host::DXGI_FORMAT_R10G10B10A2_UNORM:
    case host::DXGI_FORMAT_B8G8R8A8_UNORM: case host::DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case host::DXGI_FORMAT_B8G8R8X8_UNORM: case host::DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case host::DXGI_FORMAT_B5G6R5_UNORM: case host::DXGI_FORMAT_B5G5R5A1_UNORM:
    case host::DXGI_FORMAT_B4G4R4A4_UNORM: case host::DXGI_FORMAT_A8_UNORM:
    case host::DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM: return true;
    default: return false;
    }
}
inline bool rtv_converts(const host::D3D12_RT_FORMAT_ARRAY& targets, const host::D3D12_BLEND_DESC& blend) {
    for (unsigned i = 0; i < targets.NumRenderTargets; ++i) {
        if (!blend.RenderTarget[blend.IndependentBlendEnable ? i : 0].RenderTargetWriteMask) continue;
        switch (targets.RTFormats[i]) {
        case host::DXGI_FORMAT_UNKNOWN: case host::DXGI_FORMAT_R32_FLOAT: case host::DXGI_FORMAT_R32_UINT:
        case host::DXGI_FORMAT_R32_SINT: case host::DXGI_FORMAT_R32G32_FLOAT: case host::DXGI_FORMAT_R32G32_UINT:
        case host::DXGI_FORMAT_R32G32_SINT: case host::DXGI_FORMAT_R32G32B32_FLOAT:
        case host::DXGI_FORMAT_R32G32B32_UINT: case host::DXGI_FORMAT_R32G32B32_SINT:
        case host::DXGI_FORMAT_R32G32B32A32_FLOAT: case host::DXGI_FORMAT_R32G32B32A32_UINT:
        case host::DXGI_FORMAT_R32G32B32A32_SINT: break;
        default: return true;
        }
    }
    return false;
}
} // namespace xs
