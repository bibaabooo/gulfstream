// Shared GPU lookup layout for immediate sampler words. The device module owns the table,
// sampler heap slots and miss counter. See src/shader/README.md for publication and lifetime.
#pragma once
#include <cstdint>

namespace xs::runtime_sampler {

constexpr uint32_t kSpace = 97;  // root SRV t0 (table), root UAV u0 (miss counter)
constexpr uint32_t kBuckets = 4096;
constexpr uint32_t kMaxProbes = 16;
constexpr uint32_t kFallbackSlot = 2046;
constexpr uint32_t kComparisonFallbackSlot = 2047;
constexpr uint32_t kHashSeed = 0x811c9dc5u;
constexpr uint32_t kHashMultiplier = 0x01000193u;

struct Entry {
    uint32_t words[4] = {};
    // Each 16-bit field holds 1 + the host heap slot, or zero for an absent class.
    // The low field is regular and the high field is comparison. Both zero marks an empty bucket.
    uint32_t slots = 0;
};
static_assert(sizeof(Entry) == 20);

constexpr uint32_t bucket(const uint32_t (&words)[4]) {
    uint32_t h = kHashSeed;
    for (uint32_t word : words) h = (h ^ word) * kHashMultiplier;
    return (h ^ (h >> 16)) & (kBuckets - 1);
}

}  // namespace xs::runtime_sampler
