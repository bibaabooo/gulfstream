// d3d12_xs: where the process's commit is (README "Process commit, measured"). Diagnostics only.
//
// Every 30 s one cheap line (no walk, no hooks): process and system commit, what the graphics module's heaps charge,
// video memory, host pipelines alive and their compiles. With XL_COMMIT_CENSUS=<seconds> a census every <seconds>:
// - the address space walked (VirtualQuery): private committed bytes, writable image pages, mapped views; the part of
//   the process's commit that has NO address space here is what the kernel charges for video memory allocations
//   (heaps and committed resources of the host's D3D12: every byte of them is charged to commit, L6);
// - the heaps (HeapSummary of every heap of the process);
// - who allocated (xs_meter.cpp): the import tables of the driver's modules (nvwgf2umx, nvgpucomp64, any nv*.dll), the
//   D3D12 runtime (D3D12Core), DXC and this module count the bytes each module holds now (heap, VirtualAlloc, CRT).
//   A block made before the patch and freed after makes the count of its freeing module slightly low (the patch goes
//   in when the device is made, before the first pipeline). The shader compiler alone is metered always (the compile
//   gate budgets it); the others cost a HeapSize or VirtualQuery per free on the title's threads: census only.
#include "xs.h"
#include "xs_cost.h"
#include "xl_mem.h"
#include "xs_meter.h"

#include <psapi.h>

#include <algorithm>
#include <array>
#include <utility>

namespace xs {

void pcache_counts(uint64_t* alive, uint64_t* made, uint64_t* compiled, uint64_t* loaded);   // xs_pcache.cpp
void compile_queue_counts(uint32_t* queued, uint32_t* in_flight, uint64_t* compiles);       // xs_pipeline.cpp
int compile_in_flight(uint8_t* kinds, int max);   // xs_pipeline.cpp: the kinds of the compiles running now
void frame_window(uint64_t* frames, double* p50, double* p99, double* max_ms);   // xs_pipeline.cpp

namespace census {
namespace {

uint32_t g_period_s;
uint64_t g_start_tick;

double gib(uint64_t b) { return b / 1073741824.0; }
double gib(int64_t b) { return b / 1073741824.0; }

uint64_t process_commit() {
    PROCESS_MEMORY_COUNTERS_EX m{};
    m.cb = sizeof m;
    return GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&m, sizeof m) ? m.PrivateUsage : 0;
}

uint64_t remaining(uint64_t total, uint64_t part) { return total > part ? total - part : 0; }

void light_line(double t) {
    PERFORMANCE_INFORMATION pi{};
    pi.cb = sizeof pi;
    GetPerformanceInfo(&pi, sizeof pi);
    xl_mem_budget b{};
    xl_mem_get_budget(&b);
    uint64_t alive = 0, made = 0, compiled = 0, loaded = 0, compiles = 0;
    uint32_t queued = 0, in_flight = 0;
    pcache_counts(&alive, &made, &compiled, &loaded);
    compile_queue_counts(&queued, &in_flight, &compiles);
    meter::ActiveCompile ac[32];
    const int na = meter::active(ac, 32);
    for (int i = 0; i < na; i++) {
        if (ac[i].bytes >= (256ll << 20) || ac[i].seconds >= 20) {
            static const char* const kinds[4] = {"container graphics", "compute", "offline vertex", "offline mesh"};
            xl::log("d3d12_xs commit at %.0f s: compile in flight for %.0f s: %s, key %016llx, %.2f GiB of working "
                    "memory%s", t, ac[i].seconds, kinds[ac[i].kind & 3], ac[i].key, gib(ac[i].bytes),
                    ac[i].parked ? " (PARKED: ran away)" : ac[i].heavy ? " (the heavy one)"
                    : ac[i].waiting ? " (waiting for the heavy one)" : "");
        }
    }
    uint64_t wf = 0;
    double w50 = 0, w99 = 0, wmax = 0;
    frame_window(&wf, &w50, &w99, &wmax);
    uint8_t kinds[32];
    const int nk = compile_in_flight(kinds, 32);
    char flying[64] = "";
    for (int i = 0, at = 0; i < nk && at < 60; i++) at += _snprintf_s(flying + at, sizeof flying - at, _TRUNCATE, "%s%c", i ? "" : " (", "GCVM"[kinds[i] & 3]);
    if (nk) strcat_s(flying, ")");
    const auto textures = texture_vram_sample();
    const uint64_t other = remaining(b.vram_usage, textures.live + textures.cache);
    const uint64_t owner = vram::heap_bytes(), wc = home::pool_bytes(), tiles = home::target_bytes();
    const uint64_t targets = counters.placed_target_bytes.load(std::memory_order_relaxed);
    const uint64_t holes = remaining(owner, vram::in_use());
    const uint64_t outside = remaining(b.vram_usage, owner);
    const uint64_t owned_other = remaining(owner, wc + tiles + targets + holes + textures.live + textures.cache + textures.holds);
    xl::log("d3d12_xs commit at %.0f s: process %.2f GiB, system %.1f of %.1f GiB; our host heaps %.2f GiB; the shader "
            "compiler holds %.2f GiB%s; video memory local %.2f of %.2f GiB, non-local %.2f GiB; host pipelines alive "
            "%llu (made %llu: compiled %llu, from the file %llu), compiles in flight %u%s, queued %u; frames %llu, in the "
            "last 30 s %llu at p50 %.1f ms, p99 %.1f ms, max %.1f ms; "
            "VRAM live %.2f / cache %.2f / other %.2f GiB (target %.2f, target heaps %.2f + placed %.2f, WC %.2f, holes %.2f, "
            "texture holds %.2f, other owner %.2f, outside owner %.2f incl. %.2f shader-visible descriptor capacity "
            "and driver-managed PSOs)",
            t, gib(process_commit()), gib((uint64_t)pi.CommitTotal * pi.PageSize), gib((uint64_t)pi.CommitLimit * pi.PageSize),
            gib(b.reported[XL_COMMIT_VRAM_HEAPS] + b.reported[XL_COMMIT_STAGING] + b.reported[XL_COMMIT_READBACK]),
            gib(meter::compiler_bytes()), meter::compiler_metered() ? "" : " (not metered)", gib(b.vram_usage),
            gib(b.vram_budget), gib(b.vram_nonlocal_usage), alive, made, compiled, loaded, in_flight, flying, queued,
            counters.frames.load(), wf, w50, w99, wmax, gib(textures.live), gib(textures.cache), gib(other),
            gib(texture_vram_target()), gib(tiles),
            gib(targets), gib(wc), gib(holes), gib(textures.holds), gib(owned_other), gib(outside),
            gib(counters.shader_visible_descriptor_bytes.load(std::memory_order_relaxed)));
    char onehome[2048];
    texture_onehome_line(onehome, sizeof onehome);
    xl::log("%s (at %.0f s)", onehome, t);
}

void full_census(double t) {
    meter::start(true);
    const uint64_t from = __rdtsc();
    // the address space
    // private commit by allocation (consecutive regions of one allocation base), in size classes
    uint64_t priv = 0, image_w = 0, mapped = 0, regions = 0;
    uint64_t cls_n[5] = {}, cls_b[5] = {};   // < 1 MiB, < 16 MiB, < 256 MiB, < 1 GiB, more
    void* alloc = nullptr;
    uint64_t alloc_bytes = 0;
    auto close_alloc = [&] {
        if (alloc_bytes) {
            const int c = alloc_bytes < (1ull << 20) ? 0 : alloc_bytes < (16ull << 20) ? 1 : alloc_bytes < (256ull << 20) ? 2
                        : alloc_bytes < (1ull << 30) ? 3 : 4;
            cls_n[c]++;
            cls_b[c] += alloc_bytes;
        }
        alloc_bytes = 0;
    };
    MEMORY_BASIC_INFORMATION m;
    for (uintptr_t at = 0x10000; VirtualQuery((void*)at, &m, sizeof m); at = (uintptr_t)m.BaseAddress + m.RegionSize) {
        regions++;
        if (m.AllocationBase != alloc) {
            close_alloc();
            alloc = m.AllocationBase;
        }
        if (m.State != MEM_COMMIT) continue;
        if (m.Type == MEM_PRIVATE) {
            priv += m.RegionSize;
            alloc_bytes += m.RegionSize;
        } else if (m.Type == MEM_MAPPED) {
            mapped += m.RegionSize;
        } else if (m.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) {
            image_w += m.RegionSize;
        }
    }
    close_alloc();
    const double walk_ms = tsc_ms(__rdtsc() - from);
    // the heaps
    HANDLE heaps[256];
    const DWORD nh = GetProcessHeaps(256, heaps);
    uint64_t heap_committed = 0, process_heap = 0;
    for (DWORD i = 0; i < nh && i < 256; i++) {
        HEAP_SUMMARY hs{};
        hs.cb = sizeof hs;
        if (HeapSummary(heaps[i], 0, &hs)) {
            heap_committed += hs.cbCommitted;
            if (heaps[i] == GetProcessHeap()) process_heap = hs.cbCommitted;
        }
    }
    const uint64_t commit = process_commit();
    xl_mem_stats xs{};
    xl_mem_get_stats(&xs);
    xl_mem_budget b{};
    xl_mem_get_budget(&b);
    const uint64_t ours = b.reported[XL_COMMIT_VRAM_HEAPS] + b.reported[XL_COMMIT_STAGING] + b.reported[XL_COMMIT_READBACK];
    const int64_t without_va = (int64_t)commit - (int64_t)(priv + image_w);
    xl::log("d3d12_xs census at %.0f s: process commit %.2f GiB = private address space %.2f (by allocation: < 1 MiB "
            "%llu / %.2f, < 16 MiB %llu / %.2f, < 256 MiB %llu / %.2f, < 1 GiB %llu / %.2f, more %llu / %.2f) + writable image %.2f + charged with no address space %.2f (our host heaps report %.2f, the "
            "rest %.2f: the driver's own video memory and resources of ours outside the heaps); mapped views %.2f GiB "
            "(not in the process's commit); heaps %lu: %.2f GiB committed (process heap %.2f); xmem: title private "
            "%.2f GiB, tables %.2f GiB; walk %llu regions in %.1f ms",
            t, gib(commit), gib(priv), cls_n[0], gib(cls_b[0]), cls_n[1], gib(cls_b[1]), cls_n[2], gib(cls_b[2]), cls_n[3],
            gib(cls_b[3]), cls_n[4], gib(cls_b[4]), gib(image_w), gib(without_va), gib(ours),
            gib(without_va - (int64_t)ours), gib(mapped), nh, gib(heap_committed), gib(process_heap),
            gib(xs.private_bytes_now), gib(xs.table_bytes + xs.table_bytes_cached), regions, walk_ms);
    char line[1000];
    int n = _snprintf_s(line, sizeof line, _TRUNCATE, "d3d12_xs census at %.0f s, held now by (heap / VirtualAlloc / malloc, GiB):", t);
    int64_t sum_heap = 0, sum_va = 0, sum_crt = 0;
    meter::Held held[16];
    const int nm = meter::held(held, 16);
    for (int s = 0; s < nm && s < 16; s++) {
        const int64_t h = held[s].heap, v = held[s].va, c = held[s].crt;
        sum_heap += h;
        sum_va += v;
        sum_crt += c;
        if (h || v || c) {
            n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " %s %.3f / %.3f / %.3f;", held[s].name, gib(h), gib(v), gib(c));
        }
    }
    _snprintf_s(line + n, sizeof line - n, _TRUNCATE,
                " sum %.2f / %.2f / %.2f; the heaps' rest (other modules, the title's host calls) %.2f; private not in a "
                "heap, xmem or these modules %.2f",
                gib(sum_heap), gib(sum_va), gib(sum_crt), gib((int64_t)heap_committed - sum_heap - sum_crt),
                gib((int64_t)priv - (int64_t)heap_committed - (int64_t)xs.private_bytes_now -
                    (int64_t)(xs.table_bytes + xs.table_bytes_cached) - sum_va));
    xl::log("%s", line);
}

// What the ledgers explain of the process's commit: the graphics module's heaps (charged as private address space)
// and xmem's title memory and tables. For the compile gate's "unexplained growth".
uint64_t known_commit() {
    xl_mem_budget b{};
    xl_mem_get_budget(&b);
    xl_mem_stats st{};
    xl_mem_get_stats(&st);
    return b.reported[XL_COMMIT_VRAM_HEAPS] + b.reported[XL_COMMIT_STAGING] + b.reported[XL_COMMIT_READBACK] +
           st.private_bytes_now + st.table_bytes + st.table_bytes_cached;
}
uint32_t pressure_level() {
    xl_mem_budget b{};
    xl_mem_get_budget(&b);
    return b.pressure;
}

DWORD WINAPI census_thread(void*) {
    SetThreadDescription(GetCurrentThread(), L"xl commit census");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    // on whole multiples of the period, in seconds since the process started
    uint64_t next_light = 30, next_full = g_period_s ? g_period_s : ~0ull;
    for (unsigned round = 0;; ++round) {
        Sleep(250);
        if (round % 4 == 3) {
            queues_stall_check();   // a title queue parked for good: its blocker named (xs_queue.cpp)
            raw_window::watch();    // a submission stuck inside the raw directory (xs_raw_window.cpp, S3)
        }
        const double t = (GetTickCount64() - g_start_tick) / 1000.0;
        const uint64_t s = (uint64_t)t;
        while (next_light + 30 <= s) next_light += 30;
        while (g_period_s && next_full + g_period_s <= s) next_full += g_period_s;
        if (s >= next_light) {
            light_line(t);
            next_light += 30;
        }
        if (s >= next_full) {
            full_census(t);
            next_full += g_period_s;
        }
    }
}

}  // namespace

void start() {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            // seconds since the process started (the launcher's "--seconds" counts from there too)
            FILETIME created, exited, kernel, user, now;
            GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
            GetSystemTimeAsFileTime(&now);
            const uint64_t age_ms = ((((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime) -
                                     (((uint64_t)created.dwHighDateTime << 32) | created.dwLowDateTime)) / 10000;
            g_start_tick = GetTickCount64() - age_ms;
            wchar_t value[16];
            g_period_s = GetEnvironmentVariableW(L"XL_COMMIT_CENSUS", value, 16) ? (uint32_t)_wtoi(value) : 0;
            meter::start(g_period_s != 0);   // the shader compiler always (the compile gate's budget)
            compile_gate_sources(known_commit, pressure_level, &counters.presents);
            if (g_period_s) {
                xl::log("d3d12_xs census: every %u s (XL_COMMIT_CENSUS), allocations of the driver's modules, D3D12Core, "
                        "DXC and this module counted from now on", g_period_s);
            }
            CloseHandle(CreateThread(nullptr, 256 << 10, census_thread, nullptr, 0, nullptr));
            return TRUE;
        },
        nullptr, nullptr);
}

}  // namespace census
}  // namespace xs
