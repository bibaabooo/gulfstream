// xmem.dll for the title: the console's memory calls on the host.
// Built against the console SDK's own xmem.h (from the local SDK folder; nothing of it is in this tree).
// What the other modules may ask is in src\common\xl_mem.h; the design and its measurements are in README.md
// ("Memory"). The harness is xmem_test.cpp (run\xmem_test.exe test | stress | bench | probe).
//
// The model in one paragraph. Physical pages (64 KiB, named by number) live in 2 MiB sections ("chunks"), made
// when a page of them is first allocated and closed when their last page is freed: that is the only thing that
// commits memory for pages, and closing is what gives it back. A mappable reservation of the title is a host
// placeholder; showing a page there is one view of 64 KiB (MapViewOfFile3 in place of a placeholder), taking it
// away is one UnmapViewOfFile2 that leaves the placeholder behind. What is where is a table of one 32-bit word
// per 64 KiB of reservation, read without locks by everyone and written under a lock that covers 2 MiB of
// addresses. The GPU's page-mapping copies write only that table.
//
// Differences to the archived layer (read, not copied; reference-archive\...\xmem.rs): it kept one section per
// allocation call and could not give freed pages back while neighbours lived (here: 2 MiB sections, closed when
// empty); it held one lock over all views while the host mapped (here: 256 stripes, and readers of the table
// take none); its GPU side found changes by protecting and scanning title memory (here: a journal of what the
// calls did, and nothing is protected); it mapped a second view for every write of its own (here: one window
// view per chunk, made once).
#define XL_MEM_BUILD
#include "xl.h"
#include "xl_mem.h"
#include "xl_ledger.h"
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <malloc.h>
#include <new>
#include <psapi.h>
#include <dxgi1_6.h>
#include <xmem.h>

namespace {

// ---------------------------------------------------------------------------------------------------------------
// Constants of the console's model and of ours.
constexpr DWORD kPages2M = 0x20000000;       // MEM_2MB_PAGES (the host would read it as large pages)
constexpr DWORD kPages64KBit = 0x00400000;   // with kPages2M: 64 KiB pages (the host would read it as AWE)
constexpr size_t kPage = 65536;              // one physical page of the console
constexpr uint32_t kChunkPages = 32;         // pages in a chunk
constexpr size_t kChunk = kPage * kChunkPages;   // 2 MiB: one section; also what XMEM_2MB_CLUSTERS hands out
// Page numbers count 4 KiB frames (a 64 KiB page's is a multiple of 16; the title keeps number >> 4 in 21 bits),
// and 0 means "none" in the scatter call: page index i has the number (i + kNumberBias) << 4.
constexpr uint64_t kNumberBias = 0x1000;     // 256 MiB of "physical address space" below the first page
constexpr uint32_t kMaxRanges = 1u << 20;   // address space reserved for the directory; committed as it fills

// A slot of a range's table: what one 64 KiB of title addresses shows.
constexpr uint32_t kIdx = 0x00ffffff;        // physical page index + 1 (0: nothing), or address >> 16 with kPriv
constexpr uint32_t kView = 1u << 31;         // a host view of the title's is mapped here
constexpr uint32_t kSplit = 1u << 30;        // this unit is a host placeholder of its own (no split call needed)
constexpr uint32_t kAlias = 1u << 29;        // put by xl_mem_alias: the GPU's mapping, never a CPU view
constexpr uint32_t kPriv = 1u << 28;         // alias of private memory: kIdx holds its address >> 16
constexpr uint32_t kLazy = 1u << 27;         // a CPU mapping without a view (yet): made on first touch, or never
// X4 (docs 15.2), per 64 KiB entry (also the inner entries of a 2 MiB cluster view); both live and die with the view.
constexpr uint32_t kWatch = 1u << 26;        // this 64 KiB of a title view is read-only because of the write watch
constexpr uint32_t kTitleProt = 1u << 25;    // the title changed this view's protection itself: never armed

// GPU-only alias entries have no CPU view. Bits 24/25 carry the copied PTE's
// permissions there (bit 25 describes CPU protection only on an actual view).
constexpr uint32_t kAliasRead = 1u << 24;
constexpr uint32_t kAliasWrite = 1u << 25;
constexpr uint32_t kAliasAccess = kAliasRead | kAliasWrite;
static_assert((XL_MEM_GPU_READ << 24) == kAliasRead && (XL_MEM_GPU_WRITE << 24) == kAliasWrite);

// Per physical page (g_phys.meta): mappings that show it, and whether the title holds it.
constexpr uint32_t kAllocated = 1u << 31;
constexpr uint32_t kZombie = 1u << 30;       // freed by the title while mapped: goes when the last mapping goes
constexpr uint32_t kVirgin = 1u << 29;       // allocated and never used since: no mapping, hold or window pointer yet
constexpr uint32_t kMoving = 1u << 28;       // a mapping call is giving the page its range home: others wait (briefly)
constexpr uint32_t kRefs = 0x00ffffff;

using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);
using VirtualFreeFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);
VirtualAlloc2Fn pVirtualAlloc2;
MapViewOfFile3Fn pMapViewOfFile3;
UnmapViewOfFile2Fn pUnmapViewOfFile2;
VirtualFreeFn pVirtualFree = VirtualFree;   // the host's, whatever the title's import table says after our patch
const HANDLE kProcess = GetCurrentProcess();

// ---------------------------------------------------------------------------------------------------------------
// Counters. Every mechanism below has one; xl_mem_get_stats and the log line read them.
struct Counters {
    std::atomic<uint64_t> pages_now, pages_peak, chunks_now, pages_held;
    std::atomic<int64_t> pages_zombie;   // signed: the free that makes a zombie and the unmap that ends it race (read clamped)
    std::atomic<uint64_t> unhold_refused, fault_view_failed;
    std::atomic<int64_t> private_bytes, optimal_bytes;
    std::atomic<uint64_t> used_peak;
    std::atomic<int64_t> views_now;
    std::atomic<uint64_t> map_calls, map_pages, unmap_pages, replace_pages, same_pages, lazy_pages;
    std::atomic<uint64_t> host_map, host_unmap, host_split, host_ticks;
    std::atomic<uint64_t> alias_calls, alias_pages, fault_waits, fault_materialized;
    std::atomic<uint64_t> ranges_now, table_bytes;
    std::atomic<uint64_t> refused_commits;
    std::atomic<uint64_t> alloc_calls, free_calls, alloc_short, free_short, va_failed, heap_allocs, heap_frees, vfree_calls;
    std::atomic<uint64_t> map_failures;
    std::atomic<int64_t> holds_now;   // xl_mem_hold without its xl_mem_unhold yet
    std::atomic<uint64_t> hold_calls, unholds;
    // For the ledger (made / gone since the start) and the budget.
    std::atomic<uint64_t> pages_made, pages_freed, zombies_made, zombies_gone, chunks_made, chunks_gone;
    std::atomic<int64_t> view_bytes;
    std::atomic<uint64_t> views_made, views_gone;
    std::atomic<uint64_t> tables_made, tables_gone;
    std::atomic<uint64_t> refused_calls, refused_bytes;
    std::atomic<uint64_t> placed_across_4g, section_fallbacks, decommits_kept;
    std::atomic<int64_t> pinned_bytes, reported[8];
} g_n;

inline void add(std::atomic<uint64_t>& c, uint64_t n = 1) { c.fetch_add(n, std::memory_order_relaxed); }
inline uint64_t ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return uint64_t(t.QuadPart);
}
uint64_t g_ticks_per_second = 10000000;

// Settings, read once from the environment (each is explained in README.md).
struct Settings {
    uint64_t physical_gib = 16;    // GULFSTREAM_XMEM_PHYS_GIB: size of the physical page space (address space only)
    uint64_t limit_mib = 13312;    // GULFSTREAM_TITLE_MB (or the older GULFSTREAM_XMEM_LIMIT_MB): the title's partition (D13.1);
                                   // 8572 with GULFSTREAM_CONSOLE=series-s. Enforced, and what XMemGetWorkingSetStatistics says
    bool lazy = false;             // GULFSTREAM_XMEM_LAZY=1: CPU views are made on first touch, not by the map call
    bool watch = false;            // GULFSTREAM_XMEM_WATCH=1: graphics pools get the host's write watch (private, not sections)
    bool large = false;            // GULFSTREAM_XMEM_LARGE=1: 2 MiB pools in host large pages if the privilege is held
    bool hook_free = true;         // GULFSTREAM_XMEM_HOOK_FREE=0: do not patch the title's VirtualFree import
    bool sections = true;          // GULFSTREAM_XMEM_SECTIONS=0: SHARED_* pools in private memory as before (design X1 off)
    bool place_4g = true;          // GULFSTREAM_XMEM_PLACE_4G=0: graphics ranges may straddle a multiple of 4 GiB (X2 off)
    bool vram = true;              // GULFSTREAM_XMEM_VRAM=0: the governor does not ask DXGI for the video memory budget
    bool audit = false;            // XL_MEM_AUDIT=1: the governor runs xl_mem_audit every 30 s
    uint64_t ledger_seconds = 30;  // XL_LEDGER_SECONDS: the ledger's lines (differences to the baseline); 0: never
    bool groups = true;            // GULFSTREAM_XMEM_GROUPS=0: every page lives in a 2 MiB chunk of its own (no page groups)
    bool homes = true;             // GULFSTREAM_XMEM_HOMES=0: PAGED_SHARED ranges get no range home (pages stay where they are)
    bool protect_raw = false;      // XL_MEM_PROTECT_RAW=1: the title's VirtualProtect reaches the host with PAGE_NOCACHE /
                                   // PAGE_WRITECOMBINE as before 2026-12-02 (the control of xmem_test protect_uncached)
} g_set;

uint64_t env_number(const wchar_t* name, uint64_t fallback) {
    wchar_t text[32];
    DWORD n = GetEnvironmentVariableW(name, text, 32);
    return n && n < 32 ? wcstoull(text, nullptr, 10) : fallback;
}

// ---------------------------------------------------------------------------------------------------------------
// The title's partition (design D13.1): every byte the title holds is charged here before it is given, and the
// charge fails above the limit as the console's would (the title's own streaming budget then keeps both of the
// host's budgets). What counts: committed memory of its ranges (as the title committed it, also where the host
// keeps more, as in a section), physical pages it has not freed, blocks of the default allocator's heaps.
std::atomic<int64_t> g_title_bytes, g_title_peak;
std::atomic<uint32_t> g_pressure;   // the governor's level: 0 fine, 1 short, 2 critical (no new memory)

// Log lines that the title can cause without bound (refusals, short or failed calls): the first `limit`, then only
// counted (the Series S profile makes "fewer pages" a normal answer). True: write this one.
inline bool say(std::atomic<uint64_t>& count, uint64_t limit = 8) {
    return count.fetch_add(1, std::memory_order_relaxed) < limit;
}
inline const char* said_last(const std::atomic<uint64_t>& count, uint64_t limit = 8) {
    return count.load(std::memory_order_relaxed) == limit ? " (not logged again; counted)" : "";
}

void refused(uint64_t bytes, const char* what) {
    uint64_t n = g_n.refused_calls.fetch_add(1, std::memory_order_relaxed);
    g_n.refused_bytes.fetch_add(bytes, std::memory_order_relaxed);
    if (n < 8) {
        xl::log("xmem: %s of %llu KiB refused: the title holds %lld MiB of its %llu MiB%s", what, (unsigned long long)(bytes >> 10),
                (long long)(g_title_bytes.load() >> 20), (unsigned long long)g_set.limit_mib, n == 7 ? " (not logged again; counted)" : "");
    }
}
// Takes `bytes` of the partition; with `less`, as much as there is in whole `unit`s. Returns what was taken. `quiet`:
// a refusal is not logged here (the caller holds a lock and calls refused() after it).
// The partition is the ONLY limit the layer puts on the title (coordinator, 2026-11-29: the title has no fallback for
// a refused allocation and stops at its int 3, so refusing earlier than the host would is strictly worse). The
// system's commit pressure (the governor's levels) only makes the layer give back its own memory; a title request
// fails beyond the partition only where the host itself fails it (logged with the system's commit numbers).
uint64_t charge(uint64_t bytes, const char* what, bool less = false, uint64_t unit = 65536, bool quiet = false) {
    if (!bytes) {
        return 0;
    }
    const int64_t limit = int64_t(g_set.limit_mib << 20);
    int64_t now = g_title_bytes.load(std::memory_order_relaxed);
    for (;;) {
        int64_t room = limit - now;
        uint64_t take = bytes;
        if (room < int64_t(bytes)) {
            take = less && room > 0 ? uint64_t(room) / unit * unit : 0;
            if (!take) {
                if (!quiet) {
                    refused(bytes, what);
                }
                return 0;
            }
        }
        if (g_title_bytes.compare_exchange_weak(now, now + int64_t(take), std::memory_order_relaxed)) {
            int64_t p = g_title_peak.load(std::memory_order_relaxed);
            while (now + int64_t(take) > p && !g_title_peak.compare_exchange_weak(p, now + int64_t(take), std::memory_order_relaxed)) {
            }
            if (take < bytes && !quiet) {
                refused(bytes - take, what);
            }
            return take;
        }
    }
}
inline void uncharge(uint64_t bytes) {
    g_title_bytes.fetch_sub(int64_t(bytes), std::memory_order_relaxed);
}
// The governor's last reading of the system's commit (written in commit_read, below).
std::atomic<uint64_t> g_sys_limit, g_sys_now, g_proc_commit;
std::atomic<uint64_t> g_host_failures;
// The host refused memory the partition had room for: the one way a title request fails inside its partition.
void host_failed(const char* what, uint64_t bytes, DWORD error) {
    if (say(g_host_failures)) {
        auto gib = [](uint64_t b) { return double(b) / double(1ull << 30); };
        xl::log("xmem: the HOST refused %s of %llu KiB (error %lu) inside the title's partition (%lld of %llu MiB held): system commit "
                "%.2f of %.2f GiB, process commit %.2f GiB, governor level %u%s",
                what, (unsigned long long)(bytes >> 10), error, (long long)(g_title_bytes.load() >> 20), (unsigned long long)g_set.limit_mib,
                gib(g_sys_now.load()), gib(g_sys_limit.load()), gib(g_proc_commit.load()), g_pressure.load(), said_last(g_host_failures));
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Classes (design D1; the rule is in xl_mem.h). Decided once in XMemVirtualAlloc, kept in the range's shape.
const char* const kClassNames[XL_MEM_CLASS_COUNT] = {"CPU",          "CPU_PAGED",      "LAYER", "SHARED_CACHED", "SHARED_WC",
                                                     "PAGED_SHARED", "PAGED_MIRRORED", "ALIAS", "GPU_ONLY"};
constexpr size_t kPagedSharedMax = size_t(512) << 20;
uint32_t class_of(uint32_t kind, bool mappable, bool commit, size_t size) {
    const bool cpu = (kind & (XL_MEM_CPU_READ | XL_MEM_CPU_WRITE)) != 0;
    if (!(kind & XL_MEM_GRAPHICS)) {
        return mappable ? XL_MEM_CLASS_CPU_PAGED : XL_MEM_CLASS_CPU;
    }
    if (mappable) {
        return size <= kPagedSharedMax ? XL_MEM_CLASS_PAGED_SHARED : XL_MEM_CLASS_PAGED_MIRRORED;
    }
    if (kind & (XL_MEM_GPU_NOCACHE | XL_MEM_GPU_EXECUTE)) {
        return XL_MEM_CLASS_LAYER;
    }
    if (!cpu) {
        return commit ? XL_MEM_CLASS_GPU_ONLY : XL_MEM_CLASS_ALIAS;
    }
    return (kind & XL_MEM_WRITE_COMBINE) ? XL_MEM_CLASS_SHARED_WC : XL_MEM_CLASS_SHARED_CACHED;
}
inline bool class_shared(uint32_t cls) {
    return cls == XL_MEM_CLASS_SHARED_CACHED || cls == XL_MEM_CLASS_SHARED_WC;
}

// ---------------------------------------------------------------------------------------------------------------
// The ledger (design D16, xl_ledger.h): what this module holds, by kind. Rows kept here are changed where their
// objects are made and destroyed; the rows of pages, chunks, views and holds are read from the counters above.
enum : unsigned {
    kLedRange = 0,                                // + class: ranges (objects), their address space (bytes)
    kLedCommit = kLedRange + XL_MEM_CLASS_COUNT,  // + class: bytes the title holds committed; objects: ranges with any
    kLedPages = kLedCommit + XL_MEM_CLASS_COUNT,  // physical pages the title holds (allocated, not freed)
    kLedZombies,                                  // pages it freed that a mapping or hold still keeps
    kLedViews,                                    // host views of title mappings
    kLedHolds,                                    // holds of layer modules
    kLedHeap,                                     // blocks of the default allocator's heaps
    kLedHomePrivate,                              // host memory behind it: private commit of the title's ranges
    kLedHomeSection,                              //   one section per SHARED_* pool (design X1)
    kLedHomeChunks,                               //   2 MiB sections of physical pages
    kLedHomeProvided,                             //   a backing provider's memory
    kLedHomeGroups,                               //   page groups: one section per batch of chunks (part of the chunks above)
    kLedHomeRange,                                //   range homes: one section per PAGED_SHARED placeholder (design X3)
    kLedShadowed,                                 //   own storage of pages that live in a range home (committed, unused)
    kLedZombieViews,                              //   sections whose view the host did not let go yet (audit gpumem #4)
    kLedWatchPages,                               // X4: pages with a watch count (xl_mem_watch_add without its end)
    kLedRevNodes,                                 // X4: reverse-map nodes of pages shown at 2+ addresses (8 bytes each)
    kLedTables,                                   // the layer's own: tables of ranges in use
    kLedTablesCached,                             //   tables of released ranges kept for reuse
    kLedDirectory,                                //   range structs and directory entries (high-water mark)
    kLedPageBooks,                                //   per-page and per-chunk books, window placeholder
    kLedJournal,                                  //   the journal ring
    kLedCommitMaps,                               //   commit bitmaps of section ranges
    kLedTrace,                                    //   XL_MEM_TRACE buffer
    kLedCount
};
const char* const kLedNames[kLedCount] = {
    "range.CPU", "range.CPU_PAGED", "range.LAYER", "range.SHARED_CACHED", "range.SHARED_WC", "range.PAGED_SHARED",
    "range.PAGED_MIRRORED", "range.ALIAS", "range.GPU_ONLY", "commit.CPU", "commit.CPU_PAGED", "commit.LAYER",
    "commit.SHARED_CACHED", "commit.SHARED_WC", "commit.PAGED_SHARED", "commit.PAGED_MIRRORED", "commit.ALIAS",
    "commit.GPU_ONLY", "pages", "pages.zombie", "views", "holds", "heap.blocks", "home.ram.private", "home.ram.section",
    "home.ram.chunks", "home.provided", "home.ram.groups", "home.ram.range", "home.shadowed", "home.zombie_views", "watch.pages", "watch.rev_nodes", "layer.tables", "layer.tables.cached", "layer.directory", "layer.page_books",
    "layer.journal", "layer.commit_maps", "layer.trace"};
xl::LedgerKind g_led[kLedCount];
xl_ledger_row g_led_baseline[kLedCount];   // under g_led_baseline_lock (audit 3 #10: torn reads by the governor)
SRWLOCK g_led_baseline_lock = SRWLOCK_INIT;
bool g_led_has_baseline;

// ---------------------------------------------------------------------------------------------------------------
// XL_MEM_TRACE=<file>: every memory call of the title as one text line (addresses, sizes, flags, page-number runs;
// no title data), for replaying a real run in the harness (design D17.4). Off: one relaxed load per call. On: lines
// go into one of two 256 KiB buffers under a lock (a copy, no system call); only the governor writes the file
// (audit 3 #10: a title thread used to write it under the lock, so every thread tracing waited for the disk). When
// the buffer in use is three quarters full the governor is woken; when it is full and the other one is still being
// written, the line is lost and counted (the trace's last line says how many).
HANDLE g_trace_file = INVALID_HANDLE_VALUE;
std::atomic<bool> g_trace_on;
SRWLOCK g_trace_lock = SRWLOCK_INIT;
constexpr size_t kTraceBuffer = 256 << 10;
char* g_trace_buffer[2];
size_t g_trace_used[2];
unsigned g_trace_active;       // the buffer title threads write into
bool g_trace_writing;          // the governor writes the other one (without the lock)
bool g_trace_woken;
HANDLE g_trace_wake;           // set when the buffer in use is three quarters full
uint64_t g_trace_lost;
uint64_t g_trace_start;

// The governor: writes what is in the buffers, oldest first, without holding the lock while it writes.
void trace_flush() {
    for (int round = 0; round < 2; round++) {
        AcquireSRWLockExclusive(&g_trace_lock);
        unsigned other = g_trace_active ^ 1;
        if (!g_trace_used[other] && g_trace_used[g_trace_active]) {
            g_trace_active = other;   // title threads go on in the empty one; the full one is written
            other ^= 1;
        }
        g_trace_woken = false;
        size_t n = g_trace_used[other];
        g_trace_writing = n != 0;
        ReleaseSRWLockExclusive(&g_trace_lock);
        if (!n) {
            return;
        }
        DWORD written;
        WriteFile(g_trace_file, g_trace_buffer[other], DWORD(n), &written, nullptr);
        AcquireSRWLockExclusive(&g_trace_lock);
        g_trace_used[other] = 0;
        g_trace_writing = false;
        ReleaseSRWLockExclusive(&g_trace_lock);
    }
}
void trace_line(const char* format, ...) {
    char line[640];
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    int n = _snprintf_s(line, sizeof line, _TRUNCATE, "%.6f %lu ", double(uint64_t(t.QuadPart) - g_trace_start) / double(g_ticks_per_second),
                        GetCurrentThreadId());
    va_list args;
    va_start(args, format);
    int m = _vsnprintf_s(line + n, sizeof line - n - 2, _TRUNCATE, format, args);
    va_end(args);
    n += m < 0 ? int(strlen(line + n)) : m;
    line[n++] = '\n';
    bool wake = false;
    AcquireSRWLockExclusive(&g_trace_lock);
    unsigned a = g_trace_active;
    if (g_trace_used[a] + size_t(n) > kTraceBuffer) {
        if (!g_trace_writing && !g_trace_used[a ^ 1]) {
            a = g_trace_active = a ^ 1;   // the full one waits for the governor
        } else {
            g_trace_lost++;
            ReleaseSRWLockExclusive(&g_trace_lock);
            return;
        }
    }
    memcpy(g_trace_buffer[a] + g_trace_used[a], line, size_t(n));
    g_trace_used[a] += size_t(n);
    if (g_trace_used[a] > kTraceBuffer * 3 / 4 && !g_trace_woken) {
        g_trace_woken = wake = true;
    }
    ReleaseSRWLockExclusive(&g_trace_lock);
    if (wake) {
        SetEvent(g_trace_wake);
    }
}
// Page numbers as runs of consecutive numbers ("<first>+<count>"), at most 16 runs, then "...".
void trace_runs(char* out, size_t room, const ULONG_PTR* numbers, size_t count) {
    size_t at = 0, runs = 0;
    out[0] = 0;
    for (size_t i = 0; i < count && runs < 16;) {
        size_t j = i + 1;
        while (j < count && numbers[j] == numbers[j - 1] + 16) {
            j++;
        }
        int n = _snprintf_s(out + at, room - at, _TRUNCATE, "%s%llx+%zu", runs ? "," : "", (unsigned long long)numbers[i], j - i);
        if (n < 0) {
            return;
        }
        at += size_t(n);
        runs++;
        i = j;
        if (runs == 16 && i < count) {
            _snprintf_s(out + at, room - at, _TRUNCATE, ",...");
        }
    }
}
void governor_start();   // the governor thread (below), started by the title's first memory call
size_t g_phys_books;     // bytes of the page books (phys_init), for the ledger

#define XL_TRACE(...)                                          \
    do {                                                       \
        if (g_trace_on.load(std::memory_order_relaxed)) {      \
            trace_line(__VA_ARGS__);                           \
        }                                                      \
    } while (0)

// ---------------------------------------------------------------------------------------------------------------
// The journal: what the calls changed, for the other modules (xl_mem_changes). A ring of the last 32768 entries;
// a writer takes a sequence number and fills its entry, a reader checks the entry's tag before and after copying.
// Cost: 1 MiB of this module's data (committed with the DLL, resident as far as written: 32 bytes a change).
constexpr uint32_t kJournal = 1u << 15;
struct JournalEntry {
    std::atomic<uint64_t> tag;   // sequence + 1 when complete, 0 while being written
    void* address;
    uint32_t what, page;
    uint64_t count;
};
JournalEntry g_journal[kJournal];
std::atomic<uint64_t> g_sequence;

void note(uint32_t what, const void* address, uint32_t page, uint64_t count) {
    uint64_t s = g_sequence.fetch_add(1, std::memory_order_acq_rel);
    JournalEntry& e = g_journal[s & (kJournal - 1)];
    e.tag.store(0, std::memory_order_release);
    e.address = const_cast<void*>(address);
    e.what = what;
    e.page = page;
    e.count = count;
    e.tag.store(s + 1, std::memory_order_release);
}

// ---------------------------------------------------------------------------------------------------------------
// Physical pages.
//
// Cost of the structures (for the default 16 GiB of page space = 8192 chunks = 262144 pages):
//   window    16 GiB of ADDRESS SPACE (a placeholder). No commit. Each live chunk has a 2 MiB view in it:
//             about 0.2 KiB of kernel memory for the view and 4 KiB of page table, both only while it lives.
//   chunks    16 bytes a chunk  = 128 KiB committed, resident as far as chunks were ever used.
//   meta      4 bytes a page    = 1 MiB committed, resident as far as pages were ever used (4 KiB per 64 MiB).
//   bitmaps   2 bits a chunk    = 2 KiB.
//   a chunk   2 MiB of commit from the moment its first page is allocated until its last is freed (a section
//             with SEC_COMMIT; the host fills it with RAM only as it is touched). Nothing else commits for pages.
struct Chunk {
    HANDLE section;       // null: dead, or being made, or being dropped. A group's chunks all name the group's section
    uint32_t free_mask;   // bit i: page i of the chunk is free
    uint16_t split;       // the window's placeholder for this chunk exists on its own (under window_lock)
    uint16_t home;        // the page group (a home, below) the chunk is part of; 0: a section of its own
};
// Per page (g_phys.home_of): where the page's bytes are when they are not in its own chunk: (home << 20) | slot, the
// slot in 64 KiB units of the home's section. 0: in its chunk (or its group). Written under g_phys.lock or by the one
// mapping call that adopts the page (kMoving, below); read without a lock.
struct Physical {
    SRWLOCK lock = SRWLOCK_INIT;          // the books of pages and chunks; never held across a system call
    SRWLOCK window_lock = SRWLOCK_INIT;   // cuts of the window's placeholder take turns (two at once: error 487)
    char* window = nullptr;
    uint32_t max_chunks = 0;
    Chunk* chunks = nullptr;
    std::atomic<uint32_t>* meta = nullptr;
    std::atomic<uint32_t>* home_of = nullptr;
    // X4 (docs 15.2): the title's CPU views of each page (the reverse map; under g_rev_locks) and the watch word (count,
    // kArmed, kArming: changed by xl_mem_watch_add / end, the handler and the title-protect rule only).
    std::atomic<uint32_t>* rev = nullptr;
    std::atomic<uint32_t>* watch = nullptr;
    // Section 16 (docs, S2): DirectStorage requests submitted with this page in their destination page list and not done
    // yet (xl_mem_pages_pending; xcrdapi counts at Submit and at done). 2 bytes a page.
    std::atomic<uint16_t>* pending = nullptr;
    uint64_t* live = nullptr;      // bit per chunk: taken (has a section, or one is being made or dropped)
    uint64_t* partial = nullptr;   // bit per chunk: has a section and free pages
} g_phys;

// ---------------------------------------------------------------------------------------------------------------
// Homes (docs\unified-memory-design.md 14.5): sections whose bytes are the storage of physical pages, each with ONE
// view of the layer's, so that the graphics module can open that view as one host heap and see every page stored
// there in place (no copy). Two kinds:
//   GROUP  the storage of consecutive chunks from one XMemAllocatePhysicalPages call of at least kGroupMin pages
//          (at most kGroupChunks chunks = 1 GiB a group; a larger call gets several groups; a group that cannot be made
//          is halved down to kGroupSplitMin before single chunks are taken). The view lies in the window at the chunks'
//          place, so a page's window pointer stays window + index * 64 KiB; a page's offset in the section is
//          (index - first page of the group) * 64 KiB. The title's batches are consecutive pages, and the title maps
//          them in runs of consecutive pages: such a run is consecutive bytes of one section = one host buffer range.
//   RANGE  the storage of the pages a PAGED_SHARED range shows (design X3/D6), by ADDRESS: one section for the title's
//          whole placeholder (185 MiB in this title, cut into five pieces); a page mapped at address a is stored at
//          (a - base). The title maps its pieces from one batch in an order that is not the address order (its 174 MiB
//          buffer spans three pieces whose pages are not consecutive), so only storage by address makes it one host
//          range. A page is ADOPTED by a range home only at a mapping that is its first use (no mapping, hold or
//          window pointer before: kVirgin): its bytes are nobody's yet, so nothing is copied or moved, ever. A page
//          that is not fresh stays where it is and that slot is not in place (counted: adopt_refused).
// What the archived layer did instead: one section per allocation call, never given back while neighbours lived, and
// the GPU side copying what a write watch found every frame. Here the GPU reads the title's pages where they are.
constexpr uint32_t kMaxHomes = 4096;
constexpr size_t kGroupMin = 256;          // pages: an allocation of at least 16 MiB gets page groups
// 1 GiB a group (Fable audit B1, 2026-12-03): the largest heap measured opened over an address view is 2,252 MiB, and
// pinning a whole group is one call of the paged worker (442 us/MiB: 1 GiB ~0.45 s, inside the title's waits); 3 GiB
// was never measured at title size and would have no fallback in the graphics module.
constexpr uint32_t kGroupChunks = 512;     // chunks: at most 1 GiB a group
constexpr uint32_t kGroupSplitMin = 128;   // chunks: a refused group is halved down to 256 MiB (the size before physgroup)
enum : uint8_t { kHomeFree = 0, kHomeGroup = 1, kHomeRange = 2, kHomeMaking = 3 };
struct Home {
    std::atomic<uint8_t> kind;           // published last when made, first when released
    HANDLE section;
    char* view;                          // the layer's view of the whole section
    size_t size;
    uint32_t first_chunk, chunks;        // GROUP
    uint32_t live_chunks;                // GROUP: chunks with an allocated page (under g_phys.lock)
    uint32_t committed_pages;            // GROUP: end of the committed prefix (under g_phys.lock)
    char* title_base;                    // RANGE: the title's placeholder the slots count from
    std::atomic<uint32_t>* occupant;     // RANGE: page index + 1 per 64 KiB slot, 0 free
    size_t occupant_bytes;
    std::atomic<int32_t> refs;           // RANGE: ranges that store here + pages homed here
};
Home g_homes[kMaxHomes];
SRWLOCK g_homes_lock = SRWLOCK_INIT;     // taking and giving back ids; finding the range home of a placeholder
std::atomic<uint64_t> g_group_splits;   // refused groups retried at half the size (down to kGroupSplitMin)
std::atomic<uint64_t> g_group_no_home;  // groups not tried for want of a free home id (not halved: physgroup audit NIT)
std::atomic<uint32_t> g_fail_groups;     // xl_mem_test_inject(XL_MEM_TEST_FAIL_GROUP): the next N group sections fail
inline bool injected(std::atomic<uint32_t>& c);
std::atomic<uint64_t> g_groups_made, g_groups_gone, g_group_failures, g_homes_made, g_homes_gone, g_adopted, g_adopt_refused,
    g_map_events;
std::atomic<int64_t> g_homed_now;

bool pin_groups() {
    static const bool group = [] {
        wchar_t value[8]{};
        return !xl_mem_run_heaps_validated ||
               GetEnvironmentVariableW(L"XL_PAGED_PIN", value, ARRAYSIZE(value)) != 3 ||
               wcscmp(value, L"run") != 0;
    }();
    return group;
}

// Where the bytes of a page are: its section and the offset there, the layer's pointer, its home and the offset there
// (home 0: a chunk of its own; not a host heap anyone opens). Lock-free; a snapshot like xl_mem_query's.
struct Loc {
    HANDLE section;
    uint64_t offset;
    char* here;
    uint32_t home;
};
inline void page_loc(uint32_t page, Loc* l) {
    uint32_t h = g_phys.home_of[page].load(std::memory_order_acquire);
    if (h) {
        const Home& m = g_homes[h >> 20];
        l->offset = uint64_t(h & 0xFFFFF) << 16;
        l->section = m.section;
        l->here = m.view + l->offset;
        l->home = h >> 20;
        return;
    }
    const Chunk& k = g_phys.chunks[page / kChunkPages];
    l->section = k.section;
    l->here = g_phys.window + (size_t(page) << 16);
    l->home = k.home;
    l->offset = k.home ? (uint64_t(page) - uint64_t(g_homes[k.home].first_chunk) * kChunkPages) << 16 : uint64_t(page % kChunkPages) << 16;
}

// X4 (docs 15.2): nodes of the reverse map for pages shown at two or more addresses. 8 bytes each, address space for
// 16 M of them reserved with the page books (128 MiB, no commit), committed in 64 KiB slabs as they are first needed
// and kept (a free list under g_rev_pool_lock, a leaf). Index 0 is never used ("end").
struct RevNode {
    uint32_t a16;    // the view's address >> 16
    uint32_t next;   // next node of the page's chain; 0: the last
};
constexpr uint32_t kRevNodesMax = 1u << 24;
RevNode* g_rev_nodes;

// The watch word (g_phys.watch, X4: see the section "X4" below for its use).
constexpr uint32_t kWCount = 0xffff;
constexpr uint32_t kArmed = 1u << 16;
constexpr uint32_t kArming = 1u << 17;
constexpr uint32_t kPartial = 1u << 18;
// Audit X4 #1/#2: kernel writes in flight (the interval between the start and the return of an NtReadFile* whose buffer
// shows the page): a count in bits 24-30, sticky at its maximum (never decremented again: the page is never armed again,
// the safe direction). While it is not 0 no armer protects a view of the page and an add leaves the page un-armed; when it
// returns to 0 a page with a count gets one CPU_DIRTY entry numbered after the kernel finished. kPending: a read returned
// STATUS_PENDING over the page (its completion is not seen): the count stays, and every add reports the page not fully
// watched from then on. kWaiters: a thread sleeps in arming_take (WaitOnAddress); arming_give wakes it.
constexpr uint32_t kPending = 1u << 19;
constexpr uint32_t kWaiters = 1u << 20;
// Audit X4C (#6, #8: classes of CPU-written textures). kUrgent: an add with XL_MEM_WATCH_URGENT counted the page (the
// graphics module's CPU-filled textures: their writes must be in the next submission); a hit on such a page also goes up
// the urgent counter, the one the submission path reads. Cleared when the count goes back to 0 (a page shared with a
// streamed record stays urgent while both count: more tickets, never fewer). kLayerWritten: a layer module wrote the page
// (DirectStorage by page list or by address) and was its last known writer: a CPU write the watch sees (watch_lift) and
// a real free clear it. The graphics module classes the textures read over it as streamed (a CPU write over them means
// their memory has a new owner); a page the title's CPU fills itself (a glyph atlas) loses the mark at its first watched
// write, so its textures are read again as raw ones.
constexpr uint32_t kUrgent = 1u << 21;
constexpr uint32_t kLayerWritten = 1u << 22;
constexpr uint32_t kFlightOne = 1u << 24;
constexpr uint32_t kFlightMax = 0x7fu << 24;
constexpr uint32_t kFlight = kFlightMax;
std::atomic<uint64_t> g_w_freed_disarmed;   // pages freed while armed (audit X4 #3)

inline bool bit_get(const uint64_t* map, uint32_t i) { return (map[i >> 6] >> (i & 63)) & 1; }
inline void bit_set(uint64_t* map, uint32_t i) { map[i >> 6] |= 1ull << (i & 63); }
inline void bit_clear(uint64_t* map, uint32_t i) { map[i >> 6] &= ~(1ull << (i & 63)); }

// On failure nothing is left behind and the page space is empty (max_chunks 0): every page call then fails cleanly.
bool phys_init() {
    // A page's number >> 4 is index + kNumberBias and must fit the title's 21 bits: 2^21 - 0x1000 pages (127.75 GiB).
    uint64_t gib = g_set.physical_gib;
    uint32_t max_chunks = uint32_t(gib << 30 >> 21);
    size_t pages = size_t(max_chunks) * kChunkPages;
    size_t words = (max_chunks + 63) / 64;
    size_t bytes = sizeof(Chunk) * max_chunks + 18 * pages + 16 * words;   // meta, home_of, rev, watch: 4 bytes a page
                                                                            // each; pending: 2 bytes a page
    char* tables = pages + kNumberBias < (1u << 21)
                       ? static_cast<char*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
                       : nullptr;
    char* window = tables ? static_cast<char*>(pVirtualAlloc2(kProcess, nullptr, size_t(max_chunks) * kChunk,
                                                              MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0))
                          : nullptr;
    void* nodes = window ? VirtualAlloc(nullptr, size_t(kRevNodesMax) * sizeof(RevNode), MEM_RESERVE, PAGE_READWRITE) : nullptr;
    if (!tables || !window || !nodes) {
        xl::log("xmem: FAILED to set up the physical page space (%llu GiB): error %lu; physical pages are refused", gib,
                GetLastError());
        if (window) {
            pVirtualFree(window, 0, MEM_RELEASE);
        }
        if (tables) {
            pVirtualFree(tables, 0, MEM_RELEASE);
        }
        return false;
    }
    g_rev_nodes = static_cast<RevNode*>(nodes);
    g_phys.chunks = reinterpret_cast<Chunk*>(tables);
    g_phys.meta = reinterpret_cast<std::atomic<uint32_t>*>(tables + sizeof(Chunk) * max_chunks);
    g_phys.home_of = reinterpret_cast<std::atomic<uint32_t>*>(tables + sizeof(Chunk) * max_chunks + 4 * pages);
    g_phys.rev = reinterpret_cast<std::atomic<uint32_t>*>(tables + sizeof(Chunk) * max_chunks + 8 * pages);
    g_phys.watch = reinterpret_cast<std::atomic<uint32_t>*>(tables + sizeof(Chunk) * max_chunks + 12 * pages);
    g_phys.pending = reinterpret_cast<std::atomic<uint16_t>*>(tables + sizeof(Chunk) * max_chunks + 16 * pages);
    g_phys.live = reinterpret_cast<uint64_t*>(tables + sizeof(Chunk) * max_chunks + 18 * pages);   // (pages: 32 a chunk)
    g_phys.partial = g_phys.live + words;
    g_phys.window = window;
    g_phys.max_chunks = max_chunks;
    add(g_n.table_bytes, bytes);
    g_phys_books = bytes;
    return true;
}

// Without a lock of ours (the index is taken: its live bit is set): a section of 2 MiB and the layer's own view of
// it in the window. Null if the host has no commit left (the caller hands out fewer pages, as the call allows).
HANDLE chunk_create(uint32_t c) {
    Chunk& k = g_phys.chunks[c];
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0, DWORD(kChunk), nullptr);
    if (!section) {
        return nullptr;
    }
    char* at = g_phys.window + size_t(c) * kChunk;
    AcquireSRWLockExclusive(&g_phys.window_lock);
    if (!k.split) {
        pVirtualFree(at, kChunk, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);   // fails if it already is exactly this
        k.split = 1;
    }
    ReleaseSRWLockExclusive(&g_phys.window_lock);
    if (!pMapViewOfFile3(section, kProcess, at, 0, kChunk, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) {
        DWORD error = GetLastError();
        CloseHandle(section);
        SetLastError(error);
        return nullptr;
    }
    return section;
}

// --- views the host does not let go of at once (audit gpumem #4). The graphics module opens a host heap over a pool's
// view (OpenExistingHeapFromAddress) and over a home's view; while such a heap lives the host refuses to unmap the view
// (error 87), and the driver may destroy the heap a little after its last Release (measured: 1 of 120 pool releases
// failed, the view went 10.6 ms later; before, xmem closed the section and dropped the books anyway, and the view
// stayed for good). Now an unmap that fails with 87 is retried in 1 ms steps up to 250 ms; if the view is still there
// it becomes a ZOMBIE VIEW: kept with its section (its commit moves from its home's ledger row to home.zombie_views),
// and the governor retries 4 times a second; what has to happen after the unmap (close the section, give the group's
// chunks and the home id back) happens then. A zombie's address space stays the host's (nothing of the title is
// there: the range has left the directory), so nothing can be placed over it.
enum ViewKind : uint8_t { kViewSection = 1, kViewGroup = 2, kViewRangeHome = 3 };
struct ZombieView {
    void* view;
    ULONG flags;          // for UnmapViewOfFile2
    uint8_t kind;
    uint32_t home;        // groups and range homes
    HANDLE section;
    size_t bytes;
    ULONGLONG since;      // GetTickCount64 when it became a zombie
    uint32_t tries;
};
constexpr uint32_t kMaxZombieViews = 1024;
ZombieView g_zviews[kMaxZombieViews];
uint32_t g_zview_n;
SRWLOCK g_zview_lock = SRWLOCK_INIT;
std::atomic<uint64_t> g_zviews_made, g_zviews_gone, g_unmap_retried, g_unmap_retry_ms, g_unmap_failed_other;
std::atomic<uint32_t> g_fail_unmaps;   // XL_MEM_TEST_FAIL_UNMAP: while not 0, every view unmap fails with 87
bool unmap_once(void* view, ULONG flags) {
    if (g_fail_unmaps.load(std::memory_order_relaxed)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    return pUnmapViewOfFile2(kProcess, view, flags) != FALSE;
}
// The unmap of a view a host heap may have been opened over: true when it went (at once or within 250 ms).
bool unmap_view(void* view, ULONG flags) {
    if (unmap_once(view, flags)) {
        return true;
    }
    DWORD error = GetLastError();
    if (error != ERROR_INVALID_PARAMETER) {
        g_unmap_failed_other.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const ULONGLONG from = GetTickCount64();
    bool gone = false;
    while (!gone && GetTickCount64() - from < 250) {
        Sleep(1);
        gone = unmap_once(view, flags);
    }
    g_unmap_retried.fetch_add(1, std::memory_order_relaxed);
    g_unmap_retry_ms.fetch_add(GetTickCount64() - from, std::memory_order_relaxed);
    return gone;
}
void zombie_view_add(void* view, ULONG flags, uint8_t kind, uint32_t home, HANDLE section, size_t bytes) {
    AcquireSRWLockExclusive(&g_zview_lock);
    const bool room = g_zview_n < kMaxZombieViews;
    if (room) {
        g_zviews[g_zview_n++] = {view, flags, kind, home, section, bytes, GetTickCount64(), 0};
    }
    ReleaseSRWLockExclusive(&g_zview_lock);
    g_led[kLedZombieViews].make(int64_t(bytes));
    add(g_zviews_made);
    static std::atomic<uint64_t> said;
    if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
        xl::log("xmem: the host still holds the view %p (%.1f MiB, %s) 250 ms after its release (error %lu): kept as a "
                "zombie view, retried 4 times a second%s",
                view, double(bytes) / 1048576.0, kind == kViewSection ? "a pool's section" : kind == kViewGroup ? "a page group" : "a range home",
                GetLastError(), room ? "" : " (the zombie table is full: it stays for good)");
    }
}
void zombie_view_finish(const ZombieView& z);   // below (needs the page books)
// The governor (and the exit report): every zombie view is tried once.
void zombie_views_retry() {
    if (!g_zview_n) {
        return;
    }
    ZombieView done[64];
    uint32_t n = 0;
    AcquireSRWLockExclusive(&g_zview_lock);
    for (uint32_t i = 0; i < g_zview_n && n < 64;) {
        ZombieView& z = g_zviews[i];
        z.tries++;
        if (unmap_once(z.view, z.flags)) {
            done[n++] = z;
            g_zviews[i] = g_zviews[--g_zview_n];
        } else {
            i++;
        }
    }
    ReleaseSRWLockExclusive(&g_zview_lock);
    for (uint32_t i = 0; i < n; i++) {
        zombie_view_finish(done[i]);
        g_led[kLedZombieViews].drop(int64_t(done[i].bytes));
        add(g_zviews_gone);
        static std::atomic<uint64_t> said;
        if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
            xl::log("xmem: zombie view %p (%.1f MiB) unmapped after %.0f ms (%u retries): its memory went back", done[i].view,
                    double(done[i].bytes) / 1048576.0, double(GetTickCount64() - done[i].since), done[i].tries);
        }
    }
}

// A chunk whose pages are all free and unmapped leaves the books under g_phys.lock (chunk_detach); its window view
// and section go after the lock (chunk_finish), and only then is its index free again. The same for a whole group
// (home set, section set: all its chunks at once) and for a range home whose last page went (home set, section null).
struct Dropped {
    uint32_t chunk;
    HANDLE section;
    uint32_t home;   // kZombieHome: a group whose view became a zombie (chunk_finish skips the rest of it)
};
constexpr uint32_t kZombieHome = ~0u;
void emit_home(uint32_t what, uint32_t id);   // home events (below, with the range events)
void range_home_release(uint32_t id);
void chunk_detach(uint32_t c, Dropped* d) {
    Chunk& k = g_phys.chunks[c];
    *d = {c, k.section, 0};
    k.section = nullptr;
    k.free_mask = 0;
    bit_clear(g_phys.partial, c);   // the live bit stays until chunk_finish
    g_n.chunks_now.fetch_sub(1, std::memory_order_relaxed);
    add(g_n.chunks_gone);
    g_n.pages_held.fetch_sub(kChunkPages, std::memory_order_relaxed);
}
// Under g_phys.lock: the group's last page went; every chunk of it leaves the books (their pages were all held).
void group_detach(uint32_t id, Dropped* d) {
    Home& g = g_homes[id];
    *d = {g.first_chunk, g.section, id};
    for (uint32_t i = 0; i < g.chunks; i++) {
        Chunk& k = g_phys.chunks[g.first_chunk + i];
        k.section = nullptr;
        k.free_mask = 0;
        bit_clear(g_phys.partial, g.first_chunk + i);
    }
    g_n.chunks_now.fetch_sub(g.chunks, std::memory_order_relaxed);
    add(g_n.chunks_gone, g.chunks);
    g_n.pages_held.fetch_sub(uint64_t(g.chunks) * kChunkPages, std::memory_order_relaxed);
}
void home_give(uint32_t id) {
    AcquireSRWLockExclusive(&g_homes_lock);
    g_homes[id].kind.store(kHomeFree, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_homes_lock);
}
// Without g_phys.lock: gives the chunks' commit and RAM back.
void chunk_finish(Dropped* d, size_t n) {
    if (!n) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (d[i].home && !d[i].section) {
            range_home_release(d[i].home);
            continue;
        }
        if (d[i].home) {
            // A group: the graphics module lets go of its heap over the view first (it returns when nothing is in use).
            emit_home(XL_MEM_HOME_RELEASING, d[i].home);
            const Home& g = g_homes[d[i].home];
            g_led[kLedHomeGroups].drop(int64_t(g.size));
            add(g_groups_gone);
            if (!unmap_view(g.view, MEM_PRESERVE_PLACEHOLDER)) {   // the group's extent stays one placeholder
                // A zombie: its chunks stay live and its id taken until the governor's unmap (zombie_view_finish);
                // no lookup finds it meanwhile.
                AcquireSRWLockExclusive(&g_homes_lock);
                g_homes[d[i].home].kind.store(kHomeMaking, std::memory_order_release);
                ReleaseSRWLockExclusive(&g_homes_lock);
                zombie_view_add(g.view, MEM_PRESERVE_PLACEHOLDER, kViewGroup, d[i].home, d[i].section, g.size);
                d[i].home = kZombieHome;
                continue;
            }
            CloseHandle(d[i].section);
            continue;
        }
        pUnmapViewOfFile2(kProcess, g_phys.window + size_t(d[i].chunk) * kChunk, MEM_PRESERVE_PLACEHOLDER);
        CloseHandle(d[i].section);
    }
    AcquireSRWLockExclusive(&g_phys.lock);
    for (size_t i = 0; i < n; i++) {
        if (d[i].home == kZombieHome) {
            continue;
        }
        if (d[i].home && d[i].section) {
            const Home& g = g_homes[d[i].home];
            for (uint32_t c = 0; c < g.chunks; c++) {
                Chunk& k = g_phys.chunks[g.first_chunk + c];
                k.home = 0;
                k.split = 0;   // the extent is one placeholder: a chunk made there later cuts its own out of it
                bit_clear(g_phys.live, g.first_chunk + c);
            }
        } else if (!d[i].home) {
            bit_clear(g_phys.live, d[i].chunk);
        }
    }
    ReleaseSRWLockExclusive(&g_phys.lock);
    for (size_t i = 0; i < n; i++) {
        if (d[i].home && d[i].home != kZombieHome && d[i].section) {
            home_give(d[i].home);
        }
    }
}

// Releases that a reference reached while the caller holds a stripe (set_unit, xl_mem_alias): kept here and finished
// by the caller once its stripe is let go (audit pagemap #3: chunk_finish runs the home's RELEASING callback, whose
// graphics side drains the GPU, and the 250 ms unmap retry; under a stripe that held every fault of the 2 MiB window
// and every mapping call there for as long: 612 ms measured, against xl_mem.h and CONTRACT.md 1). Usually empty.
struct Drops {
    Dropped inline_d[8];
    Dropped* d = inline_d;
    size_t n = 0, cap = 8;
    Drops() = default;
    Drops(const Drops&) = delete;
    Drops& operator=(const Drops&) = delete;
    void add(Dropped* x, size_t k) {
        if (n + k > cap) {
            size_t want = cap * 2 > n + k ? cap * 2 : n + k;
            Dropped* bigger = static_cast<Dropped*>(malloc(want * sizeof(Dropped)));
            if (!bigger) {
                chunk_finish(x, k);   // (no memory for the list: finished at once, as before)
                return;
            }
            memcpy(bigger, d, n * sizeof(Dropped));
            if (d != inline_d) {
                free(d);
            }
            d = bigger;
            cap = want;
        }
        memcpy(d + n, x, k * sizeof(Dropped));
        n += k;
    }
    void finish() {   // with no stripe held
        if (n) {
            chunk_finish(d, n);
            n = 0;
        }
    }
    ~Drops() {
        finish();
        if (d != inline_d) {
            free(d);
        }
    }
};

uint32_t home_take() {
    AcquireSRWLockExclusive(&g_homes_lock);
    uint32_t id = 0;
    for (uint32_t i = 1; i < kMaxHomes && !id; i++) {
        if (g_homes[i].kind.load(std::memory_order_relaxed) == kHomeFree) {
            g_homes[i].kind.store(kHomeMaking, std::memory_order_relaxed);
            id = i;
        }
    }
    ReleaseSRWLockExclusive(&g_homes_lock);
    return id;
}

// A group for up to `want` pages (at least kGroupMin; at most `cap` <= kGroupChunks chunks): n consecutive dead chunk
// indices, searched from the top of the page space down (single pages are taken lowest first, so the two rarely meet),
// ONE section of n * 2 MiB and ONE view of it in the window at those chunks. Returns how many pages it gave (0: none,
// the caller halves `cap` or takes chunks), the first page's number and in *tried the chunks it tried; the pages are
// consecutive.
size_t phys_allocate_group(size_t want, uint32_t cap, ULONG_PTR* first_number, uint32_t* tried) {
    uint32_t n = uint32_t((want + kChunkPages - 1) / kChunkPages);
    if (n > cap) {
        n = cap;
    }
    *tried = n;
    if (want > size_t(n) * kChunkPages) {
        want = size_t(n) * kChunkPages;
    }
    uint32_t id = home_take();
    if (!id) {
        // Every home id is taken: a smaller group would not help (no split: *tried 0); the pages come from single chunks.
        *tried = 0;
        if (g_group_no_home.fetch_add(1, std::memory_order_relaxed) < 4)
            xl::log("xmem: no free home id for a page group of %u chunks: the pages come from single chunks", n);
        return 0;
    }
    uint32_t first = ~0u;
    AcquireSRWLockExclusive(&g_phys.lock);
    for (uint32_t top = g_phys.max_chunks; top >= n;) {
        uint32_t run = 0;
        while (run < n && !bit_get(g_phys.live, top - 1 - run)) {
            run++;
        }
        if (run == n) {
            first = top - n;
            break;
        }
        top -= run + 1;   // chunk top - 1 - run is taken: go on below it
    }
    for (uint32_t i = 0; first != ~0u && i < n; i++) {
        bit_set(g_phys.live, first + i);
    }
    ReleaseSRWLockExclusive(&g_phys.lock);
    const size_t bytes = size_t(n) * kChunk;
    const bool whole = pin_groups();
    const size_t committed = whole ? bytes : want * kPage;
    const bool fail = first != ~0u && g_fail_groups.load(std::memory_order_relaxed) && injected(g_fail_groups);
    HANDLE section = first == ~0u || fail ? nullptr
                                  : CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                                       PAGE_READWRITE | (whole ? SEC_COMMIT : SEC_RESERVE), DWORD(uint64_t(bytes) >> 32),
                                                       DWORD(bytes), nullptr);
    char* at = first == ~0u ? nullptr : g_phys.window + size_t(first) * kChunk;
    PVOID view = nullptr;
    DWORD error = first == ~0u ? ERROR_NOT_ENOUGH_MEMORY : fail ? ERROR_COMMITMENT_LIMIT : GetLastError();
    if (section) {
        AcquireSRWLockExclusive(&g_phys.window_lock);
        // The extent must be exactly one placeholder. Its two ends are cut out of whatever placeholder holds them (the
        // window's big one, an earlier group's extent: each is an allocation of its own, so VirtualQuery names its
        // start), then the whole placeholders in between become one. Nothing here is mapped (the chunks are dead).
        char* edges[2] = {at, at + bytes};
        for (char* edge : edges) {
            MEMORY_BASIC_INFORMATION mi;
            if (edge < g_phys.window + size_t(g_phys.max_chunks) * kChunk && VirtualQuery(edge, &mi, sizeof mi) && mi.State == MEM_RESERVE &&
                static_cast<char*>(mi.AllocationBase) < edge) {
                pVirtualFree(edge, size_t(static_cast<char*>(mi.BaseAddress) + mi.RegionSize - edge), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
            }
        }
        MEMORY_BASIC_INFORMATION mi;
        if (VirtualQuery(at, &mi, sizeof mi) && mi.RegionSize < bytes) {
            pVirtualFree(at, bytes, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
        }
        for (uint32_t i = 0; i < n; i++) {
            g_phys.chunks[first + i].split = 0;
        }
        view = pMapViewOfFile3(section, kProcess, at, 0, bytes, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
        error = view ? 0 : GetLastError();
        if (view && !whole && !VirtualAlloc(view, committed, MEM_COMMIT, PAGE_READWRITE)) {
            error = GetLastError();
            pUnmapViewOfFile2(kProcess, view, MEM_PRESERVE_PLACEHOLDER);
            view = nullptr;
        }
        ReleaseSRWLockExclusive(&g_phys.window_lock);
    }
    if (!view) {
        if (section) {
            CloseHandle(section);
        }
        if (first != ~0u) {
            AcquireSRWLockExclusive(&g_phys.lock);
            for (uint32_t i = 0; i < n; i++) {
                bit_clear(g_phys.live, first + i);
            }
            ReleaseSRWLockExclusive(&g_phys.lock);
        }
        home_give(id);
        if (g_group_failures.fetch_add(1, std::memory_order_relaxed) < 8) {
            xl::log("xmem: no page group of %u chunks (%s, error %lu): %s", n,
                    first == ~0u ? "no run of free chunk indices" : "section or view refused", error,
                    n > kGroupSplitMin ? "tried again at half the size" : "the pages come from single chunks");
        }
        return 0;
    }
    Home& g = g_homes[id];
    g.section = section;
    g.view = at;
    g.size = bytes;
    g.first_chunk = first;
    g.chunks = n;
    g.live_chunks = n;
    g.committed_pages = uint32_t(committed / kPage);
    g.title_base = nullptr;
    g.occupant = nullptr;
    g.refs.store(0, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_phys.lock);
    size_t got = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = first + i;
        Chunk& k = g_phys.chunks[c];
        k.section = section;
        k.home = uint16_t(id);
        uint32_t take = uint32_t(want - got < kChunkPages ? want - got : kChunkPages);
        for (uint32_t p = 0; p < take; p++) {
            g_phys.meta[c * kChunkPages + p].store(kAllocated | kVirgin, std::memory_order_release);
        }
        got += take;
        k.free_mask = take == kChunkPages ? 0 : ~0u << take;
        add(g_n.pages_held, kChunkPages - take);
        if (k.free_mask) {
            bit_set(g_phys.partial, c);
        }
    }
    g.kind.store(kHomeGroup, std::memory_order_release);
    g_n.chunks_now.fetch_add(n, std::memory_order_relaxed);
    add(g_n.chunks_made, n);
    uint64_t now = g_n.pages_now.fetch_add(got, std::memory_order_relaxed) + got;
    add(g_n.pages_made, got);
    if (now > g_n.pages_peak.load(std::memory_order_relaxed)) {
        g_n.pages_peak.store(now, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_phys.lock);
    add(g_groups_made);
    g_led[kLedHomeGroups].make(int64_t(bytes));
    *first_number = (ULONG_PTR(first) * kChunkPages + kNumberBias) << 4;
    emit_home(XL_MEM_HOME_CREATED, id);
    return got;
}

void used_changed();

// Takes up to `want` pages (at most 1024), the lowest free ones first (so that chunks at the top run empty and can
// be closed); with `clusters`, whole chunks only. Returns how many it got. `out` is the layer's own buffer, never
// the title's. New chunks are made between two short turns of g_phys.lock: their indices are taken in the first,
// their sections and window views made without the lock, their pages handed out in the second.
size_t phys_allocate_locked(size_t want, bool clusters, ULONG_PTR* out) {
    size_t got = 0;
    uint32_t making[32];
    size_t m = 0;
    AcquireSRWLockExclusive(&g_phys.lock);
    size_t words = (g_phys.max_chunks + 63) / 64;
    if (!clusters) {
        for (size_t w = 0; w < words && got < want; w++) {
            uint64_t bits = g_phys.partial[w];
            while (bits && got < want) {
                unsigned long b;
                _BitScanForward64(&b, bits);
                bits &= bits - 1;
                uint32_t c = uint32_t(w * 64 + b);
                Chunk& k = g_phys.chunks[c];
                while (k.free_mask && got < want) {
                    unsigned long p;
                    _BitScanForward(&p, k.free_mask);
                    uint32_t page = c * kChunkPages + p;
                    if (k.home) {
                        Home& home = g_homes[k.home];
                        const uint32_t slot = page - home.first_chunk * kChunkPages;
                        if (slot >= home.committed_pages) {
                            if (!VirtualAlloc(home.view + size_t(slot) * kPage, kPage, MEM_COMMIT, PAGE_READWRITE)) {
                                if (g_group_failures.fetch_add(1, std::memory_order_relaxed) < 8) {
                                    xl::log("xmem: could not commit page %u of group %u: error %lu", slot, k.home, GetLastError());
                                }
                                break;
                            }
                            home.committed_pages = slot + 1;
                        }
                        if (k.free_mask == ~0u) {
                            home.live_chunks++;  // an empty chunk of a group that lives on is used again
                        }
                    }
                    k.free_mask &= k.free_mask - 1;
                    g_phys.meta[page].store(kAllocated | kVirgin, std::memory_order_release);
                    out[got++] = (page + kNumberBias) << 4;
                    g_n.pages_held.fetch_sub(1, std::memory_order_relaxed);
                }
                if (!k.free_mask) {
                    bit_clear(g_phys.partial, c);
                }
            }
        }
    }
    size_t need = clusters ? (want - got) / kChunkPages : (want - got + kChunkPages - 1) / kChunkPages;
    for (size_t w = 0; w < words && m < need && m < 32; w++) {
        uint64_t dead = ~g_phys.live[w];
        while (dead && m < need && m < 32) {
            unsigned long b;
            _BitScanForward64(&b, dead);
            dead &= dead - 1;
            uint32_t c = uint32_t(w * 64 + b);
            if (c >= g_phys.max_chunks) {
                w = words;
                break;
            }
            bit_set(g_phys.live, c);
            making[m++] = c;
        }
    }
    ReleaseSRWLockExclusive(&g_phys.lock);
    HANDLE made[32];
    bool out_of_commit = false;
    for (size_t i = 0; i < m; i++) {
        made[i] = out_of_commit ? nullptr : chunk_create(making[i]);
        out_of_commit = !made[i];
    }
    AcquireSRWLockExclusive(&g_phys.lock);
    for (size_t i = 0; i < m; i++) {
        uint32_t c = making[i];
        if (!made[i]) {
            bit_clear(g_phys.live, c);
            continue;
        }
        Chunk& k = g_phys.chunks[c];
        k.section = made[i];
        add(g_n.chunks_now);
        add(g_n.chunks_made);
        uint32_t take = uint32_t(want - got < kChunkPages ? want - got : kChunkPages);
        for (uint32_t p = 0; p < take; p++) {
            uint32_t page = c * kChunkPages + p;
            g_phys.meta[page].store(kAllocated | kVirgin, std::memory_order_release);
            out[got++] = (page + kNumberBias) << 4;
        }
        k.free_mask = take == kChunkPages ? 0 : ~0u << take;
        add(g_n.pages_held, kChunkPages - take);
        if (k.free_mask) {
            bit_set(g_phys.partial, c);
        }
    }
    uint64_t now = g_n.pages_now.fetch_add(got, std::memory_order_relaxed) + got;
    add(g_n.pages_made, got);
    if (now > g_n.pages_peak.load(std::memory_order_relaxed)) {
        g_n.pages_peak.store(now, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_phys.lock);
    used_changed();
    return got;
}

// The same for the title's array: filled in batches from a buffer of ours after the lock is let go. The array
// may lie in mapped memory whose view a mapping call is exchanging; a fault on it under g_phys.lock would wait
// for that call's stripe while the call waits for g_phys.lock (phys_unref of a page freed while mapped).
// A batch of at least kGroupMin pages gets one group when it fits. Larger batches can take several groups (1 GiB
// each), with pages handed out in section order within each group; the remainder of such a batch, however small, is a
// group of its own (a small home). A refused group is tried again at half the size down to kGroupSplitMin chunks
// (256 MiB, the size before physgroup; counted: group_splits); then 1024 pages come from single chunks (home 0: not
// seen by the GPU in place) and the next group is tried. Each group made after a refusal doubles the cap again, up to
// kGroupChunks (physgroup audit NIT: the cap never came back within a call): at most one refusal per group made.
size_t phys_allocate(size_t want, bool clusters, ULONG_PTR* out) {
    ULONG_PTR batch[1024];   // a multiple of a chunk's pages, so that clusters stay whole
    size_t got = 0;
    uint32_t cap = kGroupChunks;
    while (got < want) {
        if (g_set.groups && want >= kGroupMin) {
            ULONG_PTR first;
            uint32_t tried = 0;
            size_t n = phys_allocate_group(clusters ? (want - got) / kChunkPages * kChunkPages : want - got, cap, &first, &tried);
            if (!n && tried > kGroupSplitMin) {
                cap = tried / 2 > kGroupSplitMin ? tried / 2 : kGroupSplitMin;
                add(g_group_splits);
                continue;
            }
            for (size_t i = 0; i < n;) {
                size_t k = n - i < 1024 ? n - i : 1024;
                for (size_t j = 0; j < k; j++) {
                    batch[j] = first + ULONG_PTR(i + j) * 16;
                }
                memcpy(out + got + i, batch, k * sizeof(ULONG_PTR));
                i += k;
            }
            got += n;
            if (n) {
                cap = cap < kGroupChunks / 2 ? cap * 2 : kGroupChunks;
                continue;
            }
        }
        size_t ask = want - got < 1024 ? want - got : 1024;
        size_t n = phys_allocate_locked(ask, clusters, batch);
        memcpy(out + got, batch, n * sizeof(ULONG_PTR));
        got += n;
        if (n < ask) {
            break;
        }
    }
    return got;
}

// With g_phys.lock held: the page (free of mappings, no longer the title's) goes back; its chunk too if empty, its
// group if that was the group's last page, its range home if it was the home's last reference. What goes is detached
// into d[0..1] (the caller finishes it after the lock); returns how many entries.
size_t phys_release_locked(uint32_t page, Dropped* d) {
    size_t n = 0;
    if (uint32_t h = g_phys.home_of[page].load(std::memory_order_relaxed)) {
        // Stored in a range home: the slot is free again (before the page can be handed out again: under this lock).
        Home& m = g_homes[h >> 20];
        m.occupant[h & 0xFFFFF].store(0, std::memory_order_release);
        g_phys.home_of[page].store(0, std::memory_order_release);
        g_homed_now.fetch_sub(1, std::memory_order_relaxed);
        g_led[kLedShadowed].drop(int64_t(kPage));
        if (m.refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            d[n++] = {0, nullptr, h >> 20};
        }
    }
    // X4 (audit X4 #3): really free, no view left: not armed any more (the same step the handler may take at any time;
    // the count and the kernel-write count stay, so no reset can race a late end), so that the next owner's views are
    // born writable and pay no fault. g_phys.watch exists whenever pages do.
    if (g_phys.watch[page].fetch_and(~(kArmed | kLayerWritten), std::memory_order_acq_rel) & kArmed) {
        add(g_w_freed_disarmed);
    }
    uint32_t c = page / kChunkPages;
    Chunk& k = g_phys.chunks[c];
    k.free_mask |= 1u << (page % kChunkPages);
    g_n.pages_now.fetch_sub(1, std::memory_order_relaxed);
    add(g_n.pages_held);
    if (k.free_mask == ~0u) {
        if (!k.home) {
            chunk_detach(c, &d[n++]);
            return n;
        }
        // A chunk of a group: it stays (its pages are held) until the group's last chunk is empty.
        if (--g_homes[k.home].live_chunks == 0) {
            group_detach(k.home, &d[n++]);
            return n;
        }
    }
    bit_set(g_phys.partial, c);
    return n;
}

// FREED entries of the journal: one per run of consecutive page indices.
struct FreedRuns {
    uint32_t first = ~0u, count = 0;
    void add(uint32_t page) {
        if (count && page == first + count) {
            count++;
            return;
        }
        flush();
        first = page;
        count = 1;
    }
    void flush() {
        if (count) {
            note(XL_MEM_FREED, nullptr, first, count);
        }
        count = 0;
    }
};

// A mapping is about to show the page: false if the title does not hold it. Every use ends the page's "fresh" state
// (kVirgin). `adopt` (a mapping into a range with a range home): *adopting is true if this is the page's first use at
// all; the page is then kMoving until the caller has given it its home (adopt), and every other user waits for that
// here (a few stores; the adopter holds a stripe, never waits for anything).
inline uint32_t meta_settled(uint32_t page) {
    uint32_t m = g_phys.meta[page].load(std::memory_order_acquire);
    while (m & kMoving) {
        _mm_pause();
        m = g_phys.meta[page].load(std::memory_order_acquire);
    }
    return m;
}
inline bool phys_ref(uint32_t page, bool adopt = false, bool* adopting = nullptr) {
    if (page >= g_phys.max_chunks * kChunkPages) {
        return false;
    }
    uint32_t m = meta_settled(page);
    for (;;) {
        if (!(m & kAllocated) || (m & kRefs) == kRefs) {
            return false;   // not the title's; or 16 M references: refuse rather than overflow into the flags
        }
        const bool first = adopt && (m & kVirgin) && !(m & kRefs);
        uint32_t next = ((m + 1) & ~kVirgin) | (first ? kMoving : 0);
        if (g_phys.meta[page].compare_exchange_weak(m, next, std::memory_order_acq_rel)) {
            if (adopting) {
                *adopting = first;
            }
            return true;
        }
        if (m & kMoving) {
            m = meta_settled(page);
        }
    }
}
// The layer takes a pointer to the page's bytes without a reference (xl_mem_page_here): the page is not fresh any more.
inline void phys_touch(uint32_t page) {
    uint32_t m = meta_settled(page);
    while ((m & kVirgin) && !g_phys.meta[page].compare_exchange_weak(m, m & ~kVirgin, std::memory_order_acq_rel)) {
        if (m & kMoving) {
            m = meta_settled(page);
        }
    }
}

// A layer module holds the page (xl_mem_hold): like a mapping it keeps the page and its chunk, also after the title
// freed it (then it is a zombie, as under a mapping). Unlike phys_ref it accepts a zombie that something else
// still shows or holds (refs > 0): such a page is still there; one with no refs left is on its way out.
inline bool phys_hold(uint32_t page) {
    if (page >= g_phys.max_chunks * kChunkPages) {
        return false;
    }
    uint32_t m = meta_settled(page);
    for (;;) {
        if (!(m & kAllocated) && !((m & kZombie) && (m & kRefs))) {
            return false;
        }
        if ((m & kRefs) == kRefs) {
            return false;   // 16 M references: refuse rather than overflow into the flags
        }
        if (g_phys.meta[page].compare_exchange_weak(m, (m + 1) & ~kVirgin, std::memory_order_acq_rel)) {
            return true;
        }
        if (m & kMoving) {
            m = meta_settled(page);
        }
    }
}

// A mapping (or a hold) of the page is gone. The last one of a page the title freed meanwhile releases it.
// False if the page had no reference to give back (a caller's mistake: an unhold without its hold); then nothing
// changes. A compare-and-swap, not a subtraction: a reference count of 0 never wraps into the flags.
bool phys_unref(uint32_t page, Drops* after_stripe = nullptr) {
    if (page >= g_phys.max_chunks * kChunkPages) {
        return false;   // never a page (callers pass only what phys_ref took; this keeps a mistake out of other tables)
    }
    uint32_t m = g_phys.meta[page].load(std::memory_order_relaxed);
    do {
        if (!(m & kRefs)) {
            return false;
        }
    } while (!g_phys.meta[page].compare_exchange_weak(m, m - 1, std::memory_order_acq_rel));
    if (m - 1 == kZombie) {
        uint32_t expect = kZombie;
        if (g_phys.meta[page].compare_exchange_strong(expect, 0, std::memory_order_acq_rel)) {
            Dropped d[2];
            AcquireSRWLockExclusive(&g_phys.lock);
            size_t dropped = phys_release_locked(page, d);
            ReleaseSRWLockExclusive(&g_phys.lock);
            if (after_stripe) {
                after_stripe->add(d, dropped);   // the caller holds a stripe: it finishes them after letting it go
            } else {
                chunk_finish(d, dropped);
            }
            g_n.pages_zombie.fetch_sub(1, std::memory_order_relaxed);
            add(g_n.zombies_gone);
            note(XL_MEM_FREED, nullptr, page, 1);
        }
    }
    return true;
}

inline bool number_to_page(ULONG_PTR number, uint32_t* page) {
    uint64_t index = (uint64_t(number) >> 4) - kNumberBias;
    if ((number & 15) || index >= uint64_t(g_phys.max_chunks) * kChunkPages) {
        return false;
    }
    *page = uint32_t(index);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Ranges: one for each reservation or allocation XMemVirtualAlloc made. Found by address without a lock: the
// directory is a sorted array under a version counter (a reader that saw a writer retries).
//
// Cost: a Range is about 128 bytes, the directory entry 24, both committed in steps of 64 KiB as the directory
// fills (address space for a million ranges is reserved: 152 MiB, no commit) and never given back (the high-water
// mark: the title makes a few dozen, plus one per XMemAllocDefault block above 128 KiB). A range that takes
// mappings or aliases has a table of 4 bytes per 64 KiB of its size (24 GiB: 1.5 MiB committed, resident as far
// as slots were ever written: 4 KiB per 64 MiB); tables of released ranges are kept for reuse (see new_table).
// kSection: one section and one view of it for the whole range (SHARED_* pools, design X1): the host keeps all of it
// committed; the title's commits and decommits inside are book-keeping in `commit_map`.
enum Origin : uint8_t { kHost, kPlaceholders, kProvided, kSection };
// What a range is. Written once, before the range enters the directory, and never while it is there.
struct Shape {
    char* base;
    size_t size;
    uint64_t flags;
    uint32_t type, protect, kind, host_protect;
    uint8_t unit_shift;   // mapping unit of a mappable range: 16 (64 KiB) or 21 (2 MiB)
    uint8_t page_shift;   // what the title asked for: 12, 16 or 21
    Origin origin;
    bool mappable, lazy, from_default_allocator;
    bool title_placeholder;   // the title reserved it with MEM_RESERVE_PLACEHOLDER (pieces of it replace it)
    bool from_placeholder;    // a piece of such a placeholder: MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER gives it back
    uint8_t cls;              // xl_mem_class (design D1)
    uint8_t map_shift;        // kSection, kProvided: unit of commit_map (16 or 21)
    uint8_t provider;         // kProvided: 1 = xl_mem_backing, 2 = xl_mem_backing2 (its release gets it back)
    uint8_t provided;         // kProvided: XL_MEM_PROVIDED_* bits the provider said
    HANDLE section;           // kSection: the section behind the whole range
    std::atomic<uint64_t>* commit_map;   // kSection, kProvided: bit per unit, set = committed by the title
    size_t map_bytes;         // committed for commit_map
    uint16_t home;            // PAGED_SHARED: the range home its fresh pages are stored in (14.5), 0: none
};
struct Range {
    Shape shape;
    std::atomic<uint32_t> gen;        // goes up when the range leaves the directory: a copy with another is stale
    std::atomic<std::atomic<uint32_t>*> slots;
    size_t table_bytes;               // committed for `slots` (it may come from a bigger released range)
    std::atomic<uint64_t> changes;
    std::atomic<int64_t> committed;   // private bytes the title committed here
    // Mappable ranges: the first mapping at an address cuts its placeholder out under this. Other ranges: commits
    // and decommits measure "committed before / after" under it, so that two threads committing pieces of one page
    // count it once (audit 2 #4), and release_range passes it before it reads `committed`.
    SRWLOCK split_lock;
    std::atomic<bool> pinned;         // xl_mem_set_pinned (kSection ranges only)
    // kSection: the title's protection changes, as book-keeping (see prot_set), under split_lock: sorted runs of
    // 4 KiB pages from the base that have another protection than the range's own. Null until the first one.
    struct ProtRun {
        uint32_t lo, hi, protect;
    };
    ProtRun* prot_runs;
    uint32_t prot_count, prot_cap;
    uint32_t id;                      // index + 1 in g_ranges: set when the struct is made, the same in every life
    Range* next_free;
};
struct DirEntry {
    uintptr_t base, end;
    Range* range;
};
Range* g_ranges;     // kMaxRanges reserved, g_ranges_bytes committed
DirEntry* g_dir;     // kMaxRanges reserved, g_dir_bytes committed
size_t g_ranges_bytes, g_dir_bytes;
std::atomic<uint32_t> g_dir_version, g_dir_count;
SRWLOCK g_dir_lock = SRWLOCK_INIT;
Range* g_range_free;
uint32_t g_range_next;
// A pointer read out of the directory without its lock may come from entries a writer is moving. Reading through it
// is safe if it points into the structs ever made (committed, never given back): what is read there is thrown away
// by the version check that follows, before anything it names (a table) is followed. Cheaper than a second version
// check before the first read (xl_mem_query: 4.1 instead of 5.2 ns).
inline bool range_pointer_ok(const Range* r) {
    return uintptr_t(r) - uintptr_t(g_ranges) < uintptr_t(*static_cast<volatile uint32_t*>(&g_range_next)) * sizeof(Range);
}


bool dir_init() {
    g_ranges = static_cast<Range*>(VirtualAlloc(nullptr, sizeof(Range) * size_t(kMaxRanges), MEM_RESERVE, PAGE_READWRITE));
    g_dir = static_cast<DirEntry*>(VirtualAlloc(nullptr, sizeof(DirEntry) * size_t(kMaxRanges), MEM_RESERVE, PAGE_READWRITE));
    return g_ranges && g_dir;
}
// Under g_dir_lock: makes sure `need` bytes from `base` on are committed.
bool dir_commit(void* base, size_t* committed, size_t need) {
    if (need <= *committed) {
        return true;
    }
    size_t to = (need + 65535) & ~size_t(65535);
    if (!VirtualAlloc(static_cast<char*>(base) + *committed, to - *committed, MEM_COMMIT, PAGE_READWRITE)) {
        return false;
    }
    add(g_n.table_bytes, to - *committed);
    *committed = to;
    return true;
}

// A copy of a range as it was when found, taken without a lock. A Range struct is reused once its range is
// released, and readers run while that happens, so nobody reads a Range's fields after find: they read this copy,
// which find takes under the directory's version (a reader that saw a writer retries). `gen` says whether the copy
// is still the live range: the mapping calls compare it under their stripe (release_range bumps it, then passes
// every stripe once, before it tears the range down), lock-free readers compare it after they read the table.
struct Found : Shape {
    Range* r;
    uint32_t gen;
    std::atomic<uint32_t>* slots;   // the range's table at the time (null: none yet)
    uint32_t entry;                 // the table entry of the address asked about (0 without a table)
    // After reading table entries without a lock: true if the range was not released meanwhile (on x64 loads are
    // not reordered with older loads, so an entry read before this check is from the live table).
    bool still() const {
        std::atomic_thread_fence(std::memory_order_acquire);
        return r->gen.load(std::memory_order_relaxed) == gen;
    }
};

// With `entry`, also the table entry of the address (f->entry; 0 without a table), read and checked like the rest.
// The directory's version when it is even (no writer in the middle). A writer that was preempted, or runs at a lower
// priority on this processor, finishes only if it gets to run: after a few pauses the reader waits on the directory
// lock, which every writer holds exclusively for as long as the version is odd. Blocking there hands the processor to
// the writer and wakes the reader when it is done (audit 2 #8, test version_spin: a reader at high priority waited
// 2.6 s for the host's starvation boost when it only spun, 40 ms when it yielded with SwitchToThread and Sleep(1),
// well under 1 ms with the lock). The lock is let go at once: the caller's reads are checked by the version as ever.
__declspec(noinline) uint32_t dir_version_wait() {
    for (unsigned spins = 0;; spins++) {
        uint32_t v = g_dir_version.load(std::memory_order_acquire);
        if (!(v & 1)) {
            return v;
        }
        if (spins < 64) {
            _mm_pause();
        } else {
            AcquireSRWLockShared(&g_dir_lock);
            v = g_dir_version.load(std::memory_order_acquire);
            ReleaseSRWLockShared(&g_dir_lock);
            if (!(v & 1)) {
                return v;
            }
        }
    }
}
inline uint32_t dir_version_even() {   // the common case inline, the wait out of line
    uint32_t v = g_dir_version.load(std::memory_order_acquire);
    return (v & 1) ? dir_version_wait() : v;
}
inline bool dir_same(uint32_t v) {
    std::atomic_thread_fence(std::memory_order_acquire);
    return g_dir_version.load(std::memory_order_relaxed) == v;
}

template <bool entry = false>
bool find(uintptr_t a, Found* f) {
    for (;;) {
        uint32_t v = dir_version_even();
        uint32_t lo = 0, hi = g_dir_count.load(std::memory_order_relaxed);
        Range* r = nullptr;
        uintptr_t base = 0;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            uintptr_t end = g_dir[mid].end;
            base = g_dir[mid].base;
            if (a < base) {
                hi = mid;
            } else if (a >= end) {
                lo = mid + 1;
            } else {
                r = g_dir[mid].range;
                break;
            }
        }
        if (r) {
            // The pointer came out of entries a writer may have been moving: it is only followed if it points into
            // the structs (see range_pointer_ok); what it gives is used once the version below says it was stable.
            if (!range_pointer_ok(r)) {
                continue;
            }
            *static_cast<Shape*>(f) = r->shape;
            f->r = r;
            f->gen = r->gen.load(std::memory_order_relaxed);
            f->slots = r->slots.load(std::memory_order_acquire);
        }
        if (!dir_same(v)) {
            continue;
        }
        if (!r) {
            return false;
        }
        // Consistent now: the range was in the directory at version v and nothing left it since.
        if (!entry) {
            f->entry = 0;
            return true;
        }
        size_t slot = size_t(a - base) >> 16;
        f->entry = f->slots && slot < (f->size >> 16) ? f->slots[slot].load(std::memory_order_acquire) : 0;
        if (f->slots && !f->still()) {
            continue;   // released (and its table maybe reused) under us: look again
        }
        return true;
    }
}
template <bool entry = false>
inline bool find(const void* a, Found* f) { return find<entry>(uintptr_t(a), f); }

// Records a range whose shape (and table, if it has one) is complete: readers see all of it or nothing.
Range* range_add(const Shape& shape, std::atomic<uint32_t>* slots, size_t table_bytes) {
    AcquireSRWLockExclusive(&g_dir_lock);
    uint32_t n = g_dir_count.load(std::memory_order_relaxed);
    Range* r = g_range_free;
    bool fresh = false;
    if (n < kMaxRanges && dir_commit(g_dir, &g_dir_bytes, sizeof(DirEntry) * (n + 1))) {
        if (r) {
            g_range_free = r->next_free;
        } else if (g_range_next < kMaxRanges && dir_commit(g_ranges, &g_ranges_bytes, sizeof(Range) * (g_range_next + 1))) {
            r = new (&g_ranges[g_range_next]) Range();
            r->id = ++g_range_next;
            fresh = true;
        }
    } else {
        r = nullptr;
    }
    if (!r) {
        ReleaseSRWLockExclusive(&g_dir_lock);
        xl::log("xmem: FAILED to record a range (%u ranges; the directory holds %u): the allocation is refused", n, kMaxRanges);
        return nullptr;
    }
    (void)fresh;
    r->shape = shape;
    r->slots.store(slots, std::memory_order_relaxed);
    r->table_bytes = table_bytes;
    r->changes.store(0, std::memory_order_relaxed);
    r->committed.store(0, std::memory_order_relaxed);
    r->pinned.store(false, std::memory_order_relaxed);
    r->prot_runs = nullptr;   // (released with the range's previous life)
    r->prot_count = r->prot_cap = 0;
    // split_lock is NOT initialised again: a thread that found the range's previous life may still hold it (it
    // finds out by the generation after taking it); a free SRW lock is all zero, as the struct was made.
    uint32_t at = 0;
    while (at < n && g_dir[at].base < uintptr_t(shape.base)) {
        at++;
    }
    g_dir_version.fetch_add(1, std::memory_order_acq_rel);
    memmove(&g_dir[at + 1], &g_dir[at], sizeof(DirEntry) * (n - at));
    g_dir[at] = {uintptr_t(shape.base), uintptr_t(shape.base) + shape.size, r};
    g_dir_count.store(n + 1, std::memory_order_relaxed);
    g_dir_version.fetch_add(1, std::memory_order_acq_rel);
    ReleaseSRWLockExclusive(&g_dir_lock);
    add(g_n.ranges_now);
    g_led[kLedRange + shape.cls].make(int64_t(shape.size));
    return r;
}

// The range leaves the directory and its copies become stale (gen). False if `f` is not the live range any more
// (released by another thread). The struct is not reused until range_recycle: the releaser still works on it.
bool range_remove(const Found& f) {
    bool removed = false;
    AcquireSRWLockExclusive(&g_dir_lock);
    uint32_t n = g_dir_count.load(std::memory_order_relaxed);
    for (uint32_t at = 0; at < n; at++) {
        if (g_dir[at].range == f.r) {
            if (f.r->gen.load(std::memory_order_relaxed) == f.gen) {
                g_dir_version.fetch_add(1, std::memory_order_acq_rel);
                memmove(&g_dir[at], &g_dir[at + 1], sizeof(DirEntry) * (n - at - 1));
                g_dir_count.store(n - 1, std::memory_order_relaxed);
                f.r->gen.fetch_add(1, std::memory_order_acq_rel);
                g_dir_version.fetch_add(1, std::memory_order_acq_rel);
                g_n.ranges_now.fetch_sub(1, std::memory_order_relaxed);
                g_led[kLedRange + f.cls].drop(int64_t(f.size));
                removed = true;
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_dir_lock);
    return removed;
}

// The struct of a removed range may be used for another one (its table went back with drop_table).
void range_recycle(Range* r) {
    AcquireSRWLockExclusive(&g_dir_lock);
    r->next_free = g_range_free;
    g_range_free = r;
    ReleaseSRWLockExclusive(&g_dir_lock);
}

// Whether an address of the range with nothing mapped or aliased at it is private host memory (a pool), as
// opposed to bare address space (a mappable reservation, or one the title reserved without access for the GPU).
inline bool has_private(const Shape& r) {
    return !r.mappable && r.origin != kPlaceholders && r.host_protect != PAGE_NOACCESS;
}

inline uint32_t range_id_of(const Range* r) {
    return r->id;
}

// The title's committed bytes of a range changed by `delta` (commit, decommit, release): its count, the module's,
// the class's and (private memory) the home's row of the ledger. A row's objects are the ranges that hold any.
void committed_changed(Range* r, const Shape& s, int64_t delta) {
    if (!delta) {
        return;
    }
    int64_t before = r->committed.fetch_add(delta, std::memory_order_relaxed);
    int64_t after = before + delta;
    g_n.private_bytes.fetch_add(delta, std::memory_order_relaxed);
    if (s.kind & XL_MEM_GPU_OPTIMAL) {
        g_n.optimal_bytes.fetch_add(delta, std::memory_order_relaxed);
    }
    auto count = [&](xl::LedgerKind& k) {
        if (before <= 0 && after > 0) {
            k.make(0);
        } else if (before > 0 && after <= 0) {
            k.drop(0);
        }
        k.grow(delta);
    };
    count(g_led[kLedCommit + s.cls]);
    if (s.origin == kHost) {
        count(g_led[kLedHomePrivate]);   // a section's or a provider's home bytes are counted whole, at creation
    }
}

// Under the range's split_lock (and with its generation checked): units [lo, hi) of a section range's commit map
// become committed (on) or not. Returns the bytes that changed state.
int64_t map_mark(const Shape& s, size_t lo, size_t hi, bool on) {
    const size_t unit = size_t(1) << s.map_shift;
    int64_t changed = 0;
    for (size_t u = lo >> s.map_shift; u < (hi + unit - 1) >> s.map_shift; u++) {
        std::atomic<uint64_t>& w = s.commit_map[u >> 6];
        uint64_t bit = 1ull << (u & 63), old = w.load(std::memory_order_relaxed);
        if (((old & bit) != 0) != on) {
            w.store(on ? old | bit : old & ~bit, std::memory_order_relaxed);
            changed += int64_t(unit);
        }
    }
    return changed;
}

// Under the range's split_lock: the bytes of units of [lo, hi) that are not committed (what a commit adds).
int64_t map_unmarked(const Shape& s, size_t lo, size_t hi) {
    const size_t unit = size_t(1) << s.map_shift;
    int64_t fresh = 0;
    for (size_t u = lo >> s.map_shift; u < (hi + unit - 1) >> s.map_shift; u++) {
        if (!((s.commit_map[u >> 6].load(std::memory_order_relaxed) >> (u & 63)) & 1)) {
            fresh += int64_t(unit);
        }
    }
    return fresh;
}

// A registered callback (range events, pressure): callback and context as ONE pair behind one pointer, so that a
// caller never gets one registration's callback with another's context; and a count of the calls running, so that
// changing or switching it off returns only once those calls have returned (audit 3 #10). Pairs live in a small
// pool of this module (no allocation; a pair is reused once nobody runs it any more).
struct Sink {
    void* fn;
    void* ctx;
    std::atomic<uint32_t> users;   // calls of it running (and, for a moment, callers that found it stale)
    std::atomic<bool> taken;       // a registration owns it (or did, and calls of it still run)
    std::atomic<bool> retired;     // no longer registered: the last user frees it
};
Sink g_sinks[32];
struct SinkFrame {   // a callback running on this thread (on its stack): how a thread knows its own calls
    Sink* sink;
    SinkFrame* up;
};
__declspec(thread) SinkFrame* t_sink_frames;
SRWLOCK g_sink_lock = SRWLOCK_INIT;   // registrations take turns (never held while waiting or calling)

inline void sink_free_if_idle(Sink* s) {
    if (s->users.load(std::memory_order_acquire) == 0 && s->retired.exchange(false, std::memory_order_acq_rel)) {
        s->taken.store(false, std::memory_order_release);
    }
}
// The registered pair, counted as running (null: none). One sink_leave per pair returned.
inline Sink* sink_enter(std::atomic<Sink*>& slot, SinkFrame* frame) {
    for (;;) {
        Sink* s = slot.load(std::memory_order_acquire);
        if (!s) {
            return nullptr;
        }
        s->users.fetch_add(1, std::memory_order_acq_rel);
        if (slot.load(std::memory_order_acquire) == s) {
            frame->sink = s;
            frame->up = t_sink_frames;
            t_sink_frames = frame;
            return s;
        }
        if (s->users.fetch_sub(1, std::memory_order_acq_rel) == 1 && s->retired.load(std::memory_order_acquire)) {
            sink_free_if_idle(s);
        }
    }
}
inline void sink_leave(SinkFrame* frame) {
    t_sink_frames = frame->up;
    Sink* s = frame->sink;
    if (s->users.fetch_sub(1, std::memory_order_acq_rel) == 1 && s->retired.load(std::memory_order_acquire)) {
        sink_free_if_idle(s);
    }
}
// Registers (fn, ctx) (fn null: none) and waits until the calls of the previous pair on other threads returned.
void sink_set(std::atomic<Sink*>& slot, void* fn, void* ctx) {
    Sink* fresh = nullptr;
    for (unsigned spins = 0; fn && !fresh; spins++) {
        for (Sink& s : g_sinks) {
            bool free = false;
            if (s.users.load(std::memory_order_acquire) == 0 && s.taken.compare_exchange_strong(free, true, std::memory_order_acq_rel)) {
                s.fn = fn;
                s.ctx = ctx;
                s.retired.store(false, std::memory_order_relaxed);
                fresh = &s;
                break;
            }
        }
        if (!fresh) {
            if (spins == 0) {
                xl::log("xmem: 32 callback registrations still run: this one waits for one of them to return");
            }
            Sleep(1);
        }
    }
    AcquireSRWLockExclusive(&g_sink_lock);
    Sink* old = slot.exchange(fresh, std::memory_order_acq_rel);
    ReleaseSRWLockExclusive(&g_sink_lock);
    if (!old) {
        return;
    }
    uint32_t mine = 0;   // calls of the old pair running on this thread (a callback that changes the registration)
    for (SinkFrame* f = t_sink_frames; f; f = f->up) {
        mine += f->sink == old;
    }
    for (unsigned spins = 0; old->users.load(std::memory_order_acquire) > mine; spins++) {
        if (spins < 64) {
            _mm_pause();
        } else {
            Sleep(spins < 128 ? 0 : 1);
        }
    }
    old->retired.store(true, std::memory_order_release);
    sink_free_if_idle(old);
}

// The title's protection of a section range (book-keeping; under split_lock with the generation checked). The
// graphics module opens pinned pools as host heaps over their view (OpenExistingHeapFromAddress), and the host refuses
// VirtualProtect inside such a view (error 87, measured by the graphics module): so a protection change of the title
// there is recorded, answered with success and reported by XMemVirtualQuery, and the host's protection stays. Cost: a
// few runs a range (the title protects rarely); nothing at all for a range it never protects.
// Pages [lo, hi) (4 KiB, from the base) get `protect`; protect == 0: the range's own again. False: no memory.
bool prot_set(Range* r, uint32_t lo, uint32_t hi, uint32_t protect) {
    using Run = Range::ProtRun;
    if (!r->prot_runs && !protect) {
        return true;
    }
    // at most two new runs: the new one and the right half of one it splits
    if (r->prot_count + 2 > r->prot_cap) {
        uint32_t cap = r->prot_cap ? r->prot_cap * 2 : 8;
        Run* bigger = static_cast<Run*>(HeapAlloc(GetProcessHeap(), 0, cap * sizeof(Run)));
        if (!bigger) {
            return false;
        }
        if (r->prot_runs) {
            memcpy(bigger, r->prot_runs, r->prot_count * sizeof(Run));
            HeapFree(GetProcessHeap(), 0, r->prot_runs);
        }
        g_led[kLedCommitMaps].grow(int64_t((cap - r->prot_cap) * sizeof(Run)));
        r->prot_runs = bigger;
        r->prot_cap = cap;
    }
    Run* runs = r->prot_runs;
    uint32_t n = 0;
    Run out[2];
    uint32_t extra = 0;
    for (uint32_t i = 0; i < r->prot_count; i++) {   // cut [lo, hi) out of every run, in place
        Run x = runs[i];
        if (x.hi <= lo || x.lo >= hi) {
            runs[n++] = x;
            continue;
        }
        if (x.lo < lo) {
            runs[n++] = {x.lo, lo, x.protect};
        }
        if (x.hi > hi) {
            out[extra++] = {hi, x.hi, x.protect};   // at most one run reaches past hi
        }
    }
    if (protect) {
        out[extra++] = {lo, hi, protect};
    }
    for (uint32_t k = 0; k < extra; k++) {   // insert, sorted by lo
        uint32_t at = n;
        while (at && runs[at - 1].lo > out[k].lo) {
            runs[at] = runs[at - 1];
            at--;
        }
        runs[at] = out[k];
        n++;
    }
    r->prot_count = n;
    return true;
}
// The recorded protection of page `page` (0: the range's own) and the first page from which it may differ.
uint32_t prot_get(const Range* r, uint32_t page, uint32_t* next) {
    *next = ~0u;
    for (uint32_t i = 0; i < r->prot_count; i++) {
        const Range::ProtRun& x = r->prot_runs[i];
        if (page < x.lo) {
            *next = x.lo;
            return 0;
        }
        if (page < x.hi) {
            *next = x.hi;
            return x.protect;
        }
    }
    return 0;
}

// Range events (xl_mem_on_range): one callback, called outside every lock of ours.
std::atomic<Sink*> g_range_sink;
void range_desc(const Shape& s, const Range* r, xl_mem_range* d) {
    d->base = s.base;
    d->size = s.size;
    d->xmem_flags = s.flags;
    d->protect = s.protect;
    d->kind = s.kind;
    d->cls = s.cls;
    d->range_id = range_id_of(r);
    d->page_size = 1u << s.page_shift;
    d->provided = s.origin == kProvided ? (XL_MEM_PROVIDED | (s.provided & XL_MEM_PROVIDED_BAR ? XL_MEM_BAR : 0)) : 0;
    d->range_section = s.origin == kSection ? s.section : nullptr;
}
void emit_range(uint32_t what, const Shape& s, const Range* r) {
    if (!g_range_sink.load(std::memory_order_relaxed)) {
        return;   // the common case before the graphics module registers: one load
    }
    SinkFrame frame;
    Sink* sink = sink_enter(g_range_sink, &frame);
    if (sink) {
        xl_mem_range d;
        range_desc(s, r, &d);
        reinterpret_cast<xl_mem_range_event>(sink->fn)(sink->ctx, what, &d);
        sink_leave(&frame);
    }
}

// Home events (xl_mem_on_home) and mapping events (xl_mem_on_map): the same kind of registration.
std::atomic<Sink*> g_home_sink, g_map_sink;
void home_desc(uint32_t id, xl_mem_home* d) {
    const Home& h = g_homes[id];
    d->id = id;
    d->kind = h.kind.load(std::memory_order_acquire) == kHomeRange ? XL_MEM_HOME_RANGE : XL_MEM_HOME_GROUP;
    d->view = h.view;
    d->size = h.size;
    d->section = h.section;
    d->title_base = h.title_base;
}
void emit_home(uint32_t what, uint32_t id) {
    if (!g_home_sink.load(std::memory_order_relaxed)) {
        return;
    }
    SinkFrame frame;
    if (Sink* sink = sink_enter(g_home_sink, &frame)) {
        xl_mem_home d;
        home_desc(id, &d);
        reinterpret_cast<xl_mem_home_event>(sink->fn)(sink->ctx, what, &d);
        sink_leave(&frame);
    }
}
inline bool gpu_visible(uint32_t cls) {
    return cls == XL_MEM_CLASS_PAGED_SHARED || cls == XL_MEM_CLASS_PAGED_MIRRORED || cls == XL_MEM_CLASS_ALIAS;
}
void emit_map(void* at, size_t pages, uint32_t range_id) {
    if (!g_map_sink.load(std::memory_order_relaxed)) {
        return;
    }
    SinkFrame frame;
    if (Sink* sink = sink_enter(g_map_sink, &frame)) {
        add(g_map_events);
        reinterpret_cast<xl_mem_map_event>(sink->fn)(sink->ctx, at, pages, range_id);
        sink_leave(&frame);
    }
}

// The range home of a PAGED_SHARED range (design X3, 14.5): the one that holds [base, base + size) already (a later
// piece of the same placeholder), else a new one for [whole_base, whole_base + whole_size) (the title's whole
// placeholder when the range is a piece of it; else the range itself). One reference for the range. 0: none (off, no
// id, the host refused the section): the range works as before, its pages stay in their chunks (logged).
uint32_t range_home_for(char* whole_base, size_t whole_size, char* base, size_t size) {
    if (!g_set.homes) {
        return 0;
    }
    AcquireSRWLockExclusive(&g_homes_lock);
    for (uint32_t i = 1; i < kMaxHomes; i++) {
        Home& h = g_homes[i];
        if (h.kind.load(std::memory_order_relaxed) == kHomeRange && h.title_base <= base && base + size <= h.title_base + h.size) {
            int32_t refs = h.refs.load(std::memory_order_relaxed);
            while (refs > 0 && !h.refs.compare_exchange_weak(refs, refs + 1, std::memory_order_acq_rel)) {
            }
            if (refs > 0) {
                ReleaseSRWLockExclusive(&g_homes_lock);
                return i;
            }
        }
    }
    uint32_t id = 0;
    for (uint32_t i = 1; i < kMaxHomes && !id; i++) {
        if (g_homes[i].kind.load(std::memory_order_relaxed) == kHomeFree) {
            g_homes[i].kind.store(kHomeMaking, std::memory_order_relaxed);
            id = i;
        }
    }
    ReleaseSRWLockExclusive(&g_homes_lock);
    if (!id) {
        return 0;
    }
    if (!whole_base) {
        whole_base = base;
        whole_size = size;
    }
    // Made outside the lock: a second piece of the same placeholder that comes meanwhile finds nothing and makes a
    // home of its own (the title takes its pieces on one thread; it would only cost the in-place run across pieces).
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, DWORD(uint64_t(whole_size) >> 32),
                                        DWORD(whole_size), nullptr);
    char* view = section ? static_cast<char*>(pMapViewOfFile3(section, kProcess, nullptr, 0, whole_size, 0, PAGE_READWRITE, nullptr, 0)) : nullptr;
    size_t slots = whole_size >> 16;
    size_t occupant_bytes = (slots * 4 + 4095) & ~size_t(4095);
    auto* occupant = view ? static_cast<std::atomic<uint32_t>*>(VirtualAlloc(nullptr, occupant_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
                          : nullptr;
    if (!occupant) {
        DWORD error = GetLastError();
        if (view) {
            pUnmapViewOfFile2(kProcess, view, 0);
        }
        if (section) {
            CloseHandle(section);
        }
        home_give(id);
        xl::log("xmem: no range home for the PAGED_SHARED range %p + %#zx (error %lu): its pages stay in their chunks", base, size, error);
        return 0;
    }
    Home& h = g_homes[id];
    h.section = section;
    h.view = view;
    h.size = whole_size;
    h.first_chunk = h.chunks = h.live_chunks = 0;
    h.title_base = whole_base;
    h.occupant = occupant;
    h.occupant_bytes = occupant_bytes;
    h.refs.store(1, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_homes_lock);
    h.kind.store(kHomeRange, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_homes_lock);
    add(g_homes_made);
    g_led[kLedHomeRange].make(int64_t(whole_size));
    g_led[kLedCommitMaps].grow(int64_t(occupant_bytes));
    xl::log("xmem: range home %u for %p + %#zx (the title's placeholder; %.1f MiB, one section, the layer's view at %p): fresh pages "
            "mapped there are stored by address",
            id, whole_base, whole_size, double(whole_size) / 1048576.0, view);
    emit_home(XL_MEM_HOME_CREATED, id);
    return id;
}
// Outside every lock: a range or a page let go of its range home; the last one releases it.
void range_home_unref(uint32_t id) {
    if (id && g_homes[id].refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        range_home_release(id);
    }
}
void range_home_release(uint32_t id) {
    Home& h = g_homes[id];
    emit_home(XL_MEM_HOME_RELEASING, id);
    AcquireSRWLockExclusive(&g_homes_lock);
    h.kind.store(kHomeMaking, std::memory_order_release);   // no lookup finds it any more
    ReleaseSRWLockExclusive(&g_homes_lock);
    pVirtualFree(h.occupant, 0, MEM_RELEASE);   // nobody reads it: no lookup finds the home any more
    g_led[kLedHomeRange].drop(int64_t(h.size));
    g_led[kLedCommitMaps].grow(-int64_t(h.occupant_bytes));
    add(g_homes_gone);
    h.occupant = nullptr;
    if (!unmap_view(h.view, 0)) {
        xl::log("xmem: range home %u (%p + %#zx) released: its last range and page went; its view is a zombie", id, h.title_base, h.size);
        zombie_view_add(h.view, 0, kViewRangeHome, id, h.section, h.size);   // the id stays taken until it goes
        return;
    }
    xl::log("xmem: range home %u (%p + %#zx) released: its last range and page went", id, h.title_base, h.size);
    CloseHandle(h.section);
    h.section = nullptr;
    h.view = nullptr;
    home_give(id);
}

// After the governor's unmap of a zombie view: what its release would have done after the unmap.
void zombie_view_finish(const ZombieView& z) {
    CloseHandle(z.section);
    if (z.kind == kViewSection) {
        return;
    }
    if (z.kind == kViewRangeHome) {
        g_homes[z.home].section = nullptr;
        g_homes[z.home].view = nullptr;
        home_give(z.home);
        return;
    }
    const Home& g = g_homes[z.home];   // a group: its chunks and its id are free now
    AcquireSRWLockExclusive(&g_phys.lock);
    for (uint32_t c = 0; c < g.chunks; c++) {
        Chunk& k = g_phys.chunks[g.first_chunk + c];
        k.home = 0;
        k.split = 0;
        bit_clear(g_phys.live, g.first_chunk + c);
    }
    ReleaseSRWLockExclusive(&g_phys.lock);
    home_give(z.home);
}

// With the stripe of the slot held, after phys_ref said this mapping is the page's first use (kMoving set): the page
// is stored at its address in the range's home if that slot is free. Nothing is copied: the page's bytes are nobody's
// yet (a console page is not zeroed either). Ends kMoving either way.
void adopt(const Shape& r, size_t slot, uint32_t page) {
    Home& h = g_homes[r.home];
    size_t hs = (size_t(r.base - h.title_base) >> 16) + slot;
    uint32_t expect = 0;
    if (hs < (h.size >> 16) && h.occupant[hs].compare_exchange_strong(expect, page + 1, std::memory_order_acq_rel)) {
        h.refs.fetch_add(1, std::memory_order_acq_rel);   // the range holds one: the home is alive
        g_phys.home_of[page].store((uint32_t(r.home) << 20) | uint32_t(hs), std::memory_order_release);
        add(g_adopted);
        g_homed_now.fetch_add(1, std::memory_order_relaxed);
        g_led[kLedShadowed].make(int64_t(kPage));
    } else {
        add(g_adopt_refused);
    }
    g_phys.meta[page].fetch_and(~kMoving, std::memory_order_acq_rel);
}

// Tables (4 bytes per 64 KiB of a range). A released range's table is kept for the next range of its size class
// (a power of two of bytes, from 4 KiB): a lock-free reader that found the range a moment ago may still read it, so
// its memory must stay readable; what such a reader reads is thrown away by its generation check. Address space
// is reserved for the whole class, commit only for what a range needs (more is committed when a bigger range of
// the class takes it). So table memory is bounded by the most tables of each class alive at once, and the live
// part (table_bytes) goes back to the start when the ranges are released (the rest: table_bytes_cached).
struct TableFree {
    TableFree* next;
    size_t committed;
};
TableFree* g_table_free[48];
SRWLOCK g_table_lock = SRWLOCK_INIT;
std::atomic<uint64_t> g_table_cached;

inline unsigned table_class(size_t bytes) {
    unsigned k = 12;
    while ((size_t(1) << k) < bytes) {
        k++;
    }
    return k;
}

std::atomic<uint32_t>* new_table(size_t range_size, size_t* committed) {
    size_t need = ((range_size >> 16) * 4 + 4095) & ~size_t(4095);
    unsigned k = table_class(need);
    AcquireSRWLockExclusive(&g_table_lock);
    TableFree* t = g_table_free[k];
    if (t) {
        g_table_free[k] = t->next;
    }
    ReleaseSRWLockExclusive(&g_table_lock);
    if (t) {
        size_t have = t->committed;
        g_table_cached.fetch_sub(have, std::memory_order_relaxed);
        if (have < need && !VirtualAlloc(t, need, MEM_COMMIT, PAGE_READWRITE)) {
            AcquireSRWLockExclusive(&g_table_lock);   // no commit for more: back to the pool, fail like a fresh one
            t->next = g_table_free[k];
            g_table_free[k] = t;
            ReleaseSRWLockExclusive(&g_table_lock);
            g_table_cached.fetch_add(have, std::memory_order_relaxed);
            return nullptr;
        }
        *committed = have > need ? have : need;
        memset(t, 0, need);
        add(g_n.table_bytes, *committed);
        add(g_n.tables_made);
        return reinterpret_cast<std::atomic<uint32_t>*>(t);
    }
    void* fresh = VirtualAlloc(nullptr, size_t(1) << k, MEM_RESERVE, PAGE_READWRITE);
    if (!fresh || !VirtualAlloc(fresh, need, MEM_COMMIT, PAGE_READWRITE)) {
        if (fresh) {
            pVirtualFree(fresh, 0, MEM_RELEASE);
        }
        return nullptr;
    }
    *committed = need;
    add(g_n.table_bytes, need);
    add(g_n.tables_made);
    return static_cast<std::atomic<uint32_t>*>(fresh);
}

void drop_table(std::atomic<uint32_t>* table, size_t range_size, size_t committed) {
    if (!table) {
        return;
    }
    size_t need = ((range_size >> 16) * 4 + 4095) & ~size_t(4095);
    TableFree* t = reinterpret_cast<TableFree*>(table);
    unsigned k = table_class(need);
    g_n.table_bytes.fetch_sub(committed, std::memory_order_relaxed);
    add(g_n.tables_gone);
    g_table_cached.fetch_add(committed, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_table_lock);
    t->committed = committed;
    t->next = g_table_free[k];
    g_table_free[k] = t;
    ReleaseSRWLockExclusive(&g_table_lock);
}

// The table of a range that had none (an alias target): made once, under the directory lock, and only while the
// range is live, so that release_range sees it.
std::atomic<uint32_t>* ensure_slots(Found& f) {
    if (f.slots) {
        return f.slots;
    }
    std::atomic<uint32_t>* t = f.r->slots.load(std::memory_order_acquire);
    if (!t) {
        size_t committed;
        std::atomic<uint32_t>* fresh = new_table(f.size, &committed);
        if (!fresh) {
            return nullptr;
        }
        AcquireSRWLockExclusive(&g_dir_lock);
        if (f.r->gen.load(std::memory_order_relaxed) == f.gen) {
            t = f.r->slots.load(std::memory_order_relaxed);
            if (!t) {
                f.r->table_bytes = committed;
                f.r->slots.store(fresh, std::memory_order_release);
                t = fresh;
                fresh = nullptr;
            }
        }
        ReleaseSRWLockExclusive(&g_dir_lock);
        drop_table(fresh, f.size, committed);   // lost the race (or the range went): ours goes back to the pool
    }
    f.slots = t;
    return t;
}

uint32_t kind_of(uint64_t flags, DWORD protect, DWORD type) {
    uint32_t kind = 0;
    DWORD cpu = protect & 0xff;
    if (cpu & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)) kind |= XL_MEM_CPU_READ;
    if (cpu & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)) kind |= XL_MEM_CPU_WRITE;
    if (protect & PAGE_WRITECOMBINE) kind |= XL_MEM_WRITE_COMBINE;
    if (protect & (0x1000 | 0x2000 | 0x8000 | 0x10000)) kind |= XL_MEM_GPU_READ;
    if (protect & (0x2000 | 0x10000)) kind |= XL_MEM_GPU_WRITE;
    if (protect & (0x4000 | 0x8000 | 0x10000)) kind |= XL_MEM_GPU_EXECUTE;
    if (protect & 0x20000) kind |= XL_MEM_COHERENT;
    if (protect & 0x40000) kind |= XL_MEM_GPU_NOCACHE;
    if ((flags & 3) == 3) kind |= XL_MEM_GRAPHICS;
    if ((flags & 7) == 7) kind |= XL_MEM_LOW_4G;
    if (flags & XMEM_MAPPABLE) kind |= XL_MEM_MAPPABLE;
    if ((flags & 0x380) == 0x280 || (flags & 0x380) == 0x380) kind |= XL_MEM_GPU_OPTIMAL;
    if ((type & kPages2M) && !(type & kPages64KBit)) kind |= XL_MEM_PAGES_2M;
    return kind;
}

// ---------------------------------------------------------------------------------------------------------------
// Mappings. A lock stripe covers 2 MiB of addresses (hashed onto 256 locks): two threads mapping in different
// 2 MiB windows do not wait for each other here (the host's own address-space lock is the rest), and a thread
// that reads title memory never takes one, unless it faults in the moment a mapping under it is exchanged.
SRWLOCK g_stripes[256];
inline SRWLOCK* stripe(uintptr_t address) {
    return &g_stripes[((address >> 21) * 0x9e3779b97f4a7c15ull) >> 56];
}

// Takes the stripe of `address` and checks that the range is still the live one; false (nothing held) if not.
inline bool lock_live(const Found& f, uintptr_t address, SRWLOCK** held) {
    SRWLOCK* lock = stripe(address);
    AcquireSRWLockExclusive(lock);
    if (f.r->gen.load(std::memory_order_acquire) != f.gen) {
        ReleaseSRWLockExclusive(lock);
        return false;
    }
    *held = lock;
    return true;
}

// After a range's gen went up: waits once for every stripe, so that no mapping call that checked the old gen
// under its stripe is still at work on the range (each holds one stripe at a time and checks gen after taking
// it; the bump is a locked instruction before the first of these acquisitions, so a later taker sees it).
void stripe_barrier() {
    for (SRWLOCK& s : g_stripes) {
        AcquireSRWLockExclusive(&s);
        ReleaseSRWLockExclusive(&s);
    }
}

// The alias table of a range that is not mappable is written by xl_mem_alias only, which is called per page by the
// GPU side and must stay cheap: instead of a stripe (two locked instructions) its writers announce themselves in a
// slot of their own with a plain store, then check the range's gen. A release of such a range bumps gen, then
// FlushProcessWriteBuffers (the heavy half of an asymmetric fence: every thread's earlier stores become visible,
// its later loads see the bump) and waits until no slot names the range; only then does its table go back to the
// pool. A writer that announced itself after the flush sees the new gen and writes nothing.
struct alignas(64) Writer {
    std::atomic<Range*> busy;
    // Calls of this thread that change what the audit compares (audit 3 #3): entered and left, each written only by
    // the thread itself with a plain store (no locked instruction on the title's path); the audit reads them all.
    std::atomic<uint64_t> entered, left;
    Writer* next;
};
Writer* g_writers;
SRWLOCK g_writers_lock = SRWLOCK_INIT;
__declspec(thread) Writer* t_writer;

Writer* my_writer() {
    Writer* w = t_writer;
    if (!w) {
        w = new (std::nothrow) Writer{};
        if (!w) {
            return nullptr;
        }
        AcquireSRWLockExclusive(&g_writers_lock);
        w->next = g_writers;
        g_writers = w;
        ReleaseSRWLockExclusive(&g_writers_lock);
        t_writer = w;
    }
    return w;
}
// The thread ends (DLL_THREAD_DETACH): its slot goes.
void writer_exit() {
    Writer* w = t_writer;
    if (!w) {
        return;
    }
    AcquireSRWLockExclusive(&g_writers_lock);
    for (Writer** at = &g_writers; *at; at = &(*at)->next) {
        if (*at == w) {
            *at = w->next;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_writers_lock);
    t_writer = nullptr;
    delete w;
}
// A call that changes the books the audit compares (tables and counters of views, pages, chunks, ranges, commits,
// heap blocks, the title's bytes) is "in flight" from here to the end of its scope; xl_mem_audit trusts a pass only
// if no call was in flight before and after it and no call entered meanwhile (audit 3 #3: it reported mismatches of
// calls caught half-way, e.g. while a RELEASING callback waits). Cost: two plain stores into this thread's own slot,
// ordered by x64's store order (a change of the call that the audit can see is visible after its entry; its exit is
// visible after all of them). Placed on the calls that change those books only: not on the per-page alias fast path,
// not on map calls that change nothing (set_unit takes it only where a view comes or goes).
std::atomic<uint64_t> g_unslotted_entered, g_unslotted_left;   // threads that got no slot (no memory for one)
struct Mutating {
    Writer* w;
    bool on;
    // `allocate` false: a thread without a slot counts in the shared pair instead of making one (the fault handler:
    // no heap call inside an exception handler).
    explicit Mutating(bool really = true, bool allocate = true) : w(nullptr), on(really) {
        if (!on) {
            return;
        }
        w = t_writer ? t_writer : allocate ? my_writer() : nullptr;
        if (w) {
            w->entered.store(w->entered.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        } else {
            g_unslotted_entered.fetch_add(1);
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    ~Mutating() {
        if (!on) {
            return;
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
        if (w) {
            w->left.store(w->left.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        } else {
            g_unslotted_left.fetch_add(1);
        }
    }
    Mutating(const Mutating&) = delete;
    Mutating& operator=(const Mutating&) = delete;
};
// For the audit (with g_writers_lock held shared): whether no call is in flight; `*sum` changes when any entered.
bool calls_quiet(uint64_t* sum) {
    uint64_t e = g_unslotted_entered.load(), l = g_unslotted_left.load();
    bool quiet = e == l;
    uint64_t total = e + l;
    for (Writer* w = g_writers; w; w = w->next) {
        e = w->entered.load(std::memory_order_acquire);
        l = w->left.load(std::memory_order_acquire);
        quiet &= e == l;
        total += e + l;
    }
    *sum = total;
    return quiet;
}
inline bool this_thread_in_call() {
    Writer* w = t_writer;
    return w && w->entered.load(std::memory_order_relaxed) != w->left.load(std::memory_order_relaxed);
}
std::atomic<uint32_t> g_test_skew;   // XL_MEM_TEST_SKEW: views the audit sees more than there are

inline bool write_begin(Writer* w, const Found& f) {
    w->busy.store(f.r, std::memory_order_relaxed);
    std::atomic_signal_fence(std::memory_order_seq_cst);   // the CPU's half of the fence is writers_barrier's flush
    if (f.r->gen.load(std::memory_order_relaxed) != f.gen) {
        w->busy.store(nullptr, std::memory_order_relaxed);
        return false;
    }
    return true;
}
inline void write_end(Writer* w) {
    w->busy.store(nullptr, std::memory_order_release);
}
void writers_barrier(Range* r) {
    FlushProcessWriteBuffers();
    AcquireSRWLockShared(&g_writers_lock);
    for (Writer* w = g_writers; w; w = w->next) {
        while (w->busy.load(std::memory_order_acquire) == r) {
            _mm_pause();
        }
    }
    ReleaseSRWLockShared(&g_writers_lock);
}
// After a range left the directory: no writer of its table is at work any more when this returns.
void table_barrier(const Found& f) {
    if (f.mappable || f.origin == kPlaceholders) {
        stripe_barrier();
    } else {
        writers_barrier(f.r);
    }
}

// Failure injection for the harness (xl_mem_test_inject): the next N cuts or views of title mappings fail as the
// host would make them fail. One relaxed load of zero on the normal path.
std::atomic<uint32_t> g_fail_maps, g_fail_cuts;
std::atomic<uint32_t> g_test_pressure;   // XL_MEM_TEST_PRESSURE: 0 off, else the governor's level + 1
inline bool injected(std::atomic<uint32_t>& c) {
    uint32_t v = c.load(std::memory_order_relaxed);
    while (v && !c.compare_exchange_weak(v, v - 1, std::memory_order_relaxed)) {
    }
    return v != 0;
}
// XL_MEM_TEST_PAUSE_MAP: the unit count after which the next mapping call waits (0 off, ~0u while one waits). The call
// waits with its stripe held, as a preempted title thread would; xl_mem_query reads without it.
std::atomic<uint32_t> g_pause_map;
void test_pause(uint32_t n) {
    if (n == ~0u || !g_pause_map.compare_exchange_strong(n, ~0u)) {
        return;
    }
    const uint64_t until = GetTickCount64() + 10000;
    uint32_t paused = ~0u;
    while (g_pause_map.load(std::memory_order_acquire) == ~0u && GetTickCount64() < until) {
        WaitOnAddress(&g_pause_map, &paused, sizeof paused, 100);
    }
    if (g_pause_map.compare_exchange_strong(paused, 0))
        xl::log("xmem: test remap pause timed out after 10 s at unit %u", n);
}
PVOID map_view(HANDLE section, char* at, uint64_t offset, size_t bytes, DWORD protect) {
    if (injected(g_fail_maps)) {
        SetLastError(ERROR_COMMITMENT_LIMIT);
        return nullptr;
    }
    return pMapViewOfFile3(section, kProcess, at, offset, bytes, MEM_REPLACE_PLACEHOLDER, protect, nullptr, 0);
}

// ---------------------------------------------------------------------------------------------------------------
// X4 (docs\unified-memory-design.md 15): the reverse map and the CPU write watch.
//
// The reverse map: per physical page, the title's CPU views that show it (g_phys.rev, 4 bytes a page): 0 none; the
// view's address >> 16 for one (31 bits: the whole user address space, not only the 24 bits 15.2 named); kRevMore +
// the first node of a chain (RevNode, above) for two or more. A view enters at its birth (view_born, from materialize:
// title mappings, lazy first touch, xl_mem_pin, a 2 MiB cluster view with one entry per page) and leaves at its death
// (title_view_unmap, the one place a title view is unmapped: set_unit, which release_range and its roll-back use);
// both under the view's stripe. The layer's own views (window, groups, range homes, zombies) and aliases without a
// view are not in it. g_rev_locks guard rev[page] and its chain; leaves, nothing but g_rev_pool_lock below them, no
// system call under them (a node is taken before the lock, and the lock is let go to take one if it was not enough).
//
// The watch word (g_phys.watch, 4 bytes a page): a count (16 bits: reads of the graphics module that name the page),
// kArmed (no write since the last arm), kArming (an add or end of this page is in progress: the per-page mutex of
// layer threads), kPartial (the last arm left a view unwatched: the title protected it itself, or the host refused).
// The count is changed only by add / end pairs: it survives a free of the page (I13).
//
// Not the archived layer's way (it protected whole pools and scanned them every frame): here only the pages under a
// CPU-filled texture are armed, one fault per written 64 KiB per submission, nothing is scanned.
constexpr uint32_t kRevMore = 1u << 31;
constexpr uint32_t kRevSlab = 65536 / sizeof(RevNode);   // nodes committed at a time
uint32_t g_rev_free;        // free list (under g_rev_pool_lock)
uint32_t g_rev_committed;   // nodes committed so far (under g_rev_pool_lock)
SRWLOCK g_rev_pool_lock = SRWLOCK_INIT;
SRWLOCK g_rev_locks[64];    // all zero = SRWLOCK_INIT
inline SRWLOCK* rev_lock(uint32_t page) { return &g_rev_locks[page & 63]; }


std::atomic<uint64_t> g_watch_hits;   // armed -> written, by every path (xl_mem_watch_hits: one load)
std::atomic<uint64_t> g_watch_urgent_hits;   // ... of pages with kUrgent (xl_mem_watch_urgent_hits)
// Every armed -> written transition goes through here, with the watch word as it was before the transition.
inline void watch_hit(uint32_t word) {
    g_watch_hits.fetch_add(1, std::memory_order_acq_rel);
    if (word & kUrgent) {
        g_watch_urgent_hits.fetch_add(1, std::memory_order_acq_rel);
    }
}
// Audit X4C #8 (e): where a slow watch fault spends its time. log2 histograms in microseconds ([0] < 1 us, [k] < 2^k us,
// the last bucket the rest) of the handler's wait for its stripe (t1, from its entry) and of its lift (t2, the
// VirtualProtect), and of how long an armer (add / end) holds a stripe exclusive; the worst of each with the priority of
// the thread that paid it. Slow faults (t1 or t2 above 1 ms) are counted, and those that fell while a layer module
// opened a page group as a host heap (xl_mem_note_busy) apart.
constexpr int kHist = 20;
struct WatchHist {
    std::atomic<uint64_t> stripe[kHist], lift[kHist], hold[kHist];
    std::atomic<uint64_t> stripe_worst, lift_worst, hold_worst;   // ticks
    std::atomic<int32_t> stripe_prio, lift_prio, hold_prio;
    std::atomic<uint64_t> slow, slow_busy, ceiling_raises, end_busy;
} g_wh;
std::atomic<int32_t> g_busy_opens;   // layer work in progress that holds the address space's locks (group opens)
inline int hist_bucket(uint64_t ticks_n) {
    const uint64_t us = ticks_n * 1000000ull / (g_ticks_per_second ? g_ticks_per_second : 1);
    int b = 0;
    while (b < kHist - 1 && us >= (1ull << b)) {
        b++;
    }
    return b;
}
inline void hist_note(std::atomic<uint64_t>* h, std::atomic<uint64_t>& worst, std::atomic<int32_t>& prio, uint64_t dt) {
    h[hist_bucket(dt)].fetch_add(1, std::memory_order_relaxed);
    uint64_t m = worst.load(std::memory_order_relaxed);
    if (dt > m) {
        while (dt > m && !worst.compare_exchange_weak(m, dt, std::memory_order_relaxed)) {
        }
        if (dt > m) {
            prio.store(GetThreadPriority(GetCurrentThread()), std::memory_order_relaxed);   // (rare: a new worst only)
        }
    }
}
struct WatchCounters {
    std::atomic<int64_t> rev_entries;
    std::atomic<uint64_t> rev_missing, rev_refused;
    std::atomic<uint64_t> adds, ends, arms, views_protected, views_skipped, views_lifted, born_protected, secondary, title_hits,
        title_views, kernel_hits, kernel_pending, unwatchable, protect_failed, unbalanced, handler_faults, handler_ticks, handler_max;
    // audit X4: kernel writes (#1-#3), refused protections (#4, #7), the armer's back-off (#5), arming waits (#6), gaps (#11)
    std::atomic<uint64_t> kernel_calls, kernel_pieces, kernel_done_dirty, flight_skips, flight_stuck, born_refused, views_cut,
        arm_backoffs, arming_waits, stripe_waits, stripe_wait_ticks, lift_retries, lift_given_up;
} g_w;
std::atomic<uint32_t> g_fail_protects;   // xl_mem_test_inject(XL_MEM_TEST_FAIL_PROTECT): the next N watch protects fail

// Every VirtualProtect of a title view by the watch goes through here (a failure injected by the harness looks like
// the host's refusal; one relaxed load of zero otherwise).
inline bool protect_view(void* at, DWORD protect, DWORD* old) {
    uint32_t v = g_fail_protects.load(std::memory_order_relaxed);
    while (v) {
        if (g_fail_protects.compare_exchange_weak(v, v - 1, std::memory_order_relaxed)) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return false;
        }
    }
    return VirtualProtect(at, kPage, protect, old) != 0;
}

// Without a rev lock: a node off the free list, committing a slab if there is none. 0: no commit for one.
uint32_t rev_node_take() {
    AcquireSRWLockExclusive(&g_rev_pool_lock);
    uint32_t n = g_rev_free;
    if (n) {
        g_rev_free = g_rev_nodes[n].next;
    } else if (g_rev_committed + kRevSlab <= kRevNodesMax &&
               VirtualAlloc(g_rev_nodes + g_rev_committed, size_t(kRevSlab) * sizeof(RevNode), MEM_COMMIT, PAGE_READWRITE)) {
        uint32_t first = g_rev_committed ? g_rev_committed : 1;   // node 0 means "end"
        g_rev_committed += kRevSlab;
        add(g_n.table_bytes, uint64_t(kRevSlab) * sizeof(RevNode));
        g_phys_books += size_t(kRevSlab) * sizeof(RevNode);
        for (uint32_t i = first + 1; i < g_rev_committed; i++) {   // the rest of the slab onto the free list
            g_rev_nodes[i].next = i + 1 < g_rev_committed ? i + 1 : 0;
        }
        g_rev_free = first + 1 < g_rev_committed ? first + 1 : 0;
        n = first;
    }
    ReleaseSRWLockExclusive(&g_rev_pool_lock);
    if (n) {
        g_led[kLedRevNodes].make(int64_t(sizeof(RevNode)));
    }
    return n;
}
void rev_node_give(uint32_t n) {
    if (!n) {
        return;
    }
    AcquireSRWLockExclusive(&g_rev_pool_lock);
    g_rev_nodes[n].next = g_rev_free;
    g_rev_free = n;
    ReleaseSRWLockExclusive(&g_rev_pool_lock);
    g_led[kLedRevNodes].drop(int64_t(sizeof(RevNode)));
}

// With the view's stripe held: the title's view at a16 << 16 shows `page`. False: no node for a second address.
bool rev_insert(uint32_t page, uint32_t a16) {
    uint32_t spare[2] = {0, 0};
    bool ok = true;
    for (;;) {
        SRWLOCK* lock = rev_lock(page);
        AcquireSRWLockExclusive(lock);
        const uint32_t v = g_phys.rev[page].load(std::memory_order_relaxed);
        const uint32_t need = !v ? 0 : (v & kRevMore) ? 1 : 2;
        if ((spare[0] != 0) + (spare[1] != 0) >= int(need)) {
            if (!v) {
                g_phys.rev[page].store(a16, std::memory_order_relaxed);
            } else if (v & kRevMore) {
                uint32_t n = spare[0] ? spare[0] : spare[1];
                (spare[0] == n ? spare[0] : spare[1]) = 0;
                g_rev_nodes[n] = {a16, v & ~kRevMore};
                g_phys.rev[page].store(kRevMore | n, std::memory_order_relaxed);
            } else {   // one inline address becomes a chain of two
                g_rev_nodes[spare[1]] = {v, 0};
                g_rev_nodes[spare[0]] = {a16, spare[1]};
                g_phys.rev[page].store(kRevMore | spare[0], std::memory_order_relaxed);
                spare[0] = spare[1] = 0;
            }
            ReleaseSRWLockExclusive(lock);
            break;
        }
        ReleaseSRWLockExclusive(lock);
        for (uint32_t& s : spare) {   // take nodes without the lock, then look again (the page may have changed)
            if (!s && !(s = rev_node_take())) {
                ok = false;
            }
        }
        if (!ok) {
            break;
        }
    }
    rev_node_give(spare[0]);
    rev_node_give(spare[1]);
    if (ok) {
        g_w.rev_entries.fetch_add(1, std::memory_order_relaxed);
    } else {
        add(g_w.rev_refused);
    }
    return ok;
}

// With the view's stripe held: the view at a16 << 16 does not show `page` any more.
void rev_remove(uint32_t page, uint32_t a16) {
    uint32_t freed[2] = {0, 0};
    bool found = false;
    SRWLOCK* lock = rev_lock(page);
    AcquireSRWLockExclusive(lock);
    const uint32_t v = g_phys.rev[page].load(std::memory_order_relaxed);
    if (v == a16) {
        g_phys.rev[page].store(0, std::memory_order_relaxed);
        found = true;
    } else if (v & kRevMore) {
        uint32_t head = v & ~kRevMore, prev = 0, n = head;
        while (n && g_rev_nodes[n].a16 != a16) {
            prev = n;
            n = g_rev_nodes[n].next;
        }
        if (n) {
            const uint32_t next = g_rev_nodes[n].next;
            if (prev) {
                g_rev_nodes[prev].next = next;
            } else {
                head = next;
            }
            freed[0] = n;
            if (!g_rev_nodes[head].next) {   // one address left: inline again
                g_phys.rev[page].store(g_rev_nodes[head].a16, std::memory_order_relaxed);
                freed[1] = head;
            } else {
                g_phys.rev[page].store(kRevMore | head, std::memory_order_relaxed);
            }
            found = true;
        }
    }
    ReleaseSRWLockExclusive(lock);
    rev_node_give(freed[0]);
    rev_node_give(freed[1]);
    if (found) {
        g_w.rev_entries.fetch_sub(1, std::memory_order_relaxed);
    } else {
        add(g_w.rev_missing);
    }
}

// The views of `page` now (a copy, under its rev lock): how many there are; at most `max` are written to `out`.
size_t rev_views(uint32_t page, uint32_t* out, size_t max) {
    size_t n = 0;
    SRWLOCK* lock = rev_lock(page);
    AcquireSRWLockShared(lock);
    const uint32_t v = g_phys.rev[page].load(std::memory_order_relaxed);
    if (v && !(v & kRevMore)) {
        if (max) {
            out[0] = v;
        }
        n = 1;
    } else if (v) {
        for (uint32_t k = v & ~kRevMore; k; k = g_rev_nodes[k].next, n++) {
            if (n < max) {
                out[n] = g_rev_nodes[k].a16;
            }
        }
    }
    ReleaseSRWLockShared(lock);
    return n;
}
// The same into a buffer that grows (layer threads only: add / end).
struct Views {
    uint32_t inline_a[32];
    uint32_t* a = inline_a;
    size_t n = 0;
    bool cut = false;   // views were left out (no memory for the list): the caller's page is not fully watched (audit X4 #4)
    explicit Views(uint32_t page) {
        size_t cap = 32;
        for (;;) {
            n = rev_views(page, a, cap);
            if (n <= cap) {
                return;
            }
            if (a != inline_a) {
                free(a);
            }
            cap = n * 2;
            a = static_cast<uint32_t*>(malloc(cap * sizeof(uint32_t)));
            if (!a) {   // no memory: the first 32 only (counted: a view left out is not watched)
                a = inline_a;
                n = rev_views(page, a, 32);
                cut = n > 32;
                n = n > 32 ? 32 : n;
                add(g_w.views_cut);
                return;
            }
        }
    }
    ~Views() {
        if (a != inline_a) {
            free(a);
        }
    }
    Views(const Views&) = delete;
    Views& operator=(const Views&) = delete;
};

void protect_refused(const void* at, DWORD protect) {
    if (g_w.protect_failed.fetch_add(1, std::memory_order_relaxed) < 4) {
        xl::log("xmem: X4: VirtualProtect(%p, 64 KiB, %#lx) of a title view refused (error %lu): counted", at, protect, GetLastError());
    }
}

// With the stripe of `at` held exclusive, right after the view [at, at + bytes) of pages page.. was made and before its
// table entry is published: the view enters the reverse map, and every page of it that is armed gets this 64 KiB
// read-only (`*watched` bit i: kWatch goes into the entry of the i-th 64 KiB). The Dekker pair of 15.3: the insert
// and the armer's copy of the view list are ordered by the page's rev lock, so either the armer sees this view (and
// protects it under this stripe once the mapper lets go), or this load sees kArmed. False: no node (no commit): the
// reverse map has taken nothing back; the caller unmaps the view and fails the mapping.
bool view_born(const Shape& r, char* at, size_t bytes, uint32_t page, uint32_t* watched) {
    *watched = 0;
    const uint32_t n = uint32_t(bytes >> 16);
    for (uint32_t i = 0; i < n; i++) {
        char* a = at + (size_t(i) << 16);
        if (!rev_insert(page + i, uint32_t(uintptr_t(a) >> 16))) {
            while (i--) {
                rev_remove(page + i, uint32_t(uintptr_t(at + (size_t(i) << 16)) >> 16));
            }
            return false;
        }
        std::atomic<uint32_t>& w = g_phys.watch[page + i];
        const uint32_t v = w.load(std::memory_order_seq_cst);
        if ((v & kArmed) && r.host_protect == PAGE_READWRITE) {
            DWORD old;
            // A kernel write in flight over the page (audit X4 #1): not protected; W3: a view cannot be mapped read-only
            // and raised later. Either way a view that stays writable under kArmed means "written": kArmed goes (with
            // its entry, I11) so that add's fast path cannot claim the page; a refusal also sets kPartial (audit X4 #4).
            const bool flight = (v & kFlight) != 0;
            if (!flight && protect_view(a, PAGE_READONLY, &old)) {
                *watched |= 1u << i;
                add(g_w.born_protected);
            } else {
                if (!flight) {
                    protect_refused(a, PAGE_READONLY);
                    add(g_w.born_refused);
                }
                const uint32_t was = w.fetch_and(~kArmed, std::memory_order_acq_rel);
                if (was & kArmed) {
                    note(XL_MEM_CPU_DIRTY, a, page + i, 1);
                    watch_hit(was);
                }
                if (!flight) {
                    w.fetch_or(kPartial, std::memory_order_acq_rel);
                }
            }
        }
    }
    return true;
}

// With the stripe held: the ONE place a title view goes (set_unit; release_range and the roll-back go through it).
// Its pages leave the reverse map; kWatch / kTitleProt go with the entry the caller rewrites.
void title_view_unmap(char* at, size_t bytes, uint32_t page1) {
    pUnmapViewOfFile2(kProcess, at, MEM_PRESERVE_PLACEHOLDER);
    if (!page1) {
        add(g_w.rev_missing);   // a view without a page (never: kView implies a title page)
        return;
    }
    for (uint32_t i = 0; i < uint32_t(bytes >> 16); i++) {
        rev_remove(page1 - 1 + i, uint32_t(uintptr_t(at + (size_t(i) << 16)) >> 16));
    }
}

// With the stripe of the 64 KiB held (shared or exclusive), an entry e64 with kWatch: the page counts as written (one
// journal entry if it was armed: I11, before the lift), the view gets the title's protection back, then kWatch goes
// (so a thread that finds kWatch clear finds the view writable). No lock, no allocation, no log: the fault handler.
// Returns false if the host refused the lift: then kWatch stays (the next fault tries again; audit X4 #7) and the
// page has counted as written all the same. `protect`: the protection the view gets (the title's by default).
enum LiftWhy { kLiftFault, kLiftTitle, kLiftKernel };
bool watch_lift(const Found& f, size_t s64, uint32_t e64, LiftWhy why, DWORD protect = 0) {
    const uint32_t page = (e64 & kIdx) - 1;
    char* at = f.base + (s64 << 16);
    // (kLayerWritten goes too: the page's last known writer is the title now, audit X4C #6)
    const uint32_t was = g_phys.watch[page].fetch_and(~(kArmed | kLayerWritten), std::memory_order_acq_rel);
    if (was & kArmed) {
        if (why != kLiftKernel) {   // a kernel write's entry is written when the call returns (kernel_write_end)
            note(XL_MEM_CPU_DIRTY, at, page, 1);
            watch_hit(was);
        }
        if (why != kLiftFault) {
            add(why == kLiftTitle ? g_w.title_hits : g_w.kernel_hits);
        }
    } else if (why == kLiftFault) {
        add(g_w.secondary);
    }
    if (why == kLiftFault) {
        add(g_w.handler_faults);
    }
    DWORD old;
    if (!protect_view(at, protect ? protect : f.host_protect, &old)) {
        g_w.protect_failed.fetch_add(1, std::memory_order_relaxed);   // (no log here: the handler)
        return false;
    }
    f.slots[s64].fetch_and(~kWatch, std::memory_order_release);
    return true;
}

// An armer (add / end, with kArming of `page` held): the view at a16 << 16, if it still shows `page`, under its stripe.
// arm: made read-only (kWatch); else: given the title's protection back if it has kWatch.
// An arm takes the stripe with TryAcquire and a short back-off (audit X4 #5): a title thread suspended or preempted in
// the handler holds it shared, and an exclusive waiter would make every later fault and mapping in that 2 MiB window
// queue behind it. If it stays taken for ~kArmTries attempts the view is left alone this round (kVBusy: the page stays
// un-armed and counts as written, so the reader repairs it at the next round). end (`back_off`, audit X4C #8 (b)) takes
// it the same way: if it stays taken the lift is left for later (kVBusy: the caller keeps the page's count and ends it
// again later, so a view never stays read-only under a page whose count went to 0). The time a stripe is held
// exclusive here is measured (#8 (e)).
constexpr int kArmTries = 24;
enum ViewArm { kVProtected, kVAlready, kVTitle, kVSkipped, kVFailed, kVFlight, kVBusy };
ViewArm view_arm(uint32_t page, uint32_t a16, bool arm, bool back_off = true) {
    const uintptr_t a = uintptr_t(a16) << 16;
    Found f;
    SRWLOCK* lock = nullptr;
    if (!find(a, &f) || !f.mappable || !f.slots) {
        return kVSkipped;   // stale (I13: the view went since the copy)
    }
    if (back_off) {
        SRWLOCK* s = stripe(a);
        for (int t = 0; t < kArmTries; t++) {
            if (TryAcquireSRWLockExclusive(s)) {
                lock = s;
                break;
            }
            for (int k = 0; k < 16 << (t < 4 ? t : 4); k++) {   // ~0.2 us, growing to ~3 us a try (~70 us in all)
                _mm_pause();
            }
        }
        if (!lock) {
            add(arm ? g_w.arm_backoffs : g_wh.end_busy);
            return kVBusy;
        }
        if (f.r->gen.load(std::memory_order_acquire) != f.gen) {
            ReleaseSRWLockExclusive(lock);
            return kVSkipped;
        }
    } else if (!lock_live(f, a, &lock)) {
        return kVSkipped;
    }
    const uint64_t held_from = ticks();
    const size_t s64 = size_t(a - uintptr_t(f.base)) >> 16;
    const size_t head = s64 >> (f.unit_shift - 16) << (f.unit_shift - 16);
    const uint32_t eh = f.slots[head].load(std::memory_order_acquire);
    const uint32_t e = f.slots[s64].load(std::memory_order_acquire);
    ViewArm result = kVSkipped;
    DWORD old;
    if (!(eh & kView) || (e & kAlias) || (e & kIdx) != page + 1) {
        result = kVSkipped;   // stale: another page is shown there now
    } else if (!arm) {
        if (e & kWatch) {
            if (protect_view(reinterpret_cast<void*>(a), f.host_protect, &old)) {
                f.slots[s64].fetch_and(~kWatch, std::memory_order_release);
                result = kVProtected;
            } else {
                protect_refused(reinterpret_cast<void*>(a), f.host_protect);
                result = kVFailed;
            }
        }
    } else if (e & kTitleProt) {
        result = kVTitle;
    } else if (e & kWatch) {
        result = kVAlready;
    } else if (f.host_protect != PAGE_READWRITE) {
        result = kVSkipped;   // not writable for the title: nothing to watch
    } else if (g_phys.watch[page].load(std::memory_order_seq_cst) & kFlight) {
        // a kernel write in flight over the page (audit X4 #1): under this stripe the announcement and this check are
        // ordered, so either the announcement lifts what we protect here, or we see its count and leave the view alone
        result = kVFlight;
        add(g_w.flight_skips);
    } else if (protect_view(reinterpret_cast<void*>(a), PAGE_READONLY, &old)) {
        f.slots[s64].fetch_or(kWatch, std::memory_order_release);
        result = kVProtected;
    } else {
        protect_refused(reinterpret_cast<void*>(a), PAGE_READONLY);
        result = kVFailed;
    }
    ReleaseSRWLockExclusive(lock);
    hist_note(g_wh.hold, g_wh.hold_worst, g_wh.hold_prio, ticks() - held_from);
    return result;
}

// Audit X4C #8 (a), a priority ceiling: an armer holds stripes exclusive that a faulting title thread needs shared, so a
// preempted armer (the upload worker runs below normal) blocks the title. The slow paths of add / end run at
// THREAD_PRIORITY_HIGHEST for their duration (raised once per call, at the first slow page; put back at the end).
struct Ceiling {
    int was = THREAD_PRIORITY_ERROR_RETURN;
    bool raised = false;
    void raise() {
        if (was != THREAD_PRIORITY_ERROR_RETURN) {
            return;
        }
        was = GetThreadPriority(GetCurrentThread());
        if (was != THREAD_PRIORITY_ERROR_RETURN && was < THREAD_PRIORITY_HIGHEST &&
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST)) {
            raised = true;
            add(g_wh.ceiling_raises);
        }
    }
    ~Ceiling() {
        if (raised) {
            SetThreadPriority(GetCurrentThread(), was);
        }
    }
};

// kArming of the page: the per-page mutex of add / end (layer threads). Returns the word as it was before (kArming
// clear). The holder makes system calls and may wait for a stripe a title thread holds, so a waiter spins briefly, yields
// a few times, then sleeps on the word (WaitOnAddress, kWaiters set first, bounded) instead of yielding for ever: a
// waiter at a higher priority than a preempted holder would otherwise spin until the host's starvation boost (audit X4
// #6; audit 2 #8 measured 2.6 s for the directory's version spin).
uint32_t arming_take(uint32_t page) {
    std::atomic<uint32_t>& w = g_phys.watch[page];
    uint32_t v = w.load(std::memory_order_relaxed);
    for (unsigned spins = 0;; spins++) {
        if (!(v & kArming)) {
            if (w.compare_exchange_weak(v, v | kArming, std::memory_order_acq_rel)) {
                return v;
            }
            continue;
        }
        if (spins < 64) {
            _mm_pause();
        } else if (spins < 72) {
            SwitchToThread();
        } else {
            if (!(v & kWaiters) && !w.compare_exchange_weak(v, v | kWaiters, std::memory_order_acq_rel)) {
                continue;   // the word changed: look again
            }
            v |= kWaiters;
            add(g_w.arming_waits);
            WaitOnAddress(&w, &v, sizeof v, 10);   // returns at once if the word is no longer v; 10 ms bound (lost wakes)
        }
        v = w.load(std::memory_order_relaxed);
    }
}
// Lets kArming go; the count changes by `delta` and kPartial becomes `partial` in the same step; sleepers are woken.
void arming_give(uint32_t page, int delta, bool partial) {
    std::atomic<uint32_t>& w = g_phys.watch[page];
    uint32_t v = w.load(std::memory_order_relaxed);
    for (;;) {
        uint32_t nv = ((v & ~(kArming | kPartial | kWaiters)) + uint32_t(delta)) | (partial ? kPartial : 0);
        if (!(nv & kWCount)) {
            nv &= ~kUrgent;   // the last count went: nothing urgent reads the page any more
        }
        if (w.compare_exchange_weak(v, nv, std::memory_order_acq_rel)) {
            break;
        }
    }
    if (v & kWaiters) {
        WakeByAddressAll(&w);
    }
}

// The base of the first range above `a` (~0: none), lock-free like find.
uintptr_t next_range_base(uintptr_t a) {
    for (;;) {
        const uint32_t v = dir_version_even();
        const uint32_t count = g_dir_count.load(std::memory_order_relaxed);
        uint32_t lo = 0, hi = count;
        while (lo < hi) {
            const uint32_t mid = (lo + hi) / 2;
            if (g_dir[mid].base <= a) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        const uintptr_t base = lo < count ? g_dir[lo].base : ~uintptr_t(0);
        if (dir_same(v)) {
            return base;
        }
    }
}

// Kernel writes into title memory (D22 as fixed after audit X4 #1-#3). A kernel write is an INTERVAL, not a moment: a
// cached read copies through the title's view while the call runs, an unbuffered or pending one fills the locked pages
// through the kernel's own mapping at any time until it completes. So every NtReadFile / NtReadFileScatter of the
// process (patched once in kernelbase.dll's and kernel32.dll's imports from ntdll: ReadFile, ReadFileEx,
// ReadFileScatter, the C runtime's fread, Bink's and our own reads all end there) marks the interval:
//   begin: under the stripe of each 2 MiB window of the buffer (shared), for EVERY 64 KiB that shows a page (not only
//          watched ones: an add may come later), the page's kernel-write count + 1 (kFlight), then a watched view is
//          lifted (it counts as written, as before). Under that stripe the count and an armer's check of it are
//          ordered: an arm either comes first (and is lifted here) or sees the count (and leaves the view alone).
//   end:   the call returned anything but STATUS_PENDING: the count - 1 for exactly the pages counted at begin (the
//          list is kept; a remap during the read changes nothing); at 0 a page with a watch count (or an add in
//          progress) loses kArmed and gets one CPU_DIRTY entry numbered after the kernel finished, so every read of
//          the layer that overlapped the write is dirty and the next round reads whole bytes.
//          STATUS_PENDING: the counts stay (sticky) and the pages get kPending: never armed again, reported not fully
//          watched (the completion is not seen; the title streams through DirectStorage, which writes the window).
// Not covered (15.5): socket receives (AFD through NtDeviceIoControlFile), IoRing reads, and a lazy view that was not
// made yet (the kernel's copy fails as before X4; lazy views are off by default).
struct KernelWrite {
    struct Piece {
        uint32_t page, a16;
    };
    Piece inline_p[64];
    Piece* p = inline_p;
    size_t n = 0, cap = 64;
    KernelWrite() = default;
    KernelWrite(const KernelWrite&) = delete;
    KernelWrite& operator=(const KernelWrite&) = delete;
    ~KernelWrite() {
        if (p != inline_p) {
            free(p);
        }
    }
    bool push(uint32_t page, uint32_t a16) {
        if (n == cap) {
            Piece* q = static_cast<Piece*>(malloc(cap * 2 * sizeof(Piece)));
            if (!q) {
                return false;
            }
            memcpy(q, p, n * sizeof(Piece));
            if (p != inline_p) {
                free(p);
            }
            p = q;
            cap *= 2;
        }
        p[n++] = {page, a16};
        return true;
    }
};
// The kernel-write count of a page + 1; false at its maximum (it stays there: sticky).
inline bool flight_up(std::atomic<uint32_t>& w) {
    uint32_t v = w.load(std::memory_order_relaxed);
    for (;;) {
        if ((v & kFlight) == kFlightMax) {
            return false;
        }
        if (w.compare_exchange_weak(v, v + kFlightOne, std::memory_order_seq_cst)) {
            return true;
        }
    }
}
void kernel_write_begin(const void* p, size_t n, KernelWrite* kw) {
    if (!g_phys.watch) {
        return;
    }
    const char* at = static_cast<const char*>(p);
    const char* end = at + n < at ? reinterpret_cast<const char*>(~uintptr_t(0)) : at + n;
    const uint32_t max_page = g_phys.max_chunks * kChunkPages;
    while (at < end) {
        Found f;
        if (!find(at, &f)) {
            at = reinterpret_cast<const char*>(next_range_base(uintptr_t(at)));   // not title memory here
            continue;
        }
        const char* stop = f.base + f.size < end ? f.base + f.size : end;
        if (!f.mappable || !f.slots) {
            at = stop;
            continue;
        }
        size_t s = size_t(at - f.base) >> 16;
        const size_t last = size_t(stop - 1 - f.base) >> 16;
        const unsigned unit = f.unit_shift - 16;
        while (s <= last) {
            // One 2 MiB window at a time: first without a lock (no view here: nothing to count; a view made after this
            // look races the title's own read into that address), then under its stripe.
            const size_t window_end = size_t(((((uintptr_t(f.base) >> 16) + s) >> 5) + 1) << 5) - (uintptr_t(f.base) >> 16);
            const size_t to = window_end <= last + 1 ? window_end : last + 1;
            bool any = false;
            for (size_t k = s; k < to && !any; k++) {
                any = (f.slots[k >> unit << unit].load(std::memory_order_acquire) & kView) != 0;
            }
            if (any) {
                SRWLOCK* lock = stripe(uintptr_t(f.base) + (s << 16));
                AcquireSRWLockShared(lock);
                if (f.r->gen.load(std::memory_order_acquire) == f.gen) {
                    for (size_t k = s; k < to; k++) {
                        if (!(f.slots[k >> unit << unit].load(std::memory_order_acquire) & kView)) {
                            continue;
                        }
                        const uint32_t e = f.slots[k].load(std::memory_order_acquire);
                        const uint32_t page = (e & kIdx) - 1;
                        if ((e & kAlias) || !(e & kIdx) || page >= max_page) {
                            continue;
                        }
                        const uint32_t a16 = uint32_t((uintptr_t(f.base) >> 16) + k);
                        std::atomic<uint32_t>& w = g_phys.watch[page];
                        if (kw->n && kw->p[kw->n - 1].page == page && kw->p[kw->n - 1].a16 == a16) {
                            // the same 64 KiB again (scatter segments are 4 KiB): counted once a call
                        } else if (!flight_up(w)) {
                            add(g_w.flight_stuck);
                        } else if (kw->push(page, a16)) {
                            add(g_w.kernel_pieces);
                        } else {
                            w.fetch_or(kPending, std::memory_order_acq_rel);   // no memory for the list: stays counted
                            add(g_w.flight_stuck);
                        }
                        if (e & kWatch) {
                            watch_lift(f, k, e, kLiftKernel);
                        }
                    }
                }
                ReleaseSRWLockShared(lock);
            }
            s = to;
        }
        at = stop;
    }
}
void kernel_write_end(const KernelWrite& kw, bool pending) {
    if (!kw.n) {
        return;
    }
    add(g_w.kernel_calls);
    if (pending) {
        // the counts stay; a counted page gets its entry now (the write may go on: kPending makes every later add say
        // "not fully watched")
        add(g_w.kernel_pending);
        for (size_t i = 0; i < kw.n; i++) {
            const uint32_t page = kw.p[i].page;
            const uint32_t v = g_phys.watch[page].fetch_or(kPending, std::memory_order_seq_cst);
            if (v & (kWCount | kArming)) {
                g_phys.watch[page].fetch_and(~kArmed, std::memory_order_seq_cst);
                note(XL_MEM_CPU_DIRTY, reinterpret_cast<void*>(uintptr_t(kw.p[i].a16) << 16), page, 1);
                watch_hit(v);
                add(g_w.kernel_done_dirty);
            }
        }
        return;
    }
    for (size_t i = 0; i < kw.n; i++) {
        const uint32_t page = kw.p[i].page;
        std::atomic<uint32_t>& w = g_phys.watch[page];
        uint32_t v = w.load(std::memory_order_relaxed);
        for (;;) {
            if ((v & kFlight) == kFlightMax) {
                break;   // stuck at its maximum
            }
            uint32_t nv = v - kFlightOne;
            const bool dirty = !(nv & kFlight) && (nv & (kWCount | kArming));
            if (dirty) {
                nv &= ~kArmed;
            }
            if (w.compare_exchange_weak(v, nv, std::memory_order_seq_cst)) {
                if (dirty) {
                    note(XL_MEM_CPU_DIRTY, reinterpret_cast<void*>(uintptr_t(kw.p[i].a16) << 16), page, 1);
                    watch_hit(v);
                    add(g_w.kernel_done_dirty);
                }
                break;
            }
        }
    }
}

// With the stripe held. Replaces the placeholder of one unit by a view of its page(s), wherever their bytes are
// (their chunk, their group, their range home). kSplit goes into `flags` only with the view: a cut that failed is
// tried again next time instead of being taken for done. `*watched`: the 64 KiB pieces whose pages are armed and that
// were made read-only (X4, view_born): bit i -> kWatch in the entry of piece i.
bool materialize(const Found& r, char* at, size_t bytes, uint32_t page, uint32_t* flags, uint32_t* watched) {
    uint64_t t0 = ticks();
    Loc loc;
    page_loc(page, &loc);
    HANDLE section = loc.section;
    const uint64_t offset = loc.offset;
    PVOID view;
    if (!(*flags & kSplit)) {
        // The first time at this address: cut its own placeholder out of the larger one around it. Two threads
        // cutting the same large placeholder at once make the host refuse one of them (measured: error 487 at the
        // start of the benchmark), so the cuts of one range take turns; later mappings here need no cut and no turn.
        AcquireSRWLockExclusive(&r.r->split_lock);
        if (!injected(g_fail_cuts)) {
            pVirtualFree(at, bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);   // fails where the rest is exactly this
        }
        view = map_view(section, at, offset, bytes, r.host_protect);
        ReleaseSRWLockExclusive(&r.r->split_lock);
        if (view) {
            *flags |= kSplit;
        }
        add(g_n.host_split);
    } else {
        view = map_view(section, at, offset, bytes, r.host_protect);
    }
    add(g_n.host_map);
    add(g_n.host_ticks, ticks() - t0);
    if (!view) {
        *watched = 0;
        return false;
    }
    if (!view_born(r, at, bytes, page, watched)) {
        pUnmapViewOfFile2(kProcess, at, MEM_PRESERVE_PLACEHOLDER);   // not in the reverse map: it must not exist
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    *flags |= kView;
    g_n.views_now.fetch_add(1, std::memory_order_relaxed);
    g_n.view_bytes.fetch_add(int64_t(bytes), std::memory_order_relaxed);
    add(g_n.views_made);
    return true;
}

// With the stripe held: unit `slot` of the range shows `page1 - 1` from now on (0: nothing).
// Only a title mapping owns a reference on its page; an entry that xl_mem_alias put there (kAlias, with kPriv
// even an address and no page at all) owns none, and is simply overwritten.
// Result: kUnitSame (nothing to do), kUnitChanged, kUnitFailed (refused or the view could not be made: what was
// there before is there again), kUnitLost (the view could not be made and the old one could not be put back
// either: nothing is there now, which the journal must say).
enum : int { kUnitLost = -2, kUnitFailed = -1, kUnitSame = 0, kUnitChanged = 1 };
// Releases its references reach go to `drops`: the caller finishes them after its stripe (audit pagemap #3).
int set_unit(const Found& r, std::atomic<uint32_t>* table, size_t slot, uint32_t page1, Drops& drops) {
    const uint32_t unit = 1u << (r.unit_shift - 16);
    uint32_t e = table[slot].load(std::memory_order_relaxed);
    uint32_t old1 = (e & kAlias) ? 0 : e & kIdx;   // the page whose reference this entry owns
    if ((e & kIdx) == page1 && !(e & kAlias) && (!page1 || (e & (kView | kLazy)))) {
        add(g_n.same_pages, unit);
        return kUnitSame;
    }
    if (page1) {
        uint32_t page = page1 - 1;
        uint32_t held = 0;
        const bool home = r.home && unit == 1;   // a range with a range home stores fresh pages by address (14.5)
        bool adopting = false;
        if (unit == 1 || !(page % kChunkPages)) {
            while (held < unit && phys_ref(page + held, home, &adopting)) {
                held++;
            }
        }
        if (held < unit) {   // not the title's page (freed, never allocated), or not the first of a 2 MiB cluster
            while (held) {
                phys_unref(page + --held, &drops);
            }
            add(g_n.map_failures);
            SetLastError(ERROR_INVALID_PARAMETER);
            return kUnitFailed;
        }
        if (adopting) {
            adopt(r, slot, page);
        } else if (home && g_phys.home_of[page].load(std::memory_order_relaxed) !=
                               ((uint32_t(r.home) << 20) | uint32_t((size_t(r.base - g_homes[r.home].title_base) >> 16) + slot))) {
            add(g_adopt_refused);   // not fresh (used before): stays where it is; this address is not in place
        }
    }
    char* at = r.base + (slot << 16);
    size_t bytes = size_t(unit) << 16;
    uint32_t flags = e & (kSplit | kView);
    const bool had_view = (flags & kView) != 0;
    Mutating busy(had_view || (page1 && r.host_protect != PAGE_NOACCESS && !r.lazy));   // a view comes or goes
    if (had_view) {
        uint64_t t0 = ticks();
        title_view_unmap(at, bytes, old1);
        add(g_n.host_ticks, ticks() - t0);
        add(g_n.host_unmap);
        g_n.views_now.fetch_sub(1, std::memory_order_relaxed);
        g_n.view_bytes.fetch_sub(int64_t(bytes), std::memory_order_relaxed);
        add(g_n.views_gone);
        flags = kSplit;
    }
    int result = kUnitChanged;
    uint32_t watched = 0;   // X4: pieces of the new view made read-only at birth
    if (page1) {
        if (r.host_protect == PAGE_NOACCESS || r.lazy) {
            flags |= kLazy;
            add(g_n.lazy_pages, unit);
        } else if (!materialize(r, at, bytes, page1 - 1, &flags, &watched)) {
            DWORD error = GetLastError();
            for (uint32_t i = 0; i < unit; i++) {
                phys_unref(page1 - 1 + i, &drops);
            }
            add(g_n.map_failures);
            if (!had_view) {
                SetLastError(error);   // nothing was taken away: the entry stays as it was
                return kUnitFailed;
            }
            // The old view is gone already (the host cannot exchange in one step): put the old page back.
            uint32_t back = kSplit, back_watched = 0;
            if (old1 && materialize(r, at, bytes, old1 - 1, &back, &back_watched)) {
                for (uint32_t i = unit; i-- > 1;) {   // the old view's kWatch / kTitleProt went with it
                    table[slot + i].store((old1 + i) | ((back_watched >> i) & 1 ? kWatch : 0), std::memory_order_relaxed);
                }
                table[slot].store(back | (e & kIdx) | (back_watched & 1 ? kWatch : 0), std::memory_order_release);
                SetLastError(error);
                return kUnitFailed;
            }
            xl::log("xmem: a mapping at %p failed (error %lu) and the page shown before could not be put back: nothing is "
                    "there now", at, error);
            SetLastError(error);
            page1 = 0;
            watched = 0;
            result = kUnitLost;
        }
    }
    for (uint32_t i = unit; i-- > 1;) {
        table[slot + i].store(page1 ? (page1 + i) | ((watched >> i) & 1 ? kWatch : 0) : 0, std::memory_order_relaxed);
    }
    table[slot].store(flags | page1 | (watched & 1 ? kWatch : 0), std::memory_order_release);
    if (old1) {
        for (uint32_t i = 0; i < unit; i++) {
            phys_unref(old1 - 1 + i, &drops);
        }
        add(page1 ? g_n.replace_pages : g_n.unmap_pages, unit);
    }
    if (page1) {
        add(g_n.map_pages, unit);
    }
    return result;
}

// The journal of mapping calls: consecutive units that changed the same way become one entry. `page` of an entry
// is the first page if the run's pages are consecutive too, else ~0u (look at the table). Units that did not
// change (mapped as they were, refused, failed and put back) are not in it.
struct Runs {
    uint32_t what = 0;
    char* at = nullptr;
    char* end = nullptr;
    uint32_t first = ~0u, next = ~0u;
    bool consecutive = false;
    uint64_t pages = 0;
    bool any = false;
    // Not 0: the range (id) is one the GPU sees: what changed is also a mapping event, for the extent of all runs
    // (flush may run under a stripe; emit is called by the owner of the Runs after every lock is let go).
    uint32_t gpu_range = 0;
    char* gpu_lo = nullptr;
    char* gpu_hi = nullptr;
    Runs() = default;
    explicit Runs(const Found& f) : gpu_range(gpu_visible(f.cls) ? f.r->id : 0) {}
    void emit() {
        if (gpu_range && gpu_lo) {
            emit_map(gpu_lo, size_t(gpu_hi - gpu_lo) >> 16, gpu_range);
        }
        gpu_lo = gpu_hi = nullptr;
    }
    void add(uint32_t w, char* a, size_t bytes, uint32_t page) {
        uint32_t n = uint32_t(bytes >> 16);
        if (w != what || a != end) {
            flush();
            what = w;
            at = a;
            first = page;
            consecutive = page != ~0u;
            pages = 0;
        } else if (consecutive && page != next) {
            consecutive = false;
        }
        end = a + bytes;
        next = page == ~0u ? ~0u : page + n;
        pages += n;
        any = true;
    }
    void unit(int result, char* a, size_t bytes, uint32_t page1) {
        if (result == kUnitChanged) {
            add(page1 ? XL_MEM_MAPPED : XL_MEM_UNMAPPED, a, bytes, page1 ? page1 - 1 : ~0u);
        } else if (result == kUnitLost) {
            add(XL_MEM_UNMAPPED, a, bytes, ~0u);
        }
    }
    void flush() {
        if (what) {
            note(what, at, consecutive ? first : ~0u, pages);
            if (gpu_range) {
                gpu_lo = !gpu_lo || at < gpu_lo ? at : gpu_lo;
                gpu_hi = end > gpu_hi ? end : gpu_hi;
            }
        }
        what = 0;
    }
};

// A fault in a mappable range is ours to look at in two cases: the access fell into the moment in which a
// mapping call exchanged the view under it (the host cannot exchange a view in one step; the console can): wait
// for that call and try again. Or lazy views are on and this is the first touch: make the view.
// It decides, it does not count: with the stripe held (so no exchange is half done), the host is asked what is at
// the address; only a view whose protection allows the access means "try again". Anything else (nothing mapped,
// a view the title protected itself) goes on to the title's own handlers at once.
inline bool protection_allows(DWORD protect, ULONG_PTR access) {
    if (protect & (PAGE_GUARD | PAGE_NOACCESS)) {
        return false;
    }
    DWORD p = protect & 0xff;
    const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                           PAGE_EXECUTE_WRITECOPY;
    const DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (p & (access == 1 ? writable : readable)) != 0;
}

// A watch lift the host refused is tried again by the retried store (kWatch stays), at most kLiftTries times in a row for
// one 64 KiB on one thread; then kWatch goes and the fault is the title's (audit X4 #7). Per thread: no lock, no
// allocation in the handler. The count is reported by the end line and by the next add (outside the handler).
constexpr uint32_t kLiftTries = 8;
struct LiftRetry {
    uintptr_t at;
    uint32_t tries;
};
thread_local LiftRetry t_lift;
// The stripe wait above which the handler counts a stall (audit X4 #5 / #11): ~20 us.
uint64_t g_stall_ticks = 200;

LONG on_fault_inner(EXCEPTION_POINTERS* x, uint64_t t0) {
    const EXCEPTION_RECORD* record = x->ExceptionRecord;
    const ULONG_PTR access = record->ExceptionInformation[0];
    uintptr_t a = record->ExceptionInformation[1];
    Found f;
    if (!find(a, &f) || !f.mappable || !f.slots || f.host_protect == PAGE_NOACCESS || access == 8) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (access == 1 && f.host_protect == PAGE_READONLY) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    size_t slot = ((a - uintptr_t(f.base)) >> f.unit_shift) << (f.unit_shift - 16);
    SRWLOCK* lock = stripe(a);
    AcquireSRWLockShared(lock);
    const uint64_t t1 = ticks();
    {
        const uint64_t waited = t1 - t0;   // the dispatch and the wait for the stripe (audit X4 #11)
        if (waited > g_stall_ticks) {
            add(g_w.stripe_waits);
            add(g_w.stripe_wait_ticks, waited);
        }
    }
    bool exclusive = false;
    bool live = f.r->gen.load(std::memory_order_acquire) == f.gen;
    uint32_t e = live ? f.slots[slot].load(std::memory_order_acquire) : 0;
    if (live && access == 1) {
        // X4 (15.4 step 1): a write into a watched 64 KiB. Before the VirtualQuery below: no system call but the lift.
        const size_t s64 = (a - uintptr_t(f.base)) >> 16;
        const uint32_t e64 = f.slots[s64].load(std::memory_order_acquire);
        if (e64 & kWatch) {
            LONG result = EXCEPTION_CONTINUE_EXECUTION;
            const uintptr_t at64 = a >> 16 << 16;
            const bool lifted = watch_lift(f, s64, e64, kLiftFault);
            {
                // Audit X4C #8 (e): t1 (entry -> stripe) and t2 (the lift) of watch faults, by thread priority.
                const uint64_t t2 = ticks();
                hist_note(g_wh.stripe, g_wh.stripe_worst, g_wh.stripe_prio, t1 - t0);
                hist_note(g_wh.lift, g_wh.lift_worst, g_wh.lift_prio, t2 - t1);
                const uint64_t ms = g_ticks_per_second / 1000;
                if (t1 - t0 > ms || t2 - t1 > ms) {
                    add(g_wh.slow);
                    if (g_busy_opens.load(std::memory_order_relaxed) > 0) {
                        add(g_wh.slow_busy);
                    }
                }
            }
            if (lifted) {
                if (t_lift.at == at64) {
                    t_lift = {0, 0};
                }
            } else if (t_lift.at != at64) {
                t_lift = {at64, 1};
                add(g_w.lift_retries);
            } else if (++t_lift.tries < kLiftTries) {
                add(g_w.lift_retries);
            } else {
                // given up: the view stays read-only without kWatch; the store is the title's fault (as before X4 #7)
                f.slots[s64].fetch_and(~kWatch, std::memory_order_release);
                t_lift = {0, 0};
                add(g_w.lift_given_up);
                result = EXCEPTION_CONTINUE_SEARCH;
            }
            ReleaseSRWLockShared(lock);
            const uint64_t dt = ticks() - t0;   // from the handler's entry (audit X4 #11)
            add(g_w.handler_ticks, dt);
            uint64_t m = g_w.handler_max.load(std::memory_order_relaxed);
            while (dt > m && !g_w.handler_max.compare_exchange_weak(m, dt, std::memory_order_relaxed)) {
            }
            return result;
        }
    }
    if (!(e & kView) && (e & kLazy) && (e & kIdx) && !(e & kAlias)) {
        ReleaseSRWLockShared(lock);
        // First touch of a lazy mapping: make the view. The host may refuse it for a moment (commit or address-space
        // pressure, measured with an injected failure: the title got an access violation for a page it had mapped),
        // so it is tried a few times, giving the processor away in between without the stripe held; if it still
        // fails, the log says so before the fault goes on to the title.
        DWORD error = 0;
        Mutating busy(true, false);   // a view comes (the audit counts views)
        for (int attempt = 0; attempt < 8; attempt++) {
            if (attempt) {
                Sleep(attempt < 4 ? 0 : 1);
            }
            AcquireSRWLockExclusive(lock);
            live = f.r->gen.load(std::memory_order_acquire) == f.gen;
            e = live ? f.slots[slot].load(std::memory_order_acquire) : 0;
            if (!(!(e & kView) && (e & kLazy) && (e & kIdx) && !(e & kAlias))) {
                exclusive = true;   // made meanwhile, or the mapping changed: decided below as for any fault
                break;
            }
            uint32_t flags = e & kSplit, watched = 0;
            if (materialize(f, f.base + (slot << 16), size_t(1) << f.unit_shift, (e & kIdx) - 1, &flags, &watched)) {
                for (uint32_t i = 1; i < (1u << (f.unit_shift - 16)); i++) {
                    if ((watched >> i) & 1) {
                        f.slots[slot + i].fetch_or(kWatch, std::memory_order_relaxed);
                    }
                }
                f.slots[slot].store(flags | (e & kIdx) | (watched & 1 ? kWatch : 0), std::memory_order_release);
                add(g_n.fault_materialized);
                ReleaseSRWLockExclusive(lock);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            error = GetLastError();
            ReleaseSRWLockExclusive(lock);
        }
        if (!exclusive) {
            if (g_n.fault_view_failed.fetch_add(1, std::memory_order_relaxed) < 16) {
                xl::log("xmem: the view of a lazy mapping at %p could not be made on first touch (error %lu, 8 attempts): the "
                        "access violation goes to the title", reinterpret_cast<void*>(a), error);
            }
            return EXCEPTION_CONTINUE_SEARCH;
        }
    }
    bool again = false;
    if (e & kView) {
        MEMORY_BASIC_INFORMATION info;
        again = VirtualQuery(reinterpret_cast<void*>(a), &info, sizeof info) && info.State == MEM_COMMIT &&
                protection_allows(info.Protect, access);
    }
    if (exclusive) {
        ReleaseSRWLockExclusive(lock);
    } else {
        ReleaseSRWLockShared(lock);
    }
    if (!again) {
        return EXCEPTION_CONTINUE_SEARCH;   // nothing (accessible) is mapped there: the title's own fault, as on the console
    }
    add(g_n.fault_waits);
    return EXCEPTION_CONTINUE_EXECUTION;
}
// The handler keeps the faulting thread's last-error value: its system calls (VirtualProtect, VirtualQuery) must not
// change what the title's code reads after the retried instruction (audit X4 #7).
LONG CALLBACK on_fault(EXCEPTION_POINTERS* x) {
    const EXCEPTION_RECORD* record = x->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const uint64_t t0 = ticks();
    const DWORD error = GetLastError();
    const LONG result = on_fault_inner(x, t0);
    SetLastError(error);
    return result;
}

// Maps (or with pages == null unmaps) `count` units from `address` on; the page numbers were copied out of
// title memory by the caller, so that nothing of the title's is touched under a stripe.
bool map_run(const Found& r, char* address, size_t count, const ULONG_PTR* pages, Runs* runs) {
    std::atomic<uint32_t>* table = r.slots;
    const size_t unit_bytes = size_t(1) << r.unit_shift;
    bool ok = true;
    size_t i = 0;
    const uint32_t pause_after = g_pause_map.load(std::memory_order_relaxed);
    Drops drops;
    while (i < count) {
        char* at = address + i * unit_bytes;
        SRWLOCK* lock;
        uintptr_t window = uintptr_t(at) >> 21;
        if (!lock_live(r, uintptr_t(at), &lock)) {
            add(g_n.map_failures);
            SetLastError(ERROR_INVALID_ADDRESS);   // the range was released meanwhile
            return false;
        }
        bool changed = false;
        do {
            uint32_t page1 = 0;
            if (pages && pages[i]) {
                uint32_t page;
                if (!number_to_page(pages[i], &page)) {
                    add(g_n.map_failures);
                    SetLastError(ERROR_INVALID_PARAMETER);
                    ok = false;
                    i++;
                    continue;
                }
                page1 = page + 1;
            }
            char* unit_at = address + i * unit_bytes;
            int result = set_unit(r, table, size_t(unit_at - r.base) >> 16, page1, drops);
            ok &= result >= 0;
            changed |= result == kUnitChanged || result == kUnitLost;
            runs->unit(result, unit_at, unit_bytes, page1);
            i++;
            if (i == pause_after) {
                test_pause(pause_after);   // the harness only (XL_MEM_TEST_PAUSE_MAP)
            }
        } while (i < count && (uintptr_t(address + i * unit_bytes) >> 21) == window);
        if (changed) {
            r.r->changes.fetch_add(1, std::memory_order_relaxed);   // under the stripe: surely the live range, not a reuse
        }
        ReleaseSRWLockExclusive(lock);
        drops.finish();
    }
    return ok;
}

void log_stats(const char* why);
std::atomic<uint64_t> g_next_log;

// After a mapping call changed something (its range's `changes` went up under the stripe, where the range is known to
// be the live one; here it may be released and its struct reused already).
inline void after_change(const Found&) {
    uint64_t now = GetTickCount64();
    uint64_t next = g_next_log.load(std::memory_order_relaxed);
    if (now >= next && g_next_log.compare_exchange_strong(next, now + 10000, std::memory_order_relaxed)) {
        log_stats("every 10 s of mapping");
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Title memory in use, as the console would count it (the title steers its streaming by it).
std::atomic<uint64_t> g_given_to_system;

// What the title holds of its partition (charged in `charge`): commits, pages not freed, heap blocks.
uint64_t used_now() {
    int64_t used = g_title_bytes.load(std::memory_order_relaxed);
    return uint64_t(used > 0 ? used : 0);
}
void used_changed() {}   // the peak is kept by charge()

// How many bytes of [base, base + size) the host holds committed.
size_t committed_in(char* base, size_t size) {
    size_t total = 0;
    char* at = base;
    while (at < base + size) {
        MEMORY_BASIC_INFORMATION info;
        if (!VirtualQuery(at, &info, sizeof info)) {
            break;
        }
        char* end = static_cast<char*>(info.BaseAddress) + info.RegionSize;
        if (end > base + size) {
            end = base + size;
        }
        if (info.State == MEM_COMMIT) {
            total += size_t(end - at);
        }
        at = end;
    }
    return total;
}

xl_mem_backing g_backing;
std::atomic<bool> g_has_backing;
// The second version (step B): asked first when set. One pair, set before the title allocates (the graphics module
// sets it in D3D12ConfigureVirtualMemoryX); a release always goes to the version that gave the memory (Shape).
xl_mem_backing2 g_backing2;
std::atomic<bool> g_has_backing2;
std::atomic<uint64_t> g_provided_asked, g_provided_given, g_provided_declined;

// Memory of a provider and section pools are both committed whole on the host: the title's commits, decommits and
// protection changes there are book-keeping (commit_map, prot_runs).
inline bool bookkept(Origin o) { return o == kSection || o == kProvided; }

// The addresses the XMEM flags allow: 2..4 GiB for 32-bit graphics memory; else from 4 GiB up to 2^40 (where the
// console keeps all title memory; the title's ray-tracing builder refuses more), or to the bits it names.
void address_limits(uint64_t flags, uintptr_t* lowest, uintptr_t* highest) {
    if ((flags & 7) == 7) {
        *lowest = 0x80000000u;
        *highest = 0xffffffffu;
        return;
    }
    unsigned field = unsigned(flags >> 12) & 7;
    unsigned bits = field ? 47 - field : 40;
    *lowest = 0x100000000ull;
    *highest = (uintptr_t(1) << bits) - 1;
}

PVOID reserve_in(size_t size, DWORD host_type, DWORD host_protect, uintptr_t lowest, uintptr_t highest, size_t align) {
    MEM_ADDRESS_REQUIREMENTS need{};
    need.LowestStartingAddress = reinterpret_cast<PVOID>(lowest);
    need.HighestEndingAddress = reinterpret_cast<PVOID>(highest);
    need.Alignment = align > 65536 ? align : 0;
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &need;
    return pVirtualAlloc2(kProcess, nullptr, size, host_type, host_protect, &parameter, 1);
}

// Graphics ranges never straddle a multiple of 4 GiB (design D14 and X2): a host reserved buffer maps tiles only up
// to 4 GiB (F5), so the GPU side keeps one buffer per 4 GiB of title addresses with offset = the low 32 bits, and a
// range that crosses a boundary would need two. Up to 4 GiB a range goes into the first 4 GiB window (from `lowest`)
// that has room; a larger one starts on a multiple of 4 GiB. Cost: one failed host call per full window, at
// allocation only (the title makes a few dozen such ranges).
constexpr uint64_t k4G = 1ull << 32;

// The title's 2..4 GiB window (its 32-bit graphics memory) while bottom-up ASLR is off for the process (xlaunch turns
// it off so that d3d12_xs can place the write-combined pool's video memory where xmem chose, design 14.7): the host's
// own allocations then start at the bottom of the address space and would grow into that window. Every free stretch of
// it is reserved at load (no commit, address space only) and opened only for a title request there (under a lock, a
// few us; the title makes about 20 such ranges, at start-up).
SRWLOCK g_low_lock = SRWLOCK_INIT;
struct LowExtent { uintptr_t begin, end; };
LowExtent g_low_fence[64];
uint32_t g_low_fences;
bool g_low_fenced;
uint64_t g_low_fence_bytes;
void low_fence_build() {   // under g_low_lock (or at load)
    g_low_fence_bytes = 0;
    for (uintptr_t at = 0x80000000u; at < k4G && g_low_fences < 64;) {
        MEMORY_BASIC_INFORMATION m;
        if (!VirtualQuery(reinterpret_cast<void*>(at), &m, sizeof m)) {
            break;
        }
        const uintptr_t lo = uintptr_t(m.BaseAddress), hi = lo + m.RegionSize;
        if (m.State == MEM_FREE) {
            const uintptr_t a = ((lo > at ? lo : at) + 65535) & ~uintptr_t(65535);
            const uintptr_t e = (hi < k4G ? hi : uintptr_t(k4G)) & ~uintptr_t(65535);
            if (e > a) {
                if (pVirtualAlloc2(kProcess, reinterpret_cast<void*>(a), e - a, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                   PAGE_NOACCESS, nullptr, 0)) {
                    g_low_fence[g_low_fences++] = {a, e};
                    g_low_fence_bytes += e - a;
                }
            }
        }
        at = hi > at ? hi : at + 0x10000;
    }
}
// Carve only this request. The SDK provider and the driver's allocator can reserve VA
// on other threads without taking g_low_lock. Releasing the entire fence for each
// XMemVirtualAlloc allowed them to claim the rest of the title's window.
void* low_fence_take(size_t size, size_t align, DWORD type, DWORD protect) {
    align = std::max<size_t>(align, 65536);
    const size_t span = (size + 65535) & ~size_t(65535);
    if (!span || span > k4G / 2) return nullptr;
    for (uint32_t i = 0; i < g_low_fences; ++i) {
        auto& extent = g_low_fence[i];
        const uintptr_t at = (extent.begin + align - 1) & ~(uintptr_t(align) - 1);
        if (at > extent.end || span > extent.end - at) continue;
        void* place = reinterpret_cast<void*>(at);
        if (at != extent.begin) {
            if (g_low_fences == _countof(g_low_fence) ||
                !pVirtualFree(reinterpret_cast<void*>(extent.begin), at - extent.begin,
                              MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) continue;
            g_low_fence[g_low_fences++] = {extent.begin, at};
            extent.begin = at;
        }
        if (at + span < extent.end) {
            if (!pVirtualFree(place, span, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) continue;
            extent.begin += span;
        } else {
            extent = g_low_fence[--g_low_fences];
        }
        g_low_fence_bytes -= span;
        if (size == span && type == (MEM_RESERVE | MEM_RESERVE_PLACEHOLDER)) return place;
        // Some private allocation types cannot replace a placeholder (write watch,
        // large pages, reserve-only). Only this slice can race a fixed-address claim.
        if (!pVirtualFree(place, 0, MEM_RELEASE)) return nullptr;
        return pVirtualAlloc2(kProcess, place, size, type, protect, nullptr, 0);
    }
    return nullptr;
}
void low_fence_start() {
    PROCESS_MITIGATION_ASLR_POLICY aslr{};
    if (!env_number(L"GULFSTREAM_XMEM_LOW_FENCE", 1) ||
        !GetProcessMitigationPolicy(GetCurrentProcess(), ProcessASLRPolicy, &aslr, sizeof aslr) || aslr.EnableBottomUpRandomization) {
        return;   // bottom-up randomised: host allocations start far above 4 GiB, the window stays free by itself
    }
    low_fence_build();
    g_low_fenced = true;
    if (g_low_fence_bytes < (1ull << 30)) {   // what holds the window already (for the log)
        for (uintptr_t at = 0x80000000u; at < k4G;) {
            MEMORY_BASIC_INFORMATION m;
            if (!VirtualQuery(reinterpret_cast<void*>(at), &m, sizeof m)) {
                break;
            }
            if (m.State != MEM_FREE && uintptr_t(m.BaseAddress) + m.RegionSize > at) {
                xl::log("xmem: in the 2..4 GiB window at load: %p + %.1f MiB, state %#lx type %#lx", m.BaseAddress,
                        double(m.RegionSize) / 1048576.0, m.State, m.Type);
            }
            at = uintptr_t(m.BaseAddress) + m.RegionSize;
        }
    }
    xl::log("xmem: bottom-up ASLR is off for this process: the title's 2..4 GiB window is held free (%u stretches, %.0f MiB) for "
            "its 32-bit graphics memory", g_low_fences, double(g_low_fence_bytes) / 1048576.0);
}

PVOID reserve_host_open(size_t size, DWORD host_type, DWORD host_protect, uintptr_t lowest, uintptr_t highest, size_t align,
                        bool graphics);
PVOID reserve_host(size_t size, DWORD host_type, DWORD host_protect, uintptr_t lowest, uintptr_t highest, size_t align,
                   bool graphics = false) {
    if (!g_low_fenced || lowest >= k4G) {
        return reserve_host_open(size, host_type, host_protect, lowest, highest, align, graphics);
    }
    AcquireSRWLockExclusive(&g_low_lock);
    // First reuse previously released title addresses. This also lets the section
    // claim the VA just returned by a backing provider that declined the request.
    PVOID at = reserve_in(size, host_type, host_protect, lowest, highest, align);
    if (!at && lowest == 0x80000000u && highest == 0xffffffffu) {
        at = low_fence_take(size, align, host_type, host_protect);
        if (!at) at = reserve_in(size, host_type, host_protect, 0x10000, highest, align);
    }
    ReleaseSRWLockExclusive(&g_low_lock);
    return at;
}
PVOID reserve_host_open(size_t size, DWORD host_type, DWORD host_protect, uintptr_t lowest, uintptr_t highest, size_t align,
                        bool graphics) {
    PVOID at = nullptr;
    if (graphics && g_set.place_4g && lowest >= k4G) {
        if (size > k4G) {
            at = reserve_in(size, host_type, host_protect, lowest, highest, k4G);
        } else {
            for (uint64_t w = lowest & ~(k4G - 1); !at && w + size - 1 <= highest; w += k4G) {
                uintptr_t lo = w < lowest ? lowest : uintptr_t(w);
                uintptr_t hi = w + k4G - 1 < highest ? uintptr_t(w + k4G - 1) : highest;
                if (hi - lo + 1 >= size) {
                    at = reserve_in(size, host_type, host_protect, lo, hi, align);
                }
            }
        }
        if (at) {
            return at;
        }
        xl::log("xmem: no 4 GiB window has room for %zu MiB of graphics memory: placed where the host can", size >> 20);
    }
    at = reserve_in(size, host_type, host_protect, lowest, highest, align);
    if (!at && lowest == 0x80000000u) {   // 2..4 GiB is taken: anywhere below 4 GiB
        at = reserve_in(size, host_type, host_protect, 0x10000, highest, align);
    }
    return at;
}

// Step B (design D5): a committed graphics range offered to the second-version provider. xmem's own placement rules
// pick the address (a reservation made and given back at once), the provider is asked to put its memory there; what it
// returns must lie inside the title's limits, be 64 KiB aligned and (up to 4 GiB) not cross a multiple of 4 GiB, else it
// is given back and the range is xmem's own. Cost: one reservation and one release (a few us) per offer; the provider's
// own work (a heap of video memory and its mapping) is the provider's and is measured there.
void* provide2(size_t bytes, uint64_t flags, uint32_t protect, uint32_t kind, uint32_t cls, uintptr_t lowest, uintptr_t highest,
               size_t unit, uint8_t* provided) {
    *provided = 0;
    g_provided_asked.fetch_add(1, std::memory_order_relaxed);
    // The provider's video memory is mapped by the kernel in 2 MiB units: the place is chosen for that size.
    void* at = reserve_host((bytes + 0x1FFFFF) & ~size_t(0x1FFFFF), MEM_RESERVE, PAGE_NOACCESS, lowest, highest, unit, true);
    if (at) {
        pVirtualFree(at, 0, MEM_RELEASE);
    }
    uint32_t bits = 0;
    void* p = g_backing2.allocate(g_backing2.context, bytes, flags, protect, kind, cls, at, lowest, highest, &bits);
    if (!p) {
        g_provided_declined.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const uintptr_t a = uintptr_t(p);
    const bool inside = a >= lowest && a + bytes - 1 <= highest && !(a & 0xffff) &&
                        (bytes > k4G || (a >> 32) == ((a + bytes - 1) >> 32));
    if (!inside) {
        static std::atomic<uint64_t> said;
        if (say(said)) {
            xl::log("xmem: the backing provider gave %p + %#zx outside the title's limits %#llx..%#llx (or across 4 GiB): given back, "
                    "the range is xmem's own%s", p, bytes, (unsigned long long)lowest, (unsigned long long)highest, said_last(said));
        }
        g_backing2.release(g_backing2.context, p, bytes);
        g_provided_declined.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    g_provided_given.fetch_add(1, std::memory_order_relaxed);
    *provided = uint8_t(bits);
    return p;
}

// A SHARED_* pool as one page-file section and one view of it (design X1): the graphics module can open the section
// as a host heap (one region, no buffer straddles two) and the CPU view stays protectable, which pinned private
// memory is not (F9). The view is made in place of a placeholder at the address the rules above pick. Sections up to
// 3 GiB open as heaps (F9); a larger pool stays private (logged). Null if the host refuses; the caller falls back.
constexpr size_t kSectionMax = size_t(3) << 30;
PVOID section_alloc(size_t bytes, char* want, DWORD host_protect, uintptr_t lowest, uintptr_t highest, size_t align, HANDLE* section) {
    *section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, DWORD(uint64_t(bytes) >> 32), DWORD(bytes),
                                  nullptr);
    if (!*section) {
        return nullptr;
    }
    const DWORD type = MEM_RESERVE | MEM_RESERVE_PLACEHOLDER;
    PVOID place = want ? pVirtualAlloc2(kProcess, want, bytes, type, PAGE_NOACCESS, nullptr, 0)
                       : reserve_host(bytes, type, PAGE_NOACCESS, lowest, highest, align, true);
    PVOID view = place ? pMapViewOfFile3(*section, kProcess, place, 0, bytes, MEM_REPLACE_PLACEHOLDER, host_protect, nullptr, 0) : nullptr;
    if (!view) {
        DWORD error = GetLastError();
        if (place) {
            pVirtualFree(place, 0, MEM_RELEASE);
        }
        CloseHandle(*section);
        *section = nullptr;
        SetLastError(error);
    }
    return view;
}

// Releases a whole range, whatever it is made of. First it leaves the directory (no new lookups find it, copies
// of it are stale); then every stripe is passed once, so no mapping call is still at work on it; only then is it
// taken apart. False if another thread released it first.
enum Give { kGiveBack, kToPlaceholder };
BOOL release_range(const Found& f, Give how = kGiveBack) {
    Range* r = f.r;
    if (!range_remove(f)) {
        SetLastError(ERROR_INVALID_ADDRESS);
        return FALSE;
    }
    // Out of the directory, memory still there: the graphics module lets go of it now (invariant I3).
    emit_range(XL_MEM_RANGE_RELEASING, f, r);
    char* base = f.base;
    size_t size = f.size;
    BOOL ok = TRUE;
    std::atomic<uint32_t>* table = r->slots.load(std::memory_order_acquire);
    if (table) {
        table_barrier(f);
    }
    Found mine = f;
    mine.slots = table;
    if (f.origin == kPlaceholders) {
        const size_t unit_slots = size_t(1) << (f.unit_shift - 16);
        for (size_t slot = 0; table && slot < (size >> 16); slot += unit_slots) {
            if (table[slot].load(std::memory_order_relaxed) & kIdx) {
                SRWLOCK* lock = stripe(uintptr_t(base) + (slot << 16));
                Drops drops;
                AcquireSRWLockExclusive(lock);
                (void)set_unit(mine, table, slot, 0, drops);
                ReleaseSRWLockExclusive(lock);
                drops.finish();
            }
        }
        if (how == kToPlaceholder) {
            // A piece of the title's placeholder goes back to being one placeholder (the units were cut out of it).
            MEMORY_BASIC_INFORMATION info;
            if (VirtualQuery(base, &info, sizeof info) && info.RegionSize < size) {
                ok = pVirtualFree(base, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
            }
        } else {
            for (char* at = base; at < base + size;) {   // the placeholder is in pieces by now: each goes on its own
                MEMORY_BASIC_INFORMATION info;
                if (!VirtualQuery(at, &info, sizeof info)) {
                    break;
                }
                ok &= pVirtualFree(at, 0, MEM_RELEASE);
                at = static_cast<char*>(info.BaseAddress) + info.RegionSize;
            }
        }
    } else {
        // A commit or a pin that checked the generation before the bump is done now (both check it under this
        // lock); the pin goes here, under the lock, so that a set_pinned(true) racing the release cannot leave its
        // bytes behind (audit 3 #4). Only section ranges (this branch) can be pinned.
        AcquireSRWLockExclusive(&r->split_lock);
        const bool was_pinned = r->pinned.exchange(false);
        ReleaseSRWLockExclusive(&r->split_lock);
        if (was_pinned) {
            g_n.pinned_bytes.fetch_sub(int64_t(f.size), std::memory_order_relaxed);
        }
        int64_t committed = r->committed.load(std::memory_order_relaxed);
        committed_changed(r, f, -committed);
        uncharge(uint64_t(committed > 0 ? committed : 0));
        if (how == kToPlaceholder) {
            // A replaced piece of the title's placeholder (host memory) becomes a placeholder of the title's again.
            ok = pVirtualFree(base, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
            if (!ok) {
                static std::atomic<uint64_t> said;
                if (say(said)) {
                    xl::log("xmem: the host refused to turn the piece %p + %#zx back into a placeholder (error %lu); it has left the "
                            "books (its range is gone, its RELEASING was sent)%s", base, size, GetLastError(), said_last(said));
                }
            }
        } else if (f.origin == kProvided) {
            // RELEASING was sent above: the provider's module has let go of the range; now its memory goes back.
            if (f.provider == 2) {
                g_backing2.release(g_backing2.context, base, size);
            } else {
                g_backing.release(g_backing.context, base, size);
            }
            g_led[kLedHomeProvided].drop(int64_t(size));
        } else if (f.origin == kSection) {
            g_led[kLedHomeSection].drop(int64_t(size));
            if (unmap_view(base, 0)) {   // the view (and with it the address space) goes ...
                CloseHandle(f.section);  // ... then the section: its commit and RAM go back
            } else {
                // The host still holds it (a heap over it is not destroyed yet): the range is gone from the books, its
                // memory is a zombie view the governor retries (audit gpumem #4). The title's release succeeded.
                zombie_view_add(base, 0, kViewSection, 0, f.section, size);
            }
        } else {
            ok = pVirtualFree(base, 0, MEM_RELEASE);
        }
        if (r->prot_runs) {   // the same: read and written under split_lock with the generation checked
            g_led[kLedCommitMaps].drop(int64_t(r->prot_cap * sizeof(Range::ProtRun)));
            HeapFree(GetProcessHeap(), 0, r->prot_runs);
            r->prot_runs = nullptr;
            r->prot_count = r->prot_cap = 0;
        }
        if (f.commit_map) {   // nobody reads it any more: readers take split_lock and check the generation
            pVirtualFree(f.commit_map, 0, MEM_RELEASE);
            g_led[kLedCommitMaps].drop(int64_t(f.map_bytes));
        }
    }
    drop_table(table, size, r->table_bytes);   // after the stripe barrier: no mapping call writes it any more
    range_recycle(r);
    range_home_unref(f.home);   // pages stored there keep it until they are freed
    note(XL_MEM_RELEASED, base, ~0u, size >> 16);
    XL_TRACE("RELEASE %p %zx cls %s -> %d", base, size, kClassNames[f.cls], ok);
    return ok;
}

// The title frees what XMemVirtualAlloc gave with the host's VirtualFree: its import is pointed here, so that a
// reservation full of views can be released, a provider's memory goes back to the provider, and the count of
// title memory stays right. Anything that is not ours goes to the host untouched.
BOOL WINAPI title_VirtualFree(LPVOID address, SIZE_T size, DWORD type) {
    Found f;
    if (!find(address, &f)) {
        return pVirtualFree(address, size, type);
    }
    Mutating busy;
    add(g_n.vfree_calls);
    if (type & MEM_RELEASE) {
        if ((type & MEM_PRESERVE_PLACEHOLDER) && f.from_placeholder && address == f.base && size == f.size) {
            // A piece of the title's placeholder becomes a placeholder again: no range is there any more. The host
            // gives the memory back inside release_range, after RELEASING (audit 3 #1: it was gone before).
            return release_range(f, kToPlaceholder);
        }
        if (address != f.base || (type & (MEM_COALESCE_PLACEHOLDERS | MEM_PRESERVE_PLACEHOLDER))) {
            return pVirtualFree(address, size, type);   // a cut of the title's own placeholder, or the host's to refuse
        }
        return release_range(f);
    }
    if (!(type & MEM_DECOMMIT)) {
        return pVirtualFree(address, size, type);
    }
    char* base = static_cast<char*>(address);
    if (!size) {
        if (base != f.base) {
            SetLastError(ERROR_INVALID_ADDRESS);   // as the host answers: size 0 means "all", from the base only
            return FALSE;
        }
        size = f.size;
    }
    if (f.mappable) {   // "decommit" of mapped pages: the same as mapping nothing there
        if (size > f.size || size_t(base - f.base) > f.size - size) {
            SetLastError(ERROR_INVALID_ADDRESS);   // past the end of the reservation: the host refuses that too
            return FALSE;
        }
        size_t unit_bytes = size_t(1) << f.unit_shift;
        char* from = f.base + (size_t(base - f.base) & ~(unit_bytes - 1));
        size_t count = size_t(base + size - from + unit_bytes - 1) >> f.unit_shift;
        Runs runs(f);
        map_run(f, from, count, nullptr, &runs);
        runs.flush();
        runs.emit();
        if (runs.any) {
            after_change(f);
        }
        return TRUE;
    }
    if (f.origin == kProvided && !f.commit_map) {
        return TRUE;   // a provider's memory (first version: no books) stays whole until released
    }
    if (size > f.size || size_t(base - f.base) > f.size - size) {
        SetLastError(ERROR_INVALID_ADDRESS);   // past the end of the range: the host refuses that too
        return FALSE;
    }
    AcquireSRWLockExclusive(&f.r->split_lock);
    if (f.r->gen.load(std::memory_order_acquire) != f.gen) {
        ReleaseSRWLockExclusive(&f.r->split_lock);
        SetLastError(ERROR_INVALID_ADDRESS);   // released meanwhile
        return FALSE;
    }
    if (bookkept(f.origin)) {
        // The host cannot decommit pages of a view (and the graphics module may have the section open as a heap; a
        // provider's memory is video memory the title's decommit must not take away either):
        // the title's decommit is book-keeping (design D4.4). Its pages (of the range's size) count as given back;
        // the memory stays, a later commit finds it as it was. Decided (audit 3 #10) after the SDK's reference page of
        // XMemVirtualAlloc: unlike VirtualAlloc it promises neither zeroed memory nor the old contents (the title
        // partition does not zero pages at all, system-memory-working.md), so a recommit is not zeroed here: no cost.
        size_t lo = size_t(base - f.base) >> f.map_shift << f.map_shift;
        int64_t gone = map_mark(f, lo, size_t(base - f.base) + size, false);
        committed_changed(f.r, f, -gone);
        ReleaseSRWLockExclusive(&f.r->split_lock);
        uncharge(uint64_t(gone));
        add(g_n.decommits_kept);
        note(XL_MEM_RELEASED, base, ~0u, size >> 16);
        XL_TRACE("DECOMMIT %p %zx (section: book-keeping, %lld bytes)", base, size, (long long)gone);
        return TRUE;
    }
    size_t before = committed_in(base, size);
    BOOL ok = pVirtualFree(base, size, MEM_DECOMMIT);
    if (ok) {
        committed_changed(f.r, f, -int64_t(before));
    }
    ReleaseSRWLockExclusive(&f.r->split_lock);
    if (ok) {
        uncharge(before);
        XL_TRACE("DECOMMIT %p %zx (%zu bytes)", base, size, before);
        note(XL_MEM_RELEASED, base, ~0u, size >> 16);
    }
    return ok;
}

// The title's VirtualProtect (its import is pointed here where it has one): inside a section range that is pinned, or
// that has recorded protections already, the change is book-keeping (see prot_set); everything else goes to the host.
// `*old` is the recorded protection of the first page, else the host's protection of the range.
// X4 (15.5, the title-protect rule), in two passes under each 2 MiB window's stripe (exclusive):
//   before the host's call: a watched view under it counts as written and gets its protection back (so that a refused
//          host call cannot leave a read-only view nobody lifts; deviation 7);
//   after the host's call, only if it succeeded (audit X4 #8): every view the call covers gets kTitleProt until it goes
//          (never armed again). A view an armer protected between the passes (kWatch again) is given the title's new
//          protection over the part the call covered and the title's range protection elsewhere, and counts as written:
//          whichever came first, the arm or the host's call, the view ends with the title's protection.
void title_protects(const Found& f, char* at, size_t size, bool after, DWORD protect) {
    char* end = at + size < f.base + f.size && at + size > at ? at + size : f.base + f.size;
    size_t s = size_t(at - f.base) >> 16;
    const size_t last = size_t(end - 1 - f.base) >> 16;
    while (s <= last) {
        const size_t window_end = size_t(((((uintptr_t(f.base) >> 16) + s) >> 5) + 1) << 5) - (uintptr_t(f.base) >> 16);
        const size_t to = window_end <= last + 1 ? window_end : last + 1;
        SRWLOCK* lock;
        if (!lock_live(f, uintptr_t(f.base) + (s << 16), &lock)) {
            return;   // released meanwhile: the host answers
        }
        for (size_t k = s; k < to; k++) {
            const size_t head = k >> (f.unit_shift - 16) << (f.unit_shift - 16);
            if (!(f.slots[head].load(std::memory_order_acquire) & kView)) {
                continue;
            }
            const uint32_t e = f.slots[k].load(std::memory_order_acquire);
            if (!after) {
                if (e & kWatch) {
                    watch_lift(f, k, e, kLiftTitle);
                }
                continue;
            }
            if (e & kWatch) {   // armed between the passes: the title's protection wins
                char* v = f.base + (k << 16);
                char* lo = at > v ? at : v;
                char* hi = end < v + kPage ? end : v + kPage;
                lo = reinterpret_cast<char*>(uintptr_t(lo) & ~uintptr_t(4095));
                if (watch_lift(f, k, e, kLiftTitle) && protect) {
                    DWORD old;
                    VirtualProtect(lo, size_t(hi - lo), protect, &old);
                }
            }
            if (!(e & kTitleProt)) {
                f.slots[k].fetch_or(kTitleProt, std::memory_order_release);
                add(g_w.title_views);
            }
        }
        ReleaseSRWLockExclusive(lock);
        s = to;
    }
}

// The title's protection as the host gets it: without the GPU's bits, uncached and write-combine, as virtual_alloc
// does for its allocations (2026-12-02; XCL found the same in its own layer, 5f3e7250, no code taken): passed on, the
// host makes the pages uncached or write-combined and every CPU read of them crawls (texture uploads, the title's own
// scans). Unchanged when it has none of those bits (the common case: one test). The books keep the title's value.
std::atomic<uint64_t> g_title_protect_uncached;   // the title's VirtualProtect calls with PAGE_NOCACHE / WRITECOMBINE
DWORD host_protect_of(DWORD protect) {
    if (!(protect & ~DWORD(0xff | PAGE_GUARD))) {
        return protect;
    }
    if (protect & (PAGE_NOCACHE | PAGE_WRITECOMBINE)) {
        g_title_protect_uncached.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_set.protect_raw) {
        return protect;
    }
    const DWORD host = protect & 0x1ff;   // (PAGE_NOCACHE 0x200 and PAGE_WRITECOMBINE 0x400 are above it)
    return (host & 0xff) ? host : PAGE_NOACCESS;
}

BOOL WINAPI title_VirtualProtect(LPVOID address, SIZE_T size, DWORD protect, PDWORD old) {
    const DWORD host = host_protect_of(protect);
    Found f;
    const bool found = find(address, &f);
    if (found && f.mappable && f.slots && size && size_t(static_cast<char*>(address) - f.base) < f.size) {
        title_protects(f, static_cast<char*>(address), size, false, host);
        const BOOL ok = VirtualProtect(address, size, host, old);
        if (ok) {
            const DWORD error = GetLastError();
            title_protects(f, static_cast<char*>(address), size, true, host);
            SetLastError(error);
        }
        return ok;
    }
    if (!found) {
        // Not xmem's memory (the title's image, stacks): the title's value unchanged, as before 2026-12-02 (bits such as
        // PAGE_TARGETS_INVALID / _NO_UPDATE would be lost by the strip; drainfix audit N5).
        return VirtualProtect(address, size, protect, old);
    }
    if (!bookkept(f.origin) || (f.origin == kProvided && !f.commit_map)) {
        return VirtualProtect(address, size, host, old);
    }
    char* at = static_cast<char*>(address);
    if (!old || !size || size > f.size || size_t(at - f.base) > f.size - size) {
        return VirtualProtect(address, size, host, old);   // the host's answer to a malformed call
    }
    AcquireSRWLockExclusive(&f.r->split_lock);
    if (f.r->gen.load(std::memory_order_acquire) != f.gen) {
        ReleaseSRWLockExclusive(&f.r->split_lock);
        SetLastError(ERROR_INVALID_ADDRESS);   // released meanwhile
        return FALSE;
    }
    if (f.origin == kSection && !f.r->pinned.load(std::memory_order_relaxed) && !f.r->prot_runs) {
        ReleaseSRWLockExclusive(&f.r->split_lock);
        return VirtualProtect(address, size, host, old);   // not opened as a heap: the host's view takes it
    }
    // A provider's memory (a mapped heap of video memory): never protected on the host (NO_PROTECT), always books.
    uint32_t lo = uint32_t(size_t(at - f.base) >> 12), hi = uint32_t((size_t(at - f.base) + size + 4095) >> 12), next;
    uint32_t was = prot_get(f.r, lo, &next);
    bool ok = prot_set(f.r, lo, hi, protect == f.host_protect || protect == f.protect ? 0 : protect);
    ReleaseSRWLockExclusive(&f.r->split_lock);
    if (!ok) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    *old = was ? was : f.host_protect;
    static std::atomic<uint64_t> said;
    if (say(said, 4)) {
        xl::log("xmem: VirtualProtect(%p, %#zx, %#lx) in a pinned pool: book-keeping (the host's view keeps its protection)%s", address,
                size, protect, said_last(said, 4));
    }
    XL_TRACE("PROTECT %p %zx %lx (book-keeping)", address, size, protect);
    return TRUE;
}

// Points every import of `name` (by name) in `module`'s import table at `replacement`; `from`: only imports from that
// DLL (null: any). What was there is kept, so that unpatch_imports can put it back when this module is unloaded.
// The title's VirtualFree / VirtualProtect are patched in the executable only (a DLL of the title's that frees XMem
// memory with the host's VirtualFree is not seen); kernel reads are patched lower, in kernelbase.dll (below).
struct Patched {
    ULONG_PTR* slot;
    ULONG_PTR original;
};
Patched g_patched[16];
int g_patched_count;
PVOID g_fault_handler;

int patch_import(HMODULE module, const char* from, const char* name, void* replacement) {
    char* image = reinterpret_cast<char*>(module);
    if (!image) {
        return 0;
    }
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) {
        return 0;
    }
    int patched = 0;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(image + dir.VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk || (from && _stricmp(image + d->Name, from))) {
            continue;
        }
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(image + d->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(image + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) {
                continue;
            }
            auto* by_name = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(image + names->u1.AddressOfData);
            if (strcmp(by_name->Name, name)) {
                continue;
            }
            DWORD old;
            if (g_patched_count < 16 && VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                g_patched[g_patched_count++] = {reinterpret_cast<ULONG_PTR*>(&slots->u1.Function), slots->u1.Function};
                InterlockedExchangePointer(reinterpret_cast<void**>(&slots->u1.Function), replacement);
                VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
                patched++;
            }
        }
    }
    return patched;
}

// X4 D22 after audit X4 #3: the lowest common door of user-mode reads into a buffer is ntdll's NtReadFile /
// NtReadFileScatter. On this host (Windows 11 build 26300, dumpbin /imports) kernelbase.dll imports both by name from
// ntdll.dll (ReadFile, ReadFileEx, ReadFileScatter of every module reach them there: kernel32's are forwarders to
// kernelbase, the C runtime's fread calls ReadFile), and kernel32.dll imports NtReadFile itself too; so both import
// tables are patched, once, for the whole process. Not seen: code that calls ntdll directly (mswsock's socket reads,
// IoRing), and socket receives (AFD by NtDeviceIoControlFile): 15.5. The host's functions are taken from ntdll by name.
using NtReadFileFn = LONG(NTAPI*)(HANDLE, HANDLE, void*, void*, void*, void*, ULONG, LARGE_INTEGER*, ULONG*);
using NtReadFileScatterFn = LONG(NTAPI*)(HANDLE, HANDLE, void*, void*, void*, FILE_SEGMENT_ELEMENT*, ULONG, LARGE_INTEGER*, ULONG*);
NtReadFileFn g_NtReadFile;
NtReadFileScatterFn g_NtReadFileScatter;
constexpr LONG kStatusPending = 0x103;

LONG NTAPI hook_NtReadFile(HANDLE file, HANDLE event, void* apc, void* context, void* iosb, void* buffer, ULONG length,
                           LARGE_INTEGER* offset, ULONG* key) {
    KernelWrite kw;
    if (buffer && length) {
        kernel_write_begin(buffer, length, &kw);
    }
    XL_TRACE("READ_BEGIN %p %lu physical %u pieces %zu", buffer, length, kw.n ? kw.p[0].page : ~0u, kw.n);
    const LONG status = g_NtReadFile(file, event, apc, context, iosb, buffer, length, offset, key);
    if (kw.n || g_trace_on.load(std::memory_order_relaxed)) {
        const DWORD error = GetLastError();
        if (kw.n) kernel_write_end(kw, status == kStatusPending);
        XL_TRACE("READ_RETURN %p %lu status %lx", buffer, length, status);
        SetLastError(error);
    }
    return status;
}
LONG NTAPI hook_NtReadFileScatter(HANDLE file, HANDLE event, void* apc, void* context, void* iosb, FILE_SEGMENT_ELEMENT* segments,
                                  ULONG length, LARGE_INTEGER* offset, ULONG* key) {
    KernelWrite kw;
    if (segments && length) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);   // segments are one system page each
        for (ULONG i = 0; i < (length + si.dwPageSize - 1) / si.dwPageSize; i++) {
            if (segments[i].Buffer) {
                kernel_write_begin(segments[i].Buffer, si.dwPageSize, &kw);
            }
        }
    }
    const LONG status = g_NtReadFileScatter(file, event, apc, context, iosb, segments, length, offset, key);
    if (kw.n) {
        const DWORD error = GetLastError();
        kernel_write_end(kw, status == kStatusPending);
        SetLastError(error);
    }
    return status;
}
// Patches both doors in kernelbase.dll and kernel32.dll; the number of import slots changed.
int patch_kernel_reads() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    g_NtReadFile = reinterpret_cast<NtReadFileFn>(GetProcAddress(ntdll, "NtReadFile"));
    g_NtReadFileScatter = reinterpret_cast<NtReadFileScatterFn>(GetProcAddress(ntdll, "NtReadFileScatter"));
    if (!g_NtReadFile || !g_NtReadFileScatter) {
        return 0;
    }
    int n = 0;
    static const wchar_t* const modules[] = {L"kernelbase.dll", L"kernel32.dll"};
    for (const wchar_t* m : modules) {
        HMODULE module = GetModuleHandleW(m);
        n += patch_import(module, "ntdll.dll", "NtReadFile", reinterpret_cast<void*>(hook_NtReadFile));
        n += patch_import(module, "ntdll.dll", "NtReadFileScatter", reinterpret_cast<void*>(hook_NtReadFileScatter));
    }
    return n;
}

void unpatch_imports() {
    for (int i = 0; i < g_patched_count; i++) {
        DWORD old;
        if (VirtualProtect(g_patched[i].slot, sizeof(void*), PAGE_READWRITE, &old)) {
            *g_patched[i].slot = g_patched[i].original;
            VirtualProtect(g_patched[i].slot, sizeof(void*), old, &old);
        }
    }
    g_patched_count = 0;
}

void log_stats(const char* why) {
    xl_mem_stats s;
    xl_mem_get_stats(&s);
    xl::log("xmem (%s): pages %llu (%llu MiB; peak %llu MiB) in %llu chunks (%llu MiB committed; %llu free pages "
            "held, %llu freed-but-mapped) | private %llu MiB | views %llu | map calls %llu: pages mapped %llu, "
            "unmapped %llu, replaced %llu, same %llu, lazy %llu; host calls map %llu unmap %llu split %llu = "
            "%.1f ms | alias calls %llu (%llu pages) | faults waited %llu, views made on touch %llu | ranges %llu, "
            "tables %llu KiB (+%llu KiB kept for reuse), journal %llu | holds %llu now (%llu calls)",
            why, s.physical_pages_now, s.physical_pages_now >> 4, s.physical_pages_peak >> 4, s.physical_chunks_now,
            s.physical_chunks_now * 2, s.physical_pages_held, s.physical_pages_zombie, s.private_bytes_now >> 20, s.views_now,
            s.map_calls, s.map_pages, s.unmap_pages, s.replace_pages, s.same_pages, s.lazy_pages, s.host_map, s.host_unmap,
            s.host_split, double(s.host_ns) / 1e6, s.alias_calls, s.alias_pages, s.fault_waits, s.fault_materialized,
            s.ranges_now, s.table_bytes >> 10, s.table_bytes_cached >> 10, s.journal_sequence, s.holds_now, s.hold_calls);
    xl::log("xmem (%s): homes: page groups %llu now (%llu made, %llu refused, %llu split in half after a refusal, %llu not "
            "tried for want of a home id), range homes %llu now, pages "
            "stored by address %llu (%llu adopted at their first mapping, %llu mapped into a range home's range when not fresh); "
            "mapping events %llu | the title's protection changes with PAGE_NOCACHE / PAGE_WRITECOMBINE %llu (passed on "
            "without them)",
            why, s.groups_now, s.groups_made, s.group_failures, s.group_splits, s.group_no_home, s.range_homes_now, s.pages_homed, s.adopted, s.adopt_refused,
            s.map_events, s.title_protect_uncached);
}

// ---------------------------------------------------------------------------------------------------------------
// The default allocator's heaps (XMemAllocDefault): one host heap for cacheable memory, one per graphics memory
// type for blocks up to 128 KiB. Larger, aligned to 64 KiB or more, physical or 32-bit: XMemVirtualAlloc.
// Cost: what the host's heaps cost; nothing is committed ahead.
HANDLE g_heaps[16];
SRWLOCK g_heaps_lock = SRWLOCK_INIT;
PXMEM_ALLOCATION_HOOKS g_title_hooks;   // the title's own allocator, if its executable exports one

HANDLE heap_of(unsigned memory_type) {
    HANDLE heap = g_heaps[memory_type];
    if (heap) {
        return heap;
    }
    AcquireSRWLockExclusive(&g_heaps_lock);
    if (!g_heaps[memory_type]) {
        g_heaps[memory_type] = memory_type ? HeapCreate(0, 0, 0) : GetProcessHeap();
        if (memory_type) {
            xl::log("xmem: TODO the default allocator's heap for memory type %u is a plain host heap: its blocks "
                    "are not a range that xl_mem_query knows (no GPU kind). Only blocks <= 128 KiB live there.",
                    memory_type);
        }
    }
    heap = g_heaps[memory_type];
    ReleaseSRWLockExclusive(&g_heaps_lock);
    return heap;
}

// Protection and flags of the default allocator's memory types, as the SDK's graphics memory overview gives them.
void memory_type_traits(unsigned memory_type, uint64_t* flags, DWORD* protect) {
    static const DWORD protections[16] = {
        PAGE_READWRITE,                                              // 0 heap, cacheable
        PAGE_READWRITE | PAGE_WRITECOMBINE | 0x2000,                 // 1 graphics, write-combined
        PAGE_READWRITE | PAGE_WRITECOMBINE | 0x1000,                 // 2 graphics, write-combined, GPU read-only
        PAGE_READWRITE | 0x20000 | 0x2000,                           // 3 graphics, cacheable (coherent)
        PAGE_READWRITE | 0x1000,                                     // 4 graphics, cacheable, non-coherent, GPU r/o
        PAGE_READWRITE | PAGE_WRITECOMBINE | 0x10000 | 0x40000,      // 5 command buffer, write-combined
        PAGE_READWRITE | 0x10000 | 0x40000 | 0x20000,                // 6 command buffer, cacheable
        PAGE_READWRITE,                                              // 7 physical, cacheable
        PAGE_READWRITE | PAGE_WRITECOMBINE,                          // 8 physical, write-combined
        PAGE_READWRITE | PAGE_NOCACHE,                               // 9 physical, uncached
        PAGE_READWRITE | 0x20000 | 0x40000 | 0x2000,                 // 10 graphics, GPU uncached (fences)
        PAGE_READWRITE | 0x8000,                                     // 11 shaders, non-coherent
        PAGE_READWRITE | PAGE_WRITECOMBINE | 0x10000,                // 12 executable, write-combined
        PAGE_READWRITE, PAGE_READWRITE, PAGE_READWRITE,
    };
    *protect = protections[memory_type & 15];
    bool graphics = (memory_type >= 1 && memory_type <= 6) || (memory_type >= 10 && memory_type <= 12);
    *flags = graphics ? XMEM_GRAPHICS : XMEM_CPU;
}

}  // namespace

void wc_census_log(const char* why);   // the M1 census (above DllMain), in every report

// ===============================================================================================================
// The console's calls.
extern "C" {

// The host protection of committed memory: as the title's CPU bits say; memory the title commits for the GPU only
// (GPU bits, no CPU bits) is still memory the LAYER fills and reads (uploads, read-backs): read-write on the host
// instead of no access, so that xl_mem_query reports it as private memory with `here` = its address. The title's
// CPU is not meant to touch it, and does not fault if it does.
inline DWORD commit_protection(DWORD protect, DWORD host_protect) {
    if (host_protect == PAGE_NOACCESS && (protect & (0x1000 | 0x2000 | 0x4000 | 0x8000 | 0x10000))) {
        return PAGE_READWRITE;
    }
    return host_protect;
}

// XMemVirtualAlloc; `from_default` marks a block of the default allocator (XMemFreeDefault releases only those).
static PVOID virtual_alloc(PVOID base, SIZE_T size, DWORD type, ULONGLONG flags, DWORD protect, bool from_default) {
    static std::atomic<uint32_t> calls;
    const bool loud = calls.fetch_add(1, std::memory_order_relaxed) < 64;
    governor_start();
    Mutating busy;
    const bool two_mb = (type & kPages2M) != 0;
    const bool pages_64k = two_mb && (type & kPages64KBit);
    const uint8_t page_shift = pages_64k ? 16 : two_mb ? 21 : 12;
    const size_t unit = size_t(1) << (page_shift < 16 ? 16 : page_shift);
    DWORD host_type = type & ~(kPages2M | kPages64KBit);
    DWORD host_protect = protect & 0x1ff & ~DWORD(PAGE_NOCACHE);   // without the GPU's bits, uncached, write-combine:
    if (!(host_protect & 0xff)) {                                   // the host CPU reads this memory at full speed
        host_protect = PAGE_NOACCESS;
    }
    PVOID result = nullptr;
    const char* how = "";
    uint32_t cls = ~0u;
    if (size > (uint64_t(1) << 47) || uintptr_t(base) + size < uintptr_t(base)) {
        SetLastError(ERROR_INVALID_PARAMETER);   // more than the address space: the rounding below would overflow
        return nullptr;
    }

    if (base && !(host_type & MEM_RESERVE)) {
        // Commit inside something reserved earlier.
        Found found;
        Found* r = find(base, &found) ? &found : nullptr;
        if (r && r->mappable) {
            uint64_t n = g_n.refused_commits.fetch_add(1, std::memory_order_relaxed);
            if (n < 8) {
                xl::log("XMemVirtualAlloc(%p, %#zx, type %#lx): TODO commit inside a mappable reservation; refused%s", base, size,
                        type, n == 7 ? " (not logged again; counted)" : "");
            }
            SetLastError(ERROR_INVALID_ADDRESS);
            return nullptr;
        }
        if (r && r->origin == kProvided && !r->commit_map) {
            return base;   // a provider's memory is committed whole from the start; MEM_RESET there is allowed to do nothing
        }
        if (r && bookkept(r->origin)) {
            // A section range is committed on the host from the start: a commit is book-keeping of whole pages of the
            // range's size (charged to the title), MEM_RESET and the like need nothing.
            if (!(host_type & MEM_COMMIT)) {
                return base;
            }
            size_t lo = size_t(static_cast<char*>(base) - r->base) >> r->map_shift << r->map_shift;
            size_t hi = (size_t(static_cast<char*>(base) - r->base) + size + (size_t(1) << r->map_shift) - 1) >> r->map_shift << r->map_shift;
            if (hi > r->size) {
                hi = r->size;
            }
            // Only what is new is charged, measured under the range's lock (audit 3 #2: the whole size was charged
            // first, so a commit of committed memory failed near the limit and refused concurrent requests).
            AcquireSRWLockExclusive(&r->r->split_lock);
            if (r->r->gen.load(std::memory_order_acquire) != r->gen) {
                ReleaseSRWLockExclusive(&r->r->split_lock);
                SetLastError(ERROR_INVALID_ADDRESS);   // released meanwhile
                return nullptr;
            }
            const uint64_t fresh = uint64_t(map_unmarked(*r, lo, hi));
            if (fresh && !charge(fresh, "a commit", false, 65536, true)) {
                ReleaseSRWLockExclusive(&r->r->split_lock);
                refused(fresh, "a commit");
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return nullptr;
            }
            int64_t more = map_mark(*r, lo, hi, true);   // = fresh: both under the lock
            committed_changed(r->r, *r, more);
            if (r->r->prot_runs || protect != r->protect) {   // the protection the title committed with (book-keeping)
                prot_set(r->r, uint32_t(lo >> 12), uint32_t(hi >> 12), protect == r->protect ? 0 : protect);
            }
            ReleaseSRWLockExclusive(&r->r->split_lock);
            note(XL_MEM_COMMITTED, r->base + lo, ~0u, (hi - lo) >> 16);
            XL_TRACE("COMMIT %p %zx -> %p (section, %lld new bytes)", base, size, r->base + lo, (long long)more);
            used_changed();
            return r->base + lo;
        }
        char* from = static_cast<char*>(base);
        SRWLOCK* measure = nullptr;
        uint64_t charged = 0;
        if (r && (host_type & MEM_COMMIT)) {
            // The console commits whole pages of the range's size (64 KiB or 2 MiB), not 4 KiB ones.
            size_t page = size_t(1) << r->page_shift;
            char* lo = r->base + ((size_t(from - r->base)) & ~(page - 1));
            char* hi = r->base + ((size_t(from - r->base) + size + page - 1) & ~(page - 1));
            if (hi > r->base + r->size) {
                hi = r->base + r->size;
            }
            from = lo;
            size = size_t(hi - lo);
            host_protect = commit_protection(protect, host_protect);
            measure = &r->r->split_lock;
            AcquireSRWLockExclusive(measure);
            if (r->r->gen.load(std::memory_order_acquire) != r->gen) {
                ReleaseSRWLockExclusive(measure);
                SetLastError(ERROR_INVALID_ADDRESS);   // released meanwhile
                return nullptr;
            }
        }
        size_t before = r ? committed_in(from, size) : 0;
        if (measure && size > before) {
            // Only what is new is charged, measured under the range's lock (audit 3 #2).
            charged = charge(size - before, "a commit", false, 65536, true);
            if (!charged) {
                ReleaseSRWLockExclusive(measure);
                refused(size - before, "a commit");
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return nullptr;
            }
        }
        result = VirtualAlloc(from, size, host_type, host_protect);
        if (!result && charged) {
            host_failed("a commit", size - before, GetLastError());
        }
        int64_t more = 0;
        if (result && r && (host_type & MEM_COMMIT)) {
            more = int64_t(committed_in(from, size)) - int64_t(before);
            committed_changed(r->r, *r, more);
        }
        if (measure) {
            ReleaseSRWLockExclusive(measure);
            uncharge(charged > uint64_t(more > 0 ? more : 0) ? charged - uint64_t(more > 0 ? more : 0) : 0);
        }
        if (result && r && (host_type & MEM_COMMIT)) {
            note(XL_MEM_COMMITTED, from, ~0u, (size + kPage - 1) >> 16);
            XL_TRACE("COMMIT %p %zx -> %p (%lld new bytes)", base, size, result, (long long)more);
            used_changed();
        }
        how = r ? " (commit in a range)" : " (commit in memory that is not XMem's)";
    } else {
        if (!(host_type & MEM_RESERVE)) {
            host_type |= MEM_RESERVE;
        }
        size_t bytes = (size + (base ? uintptr_t(base) & (unit - 1) : 0) + unit - 1) & ~(unit - 1);
        char* want = base ? reinterpret_cast<char*>(uintptr_t(base) & ~(unit - 1)) : nullptr;
        uintptr_t lowest, highest;
        address_limits(flags, &lowest, &highest);
        const bool mappable = (flags & XMEM_MAPPABLE) && !(host_type & MEM_COMMIT);
        const bool commit = (host_type & MEM_COMMIT) != 0;
        if (commit) {
            host_protect = commit_protection(protect, host_protect);
        }
        uint32_t kind = kind_of(flags, protect, type);
        const bool graphics = (kind & XL_MEM_GRAPHICS) != 0;
        cls = class_of(kind, mappable, commit, bytes);
        Origin origin = kHost;
        HANDLE section = nullptr;
        uint64_t charged = 0;
        uint8_t provided_now = 0, provided_bits_now = 0;
        if (commit) {
            charged = charge(bytes, "an allocation");
            if (!charged) {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                how = " (above the title's limit)";
            }
        }
        // SMALL FIX of the bring-up branch (for the memory work to review and make its own): the title reserves
        // address space as a placeholder itself (type 0x42000, flags 7), cuts it with VirtualFree(MEM_RELEASE |
        // MEM_PRESERVE_PLACEHOLDER) and then asks for each piece with MEM_REPLACE_PLACEHOLDER (type 0x20406000,
        // flags 0x27: its descriptor heaps, five pieces). The piece is a placeholder already: for mappings it
        // is taken as it is, for memory it is replaced. The range recorded for the whole reservation leaves the
        // directory at the first piece; the title manages that address space in pieces from then on. Without
        // this the title's device set-up fails right after the device is created (title+0x19F4F58).
        const bool replace = want && (host_type & MEM_REPLACE_PLACEHOLDER);
        char* whole_base = nullptr;   // a piece of the title's placeholder: the whole (for a range home, 14.5)
        size_t whole_size = 0;
        if (commit && !charged) {
            // refused above
        } else if (replace) {
            // The piece must be exactly one placeholder (the host checks that for the memory it replaces; for a
            // piece taken for mappings this module does). The range of the whole placeholder leaves the directory
            // only once a piece has really been taken, and only if it is the title's placeholder.
            Found whole;
            const bool in_range = find(want, &whole);
            if (in_range && !whole.title_placeholder) {
                SetLastError(ERROR_INVALID_ADDRESS);   // memory or a reservation that is no placeholder: refused
                how = " (MEM_REPLACE_PLACEHOLDER where there is no placeholder of the title's)";
            } else {
                MEMORY_BASIC_INFORMATION info{};
                bool exact = VirtualQuery(want, &info, sizeof info) && info.State == MEM_RESERVE && info.BaseAddress == want &&
                             info.RegionSize == bytes;
                if (mappable) {
                    result = exact ? want : nullptr;
                    if (!exact) {
                        SetLastError(ERROR_INVALID_PARAMETER);   // as the host answers a replace of no exact placeholder
                    }
                    origin = kPlaceholders;
                    how = " (the title's own placeholder, taken for mappings)";
                } else {
                    result = pVirtualAlloc2(kProcess, want, bytes, host_type, host_protect, nullptr, 0);
                    how = " (the title's own placeholder, replaced)";
                }
                if (result && in_range) {
                    whole_base = whole.base;
                    whole_size = whole.size;
                }
                if (result && in_range && range_remove(whole)) {
                    emit_range(XL_MEM_RANGE_RELEASING, whole, whole.r);   // the whole placeholder is in pieces from now on
                    std::atomic<uint32_t>* t = whole.r->slots.load(std::memory_order_acquire);
                    if (t) {
                        table_barrier(whole);
                    }
                    drop_table(t, whole.size, whole.r->table_bytes);
                    range_recycle(whole.r);
                }
            }
        } else if (mappable) {
            // Address space for XMemMapPhysicalPages: a placeholder, which views replace piece by piece.
            DWORD t = MEM_RESERVE | MEM_RESERVE_PLACEHOLDER;
            result = want ? pVirtualAlloc2(kProcess, want, bytes, t, PAGE_NOACCESS, nullptr, 0)
                          : reserve_host(bytes, t, PAGE_NOACCESS, lowest, highest, unit, graphics);
            origin = kPlaceholders;
            how = " (placeholder for mappings)";
        } else {
            uint8_t provider = 0, provided_bits = 0;
            if (commit && !want && graphics && g_has_backing2.load(std::memory_order_acquire)) {
                result = provide2(bytes, flags, protect, kind, cls, lowest, highest, unit, &provided_bits);
                if (result) {
                    provider = 2;
                }
            }
            if (!result && commit && !want && graphics && g_has_backing.load(std::memory_order_acquire)) {
                result = g_backing.allocate(g_backing.context, bytes, flags, protect, kind, lowest, highest);
                if (result) {
                    provider = 1;
                }
            }
            if (result) {
                origin = kProvided;
                kind |= XL_MEM_PROVIDED | (provided_bits & XL_MEM_PROVIDED_BAR ? XL_MEM_BAR : 0);
                how = provided_bits & XL_MEM_PROVIDED_BAR ? " (from the backing provider: video memory through the BAR)"
                                                          : " (from the backing provider)";
            }
            provided_now = provider;
            provided_bits_now = provided_bits;
            if (!result && commit && class_shared(cls) && g_set.sections && !g_set.watch && page_shift >= 16 &&
                !(page_shift == 21 && g_set.large)) {
                if (bytes <= kSectionMax) {
                    result = section_alloc(bytes, want, host_protect, lowest, highest, unit, &section);
                }
                if (result) {
                    origin = kSection;
                    how = " (one section)";
                } else {
                    uint64_t n = g_n.section_fallbacks.fetch_add(1, std::memory_order_relaxed);
                    if (n < 8) {
                        xl::log("xmem: %s pool of %zu MiB in private memory, not a section (%s, error %lu)", kClassNames[cls], bytes >> 20,
                                bytes > kSectionMax ? "larger than the 3 GiB a heap can be opened over" : "the host refused", GetLastError());
                    }
                }
            }
            if (!result) {
                DWORD t = host_type;
                if (commit && graphics && g_set.watch) {
                    t |= MEM_WRITE_WATCH;
                    kind |= XL_MEM_WATCHED;
                }
                if (commit && page_shift == 21 && g_set.large && !want) {
                    result = reserve_host(bytes, t | kPages2M /* = the host's MEM_LARGE_PAGES */, host_protect, lowest, highest, unit, graphics);
                    if (result) {
                        kind |= XL_MEM_LARGE_PAGES;
                        how = " (host large pages)";
                    }
                }
                if (!result) {
                    // A placeholder of the title's is 2 MiB aligned (the SDK promises it, so that 2 MiB pages fit).
                    size_t align = (t & MEM_RESERVE_PLACEHOLDER) && unit < kChunk ? kChunk : unit;
                    result = want ? pVirtualAlloc2(kProcess, want, bytes, t, host_protect, nullptr, 0)
                                  : reserve_host(bytes, t, host_protect, lowest, highest, align, graphics);
                }
            }
        }
        if (!result && charged) {
            host_failed("an allocation", bytes, GetLastError());
        }
        if (result && graphics && (uintptr_t(result) >> 32) != ((uintptr_t(result) + bytes - 1) >> 32) && bytes <= k4G) {
            uint64_t n = g_n.placed_across_4g.fetch_add(1, std::memory_order_relaxed);   // the title named the address
            if (n < 8) {
                xl::log("xmem: graphics range %p + %#zx straddles a multiple of 4 GiB (%s)", result, bytes,
                        want ? "the title named the address" : "no window had room");
            }
        }
        if (result) {
            Shape s{};
            s.base = static_cast<char*>(result);
            s.size = bytes;
            s.flags = flags;
            s.type = type;
            s.protect = protect;
            s.kind = kind;
            s.host_protect = host_protect & 0xff;
            if (mappable) {   // views of the page sections: read-write, read-only, or none at all
                s.host_protect = (kind & XL_MEM_CPU_WRITE) ? PAGE_READWRITE : (kind & XL_MEM_CPU_READ) ? PAGE_READONLY : PAGE_NOACCESS;
            }
            s.page_shift = page_shift;
            s.unit_shift = page_shift == 21 ? 21 : 16;
            s.origin = origin;
            s.lazy = g_set.lazy;
            s.from_default_allocator = from_default;
            s.from_placeholder = replace;
            s.title_placeholder = !replace && !mappable && (host_type & MEM_RESERVE_PLACEHOLDER);
            s.cls = uint8_t(cls);
            s.provider = provided_now;
            s.provided = provided_bits_now;
            if (mappable && cls == XL_MEM_CLASS_PAGED_SHARED && s.unit_shift == 16) {
                s.home = uint16_t(range_home_for(whole_base, whole_size, s.base, bytes));
            }
            bool recorded = true;
            if (origin == kSection || (origin == kProvided && provided_now == 2)) {
                // The title's commit, by pages of the range's size: all committed now (it asked for that).
                s.section = section;
                s.map_shift = uint8_t(page_shift);
                size_t words = ((bytes >> s.map_shift) + 63) / 64;
                s.map_bytes = (words * 8 + 4095) & ~size_t(4095);
                s.commit_map = static_cast<std::atomic<uint64_t>*>(VirtualAlloc(nullptr, s.map_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                if (s.commit_map) {
                    map_mark(s, 0, bytes, true);
                } else {
                    recorded = false;
                }
            }
            size_t table_bytes = 0;
            std::atomic<uint32_t>* table = mappable && recorded ? new_table(bytes, &table_bytes) : nullptr;
            s.mappable = table != nullptr;
            Range* r = recorded ? range_add(s, table, table_bytes) : nullptr;
            if (!r) {
                // Not recorded (the directory is full): an allocation nobody can free properly is not handed out.
                drop_table(table, bytes, table_bytes);
                range_home_unref(s.home);
                if (s.commit_map) {
                    pVirtualFree(s.commit_map, 0, MEM_RELEASE);
                }
                if (origin == kProvided) {
                    if (provided_now == 2) {
                        g_backing2.release(g_backing2.context, result, bytes);
                    } else {
                        g_backing.release(g_backing.context, result, bytes);
                    }
                } else if (origin == kSection) {
                    pUnmapViewOfFile2(kProcess, result, 0);
                    CloseHandle(section);
                } else if (replace && mappable) {
                    // the title's own placeholder piece: it stays the title's, untouched
                } else if (replace) {
                    pVirtualFree(result, bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
                } else {
                    pVirtualFree(result, 0, MEM_RELEASE);
                }
                result = nullptr;
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                how = recorded ? " (no room in the range directory)" : " (no memory for the commit map)";
            } else {
                if (origin == kSection) {
                    g_led[kLedHomeSection].make(int64_t(bytes));
                    g_led[kLedCommitMaps].make(int64_t(s.map_bytes));
                } else if (origin == kProvided) {
                    g_led[kLedHomeProvided].make(int64_t(bytes));
                    if (s.commit_map) {
                        g_led[kLedCommitMaps].make(int64_t(s.map_bytes));
                    }
                }
                if (commit) {
                    committed_changed(r, s, int64_t(bytes));
                    charged = 0;   // the range holds the charge now
                    note(XL_MEM_COMMITTED, result, ~0u, bytes >> 16);
                    used_changed();
                }
                emit_range(replace ? XL_MEM_RANGE_SPLIT : XL_MEM_RANGE_CREATED, s, r);
            }
        }
        if (charged) {
            uncharge(charged);   // nothing was handed out
        }
    }
    static std::atomic<uint64_t> failed_said;
    if (!result) {
        add(g_n.va_failed);
    }
    if (loud || (!result && say(failed_said, 32))) {   // the first 32 failures, then counted (audit 3 #9)
        DWORD error = GetLastError();
        xl::log("XMemVirtualAlloc(%p, %#zx, type %#lx, flags %#llx, protect %#lx) -> %p%s%s%s%s%s", base, size, type, flags, protect,
                result, how, cls < XL_MEM_CLASS_COUNT ? " cls " : "", cls < XL_MEM_CLASS_COUNT ? kClassNames[cls] : "",
                result ? "" : " FAILED", result ? "" : said_last(failed_said, 32));
        SetLastError(error);
    }
    XL_TRACE("VA %p %zx type %lx flags %llx prot %lx -> %p cls %s", base, size, type, flags, protect, result,
             cls < XL_MEM_CLASS_COUNT ? kClassNames[cls] : "-");
    return result;
}

PVOID WINAPI XMemVirtualAlloc(PVOID base, SIZE_T size, DWORD type, ULONGLONG flags, DWORD protect) {
    return virtual_alloc(base, size, type, flags, protect, false);
}

BOOL WINAPI XMemVirtualQuery(HANDLE process, PVOID address, PXMEM_BASIC_INFORMATION out) {
    MEMORY_BASIC_INFORMATION info;
    if (!out || !VirtualQueryEx(process, address, &info, sizeof info)) {
        return FALSE;
    }
    ZeroMemory(out, sizeof *out);
    out->BaseAddress = info.BaseAddress;
    out->AllocationBase = info.AllocationBase;
    out->AllocationProtect = info.AllocationProtect;
    out->RegionSize = info.RegionSize;
    out->State = info.State;
    out->Protect = info.Protect;
    out->Type = info.Type;
    bool ours = process == kProcess || GetProcessId(process) == GetCurrentProcessId();
    Found found;
again:
    Found* r = ours && find(address, &found) ? &found : nullptr;
    if (!r) {
        // Not XMem's: the title's own VirtualAlloc memory counts as its CPU memory, everything else is the system's.
        out->XMemFlags = (info.State != MEM_FREE && info.Type == MEM_PRIVATE) ? XMEM_CPU : 0;
        return TRUE;
    }
    DWORD size_bits = r->page_shift == 16 ? (kPages2M | kPages64KBit) : r->page_shift == 21 ? kPages2M : 0;
    out->AllocationBase = r->base;
    out->AllocationProtect = r->protect;
    out->XMemFlags = r->flags;
    out->Type = MEM_PRIVATE;
    std::atomic<uint32_t>* table = r->mappable ? r->slots : nullptr;
    if (table) {
        // A mapped page is committed memory to the title; a stretch of equal state is one region.
        size_t slots = r->size >> 16;
        size_t slot = size_t(static_cast<char*>(address) - r->base) >> 16;
        bool mapped = (table[slot].load(std::memory_order_relaxed) & kIdx) != 0;
        size_t end = slot + 1;
        while (end < slots && ((table[end].load(std::memory_order_relaxed) & kIdx) != 0) == mapped) {
            end++;
        }
        if (!r->still()) {
            goto again;   // released meanwhile, its table maybe another range's by now: what was read is not this range's
        }
        out->BaseAddress = reinterpret_cast<PVOID>(uintptr_t(address) & ~uintptr_t(0xfff));
        out->RegionSize = size_t(r->base + (end << 16) - static_cast<char*>(out->BaseAddress));
        out->State = (mapped ? MEM_COMMIT : MEM_RESERVE) | size_bits;
        out->Protect = mapped ? r->protect : 0;
    } else if (bookkept(r->origin) && r->commit_map) {
        // The host's view is committed whole; what the title committed is the commit map (read under the lock that
        // keeps it from being freed: release_range passes that lock before it frees the map).
        AcquireSRWLockShared(&r->r->split_lock);
        if (r->r->gen.load(std::memory_order_acquire) != r->gen) {
            ReleaseSRWLockShared(&r->r->split_lock);
            goto again;
        }
        size_t units = r->size >> r->map_shift;
        size_t u = size_t(static_cast<char*>(address) - r->base) >> r->map_shift;
        auto bit = [&](size_t i) { return (r->commit_map[i >> 6].load(std::memory_order_relaxed) >> (i & 63)) & 1; };
        uint64_t on = bit(u);
        size_t end = u + 1;
        while (end < units && bit(end) == on) {
            end++;
        }
        uint32_t page = uint32_t(size_t(static_cast<char*>(address) - r->base) >> 12), next;
        uint32_t recorded = on ? prot_get(r->r, page, &next) : 0;
        ReleaseSRWLockShared(&r->r->split_lock);
        out->BaseAddress = reinterpret_cast<PVOID>(uintptr_t(address) & ~uintptr_t(0xfff));
        char* region_end = r->base + (end << r->map_shift);
        if (on && next != ~0u && r->base + (size_t(next) << 12) < region_end) {
            region_end = r->base + (size_t(next) << 12);   // a stretch of another recorded protection begins
        }
        out->RegionSize = size_t(region_end - static_cast<char*>(out->BaseAddress));
        out->State = (on ? MEM_COMMIT : MEM_RESERVE) | size_bits;
        out->Protect = on ? (recorded ? recorded : r->protect) : 0;
    } else {
        char* region_end = static_cast<char*>(info.BaseAddress) + info.RegionSize;
        if (region_end > r->base + r->size) {
            out->RegionSize = size_t(r->base + r->size - static_cast<char*>(info.BaseAddress));
        }
        out->State = info.State | size_bits;
        out->Protect = info.State == MEM_COMMIT ? r->protect : 0;
    }
    return TRUE;
}

BOOL WINAPI XMemAllocatePhysicalPages(ULONGLONG flags, PULONG_PTR count, PULONG_PTR pages) {
    if (!count || !pages || !g_phys.window) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    size_t want = *count;
    // XMEM_2MB_CLUSTERS is the 2 MiB page bit; the SDK's samples also pass MEM_64K_PAGES here (the same bit plus
    // the 64 KiB one), which asks for single pages.
    bool clusters = (flags & (kPages2M | kPages64KBit)) == kPages2M;
    if (clusters && (want % kChunkPages)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    governor_start();
    Mutating busy;
    // The title's partition: as many pages as it has room for (the call allows fewer), whole clusters for clusters.
    size_t granted = size_t(charge(uint64_t(want) * kPage, "physical pages", true, clusters ? kChunk : kPage) / kPage);
    size_t got = phys_allocate(granted, clusters, pages);
    if (got < granted) {
        host_failed("physical pages", uint64_t(granted - got) * kPage, GetLastError());
        uncharge(uint64_t(granted - got) * kPage);
    }
    *count = got;
    if (g_trace_on.load(std::memory_order_relaxed)) {
        char runs[400];
        trace_runs(runs, sizeof runs, pages, got);
        trace_line("PA flags %llx want %zu got %zu %s", flags, want, got, runs);
    }
    uint64_t calls = g_n.alloc_calls.fetch_add(1, std::memory_order_relaxed);
    if (got < want) {
        add(g_n.alloc_short);
    }
    // Every call while the first 32, then the first 16 short ones (the Series S profile makes "fewer" normal: audit 3
    // #9); the rest are counted (alloc_short, in the budget line).
    static std::atomic<uint64_t> short_said;
    if (calls < 32 || (got < want && say(short_said, 16))) {
        xl::log("XMemAllocatePhysicalPages(flags %#llx, %zu pages = %zu MiB) -> %zu pages%s; now %llu MiB in %llu chunks%s",
                flags, want, want >> 4, got, got < want ? (got < granted ? " (FEWER: the host refused)" : " (FEWER: the title's partition is full)") : "",
                g_n.pages_now.load() >> 4, g_n.chunks_now.load(), got < want ? said_last(short_said, 16) : "");
    }
    if (!got && want) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    return TRUE;
}

BOOL WINAPI XMemFreePhysicalPages(ULONG_PTR count, PULONG_PTR pages) {
    if (!pages) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    Mutating busy;
    size_t freed = 0, zombies = 0;
    FreedRuns runs;
    ULONG_PTR copy[512];
    uint32_t released[512];
    Dropped dropped[1024];   // a page can end its chunk (or group) and its range home
    for (size_t done = 0; done < count;) {
        // The title's array is read before the lock is taken: it may lie in mapped memory whose view a mapping
        // call is exchanging, and the fault handler then waits for that call's stripe, whose holder may wait for
        // this lock (phys_unref of a page freed while mapped).
        size_t n = count - done < 512 ? count - done : 512;
        memcpy(copy, pages + done, n * sizeof(ULONG_PTR));
        done += n;
        size_t nr = 0, nd = 0;
        AcquireSRWLockExclusive(&g_phys.lock);
        for (size_t i = 0; i < n; i++) {
            uint32_t page;
            if (!number_to_page(copy[i], &page)) {
                continue;
            }
            uint32_t m = g_phys.meta[page].load(std::memory_order_relaxed);
            for (;;) {
                if (!(m & kAllocated)) {
                    break;   // not the title's (freed twice): not counted
                }
                if (!(m & kRefs)) {
                    if (g_phys.meta[page].compare_exchange_weak(m, 0, std::memory_order_acq_rel)) {
                        nd += phys_release_locked(page, &dropped[nd]);
                        released[nr++] = page;
                        freed++;
                        break;
                    }
                } else if (g_phys.meta[page].compare_exchange_weak(m, (m & kRefs) | kZombie, std::memory_order_acq_rel)) {
                    // Still shown somewhere: it stays readable there, and goes when the last mapping goes. Counted
                    // here, at once: the unmap that ends it may run on another thread right now and subtract.
                    g_n.pages_zombie.fetch_add(1, std::memory_order_relaxed);
                    add(g_n.zombies_made);
                    freed++;
                    zombies++;
                    break;
                }
            }
        }
        ReleaseSRWLockExclusive(&g_phys.lock);
        chunk_finish(dropped, nd);   // closing sections is slow (about 0.1 ms each): not under the lock
        for (size_t i = 0; i < nr; i++) {
            runs.add(released[i]);   // a page freed while mapped is noted when its last mapping goes
        }
    }
    runs.flush();
    uncharge(uint64_t(freed) * kPage);   // the title holds them no more (a zombie is the layer's until it goes)
    add(g_n.pages_freed, freed);
    if (g_trace_on.load(std::memory_order_relaxed)) {
        char text[400];
        trace_runs(text, sizeof text, pages, count < 512 ? count : 512);
        trace_line("PF %zu freed %zu zombies %zu %s", size_t(count), freed, zombies, text);
    }
    uint64_t calls = g_n.free_calls.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint64_t> short_said;
    if (freed < count) {
        add(g_n.free_short);
    }
    if (calls < 32 || (freed < count && say(short_said, 16))) {
        xl::log("XMemFreePhysicalPages(%zu pages) -> %zu freed (%zu of them still mapped: kept until unmapped); now %llu MiB "
                "in %llu chunks%s", size_t(count), freed, zombies, g_n.pages_now.load() >> 4, g_n.chunks_now.load(),
                freed < count ? said_last(short_said, 16) : "");
    }
    if (freed < count) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return TRUE;
}

PVOID WINAPI XMemMapPhysicalPages(PVOID address, ULONG_PTR count, PULONG_PTR pages) {
    Found found;
    Found* r = find(address, &found) ? &found : nullptr;
    if (!r || !r->mappable || !count) {
        add(g_n.map_failures);
        SetLastError(ERROR_INVALID_ADDRESS);
        return nullptr;
    }
    const size_t unit_bytes = size_t(1) << r->unit_shift;
    char* at = static_cast<char*>(address);
    if ((uintptr_t(at) & (unit_bytes - 1)) || count > (r->size - size_t(at - r->base)) >> r->unit_shift) {
        add(g_n.map_failures);
        SetLastError(ERROR_INVALID_ADDRESS);
        return nullptr;
    }
    add(g_n.map_calls);
    bool ok = true;
    Runs runs(*r);
    if (pages) {
        ULONG_PTR copy[256];   // the title's array is read before any lock is taken
        for (size_t done = 0; done < count;) {
            size_t n = count - done < 256 ? count - done : 256;
            memcpy(copy, pages + done, n * sizeof(ULONG_PTR));
            ok &= map_run(*r, at + done * unit_bytes, n, copy, &runs);
            done += n;
        }
    } else {
        ok = map_run(*r, at, count, nullptr, &runs);
    }
    runs.flush();
    runs.emit();
    if (runs.any) {
        after_change(*r);
    }
    if (g_trace_on.load(std::memory_order_relaxed)) {
        char text[400] = "-";
        if (pages) {
            trace_runs(text, sizeof text, pages, count < 256 ? count : 256);
        }
        trace_line("MAP %p %zu %s -> %d", address, size_t(count), text, ok);
    }
    return ok ? address : nullptr;
}

BOOL WINAPI XMemMapPhysicalPagesScatter(PVOID* addresses, ULONG_PTR count, PULONG_PTR pages) {
    if (!addresses) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    add(g_n.map_calls);
    bool ok = true;
    Found found;
    Found* r = nullptr;
    char* copy_at[128];
    ULONG_PTR copy_page[128];
    for (size_t done = 0; done < count;) {
        size_t n = count - done < 128 ? count - done : 128;
        memcpy(copy_at, addresses + done, n * sizeof(PVOID));
        if (pages) {
            memcpy(copy_page, pages + done, n * sizeof(ULONG_PTR));
        } else {
            memset(copy_page, 0, n * sizeof(ULONG_PTR));
        }
        // Neighbours in the same 2 MiB window and range go under one lock and into one journal entry.
        for (size_t i = 0; i < n;) {
            char* at = copy_at[i];
            if (!r || at < r->base || at >= r->base + r->size) {
                r = find(at, &found) ? &found : nullptr;
            }
            if (!r || !r->mappable || (uintptr_t(at) & ((size_t(1) << r->unit_shift) - 1))) {
                add(g_n.map_failures);
                SetLastError(ERROR_INVALID_ADDRESS);
                ok = false;
                i++;
                continue;
            }
            const size_t unit_bytes = size_t(1) << r->unit_shift;
            std::atomic<uint32_t>* table = r->slots;
            uintptr_t window = uintptr_t(at) >> 21;
            SRWLOCK* lock;
            Runs runs(*r);
            Drops drops;
            if (!lock_live(*r, uintptr_t(at), &lock)) {   // released meanwhile: look it up again
                r = nullptr;
                continue;
            }
            do {
                at = copy_at[i];
                uint32_t page1 = 0;
                uint32_t page;
                if (copy_page[i]) {
                    if (!number_to_page(copy_page[i], &page)) {
                        add(g_n.map_failures);
                        SetLastError(ERROR_INVALID_PARAMETER);
                        ok = false;
                        i++;
                        continue;
                    }
                    page1 = page + 1;
                }
                int result = set_unit(*r, table, size_t(at - r->base) >> 16, page1, drops);
                ok &= result >= 0;
                runs.unit(result, at, unit_bytes, page1);
                i++;
            } while (i < n && (uintptr_t(copy_at[i]) >> 21) == window && copy_at[i] >= r->base &&
                     copy_at[i] < r->base + r->size && !(uintptr_t(copy_at[i]) & (unit_bytes - 1)));
            if (runs.any) {
                r->r->changes.fetch_add(1, std::memory_order_relaxed);   // under the stripe (see map_run)
            }
            ReleaseSRWLockExclusive(lock);
            drops.finish();
            runs.flush();
            runs.emit();
            if (runs.any) {
                after_change(*r);
            }
        }
        done += n;
    }
    if (g_trace_on.load(std::memory_order_relaxed)) {
        // Runs of consecutive addresses (64 KiB apart) with the first page number of each (0: unmapped), at most 16.
        char text[600];
        size_t at = 0, runs = 0;
        text[0] = 0;
        for (size_t i = 0; i < count && runs < 16;) {
            size_t j = i + 1;
            while (j < count && uintptr_t(addresses[j]) == uintptr_t(addresses[j - 1]) + kPage &&
                   (pages ? (pages[j] ? pages[j] == pages[j - 1] + 16 : !pages[j - 1]) : true)) {
                j++;
            }
            int m = _snprintf_s(text + at, sizeof text - at, _TRUNCATE, "%s%p+%zu=%llx", runs ? "," : "", addresses[i], j - i,
                                (unsigned long long)(pages ? pages[i] : 0));
            if (m < 0) {
                break;
            }
            at += size_t(m);
            runs++;
            i = j;
            if (runs == 16 && i < count) {
                _snprintf_s(text + at, sizeof text - at, _TRUNCATE, ",...");
            }
        }
        trace_line("SCATTER %zu %s -> %d", size_t(count), text, ok);
    }
    return ok;
}

BOOL WINAPI XMemTransferMemory(XMEM_TRANSFER_TYPE type, SIZE_T size) {
    // The title hands memory back to the system (or asks for the tools' share, which a retail console has not).
    size_t rounded = (size + kChunk - 1) & ~(kChunk - 1);
    BOOL ok = TRUE;
    if (type == XMemTransferTitleToSystem) {
        g_given_to_system.fetch_add(rounded, std::memory_order_relaxed);
    } else if (size) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        ok = FALSE;
    }
    uint64_t given = g_given_to_system.load() >> 20;
    xl::log("XMemTransferMemory(type %d, %#zx) -> %d; the title's limit is now %llu MiB", int(type), size, ok,
            given < g_set.limit_mib ? g_set.limit_mib - given : 0);
    return ok;
}

BOOL WINAPI XMemIsToolsMemAvailable() {
    return FALSE;
}

// What a Series X console gives a title: 13.5 GiB, 9.5 of them at the GPU's best bandwidth; used is what the
// title took through this module (pools and physical pages), not the layer's own memory.
BOOL WINAPI XMemGetWorkingSetStatistics(DWORD flags, PXMEM_WORKING_SET_STATISTICS out) {
    if (!out) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ZeroMemory(out, sizeof *out);
    uint64_t given = g_given_to_system.load(std::memory_order_relaxed);
    uint64_t limit = g_set.limit_mib << 20;
    out->GameLimit = SIZE_T(given < limit ? limit - given : 0);   // more given away than there was: nothing left
    out->GameUsed = SIZE_T(used_now());
    int64_t peak = g_title_peak.load(std::memory_order_relaxed);
    out->GameUsedPeak = SIZE_T(peak > 0 ? peak : 0);
    out->GameAllocatedPhysicalPageCount = UINT32(g_n.pages_now.load(std::memory_order_relaxed));
    out->GpuOptimalBandwidthLimit = SIZE_T(9500) << 20;
    int64_t optimal = g_n.optimal_bytes.load(std::memory_order_relaxed);
    out->GpuOptimalBandwidthUsed = SIZE_T(optimal > 0 ? optimal : 0);
    out->CpuPageTableSize = UINT32(g_n.views_now.load(std::memory_order_relaxed) * 128);
    static std::atomic<uint32_t> calls;
    if (calls.fetch_add(1, std::memory_order_relaxed) < 3) {
        xl::log("XMemGetWorkingSetStatistics(flags %#lx): limit %zu MiB, used %zu MiB, peak %zu MiB, %u physical pages", flags,
                out->GameLimit >> 20, out->GameUsed >> 20, out->GameUsedPeak >> 20, out->GameAllocatedPhysicalPageCount);
    }
    return TRUE;
}

PVOID WINAPI XMemAllocDefault(SIZE_T size, ULONGLONG attributes) {
    XALLOC_ATTRIBUTES a;
    a.Attributes = attributes;
    const unsigned memory_type = unsigned(a.s.MemoryType);
    const size_t align = size_t(1) << a.s.Alignment;
    add(g_n.heap_allocs);
    if (!size) {
        return nullptr;   // as the console's default allocator (its source is in the SDK): no empty blocks
    }
    const bool physical = memory_type >= XALLOC_MEMTYPE_PHYSICAL_CACHEABLE && memory_type <= XALLOC_MEMTYPE_PHYSICAL_UNCACHED;
    if (physical || a.s.Address32BitMapping || size > 128 * 1024 || align >= kPage || a.s.PageSize == XALLOC_PAGESIZE_2MB) {
        uint64_t flags;
        DWORD protect;
        memory_type_traits(memory_type, &flags, &protect);
        if (a.s.Address32BitMapping) {
            flags = XMEM_GRAPHICS_32BIT_ADDRESS;
            if (!(protect & 0x1f800)) {
                protect |= 0x2000;
            }
        }
        bool graphics = (flags & 3) == 3;
        DWORD type = MEM_RESERVE | MEM_COMMIT;
        if (a.s.PageSize == XALLOC_PAGESIZE_2MB || align > kPage) {
            type |= kPages2M;   // also what gives an alignment above 64 KiB (up to 512 KiB is asked for at most)
        } else if (a.s.PageSize == XALLOC_PAGESIZE_64KB || graphics) {
            type |= kPages2M | kPages64KBit;
        }
        return virtual_alloc(nullptr, size, type, flags, protect, true);
    }
    Mutating busy;
    HANDLE heap = heap_of(memory_type);
    // Aligned block: the host block's start is kept in the word before the address handed out.
    char* raw = static_cast<char*>(HeapAlloc(heap, 0, align <= 16 ? size : size + align + sizeof(void*)));
    if (!raw) {
        return nullptr;
    }
    SIZE_T got = HeapSize(heap, 0, raw);   // what the block costs the title's partition (freed by the same measure)
    if (!charge(got, "a heap block", false, 1)) {
        HeapFree(heap, 0, raw);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    g_led[kLedHeap].make(int64_t(got));
    if (align <= 16) {
        return raw;
    }
    char* at = reinterpret_cast<char*>((uintptr_t(raw) + sizeof(void*) + align - 1) & ~(align - 1));
    reinterpret_cast<void**>(at)[-1] = raw;
    return at;
}

void WINAPI XMemFreeDefault(PVOID address, ULONGLONG attributes) {
    if (!address) {
        return;
    }
    add(g_n.heap_frees);
    Mutating busy;
    Found f;
    if (find(address, &f)) {
        if (f.from_default_allocator && f.base == address) {
            release_range(f);
        } else {
            xl::log("XMemFreeDefault(%p, %#llx): inside a range that the default allocator did not make; ignored", address, attributes);
        }
        return;
    }
    XALLOC_ATTRIBUTES a;
    a.Attributes = attributes;
    HANDLE heap = heap_of(unsigned(a.s.MemoryType));
    if ((size_t(1) << a.s.Alignment) > 16) {
        address = reinterpret_cast<void**>(address)[-1];
    }
    SIZE_T got = HeapSize(heap, 0, address);
    if (got != SIZE_T(-1) && HeapFree(heap, 0, address)) {
        uncharge(got);
        g_led[kLedHeap].drop(int64_t(got));
    }
}

// The title's allocator if its executable exports one (__XMemAllocationHooks__), else the default one.
PVOID WINAPI XMemAlloc(SIZE_T size, ULONGLONG attributes) {
    if (g_title_hooks && g_title_hooks->AllocRoutine) {
        return g_title_hooks->AllocRoutine(size, attributes);
    }
    return XMemAllocDefault(size, attributes);
}

void WINAPI XMemFree(PVOID address, ULONGLONG attributes) {
    if (g_title_hooks && g_title_hooks->FreeRoutine) {
        g_title_hooks->FreeRoutine(address, attributes);
        return;
    }
    XMemFreeDefault(address, attributes);
}

}  // extern "C"

// ===============================================================================================================
// What the other modules ask (xl_mem.h).

// What one table entry `e` of the range shows at `address` (state, page, here, section), as xl_mem_query says it.
static void describe_entry(bool priv, const void* address, uint32_t e, xl_mem_info* info);
static void describe(const Found& r, const void* address, uint32_t e, xl_mem_info* info) {
    describe_entry(has_private(r), address, e, info);
}
static void describe_entry(bool priv, const void* address, uint32_t e, xl_mem_info* info) {
    info->page = ~0u;
    info->page_offset = uint32_t(uintptr_t(address) & 0xffff);
    info->gpu_access = (e & kAlias) ? (e & kAliasAccess) >> 24 : info->kind & (XL_MEM_GPU_READ | XL_MEM_GPU_WRITE);
    info->section = nullptr;
    info->section_offset = 0;
    info->home = 0;
    info->home_offset = 0;
    uint32_t index = e & kIdx;
    if (!index) {
        info->state = priv ? XL_MEM_AT_PRIVATE : XL_MEM_AT_NOTHING;
        info->here = priv ? const_cast<void*>(address) : nullptr;
        return;
    }
    if (e & kPriv) {
        info->state = XL_MEM_AT_ALIAS;
        info->here = reinterpret_cast<void*>((uintptr_t(index) << 16) + info->page_offset);
        return;
    }
    uint32_t page = index - 1;
    info->state = (e & kAlias) ? XL_MEM_AT_ALIAS : XL_MEM_AT_PAGE;
    info->page = page;
    if (page < g_phys.max_chunks * kChunkPages && (g_phys.meta[page].load(std::memory_order_acquire) & (kAllocated | kZombie))) {
        Loc loc;
        page_loc(page, &loc);
        info->here = loc.here + info->page_offset;
        info->section = loc.section;
        info->section_offset = loc.offset + info->page_offset;
        info->home = loc.home;
        info->home_offset = loc.home ? loc.offset + info->page_offset : 0;
    } else {
        info->state = XL_MEM_AT_NOTHING;   // an alias of a page the title has freed since
        info->here = nullptr;
    }
}

// The directory search of find, without the copy: the range at `a` (null: none) at directory version *v.
// The caller checks dir_same(*v) before it reads anything through the pointer.
inline Range* lookup(uintptr_t a, uint32_t* v) {
    *v = dir_version_even();
    uint32_t lo = 0, hi = g_dir_count.load(std::memory_order_relaxed);
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (a < g_dir[mid].base) {
            hi = mid;
        } else if (a >= g_dir[mid].end) {
            lo = mid + 1;
        } else {
            return g_dir[mid].range;
        }
    }
    return nullptr;
}

// What a source of xl_mem_alias needs of its range: a smaller copy than Found, taken the same way.
struct Peek {
    Range* r;
    uint32_t gen;
    char* base;
    size_t size;
    std::atomic<uint32_t>* slots;
    bool priv;
    uint32_t gpu_access;
    bool still() const {
        std::atomic_thread_fence(std::memory_order_acquire);
        return r->gen.load(std::memory_order_relaxed) == gen;
    }
};
inline bool peek(uintptr_t a, Peek* p) {
    for (;;) {
        uint32_t v;
        Range* r = lookup(a, &v);
        if (r && !range_pointer_ok(r)) {
            continue;
        }
        if (r) {
            p->r = r;
            p->gen = r->gen.load(std::memory_order_relaxed);
            p->base = r->shape.base;
            p->size = r->shape.size;
            p->slots = r->slots.load(std::memory_order_acquire);
            p->priv = has_private(r->shape);
            p->gpu_access = r->shape.kind & (XL_MEM_GPU_READ | XL_MEM_GPU_WRITE);
        }
        if (dir_same(v)) {
            return r != nullptr;
        }
    }
}

// The most frequent question, read straight from the range under the directory's version (find copies the range
// for callers that keep working with it; this one only reads): the version is checked once the shape and the table
// pointer are read (so the slot is inside that table), and again after the entry was read.
XL_MEM_API bool xl_mem_query(const void* address, xl_mem_info* info) {
    const uintptr_t a = uintptr_t(address);
    for (;;) {
        uint32_t v;
        Range* r = lookup(a, &v);
        if (!r) {
            if (dir_same(v)) {
                return false;
            }
            continue;
        }
        if (!range_pointer_ok(r)) {
            continue;   // a torn entry: nothing is read through it
        }
        const Shape& s = r->shape;
        info->range_base = s.base;
        info->range_size = s.size;
        info->xmem_flags = s.flags;
        info->protect = s.protect;
        info->kind = s.kind;
        info->page_size = 1u << s.page_shift;
        info->range_changes = r->changes.load(std::memory_order_relaxed);
        info->cls = s.cls;
        info->range_id = range_id_of(r);
        info->range_section = s.origin == kSection ? s.section : nullptr;
        info->range_section_offset = a - uintptr_t(s.base);
        const bool priv = has_private(s);
        std::atomic<uint32_t>* table = r->slots.load(std::memory_order_acquire);
        size_t slot = size_t(a - uintptr_t(s.base)) >> 16;
        if (!dir_same(v)) {
            continue;
        }
        uint32_t e = table ? table[slot].load(std::memory_order_acquire) : 0;
        if (table && !dir_same(v)) {
            continue;
        }
        describe_entry(priv, address, e, info);
        return true;
    }
}

XL_MEM_API bool xl_mem_hold(const void* address, xl_mem_info* info) {
    for (;;) {
        Found r;
        if (!find<true>(address, &r)) {
            memset(info, 0, sizeof *info);
            info->page = ~0u;
            return false;
        }
        info->range_base = r.base;
        info->range_size = r.size;
        info->xmem_flags = r.flags;
        info->protect = r.protect;
        info->kind = r.kind;
        info->page_size = 1u << r.page_shift;
        info->range_changes = r.r->changes.load(std::memory_order_relaxed);   // checked with the entry below
        info->cls = r.cls;
        info->range_id = range_id_of(r.r);
        info->range_section = r.origin == kSection ? r.section : nullptr;
        info->range_section_offset = uintptr_t(address) - uintptr_t(r.base);
        uint32_t e = r.entry;
        if (!(e & kIdx) || (e & kPriv)) {
            describe(r, address, e, info);   // private memory, an alias of it, or nothing: no page to hold
            info->here = nullptr;            // false holds nothing, so it hands out no pointer (xl_mem_query does)
            return false;
        }
        uint32_t page = (e & kIdx) - 1;
        bool held = phys_hold(page);
        // Taking the reference and reading the entry are two steps: read it again. Unchanged, the page held is the
        // one the address shows (a title mapping keeps its own reference meanwhile, so it cannot have gone; an alias
        // shows whatever page has that index, as the console GPU's page table would).
        Found again;
        if (find<true>(address, &again) && again.r == r.r && again.gen == r.gen && again.entry == e) {
            if (!held) {
                describe(r, address, e, info);   // an alias of a page that was freed and is shown nowhere
                info->here = nullptr;
                info->section = nullptr;
                return false;
            }
            describe(r, address, e, info);
            g_n.holds_now.fetch_add(1, std::memory_order_relaxed);
            add(g_n.hold_calls);
            return true;
        }
        if (held) {
            phys_unref(page);   // the address shows something else now: let go and look again
        }
    }
}

// A hold and a mapping are both references of the page, so an unhold without its hold cannot always be told from a
// right one: refused when no hold is out at all, or when the page has no reference left (then it would wrap the
// count into the flags and the page could never be freed: audit 2 #3). Logged, counted, nothing changed.
XL_MEM_API void xl_mem_unhold(uint32_t page) {
    int64_t holds = g_n.holds_now.load(std::memory_order_relaxed);
    bool ok = false;
    while (holds > 0 && !g_n.holds_now.compare_exchange_weak(holds, holds - 1, std::memory_order_relaxed)) {
    }
    if (holds > 0) {
        ok = phys_unref(page);   // the last reference of a page the title freed meanwhile gives it back (XL_MEM_FREED)
        if (!ok) {
            g_n.holds_now.fetch_add(1, std::memory_order_relaxed);
        } else {
            add(g_n.unholds);
        }
    }
    if (!ok && g_n.unhold_refused.fetch_add(1, std::memory_order_relaxed) < 8) {
        xl::log("xmem: xl_mem_unhold(page %u) without a hold (%lld holds out in all; %s): refused", page, (long long)holds,
                holds > 0 ? "the page has no reference to give back" : "none");
    }
}

// Page numbers as XMemAllocatePhysicalPages gave them (page lists of DirectStorage name pages so).
XL_MEM_API void* xl_mem_page_here(uintptr_t number) {
    uint32_t page;
    if (!number_to_page(number, &page) || !(g_phys.meta[page].load(std::memory_order_acquire) & kAllocated)) {
        return nullptr;
    }
    phys_touch(page);   // whoever has the pointer may write: the page is not fresh any more
    Loc loc;
    page_loc(page, &loc);
    return loc.here;
}

XL_MEM_API void* xl_mem_page_hold(uintptr_t number) {
    uint32_t page;
    if (!number_to_page(number, &page) || !phys_hold(page)) {
        return nullptr;
    }
    g_n.holds_now.fetch_add(1, std::memory_order_relaxed);
    add(g_n.hold_calls);
    Loc loc;
    page_loc(page, &loc);
    return loc.here;
}

XL_MEM_API void xl_mem_page_unhold(uintptr_t number) {
    uint32_t page;
    if (number_to_page(number, &page)) {
        xl_mem_unhold(page);
    }
}

// Audit X4C #6: a page a layer module wrote is marked (kLayerWritten in its watch word, until it is really freed): the
// graphics module classes the textures over it as streamed.
inline void layer_wrote(uint32_t page) {
    if (g_phys.watch && !(g_phys.watch[page].load(std::memory_order_relaxed) & kLayerWritten)) {
        g_phys.watch[page].fetch_or(kLayerWritten, std::memory_order_acq_rel);
    }
}
XL_MEM_API void xl_mem_pages_wrote(const uintptr_t* numbers, size_t count) {
    uint32_t first = ~0u, run = 0;
    for (size_t i = 0; i < count; i++) {
        uint32_t page;
        if (!number_to_page(numbers[i], &page)) {
            continue;
        }
        layer_wrote(page);
        if (run && page == first + run) {
            run++;
            continue;
        }
        if (run) {
            note(XL_MEM_PAGES_WRITTEN, nullptr, first, run);
        }
        first = page;
        run = 1;
    }
    if (run) {
        note(XL_MEM_PAGES_WRITTEN, nullptr, first, run);
    }
}

// Section 16 (S2): the same with the byte extent of the write: the request wrote `bytes` from `first_offset` in the
// first page of the list on (DirectStorage's DestinationPageOffset / DestinationSize). One entry per run of consecutive
// page indices; its `address` carries the run's extent (see xl_mem.h): the first byte's offset in the run's first page
// and the end of the last byte in its last page.
XL_MEM_API void xl_mem_pages_wrote2(const uintptr_t* numbers, size_t count, uint32_t first_offset, size_t bytes) {
    if (!bytes || first_offset >= 65536) {
        return;
    }
    const uint64_t end_all = uint64_t(first_offset) + bytes;
    size_t n = size_t((end_all + 65535) >> 16);
    n = n < count ? n : count;
    uint32_t first = ~0u, run = 0;
    size_t run_from = 0;
    auto flush = [&](size_t upto) {   // the run is list entries [run_from, upto)
        const uint64_t lo = run_from == 0 ? first_offset : 0;
        const uint64_t last = upto - 1;
        const uint64_t end = last == (end_all - 1) >> 16 ? ((end_all - 1) & 0xFFFF) + 1 : 65536;
        note(XL_MEM_PAGES_WRITTEN, reinterpret_cast<void*>(uintptr_t(lo | end << 32)), first, run);
    };
    for (size_t i = 0; i < n; i++) {
        uint32_t page;
        if (!number_to_page(numbers[i], &page)) {
            if (run) {
                flush(i);
            }
            run = 0;
            continue;
        }
        layer_wrote(page);
        if (run && page == first + run) {
            run++;
            continue;
        }
        if (run) {
            flush(i);
        }
        first = page;
        run = 1;
        run_from = i;
    }
    if (run) {
        flush(n);
    }
}

XL_MEM_API void xl_mem_pages_pending(const uintptr_t* numbers, size_t count, int delta) {
    if (!g_phys.pending) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        uint32_t page;
        if (!number_to_page(numbers[i], &page)) {
            continue;
        }
        std::atomic<uint16_t>& p = g_phys.pending[page];
        if (delta > 0) {
            p.fetch_add(uint16_t(delta), std::memory_order_acq_rel);
        } else {
            uint16_t v = p.load(std::memory_order_relaxed);
            while (v && !p.compare_exchange_weak(v, uint16_t(v > uint16_t(-delta) ? v + delta : 0), std::memory_order_acq_rel)) {
            }
        }
    }
}

XL_MEM_API bool xl_mem_page_state(uint32_t page, uint32_t* flags, uint16_t* pending) {
    if (flags) {
        // the meta bits of section 16 (kCandidate, kGpuHome, kCpuLatched) come with steps S4 / S5
        *flags = g_phys.watch && page < g_phys.max_chunks * kChunkPages &&
                         (g_phys.watch[page].load(std::memory_order_acquire) & kLayerWritten)
                     ? XL_MEM_PAGE_LAYER_WRITTEN
                     : 0;
    }
    if (!g_phys.pending || page >= g_phys.max_chunks * kChunkPages) {
        if (pending) {
            *pending = 0;
        }
        return false;
    }
    if (pending) {
        *pending = g_phys.pending[page].load(std::memory_order_acquire);
    }
    return true;
}

// Audit X4 #10(a): our vectored handler is first only until another module asks to be first (a crash reporter, an
// overlay, a driver's DLL); such a handler then sees every watch fault before us. Where ours stands is read once, at the
// first add (the start of step C), from the handle AddVectoredExceptionHandler returned: it is the handler's entry in
// ntdll's list (a LIST_ENTRY first); walking Blink until the list head (inside ntdll's image) counts the handlers
// before ours, Flink the ones after. Undocumented layout, so the walk is bounded and guarded; it only feeds a log line.
void veh_position(int* before, int* after) {
    *before = *after = -1;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!g_fault_handler || !ntdll) {
        return;
    }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<char*>(ntdll) + reinterpret_cast<IMAGE_DOS_HEADER*>(ntdll)->e_lfanew);
    const uintptr_t lo = uintptr_t(ntdll), hi = lo + nt->OptionalHeader.SizeOfImage;
    __try {
        auto* self = static_cast<LIST_ENTRY*>(g_fault_handler);
        int n = 0;
        for (LIST_ENTRY* e = self->Blink; n < 64; e = e->Blink, n++) {
            if (uintptr_t(e) >= lo && uintptr_t(e) < hi) {
                *before = n;
                break;
            }
        }
        n = 0;
        for (LIST_ENTRY* e = self->Flink; n < 64; e = e->Flink, n++) {
            if (uintptr_t(e) >= lo && uintptr_t(e) < hi) {
                *after = n;
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *before = *after = -2;
    }
}
std::atomic<uint32_t> g_watch_reported;
std::atomic<uint64_t> g_lift_given_up_said;
void watch_report() {
    if (!g_watch_reported.load(std::memory_order_relaxed) && !g_watch_reported.exchange(1)) {
        int before, after;
        veh_position(&before, &after);
        xl::log("xmem watch: the first arm; xmem's vectored handler has %d handler(s) before it and %d after it (-1: not "
                "found, -2: the list could not be read)%s", before, after,
                before > 0 ? ": WATCH FAULTS GO THROUGH ANOTHER HANDLER FIRST" : "");
    }
    const uint64_t given = g_w.lift_given_up.load(std::memory_order_relaxed);
    if (given != g_lift_given_up_said.load(std::memory_order_relaxed) && g_lift_given_up_said.exchange(given) != given) {
        xl::log("xmem watch: %llu write fault(s) on watched views whose lift the host refused %u times in a row went to the title "
                "(retried lifts so far %llu)", given, kLiftTries, g_w.lift_retries.load(std::memory_order_relaxed));
    }
}

// X4 (docs 15.2): the watch. Both calls hold kArming of one page at a time (taken by compare-and-swap, waited for by
// yielding), then the stripe of one view at a time (exclusive, one VirtualProtect under it), then nothing. A page that
// is armed and not being armed needs one compare-and-swap (add) and a count above 1 one more (end).
// Audit X4C: add2 with XL_MEM_WATCH_URGENT marks the pages kUrgent (their hits go up the urgent counter too); the slow
// paths run under the priority ceiling (#8 (a)).
XL_MEM_API size_t xl_mem_watch_add(const uint32_t* pages, size_t count) { return xl_mem_watch_add2(pages, count, 0); }
XL_MEM_API size_t xl_mem_watch_add2(const uint32_t* pages, size_t count, uint32_t flags) {
    if (!g_phys.watch || !pages) {
        return 0;
    }
    watch_report();   // once: where the handler stands among the vectored handlers; lifts the handler gave up (#7)
    Mutating busy;   // the audit compares kWatch with the counts
    Ceiling ceiling;
    const bool urgent = (flags & XL_MEM_WATCH_URGENT) != 0;
    const uint32_t mark = urgent ? kUrgent : 0;
    const uint32_t max_page = g_phys.max_chunks * kChunkPages;
    size_t full = 0;
    for (size_t i = 0; i < count; i++) {
        const uint32_t page = pages[i];
        if (page >= max_page) {
            add(g_w.unwatchable);
            continue;
        }
        add(g_w.adds);
        std::atomic<uint32_t>& w = g_phys.watch[page];
        uint32_t v = w.load(std::memory_order_acquire);
        bool done = false;
        while ((v & kArmed) && !(v & (kArming | kFlight | kPending)) && (v & kWCount) && (v & kWCount) < kWCount) {
            if (w.compare_exchange_weak(v, (v + 1) | mark, std::memory_order_acq_rel)) {   // armed: every view is protected
                done = true;
                break;
            }
        }
        if (done) {
            if (v & kPartial) {
                add(g_w.unwatchable);
            } else {
                full++;
            }
            continue;
        }
        ceiling.raise();
        v = arming_take(page);
        if ((v & kWCount) == kWCount) {
            arming_give(page, 0, (v & kPartial) != 0);
            add(g_w.unwatchable);   // 65535 reads of one page: not counted further (never: the graphics module has one a record)
            continue;
        }
        if (!(v & kWCount)) {
            g_led[kLedWatchPages].make(0);
        }
        // The Dekker pair's store (15.3): armed (a locked instruction), THEN the copy of the view list. kUrgent with
        // kArmed: a hit seen after the arm counts as urgent.
        w.fetch_or(kArmed | mark, std::memory_order_seq_cst);
        add(g_w.arms);
        bool partial = false, busy_view = false;
        uint32_t busy_a16 = 0;
        Views views(page);
        partial = views.cut;   // a view left out of the list is not watched (audit X4 #4)
        for (size_t k = 0; k < views.n; k++) {
            switch (view_arm(page, views.a[k], true)) {
            case kVProtected:
                add(g_w.views_protected);
                break;
            case kVTitle:
            case kVFailed:
                partial = true;
                add(g_w.views_skipped);
                break;
            case kVBusy:
                busy_view = true;
                busy_a16 = views.a[k];
                add(g_w.views_skipped);
                break;
            default:
                add(g_w.views_skipped);
                break;
            }
        }
        // A kernel write in flight (audit X4 #1/#2) or a view left alone because its stripe stayed taken (#5): the page
        // stays un-armed, so that the fast path cannot claim it. In flight: its end writes the entry (numbered after the
        // kernel finished; also while this add holds kArming). Busy: written now (I11), the reader repairs it next round.
        // A pending kernel read (kPending) is never seen to end: not fully watched.
        const uint32_t now = w.load(std::memory_order_seq_cst);
        if ((now & kFlight) || busy_view) {
            const uint32_t was = w.fetch_and(~kArmed, std::memory_order_seq_cst);
            if ((was & kArmed) && busy_view) {
                note(XL_MEM_CPU_DIRTY, reinterpret_cast<void*>(uintptr_t(busy_a16) << 16), page, 1);
                watch_hit(was | (urgent ? kUrgent : 0));
            }
        }
        partial |= (now & kPending) != 0;
        arming_give(page, 1, partial);
        if (partial) {
            add(g_w.unwatchable);
        } else {
            full++;
        }
    }
    if (count) XL_TRACE("WATCH_ADD first %u last %u pages %zu fully %zu flags %x", pages[0], pages[count-1], count, full, flags);
    return full;
}

// `left` null: every end is done (a stripe a title thread holds is waited for). Else (xl_mem_watch_end_some, audit X4C
// #8 (b)) a last end whose view's stripe stays taken is left undone: the page keeps its count (not armed any more; a
// view still read-only lifts on its next write, without an entry) and goes into left[]; returns how many.
size_t watch_end_core(const uint32_t* pages, size_t count, uint32_t* left) {
    if (!g_phys.watch || !pages) {
        return 0;
    }
    Mutating busy;
    Ceiling ceiling;
    size_t n_left = 0;
    const uint32_t max_page = g_phys.max_chunks * kChunkPages;
    for (size_t i = 0; i < count; i++) {
        const uint32_t page = pages[i];
        if (page >= max_page) {
            add(g_w.unbalanced);
            continue;
        }
        add(g_w.ends);
        std::atomic<uint32_t>& w = g_phys.watch[page];
        uint32_t v = w.load(std::memory_order_acquire);
        bool done = false;
        while ((v & kWCount) > 1 && !(v & kArming)) {
            if (w.compare_exchange_weak(v, v - 1, std::memory_order_acq_rel)) {
                done = true;
                break;
            }
        }
        if (done) {
            continue;
        }
        ceiling.raise();
        v = arming_take(page);
        if (!(v & kWCount)) {
            arming_give(page, 0, false);
            add(g_w.unbalanced);   // an end without its add: nothing changes
            continue;
        }
        if ((v & kWCount) > 1) {
            arming_give(page, -1, (v & kPartial) != 0);
            continue;
        }
        // The last one: not armed any more (a view born from now on stays writable), then what is still read-only is
        // lifted; the count goes to 0 only after that (the audit: kWatch only on a view of a counted page).
        w.fetch_and(~kArmed, std::memory_order_seq_cst);
        Views views(page);
        bool busy_view = false;
        for (size_t k = 0; k < views.n; k++) {
            const ViewArm r = view_arm(page, views.a[k], false, left != nullptr);
            if (r == kVProtected) {
                add(g_w.views_lifted);
            } else if (r == kVBusy) {
                busy_view = true;
            }
        }
        if (busy_view) {
            arming_give(page, 0, (v & kPartial) != 0);   // the count stays: ended again later
            left[n_left++] = page;
            continue;
        }
        arming_give(page, -1, false);
        g_led[kLedWatchPages].drop(0);
    }
    return n_left;
}
XL_MEM_API void xl_mem_watch_end(const uint32_t* pages, size_t count) { watch_end_core(pages, count, nullptr); }
XL_MEM_API size_t xl_mem_watch_end_some(uint32_t* pages, size_t count) {
    return watch_end_core(pages, count, pages);   // (left[] aliases pages[]: written at an index <= the one being read)
}

XL_MEM_API uint64_t xl_mem_watch_hits(void) {
    return g_watch_hits.load(std::memory_order_acquire);
}
XL_MEM_API uint64_t xl_mem_watch_urgent_hits(void) {
    return g_watch_urgent_hits.load(std::memory_order_acquire);
}
XL_MEM_API void xl_mem_note_busy(int delta) {
    g_busy_opens.fetch_add(delta, std::memory_order_acq_rel);
}

XL_MEM_API void xl_mem_get_watch_stats(xl_mem_watch_stats* out) {
    auto get = [](const std::atomic<uint64_t>& c) { return c.load(std::memory_order_relaxed); };
    const double ns = 1e9 / double(g_ticks_per_second);
    out->pages_counted = uint64_t(g_led[kLedWatchPages].objects.load(std::memory_order_relaxed));
    out->adds = get(g_w.adds);
    out->ends = get(g_w.ends);
    out->arms = get(g_w.arms);
    out->views_protected = get(g_w.views_protected);
    out->views_skipped = get(g_w.views_skipped);
    out->views_lifted = get(g_w.views_lifted);
    out->views_born_protected = get(g_w.born_protected);
    out->hits = g_watch_hits.load(std::memory_order_relaxed);
    out->secondary_faults = get(g_w.secondary);
    out->title_protect_hits = get(g_w.title_hits);
    out->title_protected_views = get(g_w.title_views);
    out->kernel_write_hits = get(g_w.kernel_hits);
    out->kernel_pending = get(g_w.kernel_pending);
    out->unwatchable_pages = get(g_w.unwatchable);
    out->protect_failed = get(g_w.protect_failed);
    out->unbalanced_ends = get(g_w.unbalanced);
    out->handler_faults = get(g_w.handler_faults);
    out->handler_ns_sum = uint64_t(double(get(g_w.handler_ticks)) * ns);
    out->handler_ns_max = uint64_t(double(get(g_w.handler_max)) * ns);
    const int64_t entries = g_w.rev_entries.load(std::memory_order_relaxed);
    out->rev_entries = uint64_t(entries > 0 ? entries : 0);
    out->rev_nodes = uint64_t(g_led[kLedRevNodes].objects.load(std::memory_order_relaxed));
    out->kernel_calls = get(g_w.kernel_calls);
    out->kernel_pieces = get(g_w.kernel_pieces);
    out->kernel_done_dirty = get(g_w.kernel_done_dirty);
    out->flight_skips = get(g_w.flight_skips);
    out->flight_stuck = get(g_w.flight_stuck);
    out->born_refused = get(g_w.born_refused);
    out->views_cut = get(g_w.views_cut);
    out->arm_backoffs = get(g_w.arm_backoffs);
    out->arming_waits = get(g_w.arming_waits);
    out->stripe_waits = get(g_w.stripe_waits);
    out->stripe_wait_ns = uint64_t(double(get(g_w.stripe_wait_ticks)) * ns);
    out->lift_retries = get(g_w.lift_retries);
    out->lift_given_up = get(g_w.lift_given_up);
    out->freed_disarmed = g_w_freed_disarmed.load(std::memory_order_relaxed);
    out->urgent_hits = g_watch_urgent_hits.load(std::memory_order_relaxed);
    out->ceiling_raises = get(g_wh.ceiling_raises);
    out->end_busy = get(g_wh.end_busy);
    for (int b = 0; b < XL_MEM_WATCH_HIST && b < kHist; b++) {
        out->hist_stripe[b] = get(g_wh.stripe[b]);
        out->hist_lift[b] = get(g_wh.lift[b]);
        out->hist_hold[b] = get(g_wh.hold[b]);
    }
    out->stripe_worst_ns = uint64_t(double(get(g_wh.stripe_worst)) * ns);
    out->lift_worst_ns = uint64_t(double(get(g_wh.lift_worst)) * ns);
    out->hold_worst_ns = uint64_t(double(get(g_wh.hold_worst)) * ns);
    out->stripe_worst_prio = g_wh.stripe_prio.load(std::memory_order_relaxed);
    out->lift_worst_prio = g_wh.lift_prio.load(std::memory_order_relaxed);
    out->hold_worst_prio = g_wh.hold_prio.load(std::memory_order_relaxed);
    out->slow_faults = get(g_wh.slow);
    out->slow_faults_busy = get(g_wh.slow_busy);
}

XL_MEM_API size_t xl_mem_resolve(const void* address, size_t bytes, xl_mem_span* spans, size_t max, size_t* done) {
    const char* start = static_cast<const char*>(address);
    if (uintptr_t(start) + bytes < uintptr_t(start)) {
        bytes = ~uintptr_t(0) - uintptr_t(start);   // to the end of the address space (the ranges end long before)
    }
    const char* const end = start + bytes;
    const uint32_t max_pages = g_phys.max_chunks * kChunkPages;
    std::atomic<uint32_t>* const meta = g_phys.meta;
    char* const window = g_phys.window;
    const char* at;
    size_t n;
    // The entries of a range are read without a lock and checked once, when the walk leaves the range: if it was
    // released meanwhile (its table maybe reused), the whole answer is made again.
again:
    at = start;
    n = 0;
    while (at < end) {
        Found r;
        if (!find(at, &r)) {
            break;
        }
        const char* stop = r.base + r.size < end ? r.base + r.size : end;
        const bool priv = has_private(r);
        if (!r.slots) {   // private memory (or nothing): one stretch to the range's end
            char* here = priv ? const_cast<char*>(at) : nullptr;
            size_t piece = size_t(stop - at);
            if (n && ((here && spans[n - 1].here && static_cast<char*>(spans[n - 1].here) + spans[n - 1].bytes == here) ||
                      (!here && !spans[n - 1].here))) {
                spans[n - 1].bytes += piece;
            } else if (n == max) {
                break;
            } else {
                spans[n++] = {here, piece};
            }
            at = stop;
            continue;
        }
        bool full = false;
        while (at < stop) {
            size_t piece = kPage - (uintptr_t(at) & 0xffff);
            if (piece > size_t(stop - at)) {
                piece = size_t(stop - at);
            }
            uint32_t e = r.slots[size_t(at - r.base) >> 16].load(std::memory_order_acquire);
            uint32_t index = e & kIdx;
            char* here = priv ? const_cast<char*>(at) : nullptr;
            if (!index) {
            } else if (e & kPriv) {
                here = reinterpret_cast<char*>((uintptr_t(index) << 16) + (uintptr_t(at) & 0xffff));
            } else if (index - 1 < max_pages && (meta[index - 1].load(std::memory_order_acquire) & (kAllocated | kZombie))) {
                Loc loc;
                page_loc(index - 1, &loc);
                here = loc.here + (uintptr_t(at) & 0xffff);
            } else {
                here = nullptr;
            }
            if (n && ((here && spans[n - 1].here && static_cast<char*>(spans[n - 1].here) + spans[n - 1].bytes == here) ||
                      (!here && !spans[n - 1].here))) {
                spans[n - 1].bytes += piece;
            } else if (n == max) {
                full = true;
                break;
            } else {
                spans[n++] = {here, piece};
            }
            at += piece;
        }
        if (!r.still()) {
            goto again;
        }
        if (full) {
            break;
        }
    }
    if (done) {
        *done = size_t(at - start);
    }
    return n;
}

XL_MEM_API bool xl_mem_alias(void* to, const void* from, size_t pages) {
    Found target;
    char* at = static_cast<char*>(to);
    if (!find(to, &target) || (uintptr_t(to) & 0xffff) || (from && (uintptr_t(from) & 0xffff)) ||
        pages > (target.size - size_t(at - target.base)) >> 16 || (from && uintptr_t(from) + pages * kPage < uintptr_t(from))) {
        return false;
    }
    std::atomic<uint32_t>* table = ensure_slots(target);
    if (!table) {
        return false;
    }
    add(g_n.alias_calls);
    add(g_n.alias_pages, pages);
    size_t slot = size_t(at - target.base) >> 16;
    const char* source_at = static_cast<const char*>(from);
    Peek source_found;
    Peek* source = nullptr;
    uint32_t first = ~0u;
    bool ok = true;
    // Every table entry is written only while the range is known to be live: a mappable range's under its stripe
    // (release_range passes the stripes before its table goes back to the pool), another range's with this
    // thread's writer slot announced (see write_begin). So an alias never writes into a table another range has
    // taken since. A mappable target also owns references for the title's mappings in its table: with CPU access
    // the alias is a mapping like any other (set_unit); without, the alias replaces the title's mapping, whose
    // reference then goes.
    SRWLOCK* lock = nullptr;
    Drops drops;   // finished after the stripe and the writer slot are let go
    uintptr_t window = ~uintptr_t(0);
    const bool cpu = target.mappable && target.host_protect != PAGE_NOACCESS;
    Writer* writer = nullptr;
    if (!target.mappable && target.origin != kPlaceholders) {
        writer = my_writer();
        if (!writer || !write_begin(writer, target)) {
            return false;   // released meanwhile (or no memory for this thread's slot)
        }
    }
    uint32_t entries[64];
    bool gone = false;
    size_t changed = 0;
    for (size_t done = 0; done < pages;) {
        const size_t n = pages - done < 64 ? pages - done : 64;
        // What the source shows, without a lock; each source range is checked once when the walk leaves it, and
        // if it was released meanwhile, the chunk is read again.
        if (from) {
            for (;;) {
                bool stale = false;
                for (size_t k = 0; k < n; k++) {
                    const char* s = source_at + (done + k) * kPage;
                    if (!source || s < source->base || s >= source->base + source->size) {
                        if (source && source->slots && !source->still()) {
                            stale = true;
                            break;
                        }
                        source = peek(uintptr_t(s), &source_found) ? &source_found : nullptr;
                    }
                    uint32_t entry = 0;
                    uint32_t access = source ? source->gpu_access << 24 : 0;
                    std::atomic<uint32_t>* source_table = source ? source->slots : nullptr;
                    if (source_table) {
                        uint32_t e = source_table[size_t(s - source->base) >> 16].load(std::memory_order_acquire);
                        if (e & kIdx) {
                            entry = (e & (kIdx | kPriv)) | kAlias;
                            if (e & kAlias) access = e & kAliasAccess;
                        } else if (source->priv) {
                            entry = (uintptr_t(s) >> 40) ? 0 : (uint32_t(uintptr_t(s) >> 16) | kAlias | kPriv);
                        }
                    } else if (!(uintptr_t(s) >> 40)) {
                        entry = uint32_t(uintptr_t(s) >> 16) | kAlias | kPriv;   // private memory: the address is the memory
                    } else {
                        ok = false;
                    }
                    entries[k] = entry ? entry | access : 0;
                }
                if (!stale && source && source->slots && !source->still()) {
                    stale = true;
                }
                if (!stale) {
                    break;
                }
                source = nullptr;
            }
            if (!done && entries[0] && !(entries[0] & kPriv)) {
                first = (entries[0] & kIdx) - 1;
            }
        } else {
            memset(entries, 0, n * sizeof(uint32_t));
        }
        if (writer) {
            for (size_t k = 0; k < n; k++) {   // an alias-only table; an entry that stays as it is is no change
                if (table[slot + done + k].load(std::memory_order_relaxed) != entries[k]) {
                    table[slot + done + k].store(entries[k], std::memory_order_release);
                    changed++;
                }
            }
            done += n;
            continue;
        }
        for (size_t k = 0; k < n; k++) {
            const size_t i = done + k;
            const uint32_t entry = entries[k];
            if (target.mappable && (target.unit_shift != 16 || (cpu && (entry & kPriv)))) {
                ok = false;   // a 2 MiB-unit range takes whole units only; a CPU view of private memory cannot be made
                continue;
            }
            uintptr_t a = uintptr_t(at) + i * kPage;
            if ((a >> 21) != window) {
                if (lock) {
                    ReleaseSRWLockExclusive(lock);
                    lock = nullptr;
                }
                if (!lock_live(target, a, &lock)) {
                    ok = false;   // released meanwhile
                    gone = true;
                    break;
                }
                window = a >> 21;
            }
            if (cpu) {
                // The target is memory the title's CPU reads: then this is a mapping like any other (system calls).
                int result = set_unit(target, table, slot + i, entry & kIdx, drops);
                ok &= result >= 0;
                changed += result == kUnitChanged || result == kUnitLost;
            } else {
                uint32_t old = table[slot + i].load(std::memory_order_relaxed);
                if (old != (entry | (old & kSplit))) {
                    table[slot + i].store(entry | (old & kSplit), std::memory_order_release);
                    changed++;
                    if ((old & kIdx) && !(old & kAlias)) {
                        phys_unref((old & kIdx) - 1, &drops);   // the title's mapping that was there
                    }
                }
            }
        }
        if (gone) {
            break;
        }
        done += n;
    }
    if (changed) {
        target.r->changes.fetch_add(1, std::memory_order_relaxed);   // the stripe or writer slot is still ours: the live range
    }
    if (lock) {
        ReleaseSRWLockExclusive(lock);
    }
    if (writer) {
        write_end(writer);
    }
    drops.finish();
    if (changed) {
        note(XL_MEM_ALIASED, to, first, pages);   // nothing changed (the same entries again, or the range went first): no entry
        XL_TRACE("ALIAS %p %p %zu (%zu changed)", to, from, pages, changed);
        if (gpu_visible(target.cls)) {
            emit_map(to, pages, target.r->id);   // outside every lock (the stripe and the writer slot are let go above)
        }
    }
    return ok;
}

XL_MEM_API bool xl_mem_pin(const void* address, size_t bytes) {
    const char* at = static_cast<const char*>(address);
    if (uintptr_t(at) + bytes < uintptr_t(at)) {
        return false;
    }
    const char* end = at + bytes;
    bool ok = true;
    while (at < end) {
        Found r;
        if (!find(at, &r)) {
            return false;   // not title memory
        }
        if (r.mappable) {
            if (r.host_protect == PAGE_NOACCESS) {
                return false;   // the title's CPU has no view here and gets none: a host kernel call cannot use it
            }
            std::atomic<uint32_t>* table = r.slots;
            size_t unit_bytes = size_t(1) << r.unit_shift;
            size_t slot = (size_t(at - r.base) >> r.unit_shift) << (r.unit_shift - 16);
            uint32_t e = table[slot].load(std::memory_order_acquire);
            if (!r.still()) {
                continue;
            }
            if (!(e & kIdx)) {
                ok = false;   // nothing mapped
            } else if (!(e & kView)) {
                Mutating busy;   // a view comes (the audit counts views)
                SRWLOCK* lock;
                if (!lock_live(r, uintptr_t(at), &lock)) {
                    continue;   // released meanwhile: look again
                }
                e = table[slot].load(std::memory_order_acquire);
                if (!(e & kIdx)) {
                    ok = false;
                } else if (!(e & kView)) {
                    uint32_t flags = e & kSplit, watched = 0;
                    if (materialize(r, r.base + (slot << 16), unit_bytes, (e & kIdx) - 1, &flags, &watched)) {
                        for (uint32_t i = 1; i < (1u << (r.unit_shift - 16)); i++) {
                            if ((watched >> i) & 1) {
                                table[slot + i].fetch_or(kWatch, std::memory_order_relaxed);
                            }
                        }
                        table[slot].store(flags | (e & kIdx) | (watched & 1 ? kWatch : 0), std::memory_order_release);
                        add(g_n.fault_materialized);
                    } else {
                        ok = false;
                    }
                }
                ReleaseSRWLockExclusive(lock);
            }
            at = r.base + (slot << 16) + unit_bytes;
        } else {
            // Private memory (or address space without it): the host knows what is committed and accessible.
            const char* stop = r.base + r.size < end ? r.base + r.size : end;
            while (at < stop) {
                MEMORY_BASIC_INFORMATION info;
                if (!VirtualQuery(at, &info, sizeof info) || info.State != MEM_COMMIT ||
                    !protection_allows(info.Protect, 0)) {
                    return false;
                }
                at = static_cast<const char*>(info.BaseAddress) + info.RegionSize;
            }
        }
    }
    return ok;
}

// Exported (the harness links the shipping module, so that it tests what the title runs), but inert unless the
// process says it is the harness: GULFSTREAM_XMEM_TEST=1, read at each call (rare, so no cost elsewhere).
XL_MEM_API void xl_mem_test_inject(uint32_t what, uint32_t count) {
    wchar_t v[4];
    if (GetEnvironmentVariableW(L"GULFSTREAM_XMEM_TEST", v, 4) != 1 || v[0] != L'1') {
        static std::atomic<uint32_t> said;
        if (said.fetch_add(1, std::memory_order_relaxed) < 2) {
            xl::log("xmem: xl_mem_test_inject(%u, %u) ignored: only the harness (GULFSTREAM_XMEM_TEST=1) injects failures", what, count);
        }
        return;
    }
    if (what == XL_MEM_TEST_PRESSURE) {
        g_test_pressure.store(count, std::memory_order_relaxed);
    } else if (what == XL_MEM_TEST_SKEW) {
        g_test_skew.store(count, std::memory_order_relaxed);
    } else if (what == XL_MEM_TEST_FAIL_UNMAP) {
        g_fail_unmaps.store(count, std::memory_order_relaxed);
    } else if (what == XL_MEM_TEST_FAIL_GROUP) {
        g_fail_groups.store(count, std::memory_order_relaxed);
    } else if (what == XL_MEM_TEST_FAIL_PROTECT) {
        g_fail_protects.store(count, std::memory_order_relaxed);
    } else if (what == XL_MEM_TEST_PAUSE_MAP) {
        g_pause_map.store(count, std::memory_order_release);   // 0 also lets a waiting call go on
        WakeByAddressAll(&g_pause_map);
    } else {
        (what == XL_MEM_TEST_FAIL_CUT ? g_fail_cuts : g_fail_maps).store(count, std::memory_order_relaxed);
    }
}

XL_MEM_API uint64_t xl_mem_epoch(void) {
    return g_sequence.load(std::memory_order_acquire);
}

XL_MEM_API size_t xl_mem_changes(uint64_t* cursor, xl_mem_change* out, size_t max, bool* lost) {
    uint64_t end = g_sequence.load(std::memory_order_acquire);
    uint64_t at = *cursor;
    size_t n = 0;
    if (lost) {
        *lost = false;
    }
    if (end - at > kJournal) {   // overwritten before it was read: go on from the oldest that is still there
        at = end - kJournal;
        if (lost) {
            *lost = true;
        }
    }
    while (at < end && n < max) {
        JournalEntry& e = g_journal[at & (kJournal - 1)];
        uint64_t tag = e.tag.load(std::memory_order_acquire);
        if (tag < at + 1) {
            break;   // its writer has the number but has not finished: next time
        }
        xl_mem_change c{at, e.address, e.what, e.page, e.count};
        if (tag != at + 1 || e.tag.load(std::memory_order_acquire) != tag) {
            if (lost) {
                *lost = true;   // overwritten under the reader
            }
            at = g_sequence.load(std::memory_order_acquire) - kJournal / 2;
            continue;
        }
        out[n++] = c;
        at++;
    }
    *cursor = at;
    return n;
}

XL_MEM_API void xl_mem_wrote(const void* address, size_t bytes) {
    uint32_t page = ~0u;
    Found r;
    const bool found = find<true>(address, &r);
    if (found) {
        if (r.slots) {
            uint32_t e = r.entry;
            if ((e & kIdx) && !(e & kPriv)) {
                page = (e & kIdx) - 1;
            }
        }
    }
    // Every page shown under the bytes is marked written by the layer (audit X4C #6), one lookup per 64 KiB.
    for (uintptr_t at = uintptr_t(address) & ~uintptr_t(0xFFFF), end = uintptr_t(address) + bytes; found && at < end; at += 0x10000) {
        Found q;
        if (find<true>(at, &q) && q.slots && (q.entry & kIdx) && !(q.entry & kPriv) &&
            (q.entry & kIdx) - 1 < g_phys.max_chunks * kChunkPages) {
            layer_wrote((q.entry & kIdx) - 1);
        }
    }
    note(XL_MEM_WRITTEN, address, page, bytes);
    XL_TRACE("WROTE %p %zx", address, bytes);
}

XL_MEM_API void xl_mem_word_begin(void* address, uint8_t size, xl_mem_word* t) {
    *t = {};
    t->page[0] = t->page[1] = ~0u;
    if ((size != 4 && size != 8) || uintptr_t(address) > UINTPTR_MAX - size) return;
    t->size = size;
    t->first = uint8_t((std::min)(uintptr_t(size), 65536 - (uintptr_t(address) & 65535)));
    for (unsigned i = 0; i < (t->first == size ? 1u : 2u); ++i) {
        void* at = static_cast<char*>(address) + (i ? t->first : 0);
        xl_mem_info m{};
        if (xl_mem_hold(at, &m)) {
            t->dest[i] = m.here;
            t->page[i] = m.page;
        } else if (!m.range_base || m.state == XL_MEM_AT_PRIVATE) {
            t->dest[i] = at; // ordinary host memory and private title buffers keep their API lifetime
        }
        XL_TRACE("QUEUE_WORD %p len %u page %u home %u", at, i ? size - t->first : t->first, t->page[i], m.home);
    }
}
XL_MEM_API bool xl_mem_word_store(const xl_mem_word* t, void* address, uint64_t value) {
    if (!t->size || !t->dest[0] || (t->first != t->size && !t->dest[1])) return false;
    __try {
        if (t->first != t->size) {
            memcpy(t->dest[0], &value, t->first);
            memcpy(t->dest[1], reinterpret_cast<const char*>(&value) + t->first, t->size - t->first);
        } else if (t->size == 4) {
            *static_cast<volatile uint32_t*>(t->dest[0]) = uint32_t(value);
        } else {
            *static_cast<volatile uint64_t*>(t->dest[0]) = value;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    for (unsigned i = 0; i < (t->first == t->size ? 1u : 2u); ++i) {
        if (g_trace_on.load(std::memory_order_relaxed)) {
            xl_mem_info current{};
            auto* va = static_cast<char*>(address) + (i ? t->first : 0);
            const bool mapped = xl_mem_query(va, &current);
            XL_TRACE("QUEUE_WORD_DONE %p held %u current %u home %u", va, t->page[i],
                     mapped ? current.page : ~0u, current.home);
        }
        if (t->page[i] == ~0u) continue;
        const auto page = t->page[i];
        const auto at = (uintptr_t(address) + (i ? t->first : 0)) & ~uintptr_t(65535);
        const auto old = g_phys.watch[page].fetch_and(~(kArmed | kLayerWritten), std::memory_order_acq_rel);
        if (old & (kWCount | kArming)) {
            note(XL_MEM_CPU_DIRTY, reinterpret_cast<void*>(at), page, 1);
            watch_hit(old);
        }
    }
    return true;
}
XL_MEM_API void xl_mem_word_end(const xl_mem_word* t) {
    for (uint32_t p : t->page)
        if (p != ~0u) xl_mem_unhold(p);
}

XL_MEM_API size_t xl_mem_held_wrote(const void* address, size_t bytes, const xl_mem_held_piece* held, size_t count) {
    if (!bytes) return 0;
    const uintptr_t start = uintptr_t(address);
    uintptr_t pending = start;
    const uintptr_t limit = start + bytes;
    if (limit < start) return 0;
    uint32_t first = ~0u;
    size_t remapped = 0;
    for (size_t i = 0; i < count; ++i) {
        const uintptr_t base = (start & ~uintptr_t(65535)) + (uint64_t(held[i].piece) << 16);
        if (base >= limit) break;
        const uintptr_t lo = (std::max)(base, start);
        const uintptr_t hi = lo + (std::min)(limit - lo, uintptr_t(65536 - (lo - base)));
        const uint32_t page = held[i].page;
        layer_wrote(page);   // the hold prevents recycling until after publication
        Found cur;
        if (find<true>(reinterpret_cast<const void*>(lo), &cur) && cur.slots && !(cur.entry & kPriv) &&
            (cur.entry & kIdx) == page + 1) {
            if (lo == pending) first = page;
            continue;
        }
        if (lo > pending) note(XL_MEM_WRITTEN, reinterpret_cast<void*>(pending), first, lo - pending);
        // The VA has a different owner. Notify physical aliases with the exact byte interval.
        const uintptr_t extent = (lo - base) | ((hi - base) << 32);
        note(XL_MEM_PAGES_WRITTEN, reinterpret_cast<void*>(extent), page, 1);
        XL_TRACE("HELD_REMAP %p %zx physical %u", reinterpret_cast<void*>(lo), hi - lo, page);
        pending = hi;
        first = ~0u;
        ++remapped;
    }
    if (limit > pending) note(XL_MEM_WRITTEN, reinterpret_cast<void*>(pending), first, limit - pending);
    XL_TRACE("HELD_WRITE %p %zx pieces %zu changed %zu", address, bytes, count, remapped);
    return remapped;
}

XL_MEM_API void xl_mem_set_backing(const xl_mem_backing* provider) {
    if (provider && provider->allocate && provider->release) {
        g_backing = *provider;
        g_has_backing.store(true, std::memory_order_release);
        xl::log("xmem: a backing provider is set: graphics pools are offered to it first");
    } else {
        g_has_backing.store(false, std::memory_order_release);
    }
}

XL_MEM_API void xl_mem_set_backing2(const xl_mem_backing2* provider) {
    if (provider && provider->allocate && provider->release) {
        g_backing2 = *provider;
        g_has_backing2.store(true, std::memory_order_release);
        xl::log("xmem: a backing provider (second version) is set: committed graphics ranges are offered to it first, with "
                "the address xmem would give them");
    } else {
        g_has_backing2.store(false, std::memory_order_release);
    }
}

XL_MEM_API void xl_mem_get_stats(xl_mem_stats* out) {
    auto get = [](const std::atomic<uint64_t>& c) { return c.load(std::memory_order_relaxed); };
    out->physical_pages_now = get(g_n.pages_now);
    out->physical_pages_peak = get(g_n.pages_peak);
    out->physical_chunks_now = get(g_n.chunks_now);
    out->physical_pages_held = get(g_n.pages_held);
    int64_t zombies = g_n.pages_zombie.load(std::memory_order_relaxed);
    out->physical_pages_zombie = uint64_t(zombies > 0 ? zombies : 0);
    int64_t priv = g_n.private_bytes.load(std::memory_order_relaxed);
    out->private_bytes_now = uint64_t(priv > 0 ? priv : 0);
    int64_t views = g_n.views_now.load(std::memory_order_relaxed);
    out->views_now = uint64_t(views > 0 ? views : 0);
    out->map_calls = get(g_n.map_calls);
    out->map_pages = get(g_n.map_pages);
    out->unmap_pages = get(g_n.unmap_pages);
    out->replace_pages = get(g_n.replace_pages);
    out->same_pages = get(g_n.same_pages);
    out->lazy_pages = get(g_n.lazy_pages);
    out->host_map = get(g_n.host_map);
    out->host_unmap = get(g_n.host_unmap);
    out->host_split = get(g_n.host_split);
    out->host_ns = get(g_n.host_ticks) * 1000000000ull / g_ticks_per_second;
    out->alias_calls = get(g_n.alias_calls);
    out->alias_pages = get(g_n.alias_pages);
    out->fault_waits = get(g_n.fault_waits);
    out->fault_materialized = get(g_n.fault_materialized);
    out->ranges_now = get(g_n.ranges_now);
    out->table_bytes = get(g_n.table_bytes);
    out->table_bytes_cached = g_table_cached.load(std::memory_order_relaxed);
    out->journal_sequence = g_sequence.load(std::memory_order_relaxed);
    int64_t holds = g_n.holds_now.load(std::memory_order_relaxed);
    out->holds_now = uint64_t(holds > 0 ? holds : 0);
    out->hold_calls = get(g_n.hold_calls);
    out->groups_now = get(g_groups_made) - get(g_groups_gone);
    out->groups_made = get(g_groups_made);
    out->group_failures = get(g_group_failures);
    out->group_splits = get(g_group_splits);
    out->group_no_home = get(g_group_no_home);
    out->range_homes_now = get(g_homes_made) - get(g_homes_gone);
    int64_t homed = g_homed_now.load(std::memory_order_relaxed);
    out->pages_homed = uint64_t(homed > 0 ? homed : 0);
    out->adopted = get(g_adopted);
    out->adopt_refused = get(g_adopt_refused);
    out->map_events = get(g_map_events);
    out->title_protect_uncached = get(g_title_protect_uncached);
}

// ===============================================================================================================
// Ledger, census, audit, budget and the governor (design steps 0 and 1: D13, D16).
namespace {

// The rows of the ledger, now. Rows kept in g_led are copied; the rest are read from the counters they mirror.
void ledger_rows(xl_ledger_row* rows) {
    for (unsigned i = 0; i < kLedCount; i++) {
        g_led[i].row(&rows[i], kLedNames[i], i < kLedTables);
    }
    auto get = [](const std::atomic<uint64_t>& c) { return c.load(std::memory_order_relaxed); };
    auto set = [&](unsigned i, int64_t objects, int64_t bytes, uint64_t made, uint64_t gone, int64_t peak) {
        rows[i].objects_now = objects;
        rows[i].bytes_now = bytes;
        rows[i].created = made;
        rows[i].destroyed = gone;
        rows[i].peak_bytes = peak > bytes ? peak : bytes;
    };
    int64_t held = int64_t(get(g_n.pages_made) - get(g_n.pages_freed));
    set(kLedPages, held, held * int64_t(kPage), get(g_n.pages_made), get(g_n.pages_freed), int64_t(get(g_n.pages_peak) * kPage));
    int64_t zombies = g_n.pages_zombie.load(std::memory_order_relaxed);
    set(kLedZombies, zombies, zombies * int64_t(kPage), get(g_n.zombies_made), get(g_n.zombies_gone), 0);
    set(kLedViews, g_n.views_now.load(std::memory_order_relaxed), g_n.view_bytes.load(std::memory_order_relaxed), get(g_n.views_made),
        get(g_n.views_gone), 0);
    set(kLedHolds, g_n.holds_now.load(std::memory_order_relaxed), 0, get(g_n.hold_calls), get(g_n.unholds), 0);
    int64_t chunks = int64_t(get(g_n.chunks_now));
    set(kLedHomeChunks, chunks, chunks * int64_t(kChunk), get(g_n.chunks_made), get(g_n.chunks_gone), 0);
    int64_t directory = int64_t(g_ranges_bytes + g_dir_bytes);
    int64_t tables = int64_t(get(g_n.table_bytes)) - int64_t(g_phys_books) - directory;
    set(kLedTables, int64_t(get(g_n.tables_made) - get(g_n.tables_gone)), tables, get(g_n.tables_made), get(g_n.tables_gone), 0);
    set(kLedTablesCached, 0, int64_t(g_table_cached.load(std::memory_order_relaxed)), 0, 0, 0);
    set(kLedDirectory, int64_t(g_range_next), directory, g_range_next, 0, 0);
    set(kLedPageBooks, g_phys_books ? 1 : 0, int64_t(g_phys_books), g_phys_books ? 1 : 0, 0, 0);
    set(kLedJournal, 1, int64_t(sizeof g_journal), 1, 0, 0);
    bool trace = g_trace_on.load(std::memory_order_relaxed);
    set(kLedTrace, trace ? 1 : 0, trace ? int64_t(2 * kTraceBuffer) : 0, trace ? 1 : 0, 0, 0);
}

// What a range's kind bits mean, for the census.
void describe_kind(uint32_t kind, char* out, size_t room) {
    _snprintf_s(out, room, _TRUNCATE, "CPU %s%s, GPU %s%s%s%s%s%s", (kind & XL_MEM_CPU_WRITE) ? "rw" : (kind & XL_MEM_CPU_READ) ? "r" : "none",
                (kind & XL_MEM_WRITE_COMBINE) ? " write-combined" : "",
                (kind & XL_MEM_GPU_WRITE) ? "rw" : (kind & XL_MEM_GPU_READ) ? "r" : "none", (kind & XL_MEM_GPU_EXECUTE) ? " execute" : "",
                (kind & XL_MEM_COHERENT) ? " coherent" : "", (kind & XL_MEM_GPU_NOCACHE) ? " uncached" : "",
                (kind & XL_MEM_GPU_OPTIMAL) ? ", GPU-optimal" : "", (kind & XL_MEM_LOW_4G) ? ", below 4 GiB" : "");
}

// The title's ranges grouped by what it asked for: class, flags, protection, page size, home. `wait`: take the
// directory lock (false at process exit: a killed thread may hold it; then nothing is printed).
void census(const char* why, bool wait) {
    struct Group {
        uint32_t cls, protect, kind;
        uint64_t flags;
        uint8_t page_shift;
        Origin origin;
        uint64_t count, reserved;
        int64_t committed;
    } groups[64];
    size_t n = 0, lost = 0, ranges = 0;
    if (wait) {
        AcquireSRWLockShared(&g_dir_lock);
    } else if (!TryAcquireSRWLockShared(&g_dir_lock)) {
        xl::log("xmem census (%s): the directory is locked (by a thread that ended): skipped", why);
        return;
    }
    uint32_t count = g_dir_count.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; i++) {
        const Range* r = g_dir[i].range;
        const Shape& s = r->shape;
        ranges++;
        size_t g = 0;
        while (g < n && !(groups[g].cls == s.cls && groups[g].flags == s.flags && groups[g].protect == s.protect &&
                          groups[g].page_shift == s.page_shift && groups[g].origin == s.origin)) {
            g++;
        }
        if (g == n) {
            if (n == 64) {
                lost++;
                continue;
            }
            groups[n++] = {s.cls, s.protect, s.kind, s.flags, s.page_shift, s.origin, 0, 0, 0};
        }
        groups[g].count++;
        groups[g].reserved += s.size;
        groups[g].committed += r->committed.load(std::memory_order_relaxed);
    }
    ReleaseSRWLockShared(&g_dir_lock);
    static const char* const homes[] = {"private memory", "address space for mappings", "provided", "one section"};
    xl::log("xmem census (%s): %zu ranges in %zu groups%s", why, ranges, n, lost ? " (more groups than 64: some left out)" : "");
    for (uint32_t c = 0; c < XL_MEM_CLASS_COUNT; c++) {
        for (size_t g = 0; g < n; g++) {
            if (groups[g].cls != c) {
                continue;
            }
            char kind[160];
            describe_kind(groups[g].kind, kind, sizeof kind);
            xl::log("xmem census (%s): %-14s flags %#llx protect %#x (%s), pages %s: %llu range(s), %.1f MiB reserved, %.1f MiB "
                    "committed, home %s",
                    why, kClassNames[c], (unsigned long long)groups[g].flags, groups[g].protect, kind,
                    groups[g].page_shift == 21 ? "2 MiB" : groups[g].page_shift == 16 ? "64 KiB" : "4 KiB",
                    (unsigned long long)groups[g].count, double(groups[g].reserved) / 1048576.0, double(groups[g].committed) / 1048576.0,
                    homes[groups[g].origin]);
        }
    }
}

// --- the governor's readings
std::atomic<uint64_t> g_vram_budget, g_vram_usage, g_vram_nonlocal;   // (system commit: g_sys_* above)
std::atomic<uint32_t> g_gov_ticks;
std::atomic<uint64_t> g_luid;        // low 32 | high 32 << 32, with g_luid_set
std::atomic<bool> g_luid_set, g_luid_changed;
std::atomic<Sink*> g_pressure_sink;

void budget_line(const char* why) {
    auto gib = [](uint64_t b) { return double(b) / double(1ull << 30); };
    int64_t title = g_title_bytes.load(std::memory_order_relaxed), peak = g_title_peak.load(std::memory_order_relaxed);
    uint64_t budget = g_vram_budget.load(std::memory_order_relaxed);
    xl::log("xmem budget (%s): title %.2f GiB of %.2f GiB (peak %.2f), %llu pages held; refused %llu calls (%.1f MiB); system commit "
            "%.1f of %.1f GiB, pressure %u; process commit %.2f GiB; video memory budget %.2f GiB, ours %.2f GiB, limit %.2f GiB, "
            "non-local %.2f GiB; pinned %.2f GiB; reported by the graphics module: heaps %.2f, staging %.2f, readback %.2f, metadata "
            "%.2f GiB; calls answered short: pages %llu, frees %llu, XMemVirtualAlloc failed %llu, host refusals %llu; governor looked %u times; "
            "view unmaps retried %llu (%.0f ms), zombie views %lld now (%.1f MiB; made %llu, gone %llu), unmaps failed otherwise %llu",
            why, gib(uint64_t(title > 0 ? title : 0)), gib(g_set.limit_mib << 20), gib(uint64_t(peak > 0 ? peak : 0)),
            (unsigned long long)(g_n.pages_made.load() - g_n.pages_freed.load()), (unsigned long long)g_n.refused_calls.load(),
            double(g_n.refused_bytes.load()) / 1048576.0, gib(g_sys_now.load()), gib(g_sys_limit.load()), g_pressure.load(),
            gib(g_proc_commit.load()), gib(budget), gib(g_vram_usage.load()), gib(budget > (1ull << 30) ? budget - (1ull << 30) : 0),
            gib(g_vram_nonlocal.load()), gib(uint64_t(g_n.pinned_bytes.load() > 0 ? g_n.pinned_bytes.load() : 0)),
            gib(uint64_t(g_n.reported[0].load() > 0 ? g_n.reported[0].load() : 0)), gib(uint64_t(g_n.reported[1].load() > 0 ? g_n.reported[1].load() : 0)),
            gib(uint64_t(g_n.reported[2].load() > 0 ? g_n.reported[2].load() : 0)), gib(uint64_t(g_n.reported[3].load() > 0 ? g_n.reported[3].load() : 0)),
            (unsigned long long)g_n.alloc_short.load(), (unsigned long long)g_n.free_short.load(), (unsigned long long)g_n.va_failed.load(),
            (unsigned long long)g_host_failures.load(), g_gov_ticks.load(), (unsigned long long)g_unmap_retried.load(),
            double(g_unmap_retry_ms.load()), (long long)g_led[kLedZombieViews].objects.load(),
            double(g_led[kLedZombieViews].bytes.load()) / 1048576.0, (unsigned long long)g_zviews_made.load(),
            (unsigned long long)g_zviews_gone.load(), (unsigned long long)g_unmap_failed_other.load());
    if (g_provided_asked.load(std::memory_order_relaxed)) {
        xl::log("xmem budget (%s): backing provider (second version) asked %llu times: gave %llu, declined %llu (the declined "
                "ranges are xmem's own: sections for pools); provided now %.2f GiB",
                why, (unsigned long long)g_provided_asked.load(), (unsigned long long)g_provided_given.load(),
                (unsigned long long)g_provided_declined.load(), gib(uint64_t(g_led[kLedHomeProvided].bytes.load() > 0 ? g_led[kLedHomeProvided].bytes.load() : 0)));
    }
}

// Video memory through DXGI: the governor thread only (never DllMain, never a title thread), and only once the graphics
// module named its adapter (xl_mem_set_adapter): by then DXGI is in the process already. Before, this module touches no
// DXGI at all: the governor loading it (a thread inside LoadLibrary holds the loader lock) while the process ended lost
// the exit report (audit 3 #6: ExitProcess 1000-1090 ms after the start, when the governor used to load it).
using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
IDXGIAdapter3* g_vram_adapter;   // governor thread only
bool g_vram_tried;
void vram_open() {
    if (g_vram_adapter && !g_luid_changed.exchange(false)) {
        return;
    }
    if (g_vram_adapter) {
        g_vram_adapter->Release();
        g_vram_adapter = nullptr;
    } else if (g_vram_tried && !g_luid_changed.exchange(false)) {
        return;
    }
    g_vram_tried = true;
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");   // the graphics module's (no reference taken: it stays loaded with it)
    if (!dxgi) {
        dxgi = LoadLibraryW(L"dxgi.dll");   // a caller of xl_mem_set_adapter without DXGI of its own (the harness)
    }
    auto create = dxgi ? reinterpret_cast<CreateDXGIFactory1Fn>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory6* factory = nullptr;
    if (!create || FAILED(create(__uuidof(IDXGIFactory6), reinterpret_cast<void**>(&factory)))) {
        xl::log("xmem: no DXGI factory: the video memory budget is not read");
        return;
    }
    uint64_t v = g_luid.load();
    LUID luid{DWORD(v), LONG(v >> 32)};
    HRESULT hr = factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&g_vram_adapter));
    factory->Release();
    if (FAILED(hr)) {
        g_vram_adapter = nullptr;
        xl::log("xmem: no adapter for the video memory budget (%#lx)", hr);
        return;
    }
    DXGI_ADAPTER_DESC1 desc{};
    g_vram_adapter->GetDesc1(&desc);
    xl::log("xmem: the governor reads the video memory of '%ls' (%llu MiB dedicated)", desc.Description,
            (unsigned long long)(desc.DedicatedVideoMemory >> 20));
}
void vram_read() {
    if (!g_set.vram || !g_luid_set.load(std::memory_order_acquire)) {
        return;
    }
    vram_open();
    if (!g_vram_adapter) {
        return;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonlocal{};
    if (SUCCEEDED(g_vram_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) {
        g_vram_budget.store(local.Budget, std::memory_order_relaxed);
        g_vram_usage.store(local.CurrentUsage, std::memory_order_relaxed);
    }
    if (SUCCEEDED(g_vram_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal))) {
        g_vram_nonlocal.store(nonlocal.CurrentUsage, std::memory_order_relaxed);
    }
}

// The pressure level from the system's commit headroom (D13.3), with 512 MiB of hysteresis on the way back.
void commit_read() {
    PERFORMANCE_INFORMATION p{};
    p.cb = sizeof p;
    if (K32GetPerformanceInfo(&p, sizeof p)) {
        uint64_t limit = uint64_t(p.CommitLimit) * p.PageSize, now = uint64_t(p.CommitTotal) * p.PageSize;
        g_sys_limit.store(limit, std::memory_order_relaxed);
        g_sys_now.store(now, std::memory_order_relaxed);
        uint64_t headroom = limit > now ? limit - now : 0;
        const uint64_t short_at = 6ull << 30, critical_at = 3ull << 30, back = 512ull << 20;
        uint32_t old = g_pressure.load(std::memory_order_relaxed), level = old;
        if (headroom < critical_at) {
            level = 2;
        } else if (headroom < short_at) {
            level = old == 2 && headroom < critical_at + back ? 2 : 1;
        } else {
            level = old && headroom < short_at + back ? (old == 2 ? 1 : old) : 0;
        }
        uint32_t forced = g_test_pressure.load(std::memory_order_relaxed);   // the harness (XL_MEM_TEST_PRESSURE)
        if (forced) {
            level = forced - 1;
        }
        if (level != old) {
            g_pressure.store(level, std::memory_order_relaxed);
            xl::log("xmem: commit pressure %u -> %u: %.2f GiB of the system's commit left (limit %.1f GiB)%s%s", old, level,
                    double(headroom) / double(1ull << 30), double(limit) / double(1ull << 30),
                    level ? ": the layer gives back what it can of its own; the title's requests are not refused for it" : "",
                    forced ? " (level forced by the harness)" : "");
            SinkFrame frame;
            Sink* sink = sink_enter(g_pressure_sink, &frame);
            if (sink) {
                reinterpret_cast<xl_mem_pressure>(sink->fn)(sink->ctx, level, headroom < short_at ? short_at - headroom : 0);
                sink_leave(&frame);
            }
        }
    }
    PROCESS_MEMORY_COUNTERS_EX c{};
    c.cb = sizeof c;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&c), sizeof c)) {
        g_proc_commit.store(c.PrivateUsage, std::memory_order_relaxed);
    }
}

DWORD WINAPI governor(void*) {
    SetThreadDescription(GetCurrentThread(), L"xmem governor");
    // The launcher ends a run with TerminateProcess, under which no module's exit code runs: it sets this event first
    // and waits (3 s at most) for the other one, so that the report of the end is in the log. The request is not
    // reset here: other modules wait for it too (gameinput's thread answers on its own event); once answered it is
    // no longer waited for.
    wchar_t name[64];
    swprintf_s(name, L"Local\\gulfstream-report-%lu", GetCurrentProcessId());
    HANDLE ask = CreateEventW(nullptr, TRUE, FALSE, name);
    swprintf_s(name, L"Local\\gulfstream-reported-%lu", GetCurrentProcessId());
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, name);
    uint64_t ticks_done = 0;
    bool answered = false;
    for (;;) {
        commit_read();
        vram_read();   // nothing before the graphics module named its adapter (see vram_open)
        zombie_views_retry();   // views the host did not let go of at their release (audit gpumem #4)
        g_gov_ticks.fetch_add(1, std::memory_order_relaxed);
        ticks_done++;
        if (g_set.ledger_seconds && ticks_done % (g_set.ledger_seconds * 4) == 0) {
            xl_ledger_row rows[kLedCount], base[kLedCount];
            ledger_rows(rows);
            AcquireSRWLockExclusive(&g_led_baseline_lock);
            const bool first = !g_led_has_baseline;
            if (first) {   // nobody took a baseline: the first lines are it, in full
                memcpy(g_led_baseline, rows, sizeof rows);
                g_led_has_baseline = true;
            } else {
                memcpy(base, g_led_baseline, sizeof base);
            }
            ReleaseSRWLockExclusive(&g_led_baseline_lock);
            if (first) {
                xl::ledger_log("xmem", "first", rows, kLedCount, nullptr);
                census("first", true);
            } else {
                xl::ledger_log("xmem", "every 30 s", rows, kLedCount, base);
            }
            budget_line("every 30 s");
        }
        if (g_set.audit && ticks_done % 120 == 0) {
            xl_mem_audit();
        }
        const bool tracing = g_trace_on.load(std::memory_order_relaxed);
        if (tracing) {
            trace_flush();
        }
        // 250 ms until the next look; woken earlier to write the trace (its buffer is filling) or for the report.
        HANDLE waits[2];
        DWORD nwaits = 0;
        if (ask && !answered) waits[nwaits++] = ask;
        if (tracing && g_trace_wake) waits[nwaits++] = g_trace_wake;
        const ULONGLONG due = GetTickCount64() + 250;
        bool report = false;
        for (;;) {
            ULONGLONG at = GetTickCount64();
            DWORD left = at < due ? DWORD(due - at) : 0;
            DWORD w = nwaits ? WaitForMultipleObjects(nwaits, waits, FALSE, left) : (Sleep(left), WAIT_TIMEOUT);
            if (w < WAIT_OBJECT_0 + nwaits && waits[w - WAIT_OBJECT_0] == g_trace_wake) {
                trace_flush();
                continue;
            }
            report = w < WAIT_OBJECT_0 + nwaits && waits[w - WAIT_OBJECT_0] == ask;
            break;
        }
        if (report) {
            answered = true;
            xl_mem_report("end (the launcher ends the run)");
            xl_mem_audit();
            if (tracing) {
                trace_flush();
            }
            if (done) {
                SetEvent(done);
            }
        }
    }
}

INIT_ONCE g_gov_once = INIT_ONCE_STATIC_INIT;
// Started by the title's first memory call (not at load: a copy of this module that is only loaded, as the harness's
// unload test does, has no thread). The thread keeps a reference on the module, so this code is never unloaded under it.
void governor_start() {
    InitOnceExecuteOnce(
        &g_gov_once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            HMODULE self;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&governor), &self);
            HANDLE t = CreateThread(nullptr, 64 << 10, governor, nullptr, 0, nullptr);
            if (t) {
                CloseHandle(t);
            } else {
                xl::log("xmem: FAILED to start the governor thread (error %lu): no budgets, no pressure levels", GetLastError());
            }
            return TRUE;
        },
        nullptr, nullptr);
}

// One pass of the audit; `quiet`: no call that changes the books was in flight before or after it, none entered
// meanwhile, and the counters' sum did not move (else its answer is not trusted: audit 3 #3). Holds are not in the
// sum: an unhold that ends a zombie changes the page books and pages_now in one turn of g_phys.lock, read below in one.
size_t audit_once(bool* quiet, char lines[][200], size_t max_lines) {
    auto snap = [] {
        return g_sequence.load() + g_n.map_calls.load() + g_n.alloc_calls.load() + g_n.free_calls.load() + g_n.views_made.load() +
               g_n.views_gone.load() + g_n.pages_made.load() + g_n.chunks_made.load() + uint64_t(g_title_bytes.load()) +
               g_n.heap_allocs.load() + g_n.heap_frees.load();
    };
    AcquireSRWLockShared(&g_writers_lock);   // no thread's slot comes or goes during the pass
    uint64_t calls_before = 0, calls_after = 0;
    bool idle_before = calls_quiet(&calls_before);
    uint64_t before = snap();
    size_t bad = 0;
    auto mismatch = [&](const char* what, long long seen, long long counted) {
        if (bad < max_lines) {
            _snprintf_s(lines[bad], 200, _TRUNCATE, "%s: the tables show %lld, the counters say %lld", what, seen, counted);
        }
        bad++;
    };
    // (d) views found by walking the range tables; ranges and commits by class
    int64_t views = 0, ranges[XL_MEM_CLASS_COUNT] = {}, reserved[XL_MEM_CLASS_COUNT] = {}, committed[XL_MEM_CLASS_COUNT] = {}, all = 0;
    int64_t sections = 0, section_bytes = 0;
    // X4: kWatch only on a view of a counted page; a sample of writable views (no kWatch, no kTitleProt) is asked of the
    // host after the directory lock (a read-only one there is a view nobody will lift).
    int64_t watch_stray = 0;
    uintptr_t samples[256];
    size_t sampled = 0, eligible = 0;
    uint64_t pick = 0x9E3779B97F4A7C15ull ^ g_sequence.load(std::memory_order_relaxed);
    const uint32_t max_page = g_phys.max_chunks * kChunkPages;
    AcquireSRWLockShared(&g_dir_lock);
    uint32_t count = g_dir_count.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; i++) {
        Range* r = g_dir[i].range;
        const Shape& s = r->shape;
        ranges[s.cls]++;
        reserved[s.cls] += int64_t(s.size);
        int64_t c = r->committed.load(std::memory_order_relaxed);
        committed[s.cls] += c;
        all += c;
        if (s.origin == kSection) {
            sections++;
            section_bytes += int64_t(s.size);
        }
        std::atomic<uint32_t>* table = r->slots.load(std::memory_order_acquire);
        if (s.mappable && table) {
            const size_t unit = size_t(1) << (s.unit_shift - 16);
            for (size_t slot = 0; slot < (s.size >> 16); slot++) {
                const uint32_t e = table[slot].load(std::memory_order_relaxed);
                views += (e & kView) != 0;
                const bool shown = (table[slot & ~(unit - 1)].load(std::memory_order_relaxed) & kView) != 0;
                if (e & kWatch) {
                    const uint32_t page = (e & kIdx) - 1;
                    watch_stray += !shown || (e & kAlias) || !(e & kIdx) || page >= max_page ||
                                   !(g_phys.watch[page].load(std::memory_order_relaxed) & kWCount);
                } else if (shown && !(e & kTitleProt) && s.host_protect == PAGE_READWRITE) {
                    const uintptr_t a = uintptr_t(s.base) + (slot << 16);
                    if (sampled < 256) {
                        samples[sampled++] = a;
                    } else {
                        pick ^= pick << 13, pick ^= pick >> 7, pick ^= pick << 17;
                        if (pick % (eligible + 1) < 256) {
                            samples[pick % 256] = a;
                        }
                    }
                    eligible++;
                }
            }
        }
    }
    ReleaseSRWLockShared(&g_dir_lock);
    // (e) bound pages = chunk slots in use; pages_now is changed under the same lock, so it is read inside
    int64_t used = 0;
    AcquireSRWLockShared(&g_phys.lock);
    for (uint32_t c = 0; c < g_phys.max_chunks; c++) {
        if (bit_get(g_phys.live, c) && g_phys.chunks[c].section) {
            used += kChunkPages - __popcnt(g_phys.chunks[c].free_mask);
        }
    }
    const int64_t pages_now = int64_t(g_n.pages_now.load());
    ReleaseSRWLockShared(&g_phys.lock);
    const int64_t views_now = g_n.views_now.load() + int64_t(g_test_skew.load(std::memory_order_relaxed));
    if (views != views_now) mismatch("views (walking the range tables)", views, views_now);
    // X4 (15.5 Leaks): the reverse map holds one entry per 64 KiB of title view; the watch counts match the ledger.
    if (g_phys.rev) {
        int64_t rev = 0, counted = 0;
        for (uint32_t page = 0; page < max_page; page++) {
            const uint32_t v = g_phys.rev[page].load(std::memory_order_relaxed);
            if (v & kRevMore) {
                SRWLOCK* lock = rev_lock(page);
                AcquireSRWLockShared(lock);
                uint32_t hops = 0;
                for (uint32_t k = g_phys.rev[page].load(std::memory_order_relaxed); (k & kRevMore) && hops < kRevNodesMax;) {
                    hops++;
                    k = g_rev_nodes[k & ~kRevMore].next;
                    k = k ? (k | kRevMore) : 0;
                }
                ReleaseSRWLockShared(lock);
                rev += hops;
            } else {
                rev += v != 0;
            }
            counted += (g_phys.watch[page].load(std::memory_order_relaxed) & kWCount) != 0;
        }
        const int64_t view_units = g_n.view_bytes.load() >> 16;
        if (rev != view_units) mismatch("reverse map entries (walking it) against title view bytes / 64 KiB", rev, view_units);
        if (rev != g_w.rev_entries.load()) mismatch("reverse map entries (walking it)", rev, g_w.rev_entries.load());
        if (counted != g_led[kLedWatchPages].objects.load()) mismatch("watched pages (walking the watch words)", counted, g_led[kLedWatchPages].objects.load());
        if (watch_stray) mismatch("kWatch entries not on a view of a counted page", watch_stray, 0);
        if (g_w.rev_missing.load()) mismatch("reverse map removals that found nothing", (long long)g_w.rev_missing.load(), 0);
        int64_t read_only = 0;
        for (size_t i = 0; i < sampled; i++) {
            MEMORY_BASIC_INFORMATION mi;
            read_only += VirtualQuery(reinterpret_cast<void*>(samples[i]), &mi, sizeof mi) && mi.State == MEM_COMMIT && mi.Protect != PAGE_READWRITE;
        }
        if (read_only) mismatch("writable title views (a sample) that the host shows read-only", read_only, 0);
    }
    if (used != pages_now) mismatch("bound pages (chunk slots in use)", used, (long long)pages_now);
    for (uint32_t c = 0; c < XL_MEM_CLASS_COUNT; c++) {
        char what[64];
        if (ranges[c] != g_led[kLedRange + c].objects.load() || reserved[c] != g_led[kLedRange + c].bytes.load()) {
            _snprintf_s(what, sizeof what, _TRUNCATE, "ranges of class %s", kClassNames[c]);
            mismatch(what, ranges[c], g_led[kLedRange + c].objects.load());
        }
        if (committed[c] != g_led[kLedCommit + c].bytes.load()) {
            _snprintf_s(what, sizeof what, _TRUNCATE, "committed bytes of class %s", kClassNames[c]);
            mismatch(what, committed[c], g_led[kLedCommit + c].bytes.load());
        }
    }
    if (all != g_n.private_bytes.load()) mismatch("committed bytes", all, g_n.private_bytes.load());
    if (sections != g_led[kLedHomeSection].objects.load() || section_bytes != g_led[kLedHomeSection].bytes.load())
        mismatch("sections", sections, g_led[kLedHomeSection].objects.load());
    int64_t parts = g_n.private_bytes.load() + int64_t(g_n.pages_made.load() - g_n.pages_freed.load()) * int64_t(kPage) +
                    g_led[kLedHeap].bytes.load();
    if (parts != g_title_bytes.load()) mismatch("the title's bytes (commits + pages + heap blocks)", parts, g_title_bytes.load());
    const bool same = snap() == before;
    bool idle_after = calls_quiet(&calls_after);
    ReleaseSRWLockShared(&g_writers_lock);
    *quiet = same && idle_before && idle_after && calls_before == calls_after;
    return bad;
}

}  // namespace

XL_MEM_API size_t xl_mem_audit(void) {
    char lines[16][200];
    // Called from inside a call that changes the books (a range callback): it can never be quiet. Else up to 64
    // passes: 8 at once, then one a millisecond (a title that is always inside some memory call keeps it skipped).
    const int attempts = this_thread_in_call() ? 0 : 64;
    for (int attempt = 0; attempt < attempts; attempt++) {
        bool quiet = false;
        size_t bad = audit_once(&quiet, lines, 16);
        if (quiet) {
            for (size_t i = 0; i < bad && i < 16; i++) {
                xl::log("xmem audit: MISMATCH %s", lines[i]);
            }
            static std::atomic<uint32_t> said;
            if (bad || said.fetch_add(1) < 4) {
                xl::log("xmem audit: %zu mismatches", bad);
            }
            return bad;
        }
        Sleep(attempt < 8 ? 0 : 1);
    }
    static std::atomic<uint64_t> skipped;
    if (say(skipped, 16)) {
        xl::log("xmem audit: skipped (%s)%s", attempts ? "calls that change the books were in flight during 64 attempts"
                                                       : "asked from inside such a call: a range callback", said_last(skipped, 16));
    }
    return 0;
}

XL_MEM_API const char* xl_mem_class_name(uint32_t cls) {
    return cls < XL_MEM_CLASS_COUNT ? kClassNames[cls] : "?";
}

XL_MEM_API size_t xl_mem_ledger(xl_ledger_row* out, size_t max) {
    xl_ledger_row rows[kLedCount];
    ledger_rows(rows);
    memcpy(out, rows, sizeof(xl_ledger_row) * (max < kLedCount ? max : kLedCount));
    return kLedCount;
}

XL_MEM_API void xl_mem_ledger_baseline(void) {
    xl_ledger_row rows[kLedCount];
    ledger_rows(rows);
    AcquireSRWLockExclusive(&g_led_baseline_lock);
    memcpy(g_led_baseline, rows, sizeof rows);
    g_led_has_baseline = true;
    ReleaseSRWLockExclusive(&g_led_baseline_lock);
    xl::log("xmem: ledger baseline taken (the periodic lines are differences to it)");
}

XL_MEM_API size_t xl_mem_ledger_leaks(void) {
    xl_ledger_row rows[kLedCount];
    ledger_rows(rows);
    return xl::ledger_leaks("xmem", rows, kLedCount);
}

// The X4 lines of a report: the kernel-read doors always (a run shows what went through them), the watch when
// anything was watched. At the process' end and when the launcher ends the run (xl_mem_report).
void watch_end_lines(const char* why) {
    // the kernel-read doors (audit X4 #3): always, so that a run shows what went through them
    xl::log("xmem kernel reads (%s): %llu NtReadFile* calls over title pages, %llu pieces of 64 KiB marked in flight, %llu "
            "returned pending, %llu stuck counts; %llu ended over a counted page (entries), %llu views lifted before a read",
            why, g_w.kernel_calls.load(), g_w.kernel_pieces.load(), g_w.kernel_pending.load(), g_w.flight_stuck.load(),
            g_w.kernel_done_dirty.load(), g_w.kernel_hits.load());
    if (g_w.adds.load() || g_w.title_views.load() || g_w.rev_missing.load() || g_w.rev_refused.load()) {
        xl_mem_watch_stats w;
        xl_mem_get_watch_stats(&w);
        xl::log("xmem watch (%s): pages counted %llu, adds %llu, ends %llu (unbalanced %llu), arms %llu; views protected %llu, skipped "
                "%llu, lifted %llu, protected at birth %llu; hits %llu, secondary faults %llu, title-protect hits %llu (views %llu), "
                "kernel-write hits %llu, kernel reads pending %llu, unwatchable %llu, protect refused %llu; handler %llu faults, %.1f us "
                "sum, %.1f us max (from its entry), stripe waits > 20 us %llu (%.1f us), lift retries %llu, given up %llu; armer "
                "back-offs %llu, kArming sleeps %llu, in-flight skips %llu, born refused %llu, lists cut %llu, freed while armed %llu; "
                "reverse map %llu entries, %llu nodes, %llu missing, %llu refused",
                why, w.pages_counted, w.adds, w.ends, w.unbalanced_ends, w.arms, w.views_protected, w.views_skipped, w.views_lifted,
                w.views_born_protected, w.hits, w.secondary_faults, w.title_protect_hits, w.title_protected_views, w.kernel_write_hits,
                w.kernel_pending, w.unwatchable_pages, w.protect_failed, w.handler_faults, double(w.handler_ns_sum) / 1e3,
                double(w.handler_ns_max) / 1e3, w.stripe_waits, double(w.stripe_wait_ns) / 1e3, w.lift_retries, w.lift_given_up,
                w.arm_backoffs, w.arming_waits, w.flight_skips, w.born_refused, w.views_cut, w.freed_disarmed, w.rev_entries,
                w.rev_nodes, g_w.rev_missing.load(), g_w.rev_refused.load());
    }}

XL_MEM_API void xl_mem_report(const char* why) {
    log_stats(why);
    watch_end_lines(why);
    wc_census_log(why);
    xl_ledger_row rows[kLedCount];
    ledger_rows(rows);
    xl::ledger_log("xmem", why, rows, kLedCount, nullptr);
    census(why, true);
    budget_line(why);
}

XL_MEM_API void xl_mem_get_budget(xl_mem_budget* out) {
    memset(out, 0, sizeof *out);
    int64_t title = g_title_bytes.load(), peak = g_title_peak.load();
    out->title_limit = g_set.limit_mib << 20;
    out->title_now = uint64_t(title > 0 ? title : 0);
    out->title_peak = uint64_t(peak > 0 ? peak : 0);
    out->pages_allocated = g_n.pages_made.load() - g_n.pages_freed.load();
    out->pages_bound = g_n.pages_now.load();
    out->refused_calls = g_n.refused_calls.load();
    out->refused_bytes = g_n.refused_bytes.load();
    int64_t pinned = g_n.pinned_bytes.load();
    out->pinned_bytes = uint64_t(pinned > 0 ? pinned : 0);
    for (int i = 0; i < 8; i++) {
        int64_t v = g_n.reported[i].load();
        out->reported[i] = uint64_t(v > 0 ? v : 0);
    }
    out->system_commit_limit = g_sys_limit.load();
    out->system_commit_now = g_sys_now.load();
    out->process_commit = g_proc_commit.load();
    out->vram_budget = g_vram_budget.load();
    out->vram_usage = g_vram_usage.load();
    out->vram_limit = out->vram_budget > (1ull << 30) ? out->vram_budget - (1ull << 30) : 0;
    out->vram_nonlocal_usage = g_vram_nonlocal.load();
    out->pressure = g_pressure.load();
    out->governor_ticks = g_gov_ticks.load();
}

XL_MEM_API void xl_mem_report_commit(uint32_t kind, int64_t delta_bytes) {
    if (kind < 8) {
        g_n.reported[kind].fetch_add(delta_bytes, std::memory_order_relaxed);
    }
}

XL_MEM_API void xl_mem_on_pressure(xl_mem_pressure callback, void* context) {
    sink_set(g_pressure_sink, reinterpret_cast<void*>(callback), context);
}

XL_MEM_API void xl_mem_set_adapter(uint32_t luid_low, int32_t luid_high) {
    g_luid.store(uint64_t(luid_low) | (uint64_t(uint32_t(luid_high)) << 32));
    g_luid_set.store(true);
    g_luid_changed.store(true);
}

XL_MEM_API void xl_mem_on_range(xl_mem_range_event callback, void* context) {
    sink_set(g_range_sink, reinterpret_cast<void*>(callback), context);
}

XL_MEM_API void xl_mem_on_home(xl_mem_home_event callback, void* context) {
    sink_set(g_home_sink, reinterpret_cast<void*>(callback), context);
}
XL_MEM_API void xl_mem_on_map(xl_mem_map_event callback, void* context) {
    sink_set(g_map_sink, reinterpret_cast<void*>(callback), context);
}
XL_MEM_API bool xl_mem_home_get(uint32_t id, xl_mem_home* out) {
    if (!id || id >= kMaxHomes) {
        return false;
    }
    uint8_t kind = g_homes[id].kind.load(std::memory_order_acquire);
    if (kind != kHomeGroup && kind != kHomeRange) {
        return false;
    }
    home_desc(id, out);
    return true;
}

XL_MEM_API void* xl_mem_run_view(uint32_t id, uint64_t offset, uint64_t bytes) {
    if (!id || id >= kMaxHomes || !bytes || ((offset | bytes) & (kPage - 1))) {
        return nullptr;
    }
    void* view = nullptr;
    AcquireSRWLockShared(&g_phys.lock);
    const Home& home = g_homes[id];
    if (home.kind.load(std::memory_order_acquire) == kHomeGroup && offset <= home.size &&
        bytes <= home.size - offset && offset + bytes <= uint64_t(home.committed_pages) * kPage &&
        g_phys.chunks[home.first_chunk].section == home.section) {
        view = MapViewOfFile(home.section, FILE_MAP_WRITE, DWORD(offset >> 32), DWORD(offset), SIZE_T(bytes));
    }
    ReleaseSRWLockShared(&g_phys.lock);
    return view;
}

XL_MEM_API bool xl_mem_run_unview(void* view) { return unmap_once(view, 0); }
// Into the caller's buffer after the lock (it may be title memory, as for xl_mem_ranges): a copy on the stack first.
XL_MEM_API size_t xl_mem_homes(xl_mem_home* out, size_t max) {
    size_t n = 0;
    xl_mem_home mine[256];
    AcquireSRWLockShared(&g_homes_lock);
    for (uint32_t i = 1; i < kMaxHomes; i++) {
        uint8_t kind = g_homes[i].kind.load(std::memory_order_acquire);
        if (kind == kHomeGroup || kind == kHomeRange) {
            if (out && n < max && n < 256) {
                home_desc(i, &mine[n]);
            }
            n++;
        }
    }
    ReleaseSRWLockShared(&g_homes_lock);
    for (size_t i = 0; out && i < n && i < max && i < 256; i++) {
        out[i] = mine[i];
    }
    return n;
}

// The caller's buffer is written after the directory lock is let go (audit 3 #8): it may lie in title memory whose
// fault would want that lock again (a shared re-acquire behind a waiting writer never returns). The copy is made in
// a buffer of this module (on the stack up to 64 ranges, else from the process heap for the call).
XL_MEM_API size_t xl_mem_ranges(xl_mem_range* out, size_t max) {
    if (!out || !max) {
        return g_dir_count.load(std::memory_order_acquire);
    }
    xl_mem_range local[64];
    xl_mem_range* copy = local;
    size_t room = 64;
    for (;;) {
        AcquireSRWLockShared(&g_dir_lock);
        uint32_t count = g_dir_count.load(std::memory_order_relaxed);
        size_t want = count < max ? count : max;
        if (want <= room) {
            for (size_t i = 0; i < want; i++) {
                range_desc(g_dir[i].range->shape, g_dir[i].range, &copy[i]);
            }
            ReleaseSRWLockShared(&g_dir_lock);
            memcpy(out, copy, want * sizeof(xl_mem_range));
            if (copy != local) {
                HeapFree(GetProcessHeap(), 0, copy);
            }
            return count;
        }
        ReleaseSRWLockShared(&g_dir_lock);
        if (copy != local) {
            HeapFree(GetProcessHeap(), 0, copy);
        }
        room = want + 64;   // a few more: ranges may come meanwhile
        copy = static_cast<xl_mem_range*>(HeapAlloc(GetProcessHeap(), 0, room * sizeof(xl_mem_range)));
        if (!copy) {
            return 0;
        }
    }
}

XL_MEM_API bool xl_mem_set_pinned(void* base, size_t bytes, bool pinned) {
    Found f;
    const bool found = find(base, &f);
    if (!found || f.base != base || f.size != bytes || f.origin != kSection) {
        // Unpinning what is gone is no mistake (the pin went with the range: audit 3 #5); the rest is logged, 8 times.
        static std::atomic<uint64_t> said;
        if ((pinned || found) && say(said)) {
            xl::log("xmem: xl_mem_set_pinned(%p, %#zx, %d) refused: only a whole range backed by one section can be pinned%s", base, bytes,
                    pinned, said_last(said));
        }
        return false;
    }
    AcquireSRWLockExclusive(&f.r->split_lock);
    bool live = f.r->gen.load(std::memory_order_acquire) == f.gen;
    bool was = live && f.r->pinned.exchange(pinned);
    ReleaseSRWLockExclusive(&f.r->split_lock);
    if (!live) {
        return false;
    }
    if (was != pinned) {
        g_n.pinned_bytes.fetch_add(pinned ? int64_t(bytes) : -int64_t(bytes), std::memory_order_relaxed);
    }
    return true;
}

// ===============================================================================================================
// M1 census (GULFSTREAM_XMEM_WC_CENSUS=<pages>, a diagnostic, off by default): does anyone READ the title's write-combined
// pools with the CPU? Step B (design 14.7) homes them in video memory, where a CPU read costs 0.045 GiB/s. With the pools
// in RAM (XL_WC_POOL=ram), a thread arms <pages> random 64 KiB pages of every SHARED_WC section pool of 1 MiB and more
// with PAGE_NOACCESS for 100 ms at a time; the first access to an armed page faults into the handler below, which
// counts it (read or write, and whose code: the title's image, a module of ours, or the system's, the caller found by
// unwinding past system and runtime frames), gives the page its protection back and lets the access run again.
// Not seen: accesses by the kernel (a ReadFile into an armed page fails instead: counted by xcrdapi as a failed read)
// and by the GPU. A write fault may hide a read in the same instruction (read-modify-write): counted as a write.
SRWLOCK g_wc_lock = SRWLOCK_INIT;
struct WcPage { uintptr_t at; DWORD old; bool armed; };
WcPage g_wc_pages[1024];
uint32_t g_wc_n, g_wc_want;
std::atomic<uint64_t> g_wc_faults[2][4], g_wc_armed, g_wc_rounds, g_wc_protect_failed, g_wc_pages_read, g_wc_retries;
const char* const kWcWho[4] = {"the title", "our modules", "the system", "unknown"};
HMODULE g_wc_title, g_wc_self;

unsigned wc_who(uintptr_t pc) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(pc), &m) || !m) {
        return 3;
    }
    if (m == g_wc_title) {
        return 0;
    }
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(m, path, MAX_PATH);
    if (n && n < MAX_PATH) {
        for (wchar_t* c = path; *c; ++c) {
            *c = wchar_t(towlower(*c));
        }
        if (wcsstr(path, L"\\windows\\")) {
            return 2;   // ntdll, kernelbase, the CRT and the runtime's DLLs: look at the caller instead
        }
    }
    return 1;
}
// The first frame that is not the system's (memcpy of the CRT is the caller's read).
unsigned wc_attribute(const CONTEXT* c, uintptr_t* where) {
    CONTEXT ctx = *c;
    for (int depth = 0; depth < 8; depth++) {
        const uintptr_t pc = uintptr_t(ctx.Rip);
        const unsigned who = wc_who(pc);
        if (who != 2) {
            *where = pc;
            return who;
        }
        DWORD64 image = 0;
        PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
        if (!f) {
            ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);   // a leaf: the return address is on top of the stack
            ctx.Rsp += 8;
        } else {
            void* data = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, f, &ctx, &data, &frame, nullptr);
        }
        if (!ctx.Rip) {
            break;
        }
    }
    *where = uintptr_t(c->Rip);
    return 2;
}

LONG CALLBACK wc_fault(EXCEPTION_POINTERS* x) {
    const EXCEPTION_RECORD* record = x->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const ULONG_PTR access = record->ExceptionInformation[0];
    const uintptr_t a = record->ExceptionInformation[1];
    AcquireSRWLockExclusive(&g_wc_lock);
    for (uint32_t i = 0; i < g_wc_n; i++) {
        WcPage& page = g_wc_pages[i];
        if (a - page.at < 65536) {
            if (page.armed) {
                DWORD was;
                VirtualProtect(reinterpret_cast<void*>(page.at), 65536, page.old, &was);
                page.armed = false;
                uintptr_t where = 0;
                const unsigned who = wc_attribute(x->ContextRecord, &where);
                const unsigned kind = access == 1 ? 1 : 0;
                const uint64_t n = g_wc_faults[kind][who].fetch_add(1, std::memory_order_relaxed);
                if (kind == 0) {
                    g_wc_pages_read.fetch_add(1, std::memory_order_relaxed);
                }
                ReleaseSRWLockExclusive(&g_wc_lock);
                if (n < (kind == 0 ? 12u : 3u)) {
                    HMODULE m = nullptr;
                    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(where), &m);
                    wchar_t name[MAX_PATH] = L"?";
                    if (m) {
                        GetModuleFileNameW(m, name, MAX_PATH);
                    }
                    const wchar_t* base = wcsrchr(name, L'\\');
                    xl::log("xmem census: CPU %s of an armed write-combined page at %p by %s (%ls+%#llx, thread %lu)",
                            kind ? "WRITE" : "READ", reinterpret_cast<void*>(a), kWcWho[who], base ? base + 1 : name,
                            (unsigned long long)(where - uintptr_t(m)), GetCurrentThreadId());
                }
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            // Disarmed meanwhile by the census thread: the access may run again.
            ReleaseSRWLockExclusive(&g_wc_lock);
            g_wc_retries.fetch_add(1, std::memory_order_relaxed);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    ReleaseSRWLockExclusive(&g_wc_lock);
    return EXCEPTION_CONTINUE_SEARCH;
}

void wc_disarm_all() {   // under g_wc_lock
    for (uint32_t i = 0; i < g_wc_n; i++) {
        if (g_wc_pages[i].armed) {
            DWORD was;
            VirtualProtect(reinterpret_cast<void*>(g_wc_pages[i].at), 65536, g_wc_pages[i].old, &was);
            g_wc_pages[i].armed = false;
        }
    }
}

DWORD WINAPI wc_census_thread(void*) {
    uint64_t seed = ticks() | 1;
    xl_mem_range ranges[256];
    for (;;) {
        Sleep(100);
        const size_t n = xl_mem_ranges(ranges, 256);
        uint64_t total = 0;
        for (size_t i = 0; i < n && i < 256; i++) {
            if (ranges[i].cls == XL_MEM_CLASS_SHARED_WC && ranges[i].range_section && ranges[i].size >= (1u << 20)) {
                total += ranges[i].size >> 16;
            }
        }
        AcquireSRWLockExclusive(&g_wc_lock);
        wc_disarm_all();
        g_wc_n = 0;
        for (uint32_t k = 0; total && k < g_wc_want; k++) {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            uint64_t pick = seed % total;
            for (size_t i = 0; i < n && i < 256; i++) {
                if (!(ranges[i].cls == XL_MEM_CLASS_SHARED_WC && ranges[i].range_section && ranges[i].size >= (1u << 20))) {
                    continue;
                }
                const uint64_t pages = ranges[i].size >> 16;
                if (pick < pages) {
                    const uintptr_t at = uintptr_t(ranges[i].base) + (pick << 16);
                    DWORD old = 0;
                    if (VirtualProtect(reinterpret_cast<void*>(at), 65536, PAGE_NOACCESS, &old)) {
                        g_wc_pages[g_wc_n++] = {at, old, true};
                        g_wc_armed.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        g_wc_protect_failed.fetch_add(1, std::memory_order_relaxed);
                    }
                    break;
                }
                pick -= pages;
            }
        }
        g_wc_rounds.fetch_add(1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_wc_lock);
    }
}

void wc_census_start() {
    g_wc_want = uint32_t(env_number(L"GULFSTREAM_XMEM_WC_CENSUS", 0));
    if (!g_wc_want) {
        return;
    }
    if (g_wc_want > 1024) {
        g_wc_want = 1024;
    }
    g_wc_title = GetModuleHandleW(nullptr);
    AddVectoredExceptionHandler(1, wc_fault);   // in front of xmem's own (lazy views): it only takes armed pages
    if (HANDLE t = CreateThread(nullptr, 0, wc_census_thread, nullptr, 0, nullptr)) {
        CloseHandle(t);
    }
    xl::log("xmem census: GULFSTREAM_XMEM_WC_CENSUS=%u: that many random 64 KiB pages of the write-combined pools are armed "
            "(no access) for 100 ms at a time; every first CPU access to one is counted", g_wc_want);
}

void wc_census_log(const char* why) {
    if (!g_wc_want) {
        return;
    }
    xl::log("xmem census (%s): write-combined pools: %llu pages armed in %llu rounds (%llu refused); CPU READS: the title %llu, "
            "our modules %llu, the system %llu, unknown %llu; writes: the title %llu, our modules %llu, the system %llu, unknown "
            "%llu; faults after a disarm %llu", why, (unsigned long long)g_wc_armed.load(), (unsigned long long)g_wc_rounds.load(),
            (unsigned long long)g_wc_protect_failed.load(), (unsigned long long)g_wc_faults[0][0].load(),
            (unsigned long long)g_wc_faults[0][1].load(), (unsigned long long)g_wc_faults[0][2].load(),
            (unsigned long long)g_wc_faults[0][3].load(), (unsigned long long)g_wc_faults[1][0].load(),
            (unsigned long long)g_wc_faults[1][1].load(), (unsigned long long)g_wc_faults[1][2].load(),
            (unsigned long long)g_wc_faults[1][3].load(), (unsigned long long)g_wc_retries.load());
}

// ===============================================================================================================
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        g_ticks_per_second = uint64_t(frequency.QuadPart);
        g_stall_ticks = g_ticks_per_second / 50000;   // 20 us
        HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
        pVirtualAlloc2 = reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kernelbase, "VirtualAlloc2"));
        pMapViewOfFile3 = reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kernelbase, "MapViewOfFile3"));
        pUnmapViewOfFile2 = reinterpret_cast<UnmapViewOfFile2Fn>(GetProcAddress(kernelbase, "UnmapViewOfFile2"));
        pVirtualFree = reinterpret_cast<VirtualFreeFn>(GetProcAddress(kernelbase, "VirtualFree"));
        if (!pVirtualAlloc2 || !pMapViewOfFile3 || !pUnmapViewOfFile2 || !pVirtualFree) {
            xl::log("xmem: FAILED: this Windows has no placeholders (VirtualAlloc2/MapViewOfFile3)");
            return FALSE;
        }
        g_set.physical_gib = env_number(L"GULFSTREAM_XMEM_PHYS_GIB", 16);
        if (g_set.physical_gib < 1 || g_set.physical_gib > 64) {
            g_set.physical_gib = 16;
        }
        // The title's partition: the console's, Series X 13,312 MiB, Series S 8,572 MiB (design D13.1).
        wchar_t console[16] = L"";
        GetEnvironmentVariableW(L"GULFSTREAM_CONSOLE", console, 16);
        g_set.limit_mib = env_number(L"GULFSTREAM_TITLE_MB", env_number(L"GULFSTREAM_XMEM_LIMIT_MB", _wcsicmp(console, L"series-s") ? 13312 : 8572));
        g_set.sections = env_number(L"GULFSTREAM_XMEM_SECTIONS", 1) != 0;
        g_set.place_4g = env_number(L"GULFSTREAM_XMEM_PLACE_4G", 1) != 0;
        g_set.groups = env_number(L"GULFSTREAM_XMEM_GROUPS", 1) != 0;
        g_set.homes = env_number(L"GULFSTREAM_XMEM_HOMES", 1) != 0;
        g_set.protect_raw = env_number(L"XL_MEM_PROTECT_RAW", 0) != 0;
        g_set.vram = env_number(L"GULFSTREAM_XMEM_VRAM", 1) != 0;
        g_set.audit = env_number(L"XL_MEM_AUDIT", 0) != 0;
        g_set.ledger_seconds = env_number(L"XL_LEDGER_SECONDS", 30);
        {
            wchar_t path[MAX_PATH];
            if (GetEnvironmentVariableW(L"XL_MEM_TRACE", path, MAX_PATH) - 1u < MAX_PATH - 1u) {
                g_trace_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                g_trace_buffer[0] = static_cast<char*>(VirtualAlloc(nullptr, 2 * kTraceBuffer, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                g_trace_buffer[1] = g_trace_buffer[0] ? g_trace_buffer[0] + kTraceBuffer : nullptr;
                g_trace_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (g_trace_file != INVALID_HANDLE_VALUE && g_trace_buffer[0] && g_trace_wake) {
                    LARGE_INTEGER t;
                    QueryPerformanceCounter(&t);
                    g_trace_start = uint64_t(t.QuadPart);
                    g_trace_on.store(true);
                    xl::log("xmem: XL_MEM_TRACE: every memory call of the title goes to '%ls'", path);
                } else {
                    xl::log("xmem: XL_MEM_TRACE: '%ls' could not be opened (error %lu): no trace", path, GetLastError());
                }
            }
        }
        // Test runs only (GULFSTREAM_XMEM_TEST=1): XL_MEM_TEST_PRESSURE=<level> holds the governor's level there, so that a game
        // run can show that the title is not refused at level 2 (the harness uses xl_mem_test_inject instead).
        if (env_number(L"GULFSTREAM_XMEM_TEST", 0) == 1 && env_number(L"XL_MEM_TEST_PRESSURE", 0)) {
            g_test_pressure.store(uint32_t(env_number(L"XL_MEM_TEST_PRESSURE", 0)) + 1, std::memory_order_relaxed);
        }
        g_set.lazy = env_number(L"GULFSTREAM_XMEM_LAZY", 0) != 0;
        g_set.watch = env_number(L"GULFSTREAM_XMEM_WATCH", 0) != 0;
        g_set.large = env_number(L"GULFSTREAM_XMEM_LARGE", 0) != 0;
        g_set.hook_free = env_number(L"GULFSTREAM_XMEM_HOOK_FREE", 1) != 0;
        if (g_set.large) {
            // Large pages need the "lock pages in memory" right; without it every attempt falls back to 4 KiB.
            HANDLE token;
            if (OpenProcessToken(kProcess, TOKEN_ADJUST_PRIVILEGES, &token)) {
                TOKEN_PRIVILEGES p{};
                p.PrivilegeCount = 1;
                p.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
                LookupPrivilegeValueW(nullptr, L"SeLockMemoryPrivilege", &p.Privileges[0].Luid);
                AdjustTokenPrivileges(token, FALSE, &p, 0, nullptr, nullptr);
                if (GetLastError() != ERROR_SUCCESS) {
                    xl::log("xmem: GULFSTREAM_XMEM_LARGE=1 but this account lacks the 'lock pages in memory' right: 4 KiB pages");
                }
                CloseHandle(token);
            }
        }
        for (SRWLOCK& s : g_stripes) {
            InitializeSRWLock(&s);
        }
        low_fence_start();   // first: xmem's own reservations below would otherwise go low (bottom-up ASLR off)
        if (!dir_init()) {
            xl::log("xmem: FAILED to reserve the range directory");
            return FALSE;
        }
        phys_init();   // on failure the page space is empty: page calls fail, everything else works
        g_fault_handler = AddVectoredExceptionHandler(1, on_fault);
        wc_census_start();
        HMODULE exe = GetModuleHandleW(nullptr);
        int patched = g_set.hook_free ? patch_import(exe, nullptr, "VirtualFree", reinterpret_cast<void*>(title_VirtualFree)) : 0;
        int patched_protect = g_set.hook_free ? patch_import(exe, nullptr, "VirtualProtect", reinterpret_cast<void*>(title_VirtualProtect)) : 0;
        // X4 D22 (audit X4 #3): kernel writes into title memory are marked as intervals at ntdll's NtReadFile* doors.
        wchar_t kr[4];
        // GULFSTREAM_XMEM_KREADS=0: the NtReadFile* doors are not patched (an A/B switch; kernel writes into armed views then
        // fail as W4)
        const bool kreads_off = GetEnvironmentVariableW(L"GULFSTREAM_XMEM_KREADS", kr, 4) == 1 && kr[0] == L'0';
        int patched_reads = g_set.hook_free && !kreads_off ? patch_kernel_reads() : 0;
        g_title_hooks = reinterpret_cast<PXMEM_ALLOCATION_HOOKS>(GetProcAddress(GetModuleHandleW(nullptr), "__XMemAllocationHooks__"));
        xl::log("xmem: physical page space %llu GiB (address space only; window at %p), the title's partition %llu MiB, lazy "
                "views %d, write watch %d, large pages %d, pools as sections %d, graphics ranges within 4 GiB windows %d; the "
                "title's VirtualFree import patched in %d place(s), VirtualProtect in %d; NtReadFile/NtReadFileScatter in kernelbase/kernel32 in %d; the title's allocation hooks: %s",
                g_set.physical_gib, g_phys.window, g_set.limit_mib, g_set.lazy, g_set.watch, g_set.large, g_set.sections,
                g_set.place_4g, patched, patched_protect, patched_reads, g_title_hooks ? "exported (XMemAlloc/XMemFree call them)" : "none (default allocator)");
    } else if (reason == DLL_THREAD_DETACH) {
        writer_exit();
    } else if (reason == DLL_PROCESS_DETACH) {
        // The process ends (reserved != null): its other threads are gone, killed wherever they were, maybe holding
        // a lock of ours (the writers' lock, shared, in a release that waited in the writers' barrier: audit 2 #7, the
        // end line was missing in 59 of 114 starts). So nothing here takes a lock of ours; the line comes first.
        log_stats("end");
        watch_end_lines("end");
        if (g_n.ranges_now.load() || g_n.pages_made.load()) {   // the exit report (a copy that never served memory says nothing)
            xl_ledger_row rows[kLedCount];
            ledger_rows(rows);
            xl::ledger_log("xmem", "end", rows, kLedCount, nullptr);
            census("end", !reserved);
            budget_line("end");
        }
        if (g_trace_on.load()) {
            // At the process' end the other threads are gone: the buffer is written even if one died holding its
            // lock (then its last line may be torn; better than losing the tail of the trace).
            // The older buffer first; the governor may have died writing it (then its last write may repeat).
            bool locked = TryAcquireSRWLockExclusive(&g_trace_lock);
            char tail[96];
            int n = g_trace_lost ? _snprintf_s(tail, sizeof tail, _TRUNCATE, "# %llu lines lost (the governor wrote too slowly)\n",
                                               (unsigned long long)g_trace_lost)
                                 : 0;
            for (unsigned k = 0; k < 2; k++) {
                unsigned b = g_trace_active ^ 1 ^ k;
                DWORD written;
                if (g_trace_used[b]) {
                    WriteFile(g_trace_file, g_trace_buffer[b], DWORD(g_trace_used[b]), &written, nullptr);
                    g_trace_used[b] = 0;
                }
            }
            if (n > 0) {
                DWORD written;
                WriteFile(g_trace_file, tail, DWORD(n), &written, nullptr);
            }
            if (locked) {
                ReleaseSRWLockExclusive(&g_trace_lock);
            }
        }
        if (!reserved) {
            writer_exit();   // FreeLibrary: every thread of ours is in a sane state; this one's slot goes
        }
        // Unloaded (FreeLibrary) or the process ends: the title's import and the exception handler must not point
        // into this module's code any more.
        unpatch_imports();
        if (!reserved && g_phys.watch) {
            // Unloaded while the process goes on (audit X4 #9): the handler goes, so no view may stay read-only for the
            // watch. No lock here (as above); the title's own protections (kTitleProt) are left alone.
            uint32_t lifted = 0;
            for (uint32_t i = 0, n = g_dir_count.load(); i < n; i++) {
                Range* r = g_dir[i].range;
                const Shape& sh = r->shape;
                std::atomic<uint32_t>* table = r->slots.load(std::memory_order_acquire);
                if (!sh.mappable || !table) {
                    continue;
                }
                for (size_t k = 0; k < (sh.size >> 16); k++) {
                    if (table[k].load(std::memory_order_relaxed) & kWatch) {
                        DWORD old;
                        if (VirtualProtect(sh.base + (k << 16), kPage, sh.host_protect, &old)) {
                            table[k].fetch_and(~kWatch, std::memory_order_relaxed);
                            lifted++;
                        }
                    }
                }
            }
            if (lifted) {
                xl::log("xmem: unloaded with %u watched view(s): given their protection back before the handler went", lifted);
            }
        }
        if (g_fault_handler) {
            RemoveVectoredExceptionHandler(g_fault_handler);
            g_fault_handler = nullptr;
        }
        // Unloaded while the process goes on (FreeLibrary): give back this module's own address space and tables if
        // no title memory is left in them; with pages or ranges alive they stay (their views name our sections).
        if (!reserved) {
            // These extents still belong exclusively to the fence. A carved
            // title range has already left the array, even if it is still live.
            for (uint32_t i = 0; i < g_low_fences; ++i)
                pVirtualFree(reinterpret_cast<void*>(g_low_fence[i].begin), 0, MEM_RELEASE);
            g_low_fences = 0;
            g_low_fence_bytes = 0;
            if (!g_n.pages_now.load() && !g_n.chunks_now.load() && !g_n.ranges_now.load()) {
                if (g_phys.window) {
                    pVirtualFree(g_phys.window, 0, MEM_RELEASE);
                    pVirtualFree(g_phys.chunks, 0, MEM_RELEASE);
                }
                if (g_rev_nodes) {
                    pVirtualFree(g_rev_nodes, 0, MEM_RELEASE);   // the reverse map's node space and its slabs (audit X4 #9)
                    g_rev_nodes = nullptr;
                }
                pVirtualFree(g_ranges, 0, MEM_RELEASE);
                pVirtualFree(g_dir, 0, MEM_RELEASE);
                for (TableFree*& t : g_table_free) {
                    while (t) {
                        TableFree* next = t->next;
                        pVirtualFree(t, 0, MEM_RELEASE);
                        t = next;
                    }
                }
                while (g_writers) {
                    Writer* next = g_writers->next;
                    delete g_writers;
                    g_writers = next;
                }
            } else {
                xl::log("xmem: unloaded with title memory alive (%llu pages, %llu ranges): its address space stays",
                        g_n.pages_now.load(), g_n.ranges_now.load());
            }
        }
    }
    return TRUE;
}
