#pragma once
// Commit-as-it-grows (and decommit-as-it-shrinks) for a table of fixed-size records reserved once for `max` records
// (xs_texture.cpp's records). One step commits up to 64 KiB more, never past the reservation: a step whose page-rounded
// end crosses the reservation's end fails as a whole in VirtualAlloc, which left the last records of the table
// uncommitted (measured 2026-11-30: the 130,955th texture record of 352 bytes straddled the last committed page; the
// title's world load faulted in d3d12_xs writing the record). Returns false (nothing changed) when the commit fails or
// the table is full.
#include <windows.h>
#include <stdint.h>
namespace xs {
inline size_t committed_bytes(uint32_t committed, size_t record) {
    return committed ? ((size_t)committed * record + 4095) & ~(size_t)4095 : 0;
}
inline bool grow_commit(void* base, uint32_t* committed, uint32_t max, size_t record) {
    const size_t have = committed_bytes(*committed, record);
    const size_t total = ((size_t)max * record + 4095) & ~(size_t)4095;
    if (have >= total) return false;
    const size_t bytes = total - have < 65536 ? total - have : 65536;
    if (!VirtualAlloc((char*)base + have, bytes, MEM_COMMIT, PAGE_READWRITE)) return false;
    const size_t next = (have + bytes) / record;
    *committed = next > max ? max : (uint32_t)next;
    return true;
}
// Decommits trailing whole 64 KiB chunks above `needed` records once at least two 64 KiB chunks (128 KiB hysteresis so
// boundary churn never thrashes VirtualAlloc/VirtualFree) are unused (`force` skips the hysteresis).
inline size_t shrink_commit(void* base, uint32_t* committed, size_t record, uint32_t needed, bool force = false) {
    const size_t have = committed_bytes(*committed, record);
    const size_t keep = needed ? (((size_t)needed * record + 65535) & ~(size_t)65535) : 0;
    if (have <= keep || (!force && have - keep < 2 * 65536)) return 0;
    const size_t drop = have - keep;
    if (!VirtualFree((char*)base + keep, drop, MEM_DECOMMIT)) return 0;
    *committed = (uint32_t)(keep / record);
    return drop;
}
// Per-64-KiB-chunk commit and decommit so interior unused chunks also return commit when high-index records stay live.
inline size_t chunk_bytes_at(uint32_t c, uint32_t max, size_t record) {
    const size_t off = (size_t)c << 16, total = ((size_t)max * record + 4095) & ~(size_t)4095;
    return off >= total ? 0 : (total - off < 65536 ? total - off : 65536);
}
inline bool chunk_commit_at(void* base, uint8_t* state, size_t* total_committed, uint32_t c, uint32_t max, size_t record) {
    if (state[c]) return true;
    const size_t bytes = chunk_bytes_at(c, max, record);
    if (!bytes || !VirtualAlloc((char*)base + ((size_t)c << 16), bytes, MEM_COMMIT, PAGE_READWRITE)) return false;
    state[c] = 1;
    *total_committed += bytes;
    return true;
}
inline size_t chunk_decommit_at(void* base, uint8_t* state, size_t* total_committed, uint32_t c, uint32_t max, size_t record) {
    if (!state[c]) return 0;
    const size_t bytes = chunk_bytes_at(c, max, record);
    if (!bytes || !VirtualFree((char*)base + ((size_t)c << 16), bytes, MEM_DECOMMIT)) return 0;
    state[c] = 0;
    *total_committed -= bytes;
    return bytes;
}
}  // namespace xs
