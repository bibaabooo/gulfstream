#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace xl {

struct ContentKey {
    uint64_t a, b;
    bool operator==(const ContentKey&) const = default;
};

inline uint64_t content_mix(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    return h ^ (h >> 33);
}

// The pipeline journal's existing blob key. Four lanes read the bytes once.
inline ContentKey content_key(const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    constexpr uint64_t seed = 0x626c6f62ull;
    uint64_t h0 = seed ^ 0x9E3779B97F4A7C15ull, h1 = seed + size, h2 = ~seed, h3 = seed * 0xbf58476d1ce4e5b9ull;
    size_t i = 0;
    for (; i + 32 <= size; i += 32) {
        uint64_t w[4];
        memcpy(w, p + i, 32);
        h0 = std::rotl((h0 ^ (w[0] * 0x87c37b91114253d5ull)) * 0x4cf5ad432745937full, 31);
        h1 = std::rotl((h1 ^ (w[1] * 0x87c37b91114253d5ull)) * 0x4cf5ad432745937full, 29);
        h2 = std::rotl((h2 ^ (w[2] * 0x87c37b91114253d5ull)) * 0x4cf5ad432745937full, 27);
        h3 = std::rotl((h3 ^ (w[3] * 0x87c37b91114253d5ull)) * 0x4cf5ad432745937full, 25);
    }
    uint64_t a = content_mix(h0) ^ std::rotl(content_mix(h1), 17) ^ std::rotl(content_mix(h2), 34) ^ std::rotl(content_mix(h3), 51);
    uint64_t b = content_mix(h3 + 0x632be59bd9b4e019ull) ^ std::rotl(content_mix(h2 ^ h0), 23) ^ std::rotl(content_mix(h1 + h3), 41);
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        a = content_mix(a ^ w);
        b = content_mix(b + w * 0x9E3779B97F4A7C15ull);
    }
    uint64_t tail = 0;
    if (i != size) memcpy(&tail, p + i, size - i);
    return {content_mix(a ^ tail ^ ((uint64_t)size << 56)), content_mix(b ^ (tail * 0xc2b2ae3d27d4eb4full) ^ size)};
}

inline void fold_content(ContentKey& key, uint64_t word) {
    key.a = content_mix(key.a ^ word) + 0x9E3779B97F4A7C15ull;
    key.b = content_mix(key.b + word * 0xc2b2ae3d27d4eb4full) ^ key.a;
}

inline void fold_content(ContentKey& key, const void* bytes, size_t size) {
    const auto part = content_key(bytes, size);
    fold_content(key, size);
    fold_content(key, part.a);
    fold_content(key, part.b);
}

}  // namespace xl
