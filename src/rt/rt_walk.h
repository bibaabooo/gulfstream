// rt_walk.h: what the tests do with console BVHs in an arena: our own top-level builder (format version 6),
// a format validator, and a CPU traversal that uses the C++ node test (xl_bvh.h) for every node.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "rt_arena.h"
#include "rt_scene.h"
#include "xl_bvh.h"

namespace xl::rt {

// Arena memory for the node test: addresses are absolute (kArenaBase + offset).
BvhMemory arena_memory(uint8_t* base);

// Our top-level builder: one 128-byte instance node per instance (input order = instance index, no splitting),
// box32 nodes over the instances' world bounds (binned surface-area heuristic, four-wide), a parent table for every
// slot from the elements on, and the instance fields the console traversal reads (world-to-object in the bottom
// level's compressed local space when that is scaled, translated or rotated). Written at `at` (256-aligned).
// Returns the size in bytes.
uint64_t build_tlas(uint8_t* base, uint64_t at, const Scene& s, const std::vector<ArenaBlas>& blas);

struct BvhStats {
    uint32_t box16 = 0, box32 = 0, leaves = 0, quads = 0, instances = 0, depth = 0;
    uint32_t prims = 0, dropped_degenerate = 0, winding_flips = 0, scaled = 0, split_refs = 0;
    uint64_t bytes = 0;
};
// Validates a bottom level against its source geometry, or a top level against the scene's instances.
// Checks: header (version, kind, sizes, offsets), every node reachable once from the root and inside the
// structure, every box contains its child's content, child pointers have bits 29..31 clear, the parent table
// names the parent of every box node (and no parent for the root), leaves carry the right geometry index,
// primitive indices, opacity flag, vertices and barycentric remap (every primitive once, degenerate ones may be
// dropped), instance nodes carry the inputs. Appends one line per problem to `errors`.
bool validate_blas(const uint8_t* base, uint64_t address, const Blas& src, BvhStats& st, std::vector<std::string>& errors);
bool validate_tlas(const uint8_t* base, uint64_t address, const Scene& s, const std::vector<ArenaBlas>& blas, BvhStats& st,
                   std::vector<std::string>& errors);

// CPU traversal with the C++ node test: the console traversal's semantics (instance mask, transform into the
// bottom level's local space, instance and ray flags, culling by the sign of the denominator, t range against
// tmin and the committed t, the any-hit stand-in, accept-first) with an unbounded stack. Counts node tests.
extern bool g_walk_verbose;  // print every node test (debugging)
Hit walk_trace(const uint8_t* base, uint64_t tlas, const Ray& r, const TraceMode& m, uint64_t* node_tests, bool watertight = true);

}  // namespace xl::rt
