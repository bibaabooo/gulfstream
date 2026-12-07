// rt_sdkcpu.h: the console SDK's own CPU model of traversal and of the node test, as an oracle for the tests.
// rt_sdkcpu.cpp compiles the SDK's CPU traversal header from the SDK folder (with /I, never copied); nothing of
// the SDK is linked into the layer. Single-threaded (the header keeps its state in globals).
#pragma once
#include <cstdint>

#include "rt_scene.h"

namespace xl::rt {

// The SDK's software node test. ptr64: absolute node pointer (address >> 3 | kind), as the SDK's traversal
// passes it with a zero descriptor base.
void sdk_node_test(uint64_t ptr64, const float o[3], const float d[3], const float inv[3], float extent, bool sort, uint32_t out[4]);

// The SDK's CPU ray query (ShortStack variant: per-lane, 16-entry short stack, parent-table walk when it
// overflows) over a top level at `tlas`. Candidate loop: non-opaque triangles are committed by the bench's
// any-hit stand-in (TraceMode::anyhit) or always. Returns the committed hit and the loop's iteration count.
Hit sdk_trace(uint64_t tlas, const Ray& r, const TraceMode& m, uint32_t* iterations);

}  // namespace xl::rt
