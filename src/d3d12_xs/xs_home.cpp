// d3d12_xs: homes in video memory (docs\unified-memory-design.md D5 = step B, D11/D12, section 14.5).
//
// 1. The write-combined pool's home is video memory. The title marks its big graphics pool (flags 0x283, protection
//    0x2404: CPU write-combined, GPU read-write, GPU-optimal; 2,200 MiB) as memory its CPU only writes and the GPU reads
//    AND writes. In RAM (step A) the GPU reads it at 13-21 GiB/s and its shader writes crawl at 0.09-0.11 GiB/s (M7,
//    8,000 times slower than VRAM). Here xmem's backing provider answers the allocation with a GPU upload heap (video
//    memory the CPU reaches through the resizable BAR): the title's CPU view IS that heap's mapping (no second copy),
//    CPU writes go to VRAM at ~20 GiB/s, the GPU reads and writes it at VRAM speed (870 / 807 GiB/s), nothing of it
//    is pinned in RAM, and ONE host buffer over the heap is the pool's region: GPU address = title address + delta.
//    The CPU address of the mapping is the kernel's choice, made inside CreateHeap (L3); it is steered below the
//    title's 2^40 limit, into one 4 GiB window, by reserving for that moment every free stretch above the chosen hole
//    that could hold it (measured: see "Steering" below; costs seconds once per pool at start-up). If it lands
//    elsewhere, the provider declines and the pool is a RAM section as before (counted, logged): never silently.
//    Plain VRAM (no CPU mapping) is the home only for memory the CPU never touches; the title's committed pools all
//    have CPU access, so none qualifies (the GPU-only placed targets in its 24 GiB no-access reservation get their
//    home in part 2). The cached, coherent pools (0x183 / 0x22004) stay RAM: the title's CPU reads them, and reads of
//    BAR memory run at 0.09 GiB/s.
//    Budget: the pool must fit under the VRAM owner's limit (OS budget minus 1 GiB) with what is already held; what
//    does not fit stays a RAM section and is counted as "spill" (bytes and pools) in the log and the exit report.
//
// 2. (part 2, below) placed render and depth targets at title addresses of the no-access reservation share video
//    memory by title page, as on the console.
//
// Different from the archived layer (its write-combined memory was host RAM that a thread copied to the GPU each
// frame): here the title's own stores land in video memory, there is no copy and no thread between title and GPU.
#include "xs.h"
#include "xs_translate.h"
#include "xl_mem.h"

#include <immintrin.h>
#include <vector>

namespace xs {
namespace home {

static uint64_t qpc() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}
static double ms_since(uint64_t from) {
    static const double per_ms = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart) / 1e3;
    }();
    return double(qpc() - from) / per_ms;
}

// ---------------------------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------------------------
static bool g_wc_vram = true;              // XL_WC_POOL=ram: step A (RAM sections, pinned) for every pool
static uint64_t g_wc_min = 256ull << 20;   // XL_WC_POOL_MIN_MB: smaller pools stay RAM (steering costs 0.1-3 s each)

// ---------------------------------------------------------------------------------------------------------------
// Part 1: pools whose home is a GPU upload heap
// ---------------------------------------------------------------------------------------------------------------
struct BarPool {
    uint64_t base, size;           // the title's range (= the mapping)
    host::ID3D12Heap* heap;
    host::ID3D12Resource* buffer;  // the one buffer over all of it: the region
    uint32_t region;
    bool gpu_writable;
    double create_ms, map_ms, blocked_ms;
};
static const uint32_t kMaxPools = 64;
static BarPool g_pools[kMaxPools];
static SRWLOCK g_pool_lock = SRWLOCK_INIT;    // the table; held across a whole provide (one steering at a time)
static std::atomic<uint64_t> g_pool_bytes, g_pools_made, g_pools_released;
static std::atomic<uint64_t> g_declined_small, g_declined_class, g_declined_failed, g_declined_elsewhere, g_declined_no_hint;
static std::atomic<uint64_t> g_spill_pools, g_spill_bytes;   // did not fit under the VRAM limit: stayed RAM
static std::atomic<uint64_t> g_steer_regions, g_steer_ms_x1000;

uint64_t pool_bytes() { return g_pool_bytes.load(std::memory_order_relaxed); }

// Steering the CPU address of a GPU upload heap (measured 2026-11-29 with xl-scratch\vramhome\steer.exe and trace.exe,
// RTX 5080, driver 32.0.16.2114):
//   - The address is chosen by the KERNEL inside CreateHeap (no user-mode call of the runtime or driver reserves it; the
//     region is private, committed, of the heap's size), not at Map: blocking must surround CreateHeap.
//   - Unhindered it is the first free fit above the process' randomised bottom-up start B (1.2-2.5 TiB here), i.e.
//     above the title's 2^40 limit. When nothing fits above B, the kernel walks DOWN from B in 2 GiB-aligned steps
//     and takes the first candidate that fits; each failed candidate costs milliseconds (blocking everything from 2^40
//     up: 2.6 s for a walk of 1 TiB with 2,200 MiB, 6.6 s for 1.4 TiB with 32 MiB; blocking everything but one hole
//     at 20 GiB: 5-9 s). Landing addresses: the highest 2 GiB-aligned fit below the blocked space.
// So the hole is the HIGHEST 4 GiB-aligned stretch below 2^40 that is free for the pool (the walk is shortest and the
// pool lies in one 4 GiB window, as xmem's rule X2 wants), and only the free stretches above it that could hold the
// pool are reserved, each but its first GiB, so that other threads can still allocate up to 1 GiB there meanwhile.
// The cost is paid once per pool, at the title's allocation (start-up): logged and counted.
struct Blocks {
    void* at[1024];
    uint32_t n = 0;
};
static void block_above(uintptr_t hole_end, size_t need, Blocks* b) {
    const size_t keep = need > (1ull << 30) + 65536 ? (1ull << 30) : (need > 131072 ? (need - 65536) & ~0xFFFFull : 0);
    const uintptr_t top = 0x7FFFFFFE0000ull;
    for (uintptr_t at = hole_end; at < top && b->n < 1024;) {
        MEMORY_BASIC_INFORMATION m;
        if (!VirtualQuery((void*)at, &m, sizeof m)) {
            break;
        }
        const uintptr_t r_lo = (uintptr_t)m.BaseAddress, r_hi = r_lo + m.RegionSize;
        if (m.State == MEM_FREE) {
            uintptr_t a = ((r_lo > hole_end ? r_lo : hole_end) + 0xFFFF) & ~(uintptr_t)0xFFFF, e = r_hi & ~(uintptr_t)0xFFFF;
            if (e > a && e - a >= need) {
                a += keep;
                if (void* p = VirtualAlloc((void*)a, e - a, MEM_RESERVE, PAGE_NOACCESS)) {
                    b->at[b->n++] = p;
                }
            }
        }
        at = r_hi > at ? r_hi : at + 0x10000;
    }
}
// With bottom-up ASLR off (xlaunch) the kernel's walk starts near the bottom of the address space and goes UP, first
// fit: blocking the few free stretches below xmem's own pick that could hold the pool lands the mapping exactly there
// (measured: 25-38 ms per pool instead of seconds, design 14.7). Same keep rule as above.
static void block_below(uintptr_t hole, size_t need, Blocks* b) {
    const size_t keep = need > (1ull << 30) + 65536 ? (1ull << 30) : (need > 131072 ? (need - 65536) & ~0xFFFFull : 0);
    for (uintptr_t at = 0x10000; at < hole && b->n < 1024;) {
        MEMORY_BASIC_INFORMATION m;
        if (!VirtualQuery((void*)at, &m, sizeof m)) {
            break;
        }
        const uintptr_t r_lo = (uintptr_t)m.BaseAddress, r_hi = r_lo + m.RegionSize;
        if (m.State == MEM_FREE) {
            uintptr_t a = (r_lo + 0xFFFF) & ~(uintptr_t)0xFFFF, e = (r_hi < hole ? r_hi : hole) & ~(uintptr_t)0xFFFF;
            if (e > a && e - a >= need) {
                a += keep;
                if (void* p = VirtualAlloc((void*)a, e - a, MEM_RESERVE, PAGE_NOACCESS)) {
                    b->at[b->n++] = p;
                }
            }
        }
        at = r_hi > at ? r_hi : at + 0x10000;
    }
}
static bool bottom_up_off() {
    static const bool off = [] {
        PROCESS_MITIGATION_ASLR_POLICY a{};
        return GetProcessMitigationPolicy(GetCurrentProcess(), ProcessASLRPolicy, &a, sizeof a) && !a.EnableBottomUpRandomization;
    }();
    return off;
}
static bool free_for(uintptr_t at, uint64_t span) {
    MEMORY_BASIC_INFORMATION m;
    return at && VirtualQuery((void*)at, &m, sizeof m) && m.State == MEM_FREE &&
           (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize >= at + span;
}
static std::atomic<uint64_t> g_placed_low, g_placed_top;
static void unblock(Blocks* b) {
    for (uint32_t i = 0; i < b->n; i++) {
        VirtualFree(b->at[i], 0, MEM_RELEASE);
    }
    b->n = 0;
}
// The highest 4 GiB-aligned address H in [lowest, highest] with [H, H + span) free; 0 if none.
static uintptr_t top_hole(uintptr_t lowest, uintptr_t highest, uint64_t span) {
    const uint64_t k4G = 4ull << 30;
    if (span > k4G) {
        return 0;
    }
    uint64_t limit = (uint64_t)highest + 1;
    if (limit > (1ull << 40)) {
        limit = 1ull << 40;
    }
    for (uint64_t w = (limit - span) & ~(k4G - 1); w >= lowest && w >= k4G; w -= k4G) {
        MEMORY_BASIC_INFORMATION m;
        if (VirtualQuery((void*)(uintptr_t)w, &m, sizeof m) && m.State == MEM_FREE &&
            (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize >= w + span) {
            return (uintptr_t)w;
        }
    }
    return 0;
}

// The watcher lets the address space go as soon as the kernel has taken the hole (inside CreateHeap), or when the
// creation has returned, or after 10 s.
struct Watch {
    Blocks* blocks;
    uintptr_t hole;
    std::atomic<bool> done{false};
    SRWLOCK lock = SRWLOCK_INIT;
    uint64_t from;
    double blocked_ms = 0;
};
static DWORD WINAPI watcher(void* arg) {
    Watch& w = *(Watch*)arg;
    for (;;) {
        MEMORY_BASIC_INFORMATION m;
        const bool taken = VirtualQuery((void*)w.hole, &m, sizeof m) && m.State != MEM_FREE;
        if (taken || w.done.load(std::memory_order_acquire) || ms_since(w.from) > 10000) {
            break;
        }
        Sleep(1);
    }
    AcquireSRWLockExclusive(&w.lock);
    if (w.blocks->n) {
        unblock(w.blocks);
        w.blocked_ms = ms_since(w.from);
    }
    ReleaseSRWLockExclusive(&w.lock);
    return 0;
}

static void bar_publish(uint32_t slot, uint64_t lo, uint64_t hi);   // part 3
static void reads_idle();
static void reads_log();

static void say_decline(const char* why, size_t bytes, std::atomic<uint64_t>& counter) {
    const uint64_t n = counter.fetch_add(1, std::memory_order_relaxed);
    if (n < 8) {
        xl::log("d3d12_xs home: a write-combined pool of %.1f MiB stays in RAM (a section, pinned as before): %s", bytes / 1048576.0, why);
    }
}

static void* provide(void*, size_t bytes, uint64_t flags, uint32_t protect, uint32_t kind, uint32_t cls, void* at,
                     uintptr_t lowest, uintptr_t highest, uint32_t* provided) {
    *provided = 0;
    if (cls != XL_MEM_CLASS_SHARED_WC || !g_wc_vram) {
        if (cls == XL_MEM_CLASS_SHARED_WC) {
            g_declined_class++;
        }
        return nullptr;   // every other class keeps xmem's home (RAM), see the head of this file
    }
    if (bytes < g_wc_min) {
        g_declined_small++;
        return nullptr;   // small pools: RAM; the GPU reads them at bus speed and they cost one region each
    }
    if (FAILED(host_start()) || !g_host.device) {
        say_decline("no host device", bytes, g_declined_failed);
        return nullptr;
    }
    const uint64_t span = (bytes + 0xFFFF) & ~0xFFFFull;
    // The kernel reserves a heap's mapping in 2 MiB units (measured in the game: a 2,199 MiB pool needs 2,200 MiB of
    // free address space below the blocked stretches, else the walk goes one 2 GiB step further down and the mapping
    // straddles a 4 GiB boundary). The hole and the blocking use that size; the title's range stays `span`.
    const uint64_t kernel_span = (span + 0x1FFFFF) & ~0x1FFFFFull;
    // The VRAM owner's budget (D12.1): what does not fit is a counted spill, never a silent one.
    const uint64_t limit = vram::limit(), held = vram::in_use();
    if (held + span > limit) {
        g_spill_pools++;
        g_spill_bytes += span;
        xl::log("d3d12_xs home: SPILL: a write-combined pool of %.1f MiB does not fit under the VRAM limit (%.0f MiB held of %.0f): "
                "its home stays RAM (counted)", bytes / 1048576.0, held / 1048576.0, limit / 1048576.0);
        return nullptr;
    }
    AcquireSRWLockExclusive(&g_pool_lock);
    uint32_t slot = kMaxPools;
    for (uint32_t i = 0; i < kMaxPools && slot == kMaxPools; i++) {
        if (!g_pools[i].heap) {
            slot = i;
        }
    }
    if (slot == kMaxPools) {
        ReleaseSRWLockExclusive(&g_pool_lock);
        say_decline("more than 64 pools", bytes, g_declined_failed);
        return nullptr;
    }
    BarPool p{};
    // Where: xmem's own pick when bottom-up ASLR is off and that place is free for the kernel's size (blocking below
    // it), else the highest free 4 GiB window below 2^40 (blocking above it).
    const uintptr_t pick = (uintptr_t)at;
    const bool low = bottom_up_off() && pick >= lowest && pick + kernel_span - 1 <= highest &&
                     (kernel_span > (4ull << 30) || (pick >> 32) == ((pick + kernel_span - 1) >> 32)) && free_for(pick, kernel_span);
    const uintptr_t hole = low ? pick : top_hole(lowest, highest, kernel_span);
    if (!hole) {
        ReleaseSRWLockExclusive(&g_pool_lock);
        say_decline("no free 4 GiB window below 2^40 inside the title's limits", bytes, g_declined_no_hint);
        return nullptr;
    }
    const uint64_t t0 = qpc();
    Blocks blocks;
    if (low) {
        block_below(hole, kernel_span, &blocks);
        g_placed_low++;
    } else {
        block_above(hole + kernel_span, kernel_span, &blocks);
        g_placed_top++;
    }
    g_steer_regions += blocks.n;
    const uint32_t blocks_n = blocks.n;
    Watch w;
    w.blocks = &blocks;
    w.hole = hole;
    w.from = qpc();
    HANDLE thread = CreateThread(nullptr, 0, watcher, &w, 0, nullptr);
    host::D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = span;
    hd.Properties.Type = host::D3D12_HEAP_TYPE_GPU_UPLOAD;
    hd.Alignment = 65536;
    // Buffers and textures on one heap (resource heap tier 2): GPU-written targets of the pool can be placed on it.
    // Not zeroed: the console does not zero a commit either (XMemVirtualAlloc promises no contents).
    hd.Flags = host::D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
    HRESULT hr = g_host.device->CreateHeap(&hd, __uuidof(host::ID3D12Heap), (void**)&p.heap);
    XS_PROBE("home: CreateHeap (pool in video memory)", span, hr);
    w.done.store(true, std::memory_order_release);
    if (thread) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
    AcquireSRWLockExclusive(&w.lock);
    if (blocks.n) {
        unblock(&blocks);
        w.blocked_ms = ms_since(w.from);
    }
    ReleaseSRWLockExclusive(&w.lock);
    p.blocked_ms = w.blocked_ms;
    g_steer_ms_x1000 += (uint64_t)(w.blocked_ms * 1000);
    if (SUCCEEDED(hr)) {
        vram::residency_priority(p.heap, host::D3D12_RESIDENCY_PRIORITY_HIGH);
        host::D3D12_RESOURCE_DESC d{};
        d.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = span;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;   // the GPU writes the pool (protection 0x2000)
        hr = g_host.device->CreatePlacedResource(p.heap, 0, &d, host::D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 __uuidof(host::ID3D12Resource), (void**)&p.buffer);
    }
    p.create_ms = ms_since(t0);
    void* cpu = nullptr;
    if (SUCCEEDED(hr)) {
        const uint64_t t1 = qpc();
        hr = p.buffer->Map(0, nullptr, &cpu);
        p.map_ms = ms_since(t1);
    }
    at = (void*)hole;   // for the log line below
    const uintptr_t a = (uintptr_t)cpu;
    const bool inside = cpu && a >= lowest && a + span - 1 <= highest && !(a & 0xFFFF) &&
                        (span > (4ull << 30) || (a >> 32) == ((a + span - 1) >> 32));
    if (FAILED(hr) || !inside) {
        if (FAILED(hr)) {
            char why[96];
            _snprintf_s(why, sizeof why, _TRUNCATE, "the GPU upload heap was not made or mapped (%#lx)", hr);
            say_decline(why, bytes, g_declined_failed);
        } else {
            char why[160];
            _snprintf_s(why, sizeof why, _TRUNCATE, "its mapping landed at %p, not inside %#llx..%#llx in one 4 GiB window (asked for %p, %s)",
                        cpu, (unsigned long long)lowest, (unsigned long long)highest, at, low ? "from below" : "from the top");
            say_decline(why, bytes, g_declined_elsewhere);
        }
        if (p.buffer) {
            p.buffer->Release();
        }
        if (p.heap) {
            p.heap->Release();
        }
        ReleaseSRWLockExclusive(&g_pool_lock);
        return nullptr;
    }
    Region region;
    region.base = a;
    region.size = span;
    region.host_gpu = p.buffer->GetGPUVirtualAddress();
    region.buffer = p.buffer;
    region.kind = kRegionBar;
    p.base = a;
    p.size = span;
    p.region = region_add(region);
    p.gpu_writable = (kind & XL_MEM_GPU_WRITE) != 0;
    g_pools[slot] = p;
    bar_publish(slot, a, a + span);
    g_pool_bytes += span;   // (with the table, under the lock: audit)
    mem::rows[mem::R_POOL_BAR].make((int64_t)span);
    ReleaseSRWLockExclusive(&g_pool_lock);
    g_pools_made++;
    xl_mem_report_commit(XL_COMMIT_VRAM_HEAPS, (int64_t)span);   // every byte of a heap is system commit too (L6)
    xl::log("d3d12_xs home: write-combined pool %#llx..%#llx (%.1f MiB, flags %#llx, protection %#x) has its home in video "
            "memory: a GPU upload heap mapped %s the address xmem chose; region %u at GPU %#llx (delta %+lld); heap and buffer "
            "%.1f ms, Map %.1f ms (address space held for %.2f ms, %u stretches, placed %s), VRAM held now %.0f of %.0f MiB",
            (unsigned long long)a, (unsigned long long)(a + span), bytes / 1048576.0, (unsigned long long)flags, protect,
            cpu == at ? "at" : "near", p.region, (unsigned long long)region.host_gpu, (long long)(region.host_gpu - a),
            p.create_ms, p.map_ms, p.blocked_ms, (unsigned)blocks_n, low ? "from below (bottom-up ASLR off)" : "from the top",
            vram::in_use() / 1048576.0,
            vram::limit() / 1048576.0);
    (void)kind;
    *provided = XL_MEM_PROVIDED_BAR | XL_MEM_PROVIDED_NO_DECOMMIT | XL_MEM_PROVIDED_NO_PROTECT;
    return cpu;
}

static std::atomic<uint64_t> g_pools_deferred;   // released behind a point: the drain before it timed out
// Pools out of the table whose heap has not gone yet (deferred behind a point, being closed, or kept for good when no
// record could be made): still in g_pool_bytes and the ledger's row, counted on the table's side by audit() (drainfix
// audit N2). Under g_pool_lock, with the counter and the row.
static int64_t g_pools_closing, g_pools_closing_bytes;
static void pool_free(void* context) {
    BarPool* gone = (BarPool*)context;
    gone->buffer->Release();   // its mapping goes with it
    gone->heap->Release();
    XS_PROBE("home: pool heap released", gone->size, 0);
    AcquireSRWLockExclusive(&g_pool_lock);
    g_pool_bytes -= gone->size;
    mem::rows[mem::R_POOL_BAR].drop((int64_t)gone->size);
    g_pools_closing--;
    g_pools_closing_bytes -= (int64_t)gone->size;
    ReleaseSRWLockExclusive(&g_pool_lock);
    g_pools_released++;
    xl_mem_report_commit(XL_COMMIT_VRAM_HEAPS, -(int64_t)gone->size);
    static std::atomic<long> said;
    if (said.fetch_add(1) < 16) {
        xl::log("d3d12_xs home: write-combined pool %#llx (%.1f MiB) released by the title: region out, heap closed",
                (unsigned long long)gone->base, gone->size / 1048576.0);
    }
    HeapFree(GetProcessHeap(), 0, gone);
}

// After XL_MEM_RANGE_RELEASING (the range is out of xmem's directory; the title's CPU no longer uses it). I3: the region
// leaves the address map first, the title's queues finish what they were given (bounded; not during process shutdown,
// where the heap simply goes with the device), then buffer and heap go. When the drain times out (a queue parked at a
// gate) they go only once a point of every queue has completed (release_after_point): the mapping, and with it the
// title's address range, stays the host's until then (nothing of the title is there: the range has left xmem's books).
static void unprovide(void*, void* base, size_t bytes) {
    AcquireSRWLockExclusive(&g_pool_lock);
    BarPool* p = nullptr;
    for (uint32_t i = 0; i < kMaxPools && !p; i++) {
        if (g_pools[i].heap && g_pools[i].base == (uint64_t)(uintptr_t)base) {
            p = &g_pools[i];
        }
    }
    if (!p) {
        ReleaseSRWLockExclusive(&g_pool_lock);
        xl::log("d3d12_xs home: xmem gave back %p + %#zx, which is no pool of ours (ignored)", base, bytes);
        return;
    }
    BarPool* gone = (BarPool*)HeapAlloc(GetProcessHeap(), 0, sizeof(BarPool));
    if (!gone) {
        // No memory for the record: the heap is kept for good (a leak, said) rather than freed under the GPU.
        g_pools_closing++;
        g_pools_closing_bytes += (int64_t)p->size;
        *p = {};
        bar_publish((uint32_t)(p - g_pools), 0, 0);
        ReleaseSRWLockExclusive(&g_pool_lock);
        xl::log("d3d12_xs home: no memory to release the pool at %p: its heap is kept", base);
        return;
    }
    *gone = *p;
    *p = {};
    g_pools_closing++;
    g_pools_closing_bytes += (int64_t)gone->size;
    bar_publish((uint32_t)(p - g_pools), 0, 0);
    ReleaseSRWLockExclusive(&g_pool_lock);
    region_remove(gone->region);
    typedef BOOLEAN(NTAPI * ShutdownFn)();
    static ShutdownFn shutting = (ShutdownFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress");
    if (!shutting || !shutting()) {
        raw_window::forget(gone->buffer);
        if (!queues_drain("a write-combined pool in video memory is released") && !drain_timeout_free()) {
            g_pools_deferred++;
            release_after_point(pool_free, gone, "a write-combined pool in video memory");
            return;
        }
    }
    pool_free(gone);
}

// The exit report when the launcher ends the run with TerminateProcess (DllMain's report never runs then): the
// launcher sets "gulfstream-report-<pid>" (manual reset, set once, never reset) and waits for each module's answer; ours
// is "gulfstream-reported-d3d-<pid>", after the module's counters (with the VRAM owner, spill and the ledger) are written.
static DWORD WINAPI report_thread(void*) {
    wchar_t name[64];
    swprintf_s(name, L"Local\\gulfstream-report-%lu", GetCurrentProcessId());
    HANDLE ask = CreateEventW(nullptr, TRUE, FALSE, name);   // xmem's governor makes the same one: whoever is first
    swprintf_s(name, L"Local\\gulfstream-reported-d3d-%lu", GetCurrentProcessId());
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, name);
    if (ask && done && WaitForSingleObject(ask, INFINITE) == WAIT_OBJECT_0) {
        const char* why = g_run_end_why.load();
        log_counters(why ? why : "exit (the launcher ends the run)");
        SetEvent(done);
    }
    return 0;
}

void configure() {
    static INIT_ONCE report_once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &report_once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            HMODULE self = nullptr;   // the thread waits for the rest of the process: the module stays loaded under it
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&report_thread, &self);
            if (HANDLE t = CreateThread(nullptr, 0, report_thread, nullptr, 0, nullptr)) {
                CloseHandle(t);
            }
            return TRUE;
        },
        nullptr, nullptr);
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            wchar_t value[32];
            if (GetEnvironmentVariableW(L"XL_WC_POOL", value, 32) && !_wcsicmp(value, L"ram")) {
                g_wc_vram = false;
            }
            if (GetEnvironmentVariableW(L"XL_WC_POOL_MIN_MB", value, 32)) {
                g_wc_min = (uint64_t)_wtoi64(value) << 20;
            }
            if (!g_wc_vram) {
                xl::log("d3d12_xs home: XL_WC_POOL=ram: write-combined pools stay RAM sections (step A)");
                return TRUE;
            }
            // The pools come right after this call (before the title makes its device): the host device first.
            if (FAILED(host_start())) {
                xl::log("d3d12_xs home: no host device at D3D12ConfigureVirtualMemoryX: write-combined pools stay RAM");
                return TRUE;
            }
            host::D3D12_FEATURE_DATA_D3D12_OPTIONS16 o16{};
            if (FAILED(g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_D3D12_OPTIONS16, &o16, sizeof o16)) ||
                !o16.GPUUploadHeapSupported) {
                xl::log("d3d12_xs home: the host has no GPU upload heaps (resizable BAR off?): write-combined pools stay RAM");
                return TRUE;
            }
            static xl_mem_backing2 provider{provide, unprovide, nullptr};
            xl_mem_set_backing2(&provider);
            xl::log("d3d12_xs home: write-combined graphics pools of %llu MiB and more get their home in video memory (GPU "
                    "upload heaps; XL_WC_POOL=ram turns it off); VRAM limit %.0f MiB",
                    (unsigned long long)(g_wc_min >> 20), vram::limit() / 1048576.0);
            return TRUE;
        },
        nullptr, nullptr);
}

// ---------------------------------------------------------------------------------------------------------------
// Part 2: placed GPU-written targets share video memory by title page, as on the console
// ---------------------------------------------------------------------------------------------------------------
// The title places its render and depth targets at addresses of its 24 GiB no-access reservation (class ALIAS) and
// reuses the same addresses for several targets over a frame (the console's aliasing: the memory is one, the title
// orders the uses with its own barriers and discards). Before this, every such target got host memory of its own
// (66 dedicated heaps, 4.1 GiB in the game). Here a target there is a host RESERVED texture whose 64 KiB tiles are
// mapped onto tiles of the layer's tile heaps, and the tile under host tile i is keyed by the title page it stands for:
//   host tile i <-> title page (address >> 16) + i, if the address is 64 KiB aligned and the page lies wholly inside the
//   console's size of the target (xg_xs); every other host tile (a page shared with a neighbour, the host's layout
//   being larger than the console's) gets a private tile.
// So two targets that overlap on the console share the tiles of the pages they overlap in (no more memory than the
// console needs), and two that do not overlap never share a tile (no corruption, whatever the host's sizes are).
// Contents: as on the console, an aliased target's bytes are undefined after another target used the memory; the host
// also needs its compression metadata initialised: every realisation discards the target once (as every placed host
// target here), and a title barrier from layout UNDEFINED on an aliased target carries the DISCARD flag (xs_list.cpp).
// Costs: CreateReservedResource 28 us p50 (F6), one UpdateTileMappings per tile heap involved, the discard round trip;
// all at the target's first use (start-up), never per frame. Tiles of a target that ends go back three presents later
// (the GPU may still be using it); without presents after a second, behind a drain of the title's queues.
// Not covered (counted, fall back to a target of its own): MSAA, arrays or 3D with packed mips, and targets outside
// no-access ranges (pools: their own bytes are there; D5.3 would place them on the pool's heap).
static const uint32_t kTilesPerHeap = 1024;             // 64 MiB heaps
static const uint32_t kMaxTileHeaps = 256;              // 16 GiB at most
static const uint64_t kTile = 65536;
struct TileHeap {
    host::ID3D12Heap* heap;
    uint64_t free_bits[kTilesPerHeap / 64];             // 1 = free
    uint32_t used;
};
static TileHeap g_theaps[kMaxTileHeaps];
static uint16_t g_tile_refs[kMaxTileHeaps * kTilesPerHeap];
static uint64_t g_tile_page[kMaxTileHeaps * kTilesPerHeap];   // title page a shared tile stands for (+1), 0: private
static uint32_t* g_page_leaf[256];                        // title page -> tile id + 1, a 256 KiB leaf per 4 GiB (< 2^40)
static SRWLOCK g_tile_lock = SRWLOCK_INIT;
static std::atomic<uint64_t> g_tile_heap_bytes, g_tiles_used;
static std::atomic<uint64_t> g_targets_made, g_targets_gone, g_targets_fallback, g_targets_failed;
static std::atomic<uint64_t> g_tiles_asked, g_tiles_shared, g_tiles_private, g_alias_targets, g_discards_added;
static std::atomic<uint64_t> g_target_host_bytes, g_target_ns, g_map_calls, g_tiles_on_pool, g_targets_on_pool;
static bool g_pool_targets_on = true;   // XL_POOL_TARGETS=0: targets in video-memory pools get memory of their own
static bool g_paged_targets_on = true;  // XL_PAGED_TARGETS=0: targets in page-mapped memory get memory of their own
static std::atomic<uint64_t> g_tiles_by_phys, g_targets_paged;

uint64_t target_bytes() { return g_tile_heap_bytes.load(std::memory_order_relaxed); }

// Keys: a title page (address >> 16, below 2^24) or, with kPhysKey, a PHYSICAL page number (xmem's, below 2^22): the
// console's memory of a target in page-mapped memory is the physical pages mapped under it, and two targets over the
// same physical pages share it wherever the title maps them (measured in the game: 44,906 pieces of page-mapped
// targets over 10,769 distinct pages, 2,803 MiB of own memory for 673 MiB of the console's).
static const uint64_t kPhysKey = 1ull << 62;
static uint32_t* g_phys_leaf[64];                         // physical page -> tile id + 1, 256 KiB per 4 GiB of pages
static uint32_t* page_slot(uint64_t key, bool make) {
    const bool phys = (key & kPhysKey) != 0;
    const uint64_t page = key & ~kPhysKey, top = page >> 16;
    uint32_t** leaves = phys ? g_phys_leaf : g_page_leaf;
    if (top >= (phys ? 64u : 256u)) {
        return nullptr;
    }
    if (!leaves[top] && make) {
        leaves[top] = (uint32_t*)VirtualAlloc(nullptr, 65536 * sizeof(uint32_t), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (leaves[top]) {
            mem::rows[mem::R_TABLES].grow(65536 * sizeof(uint32_t));
        }
    }
    return leaves[top] ? &leaves[top][page & 0xFFFF] : nullptr;
}

// Under g_tile_lock. A free tile (lowest heap first, so that high heaps run empty and go back); ~0u: none.
static uint32_t tile_take() {
    for (uint32_t h = 0; h < kMaxTileHeaps; h++) {
        TileHeap& t = g_theaps[h];
        if (!t.heap) {
            host::D3D12_HEAP_DESC hd{};
            hd.SizeInBytes = kTilesPerHeap * kTile;
            hd.Properties.Type = host::D3D12_HEAP_TYPE_DEFAULT;
            hd.Alignment = kTile;
            hd.Flags = host::D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;   // targets are discarded before their first use
            if (vram::in_use() + hd.SizeInBytes > vram::limit()) {
                static std::atomic<long> said;
                if (said.fetch_add(1) < 4) {
                    xl::log("d3d12_xs home: SPILL: a tile heap for targets would pass the VRAM limit (%.0f of %.0f MiB held): made "
                            "anyway (targets cannot be dropped), counted", vram::in_use() / 1048576.0, vram::limit() / 1048576.0);
                }
                g_spill_pools++;   // the spill counter of the owner: what had to go above the limit
                g_spill_bytes += hd.SizeInBytes;
            }
            const HRESULT heap_hr = g_host.device->CreateHeap(&hd, __uuidof(host::ID3D12Heap), (void**)&t.heap);
            XS_PROBE("home: CreateHeap (tile heap)", h, heap_hr);
            if (FAILED(heap_hr)) {
                t.heap = nullptr;
                return ~0u;
            }
            vram::residency_priority(t.heap, host::D3D12_RESIDENCY_PRIORITY_HIGH);
            for (auto& w : t.free_bits) {
                w = ~0ull;
            }
            t.used = 0;
            g_tile_heap_bytes += hd.SizeInBytes;
            mem::rows[mem::R_TARGET_HEAPS].make((int64_t)hd.SizeInBytes);
            xl_mem_report_commit(XL_COMMIT_VRAM_HEAPS, (int64_t)hd.SizeInBytes);
        }
        if (t.used == kTilesPerHeap) {
            continue;
        }
        for (uint32_t w = 0; w < kTilesPerHeap / 64; w++) {
            if (t.free_bits[w]) {
                unsigned long bit;
                _BitScanForward64(&bit, t.free_bits[w]);
                t.free_bits[w] &= ~(1ull << bit);
                t.used++;
                g_tiles_used++;
                mem::rows[mem::R_TARGET_TILES].make((int64_t)kTile);
                return h * kTilesPerHeap + w * 64 + bit;
            }
        }
    }
    return ~0u;
}
// Under g_tile_lock: one reference less; the tile is free at 0 (and its page no longer names it).
static void tile_unref(uint32_t id) {
    if (--g_tile_refs[id]) {
        return;
    }
    if (g_tile_page[id]) {
        if (uint32_t* slot = page_slot(g_tile_page[id] - 1, false)) {
            if (*slot == id + 1) {
                *slot = 0;
            }
        }
        g_tile_page[id] = 0;
    }
    TileHeap& t = g_theaps[id / kTilesPerHeap];
    t.free_bits[(id % kTilesPerHeap) / 64] |= 1ull << (id % 64);
    t.used--;
    g_tiles_used--;
    mem::rows[mem::R_TARGET_TILES].drop((int64_t)kTile);
}
// Under g_tile_lock: empty tile heaps go back to the host (all of them with `all`, else all but the lowest).
static void heaps_trim(bool all) {
    for (uint32_t h = kMaxTileHeaps; h-- > 0;) {
        TileHeap& t = g_theaps[h];
        if (t.heap && !t.used && (all || h > 0)) {
            t.heap->Release();
            XS_PROBE("home: tile heap released", h, 0);
            t.heap = nullptr;
            g_tile_heap_bytes -= kTilesPerHeap * kTile;
            mem::rows[mem::R_TARGET_HEAPS].drop((int64_t)(kTilesPerHeap * kTile));
            xl_mem_report_commit(XL_COMMIT_VRAM_HEAPS, -(int64_t)(kTilesPerHeap * kTile));
        }
    }
}

// What a target over the arena keeps (outside its 64-byte record: the record marks itself with place.block = kArena and
// place.size4k = the index here).
static const uint16_t kArena = 0xFFFE;
// A target inside a pool whose home is video memory (D5.3) maps the pool's OWN 64 KiB tiles for the title pages of its
// console size: its memory IS the pool's memory, as on the console (no VRAM of its own, aliasing by page for free).
// Such a tile is kPoolTile | its index in the pool's heap; the target holds a reference on that heap.
static const uint32_t kPoolTile = 0x80000000u;
struct Target {
    host::ID3D12Resource* h;
    uint32_t* tiles;   // tile id per host tile (arena), or kPoolTile | tile of the pool's heap
    uint32_t count;
    uint32_t arena;    // of them arena tiles (references held)
    bool aliased;      // shares at least one tile with another target (pool tiles: always assumed)
    host::ID3D12Heap* pool_heap;   // the pool's heap (a reference), null for targets of the no-access reservation
    uint32_t next_free;
    uint64_t map_value;  // the tile-mapping queue's fence value after its mappings and discard: it goes only after that
};
static Target* g_targets;   // reserved for 1 << 20, committed as it grows
static uint32_t g_target_count = 1, g_target_committed, g_target_free;
// Ended targets whose host texture and tiles wait for the GPU (gone_run). Address space for one entry per target slot
// (it can never be full), committed in 64 KiB steps as it grows; in the order they ended (serial).
struct Gone {
    uint32_t index;
    uint64_t frame, ticks, serial;
};
static const uint32_t kGoneMax = 1u << 20;
static const uint32_t kGoneBacklog = 4096;   // more waiting: no new target over the arena (target_realize: S_FALSE)
static Gone* g_gone;
static uint32_t g_gone_n, g_gone_committed;
static uint64_t g_gone_serial;               // of the latest entry
// After a drain that timed out (a title queue parked at a gate): a point of every queue and the newest entry it covers;
// nothing is released on the guess the drain used to make (before 2026-12-02: every entry went after the 2 s).
static uint64_t g_gone_point_values[64], g_gone_point_covers;
static uint32_t g_gone_point_serials[64];
static bool g_gone_point_asked;
static std::atomic<uint64_t> g_gone_released, g_gone_by_point, g_gone_drain_timeouts, g_gone_points, g_arena_backlog_refused,
    g_gone_unrecorded;

// The layer's queue for tile mappings and the first discard of a target (direct: discards need it). Its fence and value
// live for the process (drainfix audit S3): a queue released at targets_idle leaves them, the next one reuses them, so
// values stay monotonic, g_mq_wait_fence stays the right fence and an ended target's map_value still compares.
static struct MapQueue {
    host::ID3D12CommandQueue* queue;
    host::ID3D12CommandAllocator* allocator;
    host::ID3D12GraphicsCommandList7* list;
    host::ID3D12Fence* fence;
    uint64_t value;
} g_mq;
static void release_map_queue(MapQueue& q, bool keep_fence = false) {
    if (q.list) q.list->Release();
    if (q.allocator) q.allocator->Release();
    if (q.queue) q.queue->Release();
    q.list = nullptr;
    q.allocator = nullptr;
    q.queue = nullptr;
    if (!keep_fence) {
        if (q.fence) q.fence->Release();
        q = {};
    }
}

// The caller owns g_tile_lock from initialization through its last use. A failed attempt leaves
// the published state empty, so another resource can retry without borrowing half of a queue.
static HRESULT map_queue_locked(bool stop_before_list = false, bool* old_ready = nullptr) {
    if (g_mq.queue) return S_OK;
    MapQueue staged{};
    host::D3D12_COMMAND_QUEUE_DESC d{};
    d.Type = host::D3D12_COMMAND_LIST_TYPE_DIRECT;
    auto* device = g_host.device;
    HRESULT hr = device->CreateCommandQueue(&d, IID_PPV_ARGS(&staged.queue));
    if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(d.Type, IID_PPV_ARGS(&staged.allocator));
    if (SUCCEEDED(hr) && stop_before_list) {
        *old_ready = staged.queue != nullptr;    // negative control for the previous readiness check
        hr = E_OUTOFMEMORY;
    }
    if (SUCCEEDED(hr)) hr = device->CreateCommandList(0, d.Type, staged.allocator, nullptr, IID_PPV_ARGS(&staged.list));
    if (SUCCEEDED(hr)) hr = staged.list->Close();
    const bool reused = g_mq.fence != nullptr;   // a queue before this one (released at targets_idle) left its fence
    if (SUCCEEDED(hr) && !reused) hr = device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&staged.fence));
    if (FAILED(hr)) {
        release_map_queue(staged);   // (never the reused fence: the candidate does not hold it)
        xl::log("d3d12_xs home: tile queue initialization returned %#lx; candidate released", hr);
        return hr;
    }
    if (reused) {
        staged.fence = g_mq.fence;
        staged.value = g_mq.value;
    }
    g_mq = staged;
    xl::log("d3d12_xs home: the tile-mapping queue %p, its list %p", g_mq.queue, g_mq.list);
    return S_OK;
}

// Called only in a fresh harness process.
extern "C" __declspec(dllexport) int XsTestMapQueueRetry() {
    if (FAILED(host_start())) return 0;
    AcquireSRWLockExclusive(&g_tile_lock);
    bool old_ready = false;
    const bool failed = !g_mq.queue && map_queue_locked(true, &old_ready) == E_OUTOFMEMORY;
    const bool empty = !g_mq.queue && !g_mq.allocator && !g_mq.list && !g_mq.fence;
    const bool retried = empty && SUCCEEDED(map_queue_locked()) && g_mq.queue && g_mq.allocator &&
                         g_mq.list && g_mq.fence;
    if (retried) release_map_queue(g_mq); // no work was submitted
    ReleaseSRWLockExclusive(&g_tile_lock);
    return failed | (old_ready << 1) | (empty << 2) | (retried << 3);
}
// After a CPU wait for the tile-mapping queue that timed out (drainfix 2026-12-02; XCL comparison item 2): the value
// every title queue waits for on the GPU before its next submission (arena_before_execute), and a reference of the
// fence for those waits (kept to the end). While the queue is behind, no new target takes tiles (its allocator is in
// use): target_realize gives it memory of its own. A Signal the host refused breaks the queue for good (S_FALSE).
static std::atomic<uint64_t> g_mq_pending;
static std::atomic<host::ID3D12Fence*> g_mq_wait_fence;
static bool g_mq_broken;
static std::atomic<uint64_t> g_mq_timeouts, g_mq_gpu_waits, g_mq_behind_refused, g_mq_signal_failed, g_gone_map_held;
// Test switches (xmem_vram_test --map-gate): XL_TEST_MAP_GATE_MS=<n>: the first mappings wait on the GPU for a fence a
// CPU thread signals after n ms (always signalled: bounded), and the CPU wait for the queue is 50 ms instead of 2 s.
// XL_MAP_QUEUE_OLD=1 (the control): after the timeout nothing waits on the GPU and gone_run ignores map_value.
// With the gate every target over the arena waits at a gate of its own (gate value n, opened n ms after its mappings).
// XL_MAP_QUEUE_EVENT_WAIT=1 (the control of --map-gate's second gate): the CPU wait on one auto-reset event as before
// the drainfix audit (S1): the late signal of a wait that timed out ends the next wait at once, unchecked.
static DWORD g_mq_gate_ms;
static bool g_mq_old, g_mq_event_wait;
static host::ID3D12Fence* g_mq_gate;
static uint64_t g_mq_gate_value;
static HANDLE g_mq_event;   // only for XL_MAP_QUEUE_EVENT_WAIT=1
// Signals the tile-mapping queue's next value and waits for it on the CPU (2 s, bounded). False: the Signal failed
// (the queue is broken; nothing submitted before can be told done). On a timeout the value is published for the
// title queues' GPU waits and true is returned: the work is ordered before every later title submission.
static bool map_queue_wait() {
    const uint64_t value = g_mq.value + 1;
    const HRESULT hr = g_mq.queue->Signal(g_mq.fence, value);
    XS_PROBE("home: tile-mapping queue Signal", value, hr);
    if (FAILED(hr)) {
        g_mq_broken = true;
        if (g_mq_signal_failed++ < 4) {
            xl::log("d3d12_xs home: the tile-mapping queue refused a Signal (%#lx): new targets get memory of their own", hr);
        }
        return false;
    }
    g_mq.value = value;
    const DWORD ms = g_mq_gate_ms ? 50 : 2000;
    bool done;
    if (g_mq_event_wait) {   // the control: a wake is taken as the end (wrong after a wait that timed out)
        if (!g_mq_event) g_mq_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        done = g_mq.fence->GetCompletedValue() >= value;
        if (!done && g_mq_event) {
            g_mq.fence->SetEventOnCompletion(value, g_mq_event);
            done = WaitForSingleObject(g_mq_event, ms) == WAIT_OBJECT_0 || g_mq.fence->GetCompletedValue() >= value;
        }
    } else {
        // The fence's value decides, a wake is only a hint (drainfix audit S1: the auto-reset event used before kept the
        // late signal of a wait that timed out, and the next target went to the title neither waited for nor published).
        done = cpu_wait_fence(g_mq.fence, value, ms, W_OWN);
    }
    if (!done) {
        g_mq_timeouts++;
        if (!g_mq_old) {
            if (!g_mq_wait_fence.load(std::memory_order_relaxed)) {
                g_mq.fence->AddRef();   // for the title queues' waits, to the end (the fence lives for the process: S3)
                g_mq_wait_fence.store(g_mq.fence, std::memory_order_release);
            }
            g_mq_pending.store(value, std::memory_order_release);
        }
        static std::atomic<long> said;
        if (said.fetch_add(1) < 8) {
            xl::log("d3d12_xs home: the tile-mapping queue did not finish within %lu ms: %s", ms,
                    g_mq_old ? "continuing (XL_MAP_QUEUE_OLD=1)" : "the title's queues wait for it on the GPU");
        }
    }
    return true;
}

void arena_before_execute(host::ID3D12CommandQueue* queue, uint64_t* waited) {
    const uint64_t pending = g_mq_pending.load(std::memory_order_acquire);
    if (pending > *waited) {
        host::ID3D12Fence* fence = g_mq_wait_fence.load(std::memory_order_acquire);
        if (fence->GetCompletedValue() < pending) {
            if (FAILED(queue->Wait(fence, pending))) {
                return;   // not taken as done: the next submission asks again
            }
            host_wait_note(nullptr, HW_ARENA, fence, pending);
            g_mq_gpu_waits++;
        }
        *waited = pending;
    }
}

// Releases the targets whose frame is retired (or all, or after a second without presents behind a drain of the
// title's queues that got through, or behind a point taken after a drain that timed out). Under g_tile_lock.
static void gone_run(bool all) {
    const uint64_t now = counters.frames.load();
    uint64_t covered = 0;
    if (g_gone_point_asked && queues_point_done(g_gone_point_values, g_gone_point_serials)) {
        covered = g_gone_point_covers;   // every entry up to this one ended before the point: the GPU is past them
        g_gone_point_asked = false;
    }
    bool drained = false, tried = false;
    uint32_t kept = 0;
    // Mappings and discards of the tile-mapping queue are not in any title queue's point: a target goes only once that
    // queue has passed its map_value (asked once per run; one fence read).
    const uint64_t mapped = g_gone_n && g_mq.fence ? g_mq.fence->GetCompletedValue() : 0;
    for (uint32_t i = 0; i < g_gone_n; i++) {
        Gone& g = g_gone[i];
        // (The frame it ended in is retired: what was recorded in that frame has completed on every queue. Before:
        // "three presents later", which says nothing about a queue that waits at a gate.)
        const bool retired = frame_retired(g.frame);
        const bool by_point = g.serial <= covered;
        if (!all && !drained && !tried && !retired && !by_point && !g_gone_point_asked && now < g.frame + 3 &&
            ms_since(g.ticks) > 1000) {
            tried = true;
            drained = queues_drain("targets over the tile arena ended without presents");
            if (!drained && drain_timeout_free()) {
                drained = true;   // the control: everything goes on the guess, as before
            } else if (!drained) {
                // Kept: a point of every queue now; the entries so far go once it has completed (asked at each run,
                // no wait; no second drain while it is outstanding).
                queues_point(g_gone_point_values, g_gone_point_serials);
                g_gone_point_covers = g_gone_serial;
                g_gone_point_asked = true;
                g_gone_drain_timeouts++;
                g_gone_points++;
                static std::atomic<long> said;
                if (said.fetch_add(1) < 8) {
                    xl::log("d3d12_xs home: %u ended targets over the tile arena stay until the title's queues pass a point "
                            "(the drain timed out)", g_gone_n);
                }
            }
        }
        const bool map_done = g_mq_old || g_targets[g.index].map_value <= mapped;
        if ((all || drained || retired || by_point) && !map_done) {
            g_gone_map_held++;
            g_gone[kept++] = g;
        } else if (all || drained || retired || by_point) {
            g_gone_released++;
            if (by_point && !retired && !all && !drained) {
                g_gone_by_point++;
            }
            Target& t = g_targets[g.index];
            t.h->Release();
            XS_PROBE("home: reserved target released", t.h, t.count);
            for (uint32_t k = 0; k < t.count; k++) {
                if (!(t.tiles[k] & kPoolTile)) {
                    tile_unref(t.tiles[k]);
                }
            }
            if (t.pool_heap) {
                t.pool_heap->Release();
            }
            HeapFree(GetProcessHeap(), 0, t.tiles);
            t = {};
            t.next_free = g_target_free;
            g_target_free = g.index;
        } else {
            g_gone[kept++] = g;
        }
    }
    g_gone_n = kept;
    heaps_trim(all);
}

static uint32_t target_slot() {
    if (g_target_free) {
        uint32_t i = g_target_free;
        g_target_free = g_targets[i].next_free;
        return i;
    }
    if (!g_targets) {
        g_targets = (Target*)VirtualAlloc(nullptr, sizeof(Target) * (1u << 20), MEM_RESERVE, PAGE_READWRITE);
    }
    if (!g_targets || g_target_count >= (1u << 20)) {
        return 0;
    }
    if (g_target_count >= g_target_committed) {
        VirtualAlloc((char*)g_targets + (size_t)g_target_committed * sizeof(Target), 65536, MEM_COMMIT, PAGE_READWRITE);
        g_target_committed += 65536 / sizeof(Target);
        mem::rows[mem::R_TABLES].grow(65536);
    }
    return g_target_count++;
}

static bool g_arena_on = true;   // XL_TARGET_ARENA=0: every target its own placement (as before)

HRESULT target_realize(Resource* r, const host::D3D12_RESOURCE_DESC* d, const host::D3D12_CLEAR_VALUE* clear, bool enhanced,
                       host::D3D12_BARRIER_LAYOUT layout, host::D3D12_RESOURCE_STATES state) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            wchar_t v[8];
            if (GetEnvironmentVariableW(L"XL_PAGED_TARGETS", v, 8) && v[0] == L'0') {
                g_paged_targets_on = false;
                xl::log("d3d12_xs home: XL_PAGED_TARGETS=0: targets in page-mapped memory get memory of their own");
            }
            if (GetEnvironmentVariableW(L"XL_POOL_TARGETS", v, 8) && v[0] == L'0') {
                g_pool_targets_on = false;
                xl::log("d3d12_xs home: XL_POOL_TARGETS=0: targets inside video-memory pools get memory of their own");
            }
            if (GetEnvironmentVariableW(L"XL_TEST_MAP_GATE_MS", v, 8)) {   // (see g_mq_gate_ms)
                g_mq_gate_ms = (DWORD)_wtoi(v);
            }
            if (GetEnvironmentVariableW(L"XL_MAP_QUEUE_EVENT_WAIT", v, 8) && v[0] == L'1') {   // (see g_mq_event_wait)
                g_mq_event_wait = true;
                xl::log("d3d12_xs home: XL_MAP_QUEUE_EVENT_WAIT=1: the CPU wait for the tile-mapping queue takes an event's "
                        "wake as its end (the control of xmem_vram_test --map-gate)");
            }
            if (GetEnvironmentVariableW(L"XL_MAP_QUEUE_OLD", v, 8) && v[0] == L'1') {   // (see g_mq_old)
                g_mq_old = true;
                xl::log("d3d12_xs home: XL_MAP_QUEUE_OLD=1: after a timed-out wait for the tile-mapping queue nothing waits "
                        "for it (the control of xmem_vram_test --map-gate)");
            }
            if (GetEnvironmentVariableW(L"XL_TARGET_ARENA", v, 8) && v[0] == L'0') {
                g_arena_on = false;
                xl::log("d3d12_xs home: XL_TARGET_ARENA=0: placed targets get memory of their own (no sharing by title page)");
            }
            return TRUE;
        },
        nullptr, nullptr);
    if (!g_arena_on || d->SampleDesc.Count > 1 || d->Dimension == host::D3D12_RESOURCE_DIMENSION_BUFFER) {
        return S_FALSE;
    }
    xl_mem_info info;
    if (!xl_mem_query((const void*)(uintptr_t)r->address, &info)) {
        return S_FALSE;
    }
    // Inside a pool whose home is video memory: the pool's own tiles (D5.3). Else only the no-access reservation; a
    // target in a RAM pool keeps memory of its own (its bytes are the pool's, which the GPU reaches over the bus).
    host::ID3D12Heap* pool_heap = nullptr;
    uint64_t pool_base = 0, pool_size = 0;
    if ((info.kind & XL_MEM_BAR) && g_pool_targets_on) {
        AcquireSRWLockShared(&g_pool_lock);
        for (uint32_t i = 0; i < kMaxPools && !pool_heap; i++) {
            if (g_pools[i].heap && r->address >= g_pools[i].base && r->address < g_pools[i].base + g_pools[i].size) {
                pool_heap = g_pools[i].heap;
                pool_base = g_pools[i].base;
                pool_size = g_pools[i].size;
                pool_heap->AddRef();
            }
        }
        ReleaseSRWLockShared(&g_pool_lock);
    }
    const bool paged = info.cls == XL_MEM_CLASS_PAGED_SHARED || info.cls == XL_MEM_CLASS_PAGED_MIRRORED;
    if (!pool_heap && info.cls != XL_MEM_CLASS_ALIAS && info.cls != XL_MEM_CLASS_GPU_ONLY && !(paged && g_paged_targets_on)) {
        return S_FALSE;   // its address has bytes of its own (a pool in RAM): not a case for sharing by page
    }
    struct HeapRef {   // the pool heap's reference goes with every early return
        host::ID3D12Heap*& h;
        ~HeapRef() {
            if (h) {
                h->Release();
            }
        }
    } heap_ref{pool_heap};
    const uint64_t t0 = qpc();
    host::ID3D12Resource* h = nullptr;
    HRESULT hr;
    // Formats with stencil cannot be reserved (tiled) resources (D3D11.3 functional spec, "Tiled Resources": "Formats
    // containing stencil are not supported"; D3D12 keeps the rule, CreateReservedResource returns E_INVALIDARG): such a
    // target gets memory of its own without asking the host (the world run's format 19 targets, said by name).
    if (d->Format == host::DXGI_FORMAT_R32G8X24_TYPELESS || d->Format == host::DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
        d->Format == host::DXGI_FORMAT_R24G8_TYPELESS || d->Format == host::DXGI_FORMAT_D24_UNORM_S8_UINT) {
        g_targets_fallback++;
        static std::atomic<long> said_stencil;
        if (said_stencil.fetch_add(1) < 4) {
            xl::log("d3d12_xs home: a target with stencil at %#llx (%llu x %u, format %u) cannot be a reserved texture (the "
                    "host's tiled resources take no stencil formats); it gets memory of its own",
                    (unsigned long long)r->address, d->Width, d->Height, (unsigned)d->Format);
        }
        return S_FALSE;
    }
    // A reserved texture has the 64 KiB tile layout (the host's own swizzle inside each tile).
    host::D3D12_RESOURCE_DESC rd = *d;
    rd.Layout = host::D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    rd.Alignment = 0;
    d = &rd;
    uint32_t ncasts = 0;
    if (enhanced) {
        host::DXGI_FORMAT casts[4];
        ncasts = castable_formats(d, casts);
        hr = g_host.device->CreateReservedResource2(d, layout, clear, nullptr, ncasts,
                                                    ncasts ? casts : nullptr, __uuidof(host::ID3D12Resource), (void**)&h);
    } else {
        hr = g_host.device->CreateReservedResource(d, state, clear, __uuidof(host::ID3D12Resource), (void**)&h);
    }
    XS_PROBE("home: CreateReservedResource", h, hr);
    if (FAILED(hr)) {
        g_targets_fallback++;
        static std::atomic<long> said;
        if (said.fetch_add(1) < 8) {
            xl::log("d3d12_xs home: no reserved texture for a target at %#llx (%llu x %u, format %u, flags %#x): %#lx; it gets memory "
                    "of its own", (unsigned long long)r->address, d->Width, d->Height, (unsigned)d->Format, (unsigned)d->Flags, hr);
        }
        return S_FALSE;
    }
    // The tiling: per subresource, and the packed mips.
    UINT total = 0, subresources = d->MipLevels * (d->Dimension == host::D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d->DepthOrArraySize);
    host::D3D12_PACKED_MIP_INFO packed{};
    host::D3D12_TILE_SHAPE shape{};
    host::D3D12_SUBRESOURCE_TILING tilings[64];
    UINT n_tilings = subresources;
    if (subresources > 64) {
        h->Release();
        g_targets_fallback++;
        return S_FALSE;
    }
    g_host.device->GetResourceTiling(h, &total, &packed, &shape, &n_tilings, 0, tilings);
    if (!total || (packed.NumPackedMips && subresources > d->MipLevels)) {
        h->Release();   // arrays with packed mips: not handled here (counted)
        g_targets_fallback++;
        return S_FALSE;
    }
    // The console's size of the target (the title's allocation): pages wholly inside it may be shared.
    D3D12_RESOURCE_DESC cd{};
    cd.Dimension = (D3D12_RESOURCE_DIMENSION)r->dimension;
    cd.Width = r->width;
    cd.Height = (UINT)r->height;
    cd.DepthOrArraySize = r->depth_or_array;
    cd.MipLevels = (UINT16)r->mips;
    cd.Format = (DXGI_FORMAT)r->format;
    cd.SampleDesc.Count = r->samples;
    cd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    cd.Flags = (D3D12_RESOURCE_FLAGS)(r->flags & ~kResourceOurFlags);
    uint64_t console = 0, alignment = 0;
    if (!xg_layout(&cd, &console, &alignment)) {
        console = 0;   // unknown: nothing is shared (every tile private), still one place of the arena
    }
    const bool aligned = !(r->address & (kTile - 1));
    uint32_t* tiles = (uint32_t*)HeapAlloc(GetProcessHeap(), 0, sizeof(uint32_t) * total);
    AcquireSRWLockExclusive(&g_tile_lock);
    const HRESULT setup = tiles ? map_queue_locked() : E_OUTOFMEMORY;
    if (FAILED(setup)) {
        ReleaseSRWLockExclusive(&g_tile_lock);
        if (tiles) HeapFree(GetProcessHeap(), 0, tiles);
        h->Release();
        g_targets_failed++;
        return setup;
    }
    gone_run(false);
    if (g_mq_broken || g_mq.fence->GetCompletedValue() < g_mq.value) {
        // The tile-mapping queue is behind a wait that timed out (its list and allocator are still in use) or broken:
        // this target gets memory of its own (counted); the arena takes targets again once the queue is through.
        ReleaseSRWLockExclusive(&g_tile_lock);
        HeapFree(GetProcessHeap(), 0, tiles);
        h->Release();
        if (g_mq_behind_refused++ < 4) {
            xl::log("d3d12_xs home: the tile-mapping queue is %s: a new target gets memory of its own",
                    g_mq_broken ? "broken" : "still behind a wait that timed out");
        }
        return S_FALSE;
    }
    if (g_gone_n >= kGoneBacklog) {
        // 4,096 ended targets still wait for the GPU (a queue parked at a gate, no presents): no new tiles are taken
        // while none can come back; this target gets memory of its own (counted). Its reserved texture was never used.
        ReleaseSRWLockExclusive(&g_tile_lock);
        HeapFree(GetProcessHeap(), 0, tiles);
        h->Release();
        if (g_arena_backlog_refused++ < 4) {
            xl::log("d3d12_xs home: %u ended targets over the tile arena wait for the GPU: a new target gets memory of its own",
                    kGoneBacklog);
        }
        return S_FALSE;
    }
    uint32_t shared = 0, met = 0, taken = 0, on_pool = 0, by_phys = 0;
    for (UINT i = 0; i < total; i++) {
        const bool keyed = aligned && (uint64_t)(i + 1) * kTile <= console;
        if (keyed && pool_heap) {
            const uint64_t page_at = r->address + (uint64_t)i * kTile;
            if (page_at + kTile <= pool_base + pool_size) {
                tiles[i] = kPoolTile | (uint32_t)((page_at - pool_base) >> 16);   // the pool's own memory of this page
                taken++;
                shared++;
                on_pool++;
                continue;
            }
        }
        // The key of this host tile's memory: the physical page under the title page when one is mapped (page-mapped
        // memory, or an alias of a page in the no-access reservation), else the title page itself (no-access only).
        uint64_t key = ~0ull;
        if (keyed && !pool_heap) {
            xl_mem_info pi;
            const uint64_t page_at = r->address + (uint64_t)i * kTile;
            if (xl_mem_query((const void*)(uintptr_t)page_at, &pi) && pi.page != ~0u &&
                (pi.state == XL_MEM_AT_PAGE || pi.state == XL_MEM_AT_ALIAS)) {
                key = kPhysKey | pi.page;
                by_phys++;
            } else if (!paged) {
                key = page_at >> 16;
            }
        }
        uint32_t* slot = key != ~0ull ? page_slot(key, true) : nullptr;
        uint32_t id;
        if (slot && *slot) {
            id = *slot - 1;   // the page has its tile: another target over the same title page (aliasing)
            met++;
        } else {
            id = tile_take();
            if (id == ~0u) {
                break;
            }
            if (slot) {
                *slot = id + 1;
                g_tile_page[id] = key + 1;
            }
        }
        g_tile_refs[id]++;
        tiles[i] = id;
        taken++;
        shared += slot != nullptr;
    }
    const uint32_t index = taken == total ? target_slot() : 0;
    if (!index) {
        for (UINT k = 0; k < taken; k++) {
            if (!(tiles[k] & kPoolTile)) {
                tile_unref(tiles[k]);
            }
        }
        heaps_trim(false);
        ReleaseSRWLockExclusive(&g_tile_lock);
        HeapFree(GetProcessHeap(), 0, tiles);
        h->Release();
        g_targets_failed++;
        xl::log("d3d12_xs home: no tiles for a target at %#llx (%u of %u tiles): it gets memory of its own",
                (unsigned long long)r->address, taken, total);
        return S_FALSE;
    }
    // The mappings: one call per tile heap, one region and one range per tile (start-up only; 0.7-2.8 us a tile, F6).
    static thread_local std::vector<host::D3D12_TILED_RESOURCE_COORDINATE> coords;
    static thread_local std::vector<host::D3D12_TILE_REGION_SIZE> sizes;
    static thread_local std::vector<UINT> starts, counts;
    uint32_t gated = 0;   // (XL_TEST_MAP_GATE_MS: the target whose gate is set; index is never 0)
    for (uint32_t heap = 0; heap <= kMaxTileHeaps; heap++) {   // the last pass: the pool's own heap
        if (heap == kMaxTileHeaps && !on_pool) {
            break;
        }
        coords.clear();
        sizes.clear();
        starts.clear();
        counts.clear();
        for (UINT i = 0; i < total; i++) {
            const bool pool_tile = (tiles[i] & kPoolTile) != 0;
            if (pool_tile != (heap == kMaxTileHeaps) || (!pool_tile && tiles[i] / kTilesPerHeap != heap)) {
                continue;   // pass kMaxTileHeaps: the pool's own tiles
            }
            host::D3D12_TILED_RESOURCE_COORDINATE c{};
            if (packed.NumPackedMips && i >= packed.StartTileIndexInOverallResource) {
                c.Subresource = packed.NumStandardMips;
                c.X = i - packed.StartTileIndexInOverallResource;   // a tile of the packed mips: its index among them
            } else {
                UINT s = 0;
                while (s + 1 < n_tilings && tilings[s + 1].StartTileIndexInOverallResource <= i &&
                       tilings[s + 1].WidthInTiles) {
                    s++;
                }
                const UINT local = i - tilings[s].StartTileIndexInOverallResource;
                const UINT w = tilings[s].WidthInTiles ? tilings[s].WidthInTiles : 1, hh = tilings[s].HeightInTiles ? tilings[s].HeightInTiles : 1;
                c.Subresource = s;
                c.X = local % w;
                c.Y = (local / w) % hh;
                c.Z = local / (w * hh);
            }
            host::D3D12_TILE_REGION_SIZE z{};
            z.NumTiles = 1;
            coords.push_back(c);
            sizes.push_back(z);
            starts.push_back(heap == kMaxTileHeaps ? tiles[i] & ~kPoolTile : tiles[i] % kTilesPerHeap);
            counts.push_back(1);
        }
        if (coords.empty()) {
            continue;
        }
        std::vector<host::D3D12_TILE_RANGE_FLAGS> flags(coords.size(), host::D3D12_TILE_RANGE_FLAG_NONE);
        if (g_mq_gate_ms && gated != index) {   // XL_TEST_MAP_GATE_MS: each target's mappings wait for a gate of their own
            gated = index;
            if (!g_mq_gate) {
                g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_mq_gate));
            }
            if (g_mq_gate) {
                const uint64_t gate = ++g_mq_gate_value;
                g_mq.queue->Wait(g_mq_gate, gate);
                HANDLE opener = CreateThread(
                    nullptr, 0,
                    [](void* v) -> DWORD {
                        Sleep(g_mq_gate_ms);
                        g_mq_gate->Signal((uint64_t)(uintptr_t)v);   // (in order: every opener sleeps as long)
                        return 0;
                    },
                    (void*)(uintptr_t)gate, 0, nullptr);
                if (opener) {
                    CloseHandle(opener);
                } else {
                    g_mq_gate->Signal(gate);
                }
                xl::log("d3d12_xs home: XL_TEST_MAP_GATE_MS=%lu: the tile mappings wait for gate %llu", g_mq_gate_ms,
                        (unsigned long long)gate);
            }
        }
        g_mq.queue->UpdateTileMappings(h, (UINT)coords.size(), coords.data(), sizes.data(),
                                       heap == kMaxTileHeaps ? pool_heap : g_theaps[heap].heap, (UINT)starts.size(),
                                       flags.data(), starts.data(), counts.data(), host::D3D12_TILE_MAPPING_FLAG_NONE);
        g_map_calls++;
        XS_PROBE(heap == kMaxTileHeaps ? "home: UpdateTileMappings (onto the pool's heap)" : "home: UpdateTileMappings (tile heap)",
                 h, ((uint64_t)heap << 32) | coords.size());
    }
    Target& t = g_targets[index];
    t = {};
    t.h = h;
    t.tiles = tiles;
    t.count = total;
    t.arena = total - on_pool;
    t.aliased = met > 0 || on_pool > 0;   // pool pages may be any other target's too (as on the console)
    t.pool_heap = pool_heap;
    pool_heap = nullptr;                  // the target holds the reference now
    // The first use: metadata initialised (a discard), on the same queue after the mappings; waited for on the CPU (the
    // title's queue uses the target only after this returns).
    g_mq.allocator->Reset();
    g_mq.list->Reset(g_mq.allocator, nullptr);
    const bool depth = d->Flags & host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    const bool target = d->Flags & (host::D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if (!target) {
        // unordered access only: no discard exists for it; the mappings alone
    } else if (enhanced) {
        host::D3D12_TEXTURE_BARRIER b{};
        b.SyncBefore = host::D3D12_BARRIER_SYNC_NONE;
        b.SyncAfter = host::D3D12_BARRIER_SYNC_NONE;
        b.AccessBefore = host::D3D12_BARRIER_ACCESS_NO_ACCESS;
        b.AccessAfter = host::D3D12_BARRIER_ACCESS_NO_ACCESS;
        b.LayoutBefore = host::D3D12_BARRIER_LAYOUT_UNDEFINED;
        b.LayoutAfter = layout == host::D3D12_BARRIER_LAYOUT_UNDEFINED
                            ? (depth ? host::D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE : host::D3D12_BARRIER_LAYOUT_RENDER_TARGET)
                            : layout;
        b.pResource = h;
        b.Subresources.IndexOrFirstMipLevel = 0xFFFFFFFF;
        b.Flags = host::D3D12_TEXTURE_BARRIER_FLAG_DISCARD;
        host::D3D12_BARRIER_GROUP g{};
        g.Type = host::D3D12_BARRIER_TYPE_TEXTURE;
        g.NumBarriers = 1;
        g.pTextureBarriers = &b;
        g_mq.list->Barrier(1, &g);   // (a title that starts it UNDEFINED does not care which layout it is in)
    } else {
        const host::D3D12_RESOURCE_STATES writable = depth ? host::D3D12_RESOURCE_STATE_DEPTH_WRITE : host::D3D12_RESOURCE_STATE_RENDER_TARGET;
        host::D3D12_RESOURCE_BARRIER b{};
        b.Transition.pResource = h;
        b.Transition.Subresource = 0xFFFFFFFF;
        b.Transition.StateBefore = state;
        b.Transition.StateAfter = writable;
        if (state != writable) {
            g_mq.list->ResourceBarrier(1, &b);
        }
        g_mq.list->DiscardResource(h, nullptr);
        if (state != writable) {
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            g_mq.list->ResourceBarrier(1, &b);
        }
    }
    own_close(g_mq.list, "the tile-mapping queue's list");
    host::ID3D12CommandList* lists[1] = {g_mq.list};
    g_mq.queue->ExecuteCommandLists(1, lists);
    XS_PROBE("home: tile-mapping queue ExecuteCommandLists (discard)", h, 0);
    if (!map_queue_wait()) {
        // Nothing tells when the mappings and the discard are done: the target is ended at once and kept for good (its
        // map_value is never reached; counted); the resource gets memory of its own.
        t.map_value = ~0ull;
        if (g_gone_n < g_gone_committed) {
            g_gone[g_gone_n++] = {index, counters.frames.load(), qpc(), ++g_gone_serial};
        } else {
            g_gone_unrecorded++;
        }
        ReleaseSRWLockExclusive(&g_tile_lock);
        g_targets_failed++;
        return S_FALSE;
    }
    t.map_value = g_mq.value;
    XS_PROBE("home: tile-mapping queue waited", h, 0);
    ReleaseSRWLockExclusive(&g_tile_lock);
    if (ncasts) mark_castable(r);
    // The place first, the host object last (audit srvfix N1): a thread that sees r->h (texture_view, target_is_aliased,
    // resource_destroy's home::target_gone) must see the arena slot it belongs to. A release store of the pointer.
    r->place = {};
    r->place.block = kArena;
    r->place.size4k = index;
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&r->h), h);
    g_targets_made++;
    g_tiles_asked += total;
    g_tiles_shared += shared;
    g_tiles_private += total - shared;
    g_tiles_on_pool += on_pool;
    g_tiles_by_phys += by_phys;
    g_targets_paged += paged;
    g_targets_on_pool += on_pool > 0;
    if (met) {
        g_alias_targets++;
    }
    g_target_host_bytes += (uint64_t)total * kTile;
    g_target_ns += (uint64_t)(ms_since(t0) * 1e6);
    static std::atomic<long> said;
    if (said.fetch_add(1) < 64) {
        xl::log("d3d12_xs home: target %#llx (%llu x %u, %u mips, format %u, flags %#x): %u host tiles over the arena (%u keyed by "
                "title page, %u of them already under another target), console size %.2f MiB, %.2f ms",
                (unsigned long long)r->address, d->Width, d->Height, (unsigned)d->MipLevels, (unsigned)d->Format, (unsigned)d->Flags,
                total, shared, met, console / 1048576.0, ms_since(t0));
    }
    return S_OK;
}

// Census of what still gets video memory of its own (placed in a GPU block by xs_resource.cpp): by kind (buffer,
// texture, render/depth target, other GPU-written texture; placed at a title address or committed) and by the class
// of the title address. Counted once per placement, at creation (start-up), two atomics.
static const char* const kOwnKinds[8] = {"placed buffer", "placed target", "placed UAV texture", "placed texture",
                                          "committed buffer", "committed target", "committed UAV texture", "committed texture"};
static std::atomic<uint64_t> g_own_n[8][XL_MEM_CLASS_COUNT + 1], g_own_bytes[8][XL_MEM_CLASS_COUNT + 1];
static std::atomic<uint64_t> g_own_pages_asked, g_own_pages_fresh, g_own_pages_unmapped;
void placed_own(const Resource* r, const host::D3D12_RESOURCE_DESC* d, uint64_t bytes) {
    unsigned kind = d->Dimension == host::D3D12_RESOURCE_DIMENSION_BUFFER ? 0
                    : (d->Flags & (host::D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) ? 1
                    : (d->Flags & host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ? 2 : 3;
    kind += r->heap_type == 0 ? 0 : 4;
    xl_mem_info info;
    const unsigned cls = r->address && xl_mem_query((const void*)(uintptr_t)r->address, &info) ? info.cls : XL_MEM_CLASS_COUNT;
    g_own_n[kind][cls]++;
    g_own_bytes[kind][cls] += bytes;
    // Page-mapped memory: which physical pages lie under it (the console's memory of the resource is those pages; two
    // resources over the same pages share it). Distinct pages against the pages asked: what keying by page would save.
    if (cls == XL_MEM_CLASS_PAGED_SHARED || cls == XL_MEM_CLASS_PAGED_MIRRORED) {
        static uint64_t* seen = (uint64_t*)VirtualAlloc(nullptr, (1u << 26) / 8, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        static SRWLOCK lock = SRWLOCK_INIT;
        uint64_t asked = 0, fresh = 0, unmapped = 0;
        AcquireSRWLockExclusive(&lock);
        for (uint64_t off = 0; off < bytes && seen; off += kTile) {
            xl_mem_info pi;
            if (!xl_mem_query((const void*)(uintptr_t)(r->address + off), &pi) || pi.page == ~0u || pi.page >= (1u << 26)) {
                unmapped++;
                continue;
            }
            asked++;
            if (!(seen[pi.page >> 6] & (1ull << (pi.page & 63)))) {
                seen[pi.page >> 6] |= 1ull << (pi.page & 63);
                fresh++;
            }
        }
        ReleaseSRWLockExclusive(&lock);
        g_own_pages_asked += asked;
        g_own_pages_fresh += fresh;
        g_own_pages_unmapped += unmapped;
    }
}
static void own_log() {
    char line[1400];
    int n = _snprintf_s(line, sizeof line, _TRUNCATE, "d3d12_xs home: video memory of their own (GPU blocks) by kind and title class:");
    for (unsigned k = 0; k < 8; k++) {
        for (unsigned c = 0; c <= XL_MEM_CLASS_COUNT; c++) {
            if (const uint64_t count = g_own_n[k][c].load()) {
                n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " %s in %s %llu (%.0f MiB);", kOwnKinds[k],
                                 c == XL_MEM_CLASS_COUNT ? "no title memory" : xl_mem_class_name(c), (unsigned long long)count,
                                 g_own_bytes[k][c].load() / 1048576.0);
                if (n < 0) {
                    break;
                }
            }
        }
    }
    if (n >= 0 && n < (int)sizeof line) {   // srvfix2 S3: targets realised for raw views in memory of their own (in the
        const ViewOwnStats v = resource_view_own_stats();   // rows above too), against their bound
        _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " of them targets realised for raw views %.1f MiB live (peak "
                         "%.1f MiB, bound XL_VIEW_TARGET_OWN_MB %.0f MiB, refused %llu)", v.live / 1048576.0, v.peak / 1048576.0,
                         v.cap / 1048576.0, (unsigned long long)v.refused);
    }
    xl::log("%s", line);
    xl::log("d3d12_xs home: of them in page-mapped memory: 64 KiB pieces over physical pages %llu, distinct pages %llu (%.0f MiB; "
            "%.0f MiB would be shared if keyed by page), pieces without a page at creation %llu",
            (unsigned long long)g_own_pages_asked.load(), (unsigned long long)g_own_pages_fresh.load(),
            g_own_pages_fresh.load() * kTile / 1048576.0, (g_own_pages_asked.load() - g_own_pages_fresh.load()) * kTile / 1048576.0,
            (unsigned long long)g_own_pages_unmapped.load());
}

bool target_is_aliased(const Resource* r) {
    return r->place.block == kArena && g_targets && g_targets[r->place.size4k].aliased;
}

// srvfix2 S3: the bytes of a target's host tiles over the arena (shared tiles included: what it maps, not what it added).
// The caller holds a reference on r (its slot cannot end meanwhile).
uint64_t target_host_bytes(const Resource* r) {
    if (r->place.block != kArena || !g_targets) return 0;
    AcquireSRWLockShared(&g_tile_lock);
    const uint64_t bytes = (uint64_t)g_targets[r->place.size4k].count * kTile;
    ReleaseSRWLockShared(&g_tile_lock);
    return bytes;
}

void target_gone(Resource* r) {
    if (r->place.block != kArena) {
        return;
    }
    AcquireSRWLockExclusive(&g_tile_lock);
    // The table grows (one entry per target slot at most: it cannot be full). Before: at 4,096 entries a drain, and
    // then every entry went whether the drain had got through or not. The backlog is bounded in target_realize instead.
    if (!g_gone) {
        g_gone = (Gone*)VirtualAlloc(nullptr, sizeof(Gone) * (size_t)kGoneMax, MEM_RESERVE, PAGE_READWRITE);
    }
    if (g_gone && g_gone_n == g_gone_committed && g_gone_committed < kGoneMax &&
        VirtualAlloc((char*)g_gone + (size_t)g_gone_committed * sizeof(Gone), 65536, MEM_COMMIT, PAGE_READWRITE)) {
        g_gone_committed += 65536 / sizeof(Gone);
        mem::rows[mem::R_TABLES].grow(65536);
    }
    if (g_gone && g_gone_n < g_gone_committed) {
        g_gone[g_gone_n++] = {r->place.size4k, counters.frames.load(), qpc(), ++g_gone_serial};
    } else if (g_gone_unrecorded++ < 4) {
        // No memory for the entry: the target and its tiles are kept for good (a leak, counted), never freed under the GPU.
        xl::log("d3d12_xs home: no room to record an ended target over the tile arena: it is kept");
    }
    gone_run(false);
    ReleaseSRWLockExclusive(&g_tile_lock);
    r->h = nullptr;   // the arena's now (released with its tiles)
    r->place = {};
    g_targets_gone++;
}

void discard_added() { g_discards_added++; }

static void targets_frame() {
    if (!g_gone_n && !g_tiles_used.load(std::memory_order_relaxed)) {
        return;
    }
    AcquireSRWLockExclusive(&g_tile_lock);
    gone_run(false);
    ReleaseSRWLockExclusive(&g_tile_lock);
}

void settle() {
    // Only after a drain that got through does everything go; else what the GPU has passed (and a point for the rest).
    const bool drained = queues_drain("the harness or the end asks for every deferred release");
    AcquireSRWLockExclusive(&g_tile_lock);
    gone_run(drained || drain_timeout_free());
    ReleaseSRWLockExclusive(&g_tile_lock);
    point_releases_run();
    raw_window::poll(true);   // the raw directory's headers, buffers and chunk views the readers have passed
}

void targets_idle() {
    reads_idle();
    // Every ended target goes only behind a drain of the title's queues that got through (drainfix audit N1: a title
    // queue may outlive the device's last reference, parked at a gate); else what the GPU has passed, and a point.
    const bool drained = queues_drain("the device goes");
    AcquireSRWLockExclusive(&g_tile_lock);
    const bool through = g_mq.queue && !g_mq_broken && map_queue_wait() && g_mq.fence->GetCompletedValue() >= g_mq.value;
    gone_run(drained || drain_timeout_free());   // (what the tile-mapping queue has not passed stays either way)
    if (through) {
        release_map_queue(g_mq, true);   // its list, allocator and queue; the fence and value stay (S3)
    }
    ReleaseSRWLockExclusive(&g_tile_lock);
}

static void targets_log() {
    uint32_t heaps = 0;
    for (auto& t : g_theaps) {
        heaps += t.heap != nullptr;
    }
    const uint64_t asked = g_tiles_asked.load();
    xl::log("d3d12_xs home: targets over the tile arena: %llu made, %llu ended, %llu aliasing another (sharing tiles); host size "
            "%.0f MiB in %llu tiles (%llu keyed by title page, %llu private), tiles in use now %llu = %.0f MiB in %u heaps (%.0f MiB): "
            "%.0f MiB saved by sharing; in page-mapped memory %llu targets, tiles keyed by physical page %llu; on the pools' own "
            "video memory %llu targets, %llu tiles = %.0f MiB (no memory of their own); "
            "fallbacks to memory of their own %llu, failed %llu; tile-mapping calls %llu; discards added to title barriers from "
            "UNDEFINED %llu; %.1f ms in all",
            (unsigned long long)g_targets_made.load(), (unsigned long long)g_targets_gone.load(), (unsigned long long)g_alias_targets.load(),
            g_target_host_bytes.load() / 1048576.0, (unsigned long long)asked, (unsigned long long)g_tiles_shared.load(),
            (unsigned long long)g_tiles_private.load(), (unsigned long long)g_tiles_used.load(), g_tiles_used.load() * kTile / 1048576.0,
            heaps, target_bytes() / 1048576.0,
            g_target_host_bytes.load() > g_tiles_used.load() * kTile ? (g_target_host_bytes.load() - g_tiles_used.load() * kTile) / 1048576.0 : 0.0,
            (unsigned long long)g_targets_paged.load(), (unsigned long long)g_tiles_by_phys.load(),
            (unsigned long long)g_targets_on_pool.load(), (unsigned long long)g_tiles_on_pool.load(), g_tiles_on_pool.load() * kTile / 1048576.0,
            (unsigned long long)g_targets_fallback.load(), (unsigned long long)g_targets_failed.load(), (unsigned long long)g_map_calls.load(),
            (unsigned long long)g_discards_added.load(), g_target_ns.load() / 1e6);
    xl::log("d3d12_xs home: after drains that timed out: ended targets kept behind a point %llu times (released by a point "
            "%llu), new targets refused while 4,096 waited %llu, ended targets not recorded %llu, waiting now %u; write-combined "
            "pools released behind a point %llu",
            (unsigned long long)g_gone_drain_timeouts.load(), (unsigned long long)g_gone_by_point.load(),
            (unsigned long long)g_arena_backlog_refused.load(), (unsigned long long)g_gone_unrecorded.load(), g_gone_n,
            (unsigned long long)g_pools_deferred.load());
    xl::log("d3d12_xs home: the tile-mapping queue: CPU waits timed out %llu (title queues waited for it on the GPU %llu "
            "times), new targets refused while it was behind %llu, Signals refused %llu, ended targets held for its value %llu",
            (unsigned long long)g_mq_timeouts.load(), (unsigned long long)g_mq_gpu_waits.load(),
            (unsigned long long)g_mq_behind_refused.load(), (unsigned long long)g_mq_signal_failed.load(),
            (unsigned long long)g_gone_map_held.load());
}

uint64_t test_counter(const char* name) {
    if (!name) return ~0ull;
    if (!strcmp(name, "home_targets_released")) return g_gone_released.load();
    if (!strcmp(name, "home_targets_waiting")) return g_gone_n;
    if (!strcmp(name, "home_gone_by_point")) return g_gone_by_point.load();
    if (!strcmp(name, "home_gone_drain_timeouts")) return g_gone_drain_timeouts.load();
    if (!strcmp(name, "home_arena_backlog_refused")) return g_arena_backlog_refused.load();
    if (!strcmp(name, "home_tiles_used")) return g_tiles_used.load();
    if (!strcmp(name, "home_pools_released")) return g_pools_released.load();
    if (!strcmp(name, "home_pools_deferred")) return g_pools_deferred.load();
    if (!strcmp(name, "home_mq_timeouts")) return g_mq_timeouts.load();
    if (!strcmp(name, "home_mq_gpu_waits")) return g_mq_gpu_waits.load();
    if (!strcmp(name, "home_mq_behind_refused")) return g_mq_behind_refused.load();
    if (!strcmp(name, "home_gone_map_held")) return g_gone_map_held.load();
    return ~0ull;
}

// The audit's part: tiles in use = what the heaps' bitmaps say = the ledger; references = what the live targets hold.
static size_t targets_audit() {
    size_t bad = 0;
    AcquireSRWLockShared(&g_tile_lock);
    uint64_t used = 0, refs = 0, held = 0;
    for (uint32_t h = 0; h < kMaxTileHeaps; h++) {
        if (!g_theaps[h].heap) {
            continue;
        }
        uint32_t free_tiles = 0;
        for (auto w : g_theaps[h].free_bits) {
            free_tiles += (uint32_t)__popcnt64(w);
        }
        if (kTilesPerHeap - free_tiles != g_theaps[h].used) {
            bad++;
        }
        used += g_theaps[h].used;
        for (uint32_t k = 0; k < kTilesPerHeap; k++) {
            refs += g_tile_refs[h * kTilesPerHeap + k];
        }
    }
    for (uint32_t i = 1; g_targets && i < g_target_count; i++) {
        if (g_targets[i].h) {
            held += g_targets[i].arena;
        }
    }
    ReleaseSRWLockShared(&g_tile_lock);
    if (used != g_tiles_used.load() || (int64_t)(used * kTile) != mem::rows[mem::R_TARGET_TILES].bytes.load() || refs != held) {
        xl::log("d3d12_xs AUDIT: target tiles: bitmaps %llu in use, counter %llu, ledger %lld bytes; references %llu, held by targets %llu",
                (unsigned long long)used, (unsigned long long)g_tiles_used.load(), (long long)mem::rows[mem::R_TARGET_TILES].bytes.load(),
                (unsigned long long)refs, (unsigned long long)held);
        bad++;
    }
    return bad;
}


// ---------------------------------------------------------------------------------------------------------------
// Part 3: the layer reads a pool whose home is video memory (D5.4)
// ---------------------------------------------------------------------------------------------------------------
// The title writes its textures into the write-combined pool; the texture worker reads them back to de-tile them. CPU
// reads of BAR memory run at 0.045 GiB/s (0.4-1.25 GiB/s with streaming loads), so a read goes through the GPU instead:
// one copy of the pool's own buffer (region) into a readback buffer in system memory (the GPU reads VRAM at full
// speed, writes over PCIe), on a copy queue of ours, waited for on the CPU (bounded), then one cached memcpy. Small
// reads, where the round trip costs more than the bytes, use streaming loads. No title queue is touched: as on the
// console, the title orders its own CPU writes before it asks for the view.
static std::atomic<uint64_t> g_bar_lo[kMaxPools], g_bar_hi[kMaxPools];   // lock-free "is this a pool of ours"
static std::atomic<uint64_t> g_reads_gpu, g_reads_stream, g_read_bytes_gpu, g_read_bytes_stream, g_read_ns_gpu, g_read_ns_stream;
static std::atomic<uint64_t> g_read_failed, g_read_waits_long, g_read_setup_ns;
static const uint64_t kReadback = 32ull << 20;       // the readback buffer (system memory); larger reads go in pieces
static const uint64_t kStreamBelow = 128ull << 10;  // below this a read uses streaming loads (measured: round trip ~0.1 ms)
static struct ReadQueue {
    SRWLOCK lock = SRWLOCK_INIT;
    host::ID3D12CommandQueue* queue;
    host::ID3D12CommandAllocator* allocator;
    host::ID3D12GraphicsCommandList* list;
    host::ID3D12Fence* fence;
    host::ID3D12Resource* readback;
    void* cpu;
    uint64_t value;
    HANDLE event;
    bool failed;
} g_rq;

static void bar_publish(uint32_t slot, uint64_t lo, uint64_t hi) {
    g_bar_hi[slot].store(0, std::memory_order_release);
    g_bar_lo[slot].store(lo, std::memory_order_release);
    g_bar_hi[slot].store(hi, std::memory_order_release);
}

bool in_bar(const void* address) {
    const uint64_t a = (uint64_t)(uintptr_t)address;
    for (uint32_t i = 0; i < kMaxPools; i++) {
        const uint64_t hi = g_bar_hi[i].load(std::memory_order_acquire);
        if (hi && a < hi && a >= g_bar_lo[i].load(std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

// Streaming loads (MOVNTDQA) through the CPU's streaming buffers: 16-byte pieces, the unaligned ends plain.
static void stream_copy(const uint8_t* from, uint8_t* to, size_t n) {
    while (n && ((uintptr_t)from & 15)) {
        *to++ = *from++;
        n--;
    }
    for (; n >= 64; n -= 64, from += 64, to += 64) {
        __m128i a = _mm_stream_load_si128((__m128i*)from), b = _mm_stream_load_si128((__m128i*)(from + 16));
        __m128i c = _mm_stream_load_si128((__m128i*)(from + 32)), d = _mm_stream_load_si128((__m128i*)(from + 48));
        _mm_storeu_si128((__m128i*)to, a);
        _mm_storeu_si128((__m128i*)(to + 16), b);
        _mm_storeu_si128((__m128i*)(to + 32), c);
        _mm_storeu_si128((__m128i*)(to + 48), d);
    }
    for (; n >= 16; n -= 16, from += 16, to += 16) {
        _mm_storeu_si128((__m128i*)to, _mm_stream_load_si128((__m128i*)from));
    }
    while (n--) {
        *to++ = *from++;
    }
}

static bool read_queue() {   // under g_rq.lock
    if (g_rq.queue || g_rq.failed) {
        return g_rq.queue != nullptr;
    }
    host::D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = host::D3D12_COMMAND_LIST_TYPE_COPY;
    host::D3D12_HEAP_PROPERTIES hp{};
    hp.Type = host::D3D12_HEAP_TYPE_READBACK;
    host::D3D12_RESOURCE_DESC d{};
    d.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = kReadback;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const host::D3D12_RANGE everything{0, (SIZE_T)kReadback};
    if (FAILED(g_host.device->CreateCommandQueue(&qd, __uuidof(host::ID3D12CommandQueue), (void**)&g_rq.queue)) ||
        FAILED(g_host.device->CreateCommandAllocator(host::D3D12_COMMAND_LIST_TYPE_COPY, __uuidof(host::ID3D12CommandAllocator),
                                                     (void**)&g_rq.allocator)) ||
        FAILED(g_host.device->CreateCommandList(0, host::D3D12_COMMAND_LIST_TYPE_COPY, g_rq.allocator, nullptr,
                                                __uuidof(host::ID3D12GraphicsCommandList), (void**)&g_rq.list)) ||
        FAILED(g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&g_rq.fence)) ||
        FAILED(g_host.device->CreateCommittedResource(&hp, host::D3D12_HEAP_FLAG_NONE, &d, host::D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, __uuidof(host::ID3D12Resource), (void**)&g_rq.readback)) ||
        FAILED(g_rq.readback->Map(0, &everything, &g_rq.cpu))) {
        xl::log("d3d12_xs home: no copy queue or readback buffer for reads of video-memory pools: they use streaming loads");
        g_rq.failed = true;
        if (g_rq.readback) g_rq.readback->Release();
        if (g_rq.fence) g_rq.fence->Release();
        if (g_rq.list) g_rq.list->Release();
        if (g_rq.allocator) g_rq.allocator->Release();
        if (g_rq.queue) g_rq.queue->Release();
        g_rq.queue = nullptr;
        return false;
    }
    own_close(g_rq.list, "the reserved-target queue's list");
    xl::log("d3d12_xs home: the read queue %p, its list %p", g_rq.queue, g_rq.list);
    g_rq.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    mem::rows[mem::R_STAGING].make((int64_t)kReadback);
    xl_mem_report_commit(XL_COMMIT_READBACK, (int64_t)kReadback);
    return true;
}

bool bar_read(const void* address, size_t bytes, void* to) {
    uint64_t t0 = qpc();
    const uint64_t a = (uint64_t)(uintptr_t)address;
    host::ID3D12Resource* buffer = nullptr;
    uint64_t base = 0;
    if (bytes >= kStreamBelow) {
        AcquireSRWLockShared(&g_pool_lock);
        for (uint32_t i = 0; i < kMaxPools && !buffer; i++) {
            if (g_pools[i].heap && a >= g_pools[i].base && a + bytes <= g_pools[i].base + g_pools[i].size) {
                buffer = g_pools[i].buffer;
                base = g_pools[i].base;
                buffer->AddRef();   // the pool may be released meanwhile: its buffer stays until this read is done
            }
        }
        ReleaseSRWLockShared(&g_pool_lock);
    }
    if (!buffer) {
        if (!in_bar(address)) {
            g_read_failed++;
            return false;
        }
        stream_copy((const uint8_t*)address, (uint8_t*)to, bytes);
        g_reads_stream++;
        g_read_bytes_stream += bytes;
        g_read_ns_stream += (uint64_t)(ms_since(t0) * 1e6);
        return true;
    }
    bool ok = true;
    AcquireSRWLockExclusive(&g_rq.lock);
    if (!g_rq.queue && !g_rq.failed) {
        const uint64_t made = qpc();
        read_queue();
        g_read_setup_ns += (uint64_t)(ms_since(made) * 1e6);
        t0 = qpc();   // the reads' rate without the one-time set-up
    }
    if (!read_queue()) {
        ReleaseSRWLockExclusive(&g_rq.lock);
        buffer->Release();
        stream_copy((const uint8_t*)address, (uint8_t*)to, bytes);
        g_reads_stream++;
        g_read_bytes_stream += bytes;
        g_read_ns_stream += (uint64_t)(ms_since(t0) * 1e6);
        return true;
    }
    for (uint64_t done = 0; done < bytes && ok;) {
        const uint64_t n = bytes - done < kReadback ? bytes - done : kReadback;
        g_rq.allocator->Reset();
        g_rq.list->Reset(g_rq.allocator, nullptr);
        g_rq.list->CopyBufferRegion(g_rq.readback, 0, buffer, a - base + done, n);
        own_close(g_rq.list, "the reserved-target queue's list");
        host::ID3D12CommandList* lists[1] = {g_rq.list};
        g_rq.queue->ExecuteCommandLists(1, lists);
        g_rq.queue->Signal(g_rq.fence, ++g_rq.value);
        if (g_rq.fence->GetCompletedValue() < g_rq.value) {
            g_rq.fence->SetEventOnCompletion(g_rq.value, g_rq.event);
            if (WaitForSingleObject(g_rq.event, 2000) != WAIT_OBJECT_0) {
                // Never an unbounded wait: the bytes are read on the CPU instead (slow, correct), and said.
                g_read_waits_long++;
                xl::log("d3d12_xs home: a copy out of a video-memory pool did not finish within 2 s: read on the CPU instead");
                ok = false;
                break;
            }
        }
        memcpy((uint8_t*)to + done, g_rq.cpu, (size_t)n);
        done += n;
    }
    ReleaseSRWLockExclusive(&g_rq.lock);
    buffer->Release();
    if (!ok) {
        stream_copy((const uint8_t*)address, (uint8_t*)to, bytes);
    }
    g_reads_gpu++;
    g_read_bytes_gpu += bytes;
    g_read_ns_gpu += (uint64_t)(ms_since(t0) * 1e6);
    return true;
}

static void reads_idle() {
    AcquireSRWLockExclusive(&g_rq.lock);
    if (g_rq.queue) {
        g_rq.queue->Signal(g_rq.fence, ++g_rq.value);
        g_rq.fence->SetEventOnCompletion(g_rq.value, g_rq.event);
        WaitForSingleObject(g_rq.event, 2000);
        g_rq.readback->Release();
        g_rq.fence->Release();
        g_rq.list->Release();
        g_rq.allocator->Release();
        g_rq.queue->Release();
        CloseHandle(g_rq.event);
        mem::rows[mem::R_STAGING].drop((int64_t)kReadback);
        xl_mem_report_commit(XL_COMMIT_READBACK, -(int64_t)kReadback);
        g_rq.queue = nullptr;
        g_rq.readback = nullptr;
    }
    ReleaseSRWLockExclusive(&g_rq.lock);
}

static void reads_log() {
    const auto rate = [](uint64_t bytes, uint64_t ns) { return ns ? bytes / 1073741824.0 / (ns / 1e9) : 0.0; };
    xl::log("d3d12_xs home: the layer's reads of video-memory pools (texture bytes to de-tile): through the GPU %llu (%.1f MiB, "
            "%.2f GiB/s with the wait; queue and readback buffer made in %.1f ms), streaming loads %llu (%.1f MiB, %.2f GiB/s), copies "
            "over 2 s %llu, asked for bytes outside any pool %llu",
            (unsigned long long)g_reads_gpu.load(), g_read_bytes_gpu.load() / 1048576.0, rate(g_read_bytes_gpu.load(), g_read_ns_gpu.load()),
            g_read_setup_ns.load() / 1e6,
            (unsigned long long)g_reads_stream.load(), g_read_bytes_stream.load() / 1048576.0,
            rate(g_read_bytes_stream.load(), g_read_ns_stream.load()), (unsigned long long)g_read_waits_long.load(),
            (unsigned long long)g_read_failed.load());
}

// ---------------------------------------------------------------------------------------------------------------
// Budget and spill (D12.6), every present
// ---------------------------------------------------------------------------------------------------------------
static std::atomic<uint64_t> g_over_budget_frames, g_over_budget_peak, g_over_limit_frames, g_nonlocal_peak;
static std::atomic<uint64_t> g_frames_seen;
void frame() {
    targets_frame();
    const uint64_t n = ++g_frames_seen;
    if (n % 30) {
        return;   // twice a second at 60 fps: 0.6 us a look (F1)
    }
    const vram::Budget local = vram::budget(true), nonlocal = vram::budget(false);
    if (local.usage > local.budget) {
        if (!g_over_budget_frames++) {
            xl::log("d3d12_xs home: SPILL: this process uses %.0f MiB of video memory, above the OS budget of %.0f MiB: the "
                    "driver may move some of it to system memory (counted from here on)", local.usage / 1048576.0,
                    local.budget / 1048576.0);
        }
        const uint64_t over = local.usage - local.budget;
        uint64_t peak = g_over_budget_peak.load();
        while (over > peak && !g_over_budget_peak.compare_exchange_weak(peak, over)) {
        }
    }
    if (vram::in_use() > vram::limit()) {
        g_over_limit_frames++;
    }
    // The ledger's spill row: what lies beyond the OS budget now (bytes), one object while there is any.
    const int64_t over_now = local.usage > local.budget ? (int64_t)(local.usage - local.budget) : 0;
    const int64_t shown = mem::rows[mem::R_SPILL].bytes.load(std::memory_order_relaxed);
    if (over_now && !shown) {
        mem::rows[mem::R_SPILL].make(over_now);
    } else if (!over_now && shown) {
        mem::rows[mem::R_SPILL].drop(shown);
    } else if (over_now != shown) {
        mem::rows[mem::R_SPILL].grow(over_now - shown);
    }
    uint64_t peak = g_nonlocal_peak.load();
    while (nonlocal.usage > peak && !g_nonlocal_peak.compare_exchange_weak(peak, nonlocal.usage)) {
    }
}

void log() {
    raw_window::log();
    const vram::Budget local = vram::budget(true), nonlocal = vram::budget(false);
    xl::log("d3d12_xs home: VRAM owner: %.0f MiB held (blocks %.0f, pool homes %.0f, target tiles %.0f) of a limit of %.0f MiB; "
            "process video memory %.0f MiB of a budget of %.0f, non-local %.0f MiB (peak %.0f)",
            vram::in_use() / 1048576.0,
            (vram::in_use() - pool_bytes() - target_bytes()) / 1048576.0, pool_bytes() / 1048576.0, target_bytes() / 1048576.0,
            vram::limit() / 1048576.0, local.usage / 1048576.0, local.budget / 1048576.0, nonlocal.usage / 1048576.0,
            g_nonlocal_peak.load() / 1048576.0);
    xl::log("d3d12_xs home: pools in video memory: %llu made, %llu released, %.0f MiB now; declined: smaller than %llu MiB %llu, "
            "XL_WC_POOL=ram %llu, no address %llu, landed elsewhere %llu, failed %llu; SPILL: pools kept in RAM for the budget "
            "%llu (%.0f MiB), presents above the OS budget %llu (worst %.0f MiB over), above our limit %llu; placed from below %llu, "
            "from the top %llu; address space held for steering %.2f ms in all",
            (unsigned long long)g_pools_made.load(), (unsigned long long)g_pools_released.load(), pool_bytes() / 1048576.0,
            (unsigned long long)(g_wc_min >> 20), (unsigned long long)g_declined_small.load(),
            (unsigned long long)g_declined_class.load(), (unsigned long long)g_declined_no_hint.load(),
            (unsigned long long)g_declined_elsewhere.load(), (unsigned long long)g_declined_failed.load(),
            (unsigned long long)g_spill_pools.load(), g_spill_bytes.load() / 1048576.0, (unsigned long long)g_over_budget_frames.load(),
            g_over_budget_peak.load() / 1048576.0, (unsigned long long)g_over_limit_frames.load(), (unsigned long long)g_placed_low.load(),
            (unsigned long long)g_placed_top.load(), g_steer_ms_x1000.load() / 1000.0);
    targets_log();
    reads_log();
    own_log();
}

size_t audit() {
    int64_t bytes = 0, count = 0;
    size_t bad = 0;
    AcquireSRWLockShared(&g_pool_lock);
    for (uint32_t i = 0; i < kMaxPools; i++) {
        if (g_pools[i].heap) {
            bytes += (int64_t)g_pools[i].size;
            count++;
            const Region* r = region_find(g_pools[i].base);
            if (!r || region_index(r) != g_pools[i].region || r->buffer != g_pools[i].buffer) {
                xl::log("d3d12_xs AUDIT: pool %#llx in video memory: the address map does not show its region", g_pools[i].base);
                bad++;
            }
        }
    }
    count += g_pools_closing;   // out of the table, their heaps not gone yet (deferred behind a point)
    bytes += g_pools_closing_bytes;
    const uint64_t counted = g_pool_bytes.load();
    const int64_t row_bytes = mem::rows[mem::R_POOL_BAR].bytes.load(), row_objects = mem::rows[mem::R_POOL_BAR].objects.load();
    ReleaseSRWLockShared(&g_pool_lock);
    if (bytes != (int64_t)counted || bytes != row_bytes || count != row_objects) {
        xl::log("d3d12_xs AUDIT: pools in video memory: table %lld / %lld bytes, counter %llu, ledger %lld / %lld", (long long)count,
                (long long)bytes, (unsigned long long)counted, (long long)row_objects, (long long)row_bytes);
        bad++;
    }
    return bad + targets_audit();
}

}  // namespace home
}  // namespace xs
