#pragma once
#include "xs.h"
#include "xs_range.h"
#include "xshader.h"

// Dword views (translator 118, branch nullview; README.md "Dword views"). Every title buffer view a translation reads
// as dwords (kind 11: constant buffer views, structured views with or without a counter, raw views, R32_TYPELESS
// views) is written as a STRUCTURED host view of stride 4, Format UNKNOWN, no flags, the default component mapping,
// starting at the title view's exact byte (the span rule: xs_range.h dword_span). The translation declares such a
// binding (RW)StructuredBuffer<uint> (or <int>); declared stride 4 = bound stride 4, so the access is defined (a raw
// declaration on a structured view was not, and read truncated on the RTX 5080: claude-nullview GATE-fable.md B).
// A translation of an older version (ByteAddressBuffer) must never be bound to these views: the stage cache is keyed
// by the translator version, and this module writes dword views only for 118 on (the lock below; gate M5).
namespace xs {
static_assert(kTranslatorVersion >= 118, "the device writes dword views (stride-4 structured); translations before 118 "
                                         "declare ByteAddressBuffer and must not meet them");

// The predicate "a view the translations read as dwords": a buffer view, Format UNKNOWN, stride 4 (replaces every test
// of D3D12_BUFFER_*_FLAG_RAW that meant "the translation's buffer view").
inline bool dword_view(host::D3D12_SRV_DIMENSION dimension, host::DXGI_FORMAT format, UINT stride) {
    return dimension == host::D3D12_SRV_DIMENSION_BUFFER && format == host::DXGI_FORMAT_UNKNOWN && stride == 4;
}
inline bool dword_view(const host::D3D12_SHADER_RESOURCE_VIEW_DESC& d) {
    return dword_view(d.ViewDimension, d.Format, d.Buffer.StructureByteStride);
}
inline bool dword_view(const host::D3D12_UNORDERED_ACCESS_VIEW_DESC& d) {
    return d.ViewDimension == host::D3D12_UAV_DIMENSION_BUFFER && d.Format == host::DXGI_FORMAT_UNKNOWN &&
           d.Buffer.StructureByteStride == 4;
}
inline void dword_srv_desc(host::D3D12_SHADER_RESOURCE_VIEW_DESC* d, const DwordView& v) {
    memset(d, 0, sizeof *d);
    d->ViewDimension = host::D3D12_SRV_DIMENSION_BUFFER;
    d->Format = host::DXGI_FORMAT_UNKNOWN;
    d->Shader4ComponentMapping = 0x1688;   // D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING (a raw read has no swizzle: S3)
    d->Buffer.FirstElement = v.first;
    d->Buffer.NumElements = v.count;
    d->Buffer.StructureByteStride = 4;
}
inline void dword_uav_desc(host::D3D12_UNORDERED_ACCESS_VIEW_DESC* d, const DwordView& v) {
    memset(d, 0, sizeof *d);
    d->ViewDimension = host::D3D12_UAV_DIMENSION_BUFFER;
    d->Format = host::DXGI_FORMAT_UNKNOWN;
    d->Buffer.FirstElement = v.first;
    d->Buffer.NumElements = v.count;
    d->Buffer.StructureByteStride = 4;
}
// Null stand-ins for a title view of a dword kind: valid with NumElements 0 (SRV) and 1 (UAV), as the typed null views
// before (GATE-fable.md F: 0 debug-layer messages, reads 0, stores and atomics no-ops, on WARP and the RTX 5080).
inline void null_dword_srv(host::D3D12_SHADER_RESOURCE_VIEW_DESC* d) {
    dword_srv_desc(d, DwordView{});
}
inline void null_dword_uav(host::D3D12_UNORDERED_ACCESS_VIEW_DESC* d) {
    DwordView v;
    v.count = 1;
    dword_uav_desc(d, v);
}
// What a title buffer view becomes, from the title's own description alone (README.md "Dword views", the table).
enum DwordOrigin : uint8_t { kDwordCbv, kDwordStructured, kDwordRaw, kDwordTypeless, kDwordAlias, kDwordNull, kDwordOrigins,
                             kDwordTyped = 0xff };
inline DwordOrigin dword_origin(UINT stride, UINT flags_raw, host::DXGI_FORMAT host_format) {
    if (stride) return kDwordStructured;
    if (flags_raw) return kDwordRaw;
    if (host_format == host::DXGI_FORMAT_R32_TYPELESS) return kDwordTypeless;
    return kDwordTyped;
}
} // namespace xs
