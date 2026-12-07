// d3d12_xs: bytes held by other modules of the process, counted at their import tables (xs_meter.cpp).
//
// The driver's shader compiler (nvgpucomp64.dll on NVIDIA) takes GiBs of working memory per pipeline compile
// (measured 2026-11-30: 10.5 GiB with four compiles in flight, README "Process commit, measured"). The compile gate
// (xs_compile.cpp) budgets that memory, so it must be measured: the compiler's import entries for HeapAlloc,
// HeapReAlloc, HeapFree, VirtualAlloc and VirtualFree are pointed at counting functions that call the originals.
// Per module: bytes held now; per thread: bytes the compiler holds that this thread allocated and their peak (a
// compile runs on one thread, so the peak across one compile is its working memory).
// The commit census (XL_COMMIT_CENSUS) adds the driver's other modules, D3D12Core, DXC and this module.
// Cost: a HeapSize before each HeapFree / HeapReAlloc and a VirtualQuery before each VirtualFree of a metered module;
// only the census meters modules that run on the title's threads.
#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>

namespace xs {
namespace meter {

// Meters the compiler module(s) if loaded (and, with `all`, the census's modules). Again later: newly loaded ones.
void start(bool all);
bool compiler_metered();        // a compiler module was found and its entries counted
int64_t compiler_bytes();       // held by the compiler now (heap + VirtualAlloc), all threads
// The calling thread's part (compile threads): reset, then read after the compile.
void thread_reset();
int64_t thread_bytes();
int64_t thread_peak();

// A compile on this thread (the compile gate brackets each driver compile): its working memory is counted, and the
// heavy lane applies (xs_meter.cpp): one compile at a time may hold more than the light limit; another one waits at
// its next allocation until the heavy one ends (bounded by a watchdog).
void compile_begin(uint64_t key, uint8_t kind);
void compile_end();
int64_t working_bytes();          // the compiles in flight now: their working memory
uint32_t waiting_now();           // compiles held by the heavy lane now
// light_limit 0: no lane. hard_limit: a compile whose working memory would pass it is PARKED (xs_meter.cpp): it
// waits until unpark_all, on_park is called on its thread first (0: no hard limit).
void set_heavy_lane(int64_t light_limit, const std::atomic<uint64_t>* frames, int64_t hard_limit = 0,
                    void (*on_park)(int64_t bytes) = nullptr);
void unpark_all();                // tests and the end of the process: parked compiles go on
uint32_t parked_now();
int64_t parked_bytes();
struct LaneCounters {
    uint64_t heavy_compiles, waits, wait_ms, watchdog_owner, watchdog_frames, parked;
    uint32_t waiting_now;
};
void lane_counters(LaneCounters* out);
struct ActiveCompile {
    uint64_t key;
    int64_t bytes;
    double seconds;
    uint8_t kind;
    bool waiting, heavy, parked;
};
int active(ActiveCompile* out, int max);

// One module, by handle (tests: a module of their own as "compiler"). False when nothing was patched.
bool watch(HMODULE module, const char* name, bool compiler);
struct Held {
    const char* name;
    int64_t heap, va, crt;
};
int held(Held* out, int max);   // every metered module, in the order they were found

}  // namespace meter
}  // namespace xs
