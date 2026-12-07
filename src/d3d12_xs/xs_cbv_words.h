#pragma once
#include "xs_headers.h"
namespace xs {
// Only these 16 bytes belong to the inline view. Following bytes may already have another owner.
struct CbvWords {
    uint64_t address, size;
};
inline bool native_cbv(const uint32_t* w) {
    return w[3] == (D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT >> 32) &&
           (w[1] >> 16) == (D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE >> 48);
}
inline CbvWords cbv_value(const uint32_t* w) {
    CbvWords v;
    memcpy(&v, w, sizeof(v));
    return v;
}
struct CbvCacheSlot {
    CbvWords value;
    uint32_t index, generation;
};
inline bool cbv_current(const CbvCacheSlot& cached, CbvWords value, uint32_t index, uint32_t generation) {
    return cached.index == index && cached.generation == generation &&
           cached.value.address == value.address && cached.value.size == value.size;
}
inline void store_cbv(uint32_t* dest, CbvWords value) {
    memcpy(dest, &value, sizeof(value));
}
// Direct mapped. A collision costs a host view recreation. The lookup always checks all its fields.
constexpr uint32_t kCbvCacheSlots = 2048;
inline size_t cbv_cache_bytes(uint32_t count) {
    return sizeof(CbvCacheSlot) * (count < kCbvCacheSlots ? count : kCbvCacheSlots);
}
} // namespace xs
