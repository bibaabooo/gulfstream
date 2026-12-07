#pragma once
#include <cstdint>

namespace xs {
inline uint32_t descriptor_span(uint32_t end, uint32_t index, uint32_t count) {
    return index >= end ? 0 : count < end - index ? count : end - index;
}

// All offsets are relative to the title resource. Host buffers may contain many title resources.
// Check before adding the placement offset or multiplying by the element size.
inline bool buffer_view_range(uint64_t title_bytes, uint64_t host_bytes, uint64_t offset, uint32_t element, uint32_t count,
                              bool raw, uint64_t* first) {
    if (!element || !count || offset % element || offset > host_bytes)
        return false;
    uint64_t limit = host_bytes - offset;
    if (limit > title_bytes)
        limit = title_bytes;
    const uint64_t elements = limit / element;
    if (*first > elements || count > elements - *first)
        return false;
    const uint64_t placed = offset / element + *first;
    if (raw && (placed & 3))
        return false;
    *first = placed;
    return true;
}

// Dword views (translator 118, nullview; src\d3d12_xs\README.md "Dword views"). Every buffer view a translation reads
// raw (constant buffer views, structured views with or without a counter, raw views, R32_TYPELESS views) is written as a
// STRUCTURED host view of stride 4 that starts at the title view's exact byte: D3D12 asks a structured view to start on
// a multiple of its stride only, so stride 4 takes every 4-byte address (raw views need 16 bytes; the runtime removes
// the device for one that does not start there). The rule, in this order (the reasons are counted by the device):
//   1. a start that is not on 4 bytes: null view ("not on 4 bytes"; the console's raw accesses mask the FINAL address,
//      so a view off 4 bytes has no dword form);
//   2. fewer than 4 bytes: null view ("no elements": a host view of 0 elements removes the device);
//   3. past the host buffer: null view (as before; the caller checks its region and title resource first);
//   4. bytes % 4: the view covers floor(bytes / 4) dwords (a dword at byte a is in range on the console iff a + 4 <=
//      bytes); counted as a "tail", the view is written;
//   5. more than UINT32_MAX dwords, or more than 0x3fffffff for a view that is not structured (the console's byte count
//      of a raw or constant buffer view could not hold it): null view ("4 GiB or more");
//   6. else the view: FirstElement = start / 4, NumElements = dwords.
// Pure (no host calls): the device, the alias (xs_alias.cpp) and the benches (src\shader\gpu_test.cpp, gfx_test.cpp)
// use this one rule; test\hang_bounds_test.cpp checks it rule by rule.
enum class DwordSpan : uint8_t { Ok, NotOn4, NoElements, Extent, Huge };
struct DwordView {
    uint64_t first = 0;   // in dwords from the host buffer's start
    uint32_t count = 0;   // dwords
    bool tail = false;    // bytes % 4 != 0 (rule 4)
};
inline DwordSpan dword_span(uint64_t start, uint64_t bytes, uint64_t host_bytes, bool structured, DwordView* out) {
    if (start % 4) return DwordSpan::NotOn4;
    if (bytes / 4 == 0) return DwordSpan::NoElements;
    if (start > host_bytes || bytes > host_bytes - start) return DwordSpan::Extent;
    const uint64_t dwords = bytes / 4;
    if (dwords > UINT32_MAX || (!structured && dwords > 0x3fffffffull)) return DwordSpan::Huge;
    out->first = start / 4;
    out->count = uint32_t(dwords);
    out->tail = (bytes % 4) != 0;
    return DwordSpan::Ok;
}
// The same for a view of a created buffer resource: `offset` is the resource's byte offset in its host buffer, `first`
// and `count` the view's elements of `element` bytes (the stride, or 4 for raw and typeless views), `title_bytes` the
// resource's own width (a view past it reads the next title allocation: Extent, as buffer_view_range). Overflow-safe.
inline DwordSpan dword_view_range(uint64_t title_bytes, uint64_t host_bytes, uint64_t offset, uint32_t element,
                                  uint64_t first, uint64_t count, bool structured, DwordView* out) {
    if (!element) return DwordSpan::Extent;
    if (first > title_bytes / element) return DwordSpan::Extent;
    const uint64_t at = first * element;
    if (count > (title_bytes - at) / element) return DwordSpan::Extent;
    if (offset > UINT64_MAX - at) return DwordSpan::Extent;
    return dword_span(offset + at, count * element, host_bytes, structured, out);
}
inline const char* dword_span_reason(DwordSpan s) {
    switch (s) {
    case DwordSpan::Ok: return "a dword view";
    case DwordSpan::NotOn4: return "not on 4 bytes";
    case DwordSpan::NoElements: return "no elements";
    case DwordSpan::Extent: return "past its host buffer or title resource";
    case DwordSpan::Huge: return "4 GiB or more";
    }
    return "?";
}

inline bool argument_range(uint64_t title_bytes, uint64_t host_bytes, uint64_t placement, uint64_t offset, uint32_t count,
                           uint32_t stride) {
    if (!stride || (offset & 3) || placement > host_bytes || offset > host_bytes - placement || offset > title_bytes)
        return false;
    const uint64_t needed = uint64_t(count) * stride;
    return needed <= title_bytes - offset && needed <= host_bytes - placement - offset;
}

} // namespace xs
