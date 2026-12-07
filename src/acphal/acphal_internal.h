// acphal.dll inside: what the memory part (acphal.cpp) and the coprocessor part (engine.cpp) share.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>

struct SHAPE_SRC_CONTEXT;
struct SHAPE_EQCOMP_CONTEXT;
struct SHAPE_FILTVOL_CONTEXT;
struct SHAPE_DMA_CONTEXT;
struct SHAPE_XMA_CONTEXT;
struct SHAPE_PCM_CONTEXT;

// What acphal_test.exe reads through XlAcpCounters (same layout in the test).
struct XlAcpStats {
    uint64_t blocks_live, bytes_live, hals_live, context_bytes;
    uint64_t commands, messages, frames, xma_frames, xma_out_bytes, xma_errors;
    uint64_t engine_threads, reserved_bytes, frame_ticks;
    double ns_per_tick;
};

namespace acp {

using Count = std::atomic<uint64_t>;
struct Counters {
    Count allocs, alloc_failed, free_invalid, decommits, map_calls;
    Count blocks_live, bytes_live, reserved_bytes, context_bytes;
    Count hals_live, engine_threads;
    Count commands, commands_rejected, queue_full;
    Count messages, messages_dropped;
    Count frames, frames_late, frame_ticks, frame_ticks_max, engine_ticks;
    Count xma_enabled, xma_frames, xma_out_bytes, xma_errors;
};
extern Counters g_n;
inline void add(Count& c, uint64_t v) { c.fetch_add(v, std::memory_order_relaxed); }
extern double g_ns_per_tick;
uint64_t ticks();

// The context arrays (null / 0 while not allocated).
struct Contexts {
    SHAPE_SRC_CONTEXT* src = nullptr;
    SHAPE_EQCOMP_CONTEXT* eqcomp = nullptr;
    SHAPE_FILTVOL_CONTEXT* filtvol = nullptr;
    SHAPE_DMA_CONTEXT* dma = nullptr;
    SHAPE_XMA_CONTEXT* xma = nullptr;
    SHAPE_PCM_CONTEXT* pcm = nullptr;
    uint32_t num_src = 0, num_eqcomp = 0, num_filtvol = 0, num_dma = 0, num_xma = 0, num_pcm = 0;
};
extern Contexts g_ctx;

// APU address <-> CPU address (null / 0 outside the APU address space).
void* apu_to_cpu(uint32_t apu, uint32_t bytes);
uint32_t cpu_to_apu(const void* p);

// engine.cpp
uint32_t engine_connected_count();
void engine_forget_contexts();   // AcpHalReleaseShapeContexts: no context runs any more
void report(const char* when);

}  // namespace acp
