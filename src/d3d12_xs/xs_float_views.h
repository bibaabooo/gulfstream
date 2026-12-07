#pragma once
#include "xs.h"
#include <algorithm>

namespace xs {
// Decoded: float views whose conversion D3D bounds but does not fix to the bit (sRGB, BC1-5; audit F4 of gtwins)
// Unorm8 (vol32): a backed R8G8B8A8_UNORM Texture3D UAV, exact through the shader's 8-bit UNORM selector (xl_unorm_8888)
// TitleNull (srvfix): the title's own null SRV (CreateShaderResourceView without a resource). The console reads 0s through
// it ("Direct3D 11-like null binding behavior"), the host's null descriptor too, whatever the view's format and whatever
// the declaration: a load or sample gives the bits 0 in the float class and in the integer class alike. So such an
// entry matches either channel class (typed_views_ok, typed_execute_check); its TypedUint / TypedFloat bits stay those
// of its format (copies, diagnostics). Never set for a null the LAYER wrote in place of a title resource (there the
// console would read the resource): those keep their R32_UINT stand-in class. Nor (srvfix2 S4) for a title null without
// a description, of an acceleration structure, or with a channel forced to 1 (xs_device.cpp title_null_reads_zero).
enum ViewPlane : unsigned { Float2DSrv, Float3DUav, TypedUint, TypedFloat, ExactStore, Unorm10, UnormUav, Decoded, Unorm8,
                            TitleNull, ViewPlaneCount };
inline size_t view_plane_bytes(uint32_t entries) {
    return ((size_t(entries) + 63) / 64) * sizeof(uint64_t) * ViewPlaneCount;
}
inline uint64_t view_class_mismatches(uint64_t floats, uint64_t uints, uint64_t want_floats,
                                      uint64_t want_uints, uint64_t twins = 0) {
    const uint64_t expected = want_floats | want_uints | twins;
    return (expected & ~(floats ^ uints)) | (want_floats & uints) | (want_uints & floats);
}
// Snapshot only the channel evidence the dispatch check needs. Ordinary descriptor
// copies move it with their source, including the copies the title makes inline.
inline uint64_t view_plane_mask(const std::atomic<uint64_t>* words, uint32_t count, uint32_t first, unsigned plane) {
    if (!words || first >= count) return 0;
    const unsigned shift = first & 63;
    const auto* word = words + plane * ((size_t(count) + 63) / 64) + first / 64;
    uint64_t mask = word->load(std::memory_order_relaxed) >> shift;
    if (shift && count - first > 64 - shift)
        mask |= word[1].load(std::memory_order_relaxed) << (64 - shift);
    return mask;
}
inline uint64_t float_view_mask(const DescriptorHeap* heap, uint32_t first, unsigned plane = Float2DSrv) {
    return heap ? view_plane_mask(heap->float_views, heap->count, first, plane) : 0;
}
inline void write_view_plane(std::atomic<uint64_t>* words, uint32_t extent, uint32_t index, uint32_t count,
                             uint64_t bits, unsigned plane) {
    if (!words || index >= extent) return;
    count = (std::min)(count, extent - index);
    while (count) {
        unsigned start = index & 63, n = (std::min)(count, 64u - start);
        uint64_t mask = (n == 64 ? ~0ull : (1ull << n) - 1) << start;
        auto& dst = words[plane * ((size_t(extent) + 63) / 64) + index / 64];
        uint64_t old = dst.load(std::memory_order_relaxed);
        const uint64_t value = (bits << start) & mask;
        while ((old & mask) != value && !dst.compare_exchange_weak(old, (old & ~mask) | value, std::memory_order_relaxed)) {}
        bits = n == 64 ? 0 : bits >> n;
        count -= n;
        index += n;
    }
}
inline void write_float_plane(DescriptorHeap* heap, uint32_t index, uint32_t count, uint64_t bits, unsigned plane) {
    if (heap) write_view_plane(heap->float_views, heap->count, index, count, bits, plane);
}
// Eight descriptor format bytes per atomic word. Reserved values carry exact,
// backed Texture2D format and view-kind evidence across copies and bind rings.
constexpr uint8_t kPackedAtomicUav = 255;
constexpr uint8_t kR32UintSrv = 254;
constexpr uint8_t kR32UintUav = 253;
// vol32 (a diagnostic byte, no proof of its own): a null UAV the layer wrote in place of a title view it could not make
// (no host object, a format or plane the host cannot use). Before, it read as R32_UINT (null_uav_desc's format) and
// hid among the title's own null R32_UINT volumes in "no backed Texture3D view proven". (The title's own null views keep
// their DXGI format byte; their proof is the ExactStore bit, xs_device.cpp note_uav_channels.)
constexpr uint8_t kLayerNullUav = 252;
inline size_t volume_format_bytes(uint32_t entries) { return ((size_t(entries) + 7) / 8) * sizeof(uint64_t); }
// Diagnostic snapshot. The view planes provide the admission proof.
inline uint64_t volume_formats_at(const DescriptorHeap* heap, uint32_t first) {
    return view_plane_mask(heap->volume_formats, heap->count * 8, first * 8, 0);
}
inline void copy_volume_formats(std::atomic<uint64_t>* dest, uint32_t extent, uint32_t first,
                                const DescriptorHeap* source, uint32_t start, uint32_t count) {
    if (!dest) return;
    for (uint32_t at = 0; at < count; at += 8)
        write_view_plane(dest, extent * 8, (first + at) * 8, (std::min)(8u, count - at) * 8,
                         source ? volume_formats_at(source, start + at) : 0, 0);
}
inline void write_float_bits(DescriptorHeap* heap, uint32_t index, uint32_t count, uint64_t inputs = 0, uint64_t outputs = 0,
                             uint64_t uints = 0, uint64_t floats = 0, uint64_t exact = 0,
                             uint64_t packed = 0, uint64_t unorm = 0, bool copy_formats = false, uint64_t decoded = 0,
                             uint64_t unorm8 = 0, uint64_t title_null = 0) {
    // Withdraw the packing proof and the title-null mark before replacing the class. Publish them last.
    write_float_plane(heap, index, count, 0, ExactStore);
    write_float_plane(heap, index, count, 0, TitleNull);
    if (heap && !copy_formats) copy_volume_formats(heap->volume_formats, heap->count, index, nullptr, 0, count);
    write_float_plane(heap, index, count, inputs, Float2DSrv);
    write_float_plane(heap, index, count, outputs, Float3DUav);
    write_float_plane(heap, index, count, uints, TypedUint);
    write_float_plane(heap, index, count, decoded, Decoded);  // before TypedFloat: a reader that sees the float class sees Decoded (audit N2)
    write_float_plane(heap, index, count, floats, TypedFloat);
    write_float_plane(heap, index, count, packed, Unorm10);
    write_float_plane(heap, index, count, unorm, UnormUav);
    write_float_plane(heap, index, count, unorm8, Unorm8);
    if (exact)
        write_float_plane(heap, index, count, exact & ~inputs & (uints ^ floats) & ~((packed | unorm8) & ~floats), ExactStore);
    if (title_null) write_float_plane(heap, index, count, title_null, TitleNull);
}
// srvfix: the classes a check compares, with the title's null SRVs among `any` taking the class the program wants (a float
// one for a twin: its float arm reads 0 as its integer arm would).
inline void title_null_classes(uint64_t any, uint64_t want_floats, uint64_t& floats, uint64_t& uints) {
    if (!any) return;
    const uint64_t as_float = any & want_floats;
    floats = (floats & ~any) | as_float;
    uints = (uints & ~any) | (any & ~as_float);
}
} // namespace xs
