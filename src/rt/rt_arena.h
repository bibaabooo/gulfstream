// rt_arena.h: a block of memory at a fixed virtual address that stands for title memory in the ray tracing
// tests. Built structures hold absolute addresses (an instance node keeps its bottom level's address >> 8 in 32
// bits, so structures must lie below 2^40, as title memory does), so the arena is mapped at the same address in
// every test program and saved to a file with the address it lived at.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace xl::rt {

constexpr uint64_t kArenaBase = 0x0000004000000000ull;  // 256 GiB: below 2^40, far from where Windows puts heaps
constexpr uint64_t kArenaReserve = 256ull << 20;

struct ArenaBlas { uint64_t address; uint64_t size; };
struct ArenaInfo {
    std::string scene, variant;
    uint64_t tlas = 0, tlas_size = 0;
    std::vector<ArenaBlas> blas;
    uint64_t used = 0;  // bytes from kArenaBase that the file holds
};

// Maps the arena (reserve + commit) at kArenaBase. Returns nullptr if the range is taken.
uint8_t* arena_map();
void arena_unmap();

// The file: a text header line per field, then the raw bytes [kArenaBase, kArenaBase + used).
bool arena_save(const std::string& path, const ArenaInfo& info, const uint8_t* base);
bool arena_load(const std::string& path, ArenaInfo& info, uint8_t* base);  // base must be the mapped arena
std::string arena_dir();  // XL_RT_DATA, else C:\gulfstream-work\xl-scratch\rt2\bvh

}  // namespace xl::rt
