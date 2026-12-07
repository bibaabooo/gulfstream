#pragma once
#include <cstdint>
#include "xs_range.h"

namespace xs {
// A buffer UAV has only four guest words. Its published kind shares the
// existing per-entry generation word, with three bits reserved for the kind.
constexpr uint32_t kBufferTag = 0x58420000u;
constexpr uint32_t kTagSlotMask = 0xfffu;
constexpr uint32_t kTagGenerationMask = 0x1fffffffu;
constexpr uint32_t kBufferTagKind = 4;
constexpr uint32_t kInvalidBufferTagKind = 3;
// Kind 2: the entry is being written (xs_device.cpp, "the write protocol"): no proof is taken from it, and a bind's guest
// copy leaves it to its writer. Kind 0: an entry whose view carries no buffer UAV proof (or one tagged as itself).
constexpr uint32_t kWritingTagKind = 2;

inline uint32_t next_descriptor_generation(uint32_t publication) {
    const uint32_t generation = publication & kTagGenerationMask;
    return generation < kTagGenerationMask ? generation + 1 : generation;
}
inline bool buffer_uav_publication(uint32_t publication) {
    return (publication >> 29) >= kInvalidBufferTagKind;
}
inline uint32_t buffer_uav_publication(uint32_t generation, uint32_t bits) {
    const uint32_t kind = kBufferTagKind + (bits == 32 ? 3 : bits / 8);
    return (generation & kTagGenerationMask) | (kind << 29);
}
inline uint32_t buffer_uav_uint_bits(uint32_t publication) {
    const uint32_t kind = publication >> 29;
    return kind == 7 ? 32 : kind >= 4 ? (kind - 4) * 8 : 0;
}
inline bool buffer_uav_tag(const uint32_t* words) {
    return (words[0] & ~kTagSlotMask) == kBufferTag;
}
// Word 1 of an identity names the entry in its low 21 bits; above them, in heaps of up to 2^21 entries (all of the
// title's), an 11-bit fingerprint of the host view the words were stored with (xs_device.cpp view_fingerprint; 0: none,
// AUDIT-fable-3 NIT). The check covers the whole word, so validating words needs no fingerprint.
constexpr uint32_t kTagEntryBits = 21;
inline uint32_t tag_entry_mask(uint32_t count) { return count <= (1u << kTagEntryBits) ? (1u << kTagEntryBits) - 1 : ~0u; }
inline uint32_t buffer_uav_check(uint32_t magic, uint32_t word1, uint32_t publication, uint32_t incarnation) {
    return magic ^ word1 ^ publication ^ incarnation;
}
// The words name `entry` of the heap in `slot` with `publication` (any kind; `entry_mask`: tag_entry_mask of the heap).
inline bool buffer_words_name(const uint32_t* words, uint32_t slot, uint32_t entry, uint32_t publication,
                              uint32_t incarnation, uint32_t entry_mask = ~0u) {
    const uint32_t magic = kBufferTag | slot;
    return words[0] == magic && (words[1] & entry_mask) == entry && words[2] == publication &&
           words[3] == buffer_uav_check(magic, words[1], publication, incarnation);
}
inline bool buffer_uav_current(const uint32_t* words, uint32_t slot, uint32_t entry,
                               uint32_t publication, uint32_t incarnation, uint32_t entry_mask = ~0u) {
    return buffer_uav_publication(publication) && (publication & kTagGenerationMask) != kTagGenerationMask &&
           buffer_words_name(words, slot, entry, publication, incarnation, entry_mask);
}

enum class RawUav : uint8_t {
    Original, Alias, Unbacked, Alignment, Counter, Extent, Unsupported, Identity, Volatile, Revision, Capacity, Count
};

// The alias of a typed 32-bit UAV (xs_alias.cpp): a dword view of the same bytes, by the device's span rule
// (xs_range.h dword_span; translator 118: stride 4 at any 4-byte start, where raw aliases needed 16 bytes).
inline RawUav raw_uav_span(uint64_t first, uint32_t count, uint32_t bytes, uint64_t backing_bytes,
                           uint64_t* raw_first, uint32_t* raw_count) {
    if (!count || !backing_bytes) return RawUav::Unbacked;
    if (!bytes || first > backing_bytes / bytes || count > backing_bytes / bytes - first)
        return RawUav::Extent;
    DwordView v;
    switch (dword_span(first * bytes, uint64_t(count) * bytes, backing_bytes, true, &v)) {
    case DwordSpan::Ok: break;
    case DwordSpan::NotOn4: return RawUav::Alignment;
    case DwordSpan::NoElements: return RawUav::Unbacked;
    default: return RawUav::Extent;
    }
    if (v.tail) return RawUav::Extent;   // (a typed 32-bit view has whole dwords; anything else is not its alias)
    *raw_first = v.first;
    *raw_count = v.count;
    return RawUav::Alias;
}
} // namespace xs
