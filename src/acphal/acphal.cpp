// acphal.dll: the console's audio control processor (ACP) and the memory its audio hardware addresses (APU).
//
// What the title sees (SDK headers apu.h, acphal.h, shape*context.h; docs reference\audio\acphal, apu):
//   - APU memory: one cached and one non-cached heap (ApuCreateHeap), blocks from them (ApuAlloc) that have a CPU
//     address and a 32-bit APU address; conversions both ways (ApuMapVirtualAddress / ApuMapApuAddress).
//   - SHAPE context arrays (AcpHalAllocateShapeContexts): the "registers" of the audio blocks, written by the title
//     and by the hardware in memory both see.
//   - IAcpHal: Connect, SubmitCommand (typed commands with an id, the audio frame to run them in and an optional
//     notification address), PopMessage / GetNumMessages (messages the title registered for), Release.
//
// Design (and how it differs from the reference projects, whose code is not used):
//   - The APU address space is ONE reservation of ours: [cached heap][non-cached heap][context arrays]. An APU address
//     is kApuBase + offset, a CPU address base + offset: both conversions are an add and a range check, no table.
//     Pages are committed when a block is allocated and decommitted when a free range covers whole pages, so the
//     455 MiB the title reserves cost commit only for what it allocates. XCL gives every block its own host
//     allocation and keeps a list of regions to search; that costs a search per conversion and a reservation per
//     block. The blocks are kept in a fixed, sorted segment array per heap (bounded, nothing allocated per call).
//   - The context arrays do not come from the title's non-cached heap: the title asks for 0x226E00 bytes of it and
//     then allocates 0x222E00 of them itself, while its 350 XMA contexts alone are 0x5780 bytes. On the console the
//     XMA contexts are the decoder's register block; here they are the third part of the reservation.
//   - One engine thread ("acp") does what the coprocessor does: it takes commands in order at their audio frame
//     (128 samples at 48 kHz = 2.667 ms), applies them, writes notifications, posts messages, and runs the enabled
//     XMA contexts each frame. It sleeps on an address (WaitOnAddress, woken by SubmitCommand) while nothing needs a
//     frame clock, and on a high-resolution waitable timer only while contexts run or a command waits for a later
//     frame. A game thread never waits for it: SubmitCommand copies the command into a bounded ring under a lock held
//     for the copy only (ACP_E_QUEUE_FULL when full, as the console does).
#define WIN32_LEAN_AND_MEAN
#include "xl.h"
#include "xlrt.h"
#include "acphal_internal.h"

#include <acphal.h>
#include <synchapi.h>
#include <atomic>
#include <cstdint>
#include <cstring>

#pragma comment(lib, "synchronization.lib")

namespace acp {

// --- counters -------------------------------------------------------------------------------------------------
Counters g_n;

double g_ns_per_tick = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1e9 / double(f.QuadPart);
}();
uint64_t ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return uint64_t(t.QuadPart);
}

// --- the APU address space --------------------------------------------------------------------------------------
// One reservation; heap 0 = cached, heap 1 = non-cached, then the context arrays (their own bump area).
constexpr uint32_t kApuBase = 0x10000000;      // APU address of offset 0 (never 0: 0 means "none" in every structure)
constexpr uint32_t kPage = 4096;
constexpr uint32_t kMaxSegments = 4096;        // per heap: blocks + free ranges (the title makes a handful)
constexpr uint32_t kDefaultCached = 64u << 20; // apu.h: what a call before ApuCreateHeap gets
constexpr uint32_t kDefaultNonCached = 1u << 20;

struct Segment {
    uint32_t offset;    // from the start of the reservation
    uint32_t size;
    uint32_t used;      // 0 free, else 1
    uint32_t asked;     // bytes the title asked for (statistics)
};

struct Heap {
    uint32_t start, size;   // offsets in the reservation
    uint32_t count;         // segments in use
    Segment seg[kMaxSegments];
};

struct Space {
    SRWLOCK lock = SRWLOCK_INIT;
    uint8_t* base = nullptr;        // CPU address of offset 0
    uint32_t total = 0;             // bytes reserved
    uint32_t context_start = 0;     // offset of the context area
    uint32_t context_size = 0;
    bool created = false;
    bool contexts_allocated = false;
    Heap heap[2];
} g_space;

uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

// The context area: room for the maximum of every kind (acphal.h), 4 KiB aligned each.
uint32_t context_area_size() {
    uint32_t s = 0;
    s += align_up(ACP_MAX_NUM_SRC_CONTEXTS * sizeof(SHAPE_SRC_CONTEXT), kPage);
    s += align_up(ACP_MAX_NUM_EQCOMP_CONTEXTS * sizeof(SHAPE_EQCOMP_CONTEXT), kPage);
    s += align_up(ACP_MAX_NUM_FILTVOL_CONTEXTS * sizeof(SHAPE_FILTVOL_CONTEXT), kPage);
    s += align_up(ACP_MAX_NUM_DMA_CONTEXTS * sizeof(SHAPE_DMA_CONTEXT), kPage);
    s += align_up(ACP_MAX_NUM_XMA_CONTEXTS * sizeof(SHAPE_XMA_CONTEXT), kPage);
    s += align_up(ACP_MAX_NUM_PCM_CONTEXTS * sizeof(SHAPE_PCM_CONTEXT), kPage);
    return s;
}

// Commit / decommit [offset, offset + size) of the reservation, whole pages.
bool commit(uint32_t offset, uint32_t size) {
    uint32_t a = offset & ~(kPage - 1), b = align_up(offset + size, kPage);
    if (!VirtualAlloc(g_space.base + a, b - a, MEM_COMMIT, PAGE_READWRITE)) return false;
    return true;
}
void decommit_inside(uint32_t offset, uint32_t size) {
    uint32_t a = align_up(offset, kPage), b = (offset + size) & ~(kPage - 1);
    if (b > a) {
        VirtualFree(g_space.base + a, b - a, MEM_DECOMMIT);
        add(g_n.decommits, 1);
    }
}

// Under the exclusive lock.
HRESULT create_locked(uint32_t cached, uint32_t noncached) {
    if (g_space.created) return APU_E_HEAP_ALREADY_ALLOCATED;
    if (!cached) return E_INVALIDARG;
    if (!noncached) noncached = kDefaultNonCached;
    cached = align_up(cached, 1u << 16);
    noncached = align_up(noncached, 1u << 16);
    uint32_t ctx = context_area_size();
    uint64_t total = uint64_t(cached) + noncached + ctx;
    if (total > 0xC0000000ull) return E_OUTOFMEMORY;  // must stay inside 32-bit APU addresses above kApuBase
    // Reserve with room to start on 2 MiB, so that APU and CPU addresses share every alignment up to 2 MiB.
    uint8_t* r = (uint8_t*)VirtualAlloc(nullptr, size_t(total) + (2u << 20), MEM_RESERVE, PAGE_NOACCESS);
    if (!r) return E_OUTOFMEMORY;
    uint8_t* aligned = (uint8_t*)((uintptr_t(r) + (2u << 20) - 1) & ~uintptr_t((2u << 20) - 1));
    VirtualFree(r, 0, MEM_RELEASE);
    r = (uint8_t*)VirtualAlloc(aligned, size_t(total), MEM_RESERVE, PAGE_NOACCESS);
    if (!r) {  // somebody took it in between: take any start (alignments above 4 KiB then only hold in APU space)
        r = (uint8_t*)VirtualAlloc(nullptr, size_t(total), MEM_RESERVE, PAGE_NOACCESS);
        if (!r) return E_OUTOFMEMORY;
    }
    g_space.base = r;
    g_space.total = uint32_t(total);
    g_space.heap[0].start = 0;
    g_space.heap[0].size = cached;
    g_space.heap[1].start = cached;
    g_space.heap[1].size = noncached;
    for (Heap& h : g_space.heap) {
        h.count = 1;
        h.seg[0] = {h.start, h.size, 0, 0};
    }
    g_space.context_start = cached + noncached;
    g_space.context_size = ctx;
    g_space.created = true;
    g_n.reserved_bytes.store(total, std::memory_order_relaxed);
    xl::log("acphal: APU heaps: cached %u KiB, non-cached %u KiB, contexts %u KiB at %p (APU %#x), one reservation",
            cached >> 10, noncached >> 10, ctx >> 10, r, kApuBase);
    return S_OK;
}

void ensure_created() {
    if (g_space.created) return;
    AcquireSRWLockExclusive(&g_space.lock);
    if (!g_space.created) {
        create_locked(kDefaultCached, kDefaultNonCached);
        xl::log("acphal: an APU call came before ApuCreateHeap: default heaps made (as the console does)");
    }
    ReleaseSRWLockExclusive(&g_space.lock);
}

// Find the segment that starts at `offset` (binary search); -1 when none.
int find_segment(const Heap& h, uint32_t offset) {
    int lo = 0, hi = int(h.count) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (h.seg[mid].offset == offset) return mid;
        if (h.seg[mid].offset < offset) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}
// The segment containing `offset`; -1 when none.
int containing_segment(const Heap& h, uint32_t offset) {
    int lo = 0, hi = int(h.count) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        const Segment& s = h.seg[mid];
        if (offset < s.offset) hi = mid - 1;
        else if (offset >= s.offset + s.size) lo = mid + 1;
        else return mid;
    }
    return -1;
}

void insert_segment(Heap& h, int at, Segment s) {
    memmove(&h.seg[at + 1], &h.seg[at], (h.count - at) * sizeof(Segment));
    h.seg[at] = s;
    h.count++;
}
void erase_segment(Heap& h, int at) {
    memmove(&h.seg[at], &h.seg[at + 1], (h.count - at - 1) * sizeof(Segment));
    h.count--;
}

// First fit. Returns the offset, or UINT32_MAX.
uint32_t heap_alloc(Heap& h, uint32_t size, uint32_t alignment) {
    uint32_t need = align_up(size, 4);
    for (uint32_t i = 0; i < h.count; i++) {
        Segment& s = h.seg[i];
        if (s.used || s.size < need) continue;
        uint32_t apu_start = align_up(kApuBase + s.offset, alignment);
        uint32_t start = apu_start - kApuBase;
        if (start < s.offset || uint64_t(start) + need > uint64_t(s.offset) + s.size) continue;
        uint32_t front = start - s.offset, back = s.offset + s.size - (start + need);
        if (h.count + (front ? 1 : 0) + (back ? 1 : 0) > kMaxSegments) return UINT32_MAX;
        Segment used{start, need, 1, size};
        uint32_t at = i;
        if (front) {
            s.size = front;
            at = i + 1;
            insert_segment(h, int(at), used);
        } else {
            s = used;
        }
        if (back) insert_segment(h, int(at + 1), Segment{start + need, back, 0, 0});
        return start;
    }
    return UINT32_MAX;
}

// Free the block at `offset`; merges with free neighbours and gives back whole pages.
bool heap_free(Heap& h, uint32_t offset, uint32_t* freed) {
    int i = find_segment(h, offset);
    if (i < 0 || !h.seg[i].used) return false;
    *freed = h.seg[i].size;
    h.seg[i].used = 0;
    h.seg[i].asked = 0;
    if (i + 1 < int(h.count) && !h.seg[i + 1].used) {
        h.seg[i].size += h.seg[i + 1].size;
        erase_segment(h, i + 1);
    }
    if (i > 0 && !h.seg[i - 1].used) {
        h.seg[i - 1].size += h.seg[i].size;
        erase_segment(h, i);
        i--;
    }
    decommit_inside(h.seg[i].offset, h.seg[i].size);
    return true;
}

Heap* heap_of_offset(uint32_t offset) {
    for (Heap& h : g_space.heap) {
        if (offset >= h.start && offset < h.start + h.size) return &h;
    }
    return nullptr;
}

// --- context arrays -------------------------------------------------------------------------------------------
Contexts g_ctx;

}  // namespace acp

using namespace acp;

// --- conversions shared with the engine ------------------------------------------------------------------------
void* acp::apu_to_cpu(uint32_t apu, uint32_t bytes) {
    if (!g_space.created || apu < kApuBase) return nullptr;
    uint64_t off = uint64_t(apu) - kApuBase;
    if (off + bytes > g_space.total) return nullptr;
    return g_space.base + off;
}
uint32_t acp::cpu_to_apu(const void* p) {
    if (!g_space.created) return 0;
    uintptr_t off = uintptr_t(p) - uintptr_t(g_space.base);
    if (uintptr_t(p) < uintptr_t(g_space.base) || off >= g_space.total) return 0;
    return kApuBase + uint32_t(off);
}

// --- the APU memory API ----------------------------------------------------------------------------------------
STDAPI ApuCreateHeap(UINT32 cachedSizeInBytes, UINT32 nonCachedSizeInBytes) {
    AcquireSRWLockExclusive(&g_space.lock);
    HRESULT hr = create_locked(cachedSizeInBytes, nonCachedSizeInBytes);
    ReleaseSRWLockExclusive(&g_space.lock);
    xl::log("acphal!ApuCreateHeap(cached %#x, non-cached %#x) -> %#x", cachedSizeInBytes, nonCachedSizeInBytes,
            (unsigned)hr);
    return hr;
}

STDAPI ApuAlloc(void** virtualAddress, APU_ADDRESS* physicalAddress, UINT32 sizeInBytes, UINT32 alignmentInBytes,
                UINT32 flags) {
    if (virtualAddress) *virtualAddress = nullptr;
    if (physicalAddress) *physicalAddress = 0;
    if (!virtualAddress || !sizeInBytes || !alignmentInBytes || (alignmentInBytes & 3) ||
        (alignmentInBytes & (alignmentInBytes - 1)) || (flags != APU_ALLOC_CACHED && flags != APU_ALLOC_NONCACHED)) {
        add(g_n.alloc_failed, 1);
        return E_INVALIDARG;
    }
    ensure_created();
    AcquireSRWLockExclusive(&g_space.lock);
    Heap& h = g_space.heap[flags == APU_ALLOC_CACHED ? 0 : 1];
    uint32_t off = g_space.created ? heap_alloc(h, sizeInBytes, alignmentInBytes) : UINT32_MAX;
    bool ok = off != UINT32_MAX;
    if (ok && !commit(off, sizeInBytes)) {
        uint32_t freed;
        heap_free(h, off, &freed);
        ok = false;
    }
    ReleaseSRWLockExclusive(&g_space.lock);
    if (!ok) {
        add(g_n.alloc_failed, 1);
        xl::log("acphal!ApuAlloc(%#x, align %#x, flags %u) -> out of memory", sizeInBytes, alignmentInBytes, flags);
        return E_OUTOFMEMORY;
    }
    *virtualAddress = g_space.base + off;
    if (physicalAddress) *physicalAddress = kApuBase + off;
    add(g_n.blocks_live, 1);
    add(g_n.bytes_live, align_up(sizeInBytes, 4));
    add(g_n.allocs, 1);
    if (g_n.allocs.load(std::memory_order_relaxed) <= 32 || sizeInBytes >= (1u << 20)) {
        xl::log("acphal!ApuAlloc(%#x, align %#x, %s) -> %p APU %#x", sizeInBytes, alignmentInBytes,
                flags == APU_ALLOC_CACHED ? "cached" : "non-cached", *virtualAddress, kApuBase + off);
    }
    return S_OK;
}

STDAPI_(void) ApuFree(void* virtualAddress) {
    if (!virtualAddress || !g_space.created) return;
    uint32_t off = uint32_t(uintptr_t(virtualAddress) - uintptr_t(g_space.base));
    AcquireSRWLockExclusive(&g_space.lock);
    Heap* h = uintptr_t(virtualAddress) >= uintptr_t(g_space.base) ? heap_of_offset(off) : nullptr;
    uint32_t freed = 0;
    bool ok = h && heap_free(*h, off, &freed);
    ReleaseSRWLockExclusive(&g_space.lock);
    if (!ok) {
        add(g_n.free_invalid, 1);
        xl::log("acphal!ApuFree(%p): not a block of ApuAlloc (ignored)", virtualAddress);
        return;
    }
    g_n.blocks_live.fetch_sub(1, std::memory_order_relaxed);
    g_n.bytes_live.fetch_sub(freed, std::memory_order_relaxed);
}

// The APU address of a CPU address inside a block of ApuAlloc; 0 otherwise.
STDAPI_(APU_ADDRESS) ApuMapVirtualAddress(const void* virtualAddress) {
    add(g_n.map_calls, 1);
    uint32_t apu = cpu_to_apu(virtualAddress);
    if (!apu) return 0;
    uint32_t off = apu - kApuBase;
    if (off >= g_space.context_start) return apu;  // the context arrays: ours, always valid while allocated
    AcquireSRWLockShared(&g_space.lock);
    Heap* h = heap_of_offset(off);
    int i = h ? containing_segment(*h, off) : -1;
    bool ok = i >= 0 && h->seg[i].used;
    ReleaseSRWLockShared(&g_space.lock);
    return ok ? apu : 0;
}

// The CPU address of an APU address. A range check only (this is called per voice and poll): an address inside
// the reservation but in no live block gives a pointer the title must not use, as on the console.
STDAPI_(void*) ApuMapApuAddress(APU_ADDRESS apuPhysicalAddress) {
    add(g_n.map_calls, 1);
    return apu_to_cpu(apuPhysicalAddress, 1);
}

STDAPI_(bool) ApuIsVirtualAddressValid(const void* virtualAddress, UINT32 physicalAlignmentInBytes) {
    APU_ADDRESS apu = ApuMapVirtualAddress(virtualAddress);
    if (!apu) return false;
    return physicalAlignmentInBytes == 0 || (apu & (physicalAlignmentInBytes - 1)) == 0;
}

STDAPI ApuHeapGetState(ApuHeapState* state, UINT32 flags) {
    if (!state || (flags != APU_ALLOC_CACHED && flags != APU_ALLOC_NONCACHED)) return E_INVALIDARG;
    if (!g_space.created) return APU_E_HEAP_NOT_ALLOCATED;
    memset(state, 0, sizeof *state);
    AcquireSRWLockShared(&g_space.lock);
    const Heap& h = g_space.heap[flags == APU_ALLOC_CACHED ? 0 : 1];
    for (uint32_t i = 0; i < h.count; i++) {
        const Segment& s = h.seg[i];
        if (s.used) {
            state->bytesAllocated += s.asked;
            state->bytesLost += s.size - s.asked;
            state->allocationCount++;
        } else {
            state->bytesFree += s.size;
            if (s.size > state->maximumBlockSizeAvailable) state->maximumBlockSizeAvailable = s.size;
            if (s.size < 64) state->bytesLost += s.size;
        }
    }
    ReleaseSRWLockShared(&g_space.lock);
    return S_OK;
}

// --- SHAPE context arrays --------------------------------------------------------------------------------------
STDAPI AcpHalAllocateShapeContexts(SHAPE_CONTEXTS* c) {
    if (!c) return E_INVALIDARG;
    xl::log("acphal!AcpHalAllocateShapeContexts(src %u, eqcomp %u, filtvol %u, dma %u, xma %u, pcm %u)",
            c->numSrcContexts, c->numEqCompContexts, c->numFiltVolContexts, c->numDmaContexts, c->numXmaContexts,
            c->numPcmContexts);
    if (c->numSrcContexts > ACP_MAX_NUM_SRC_CONTEXTS || c->numEqCompContexts > ACP_MAX_NUM_EQCOMP_CONTEXTS ||
        c->numFiltVolContexts > ACP_MAX_NUM_FILTVOL_CONTEXTS || c->numDmaContexts > ACP_MAX_NUM_DMA_CONTEXTS ||
        c->numXmaContexts > ACP_MAX_NUM_XMA_CONTEXTS || c->numPcmContexts > ACP_MAX_NUM_PCM_CONTEXTS) {
        return E_INVALIDARG;
    }
    // acphal.h: if numSrcContexts or numPcmContexts is non-zero, numSrcContexts must be numXma + numPcm.
    if ((c->numSrcContexts || c->numPcmContexts) && c->numSrcContexts != c->numXmaContexts + c->numPcmContexts) {
        return E_INVALIDARG;
    }
    ensure_created();
    AcquireSRWLockExclusive(&g_space.lock);
    if (g_space.contexts_allocated) {
        ReleaseSRWLockExclusive(&g_space.lock);
        return ACP_E_ALREADY_ALLOCATED;
    }
    struct Kind { uint32_t count, size, max; void** cpu; APU_ADDRESS* apu; };
    // The order of the fields in SHAPE_CONTEXTS; each kind starts on a page of its own in the context area.
    Kind kinds[6] = {
        {c->numSrcContexts, sizeof(SHAPE_SRC_CONTEXT), ACP_MAX_NUM_SRC_CONTEXTS, (void**)&c->srcContextArray, &c->apuSrcContextArray},
        {c->numEqCompContexts, sizeof(SHAPE_EQCOMP_CONTEXT), ACP_MAX_NUM_EQCOMP_CONTEXTS, (void**)&c->eqCompContextArray, &c->apuEqCompContextArray},
        {c->numFiltVolContexts, sizeof(SHAPE_FILTVOL_CONTEXT), ACP_MAX_NUM_FILTVOL_CONTEXTS, (void**)&c->filtVolContextArray, &c->apuFiltVolContextArray},
        {c->numDmaContexts, sizeof(SHAPE_DMA_CONTEXT), ACP_MAX_NUM_DMA_CONTEXTS, (void**)&c->dmaContextArray, &c->apuDmaContextArray},
        {c->numXmaContexts, sizeof(SHAPE_XMA_CONTEXT), ACP_MAX_NUM_XMA_CONTEXTS, (void**)&c->xmaContextArray, &c->apuXmaContextArray},
        {c->numPcmContexts, sizeof(SHAPE_PCM_CONTEXT), ACP_MAX_NUM_PCM_CONTEXTS, (void**)&c->pcmContextArray, &c->apuPcmContextArray},
    };
    uint32_t off = g_space.context_start, committed = 0;
    bool ok = true;
    for (Kind& k : kinds) {
        uint32_t bytes = k.count * k.size;
        if (bytes) {
            ok = ok && commit(off, bytes);
            committed += align_up(bytes, kPage);
            memset(g_space.base + off, 0, bytes);
            *k.cpu = g_space.base + off;
            *k.apu = kApuBase + off;
        } else {
            *k.cpu = nullptr;
            *k.apu = 0;
        }
        off += align_up(k.max * k.size, kPage);
    }
    if (ok) {
        g_space.contexts_allocated = true;
        g_ctx.src = c->srcContextArray;
        g_ctx.eqcomp = c->eqCompContextArray;
        g_ctx.filtvol = c->filtVolContextArray;
        g_ctx.dma = c->dmaContextArray;
        g_ctx.xma = c->xmaContextArray;
        g_ctx.pcm = c->pcmContextArray;
        g_ctx.num_src = c->numSrcContexts;
        g_ctx.num_eqcomp = c->numEqCompContexts;
        g_ctx.num_filtvol = c->numFiltVolContexts;
        g_ctx.num_dma = c->numDmaContexts;
        g_ctx.num_xma = c->numXmaContexts;
        g_ctx.num_pcm = c->numPcmContexts;
        g_n.context_bytes.store(committed, std::memory_order_relaxed);
    } else {
        decommit_inside(g_space.context_start, g_space.context_size);
    }
    ReleaseSRWLockExclusive(&g_space.lock);
    if (!ok) return E_OUTOFMEMORY;
    xl::log("acphal: SHAPE contexts at %p (APU %#x): XMA array %p APU %#x", g_space.base + g_space.context_start,
            kApuBase + g_space.context_start, c->xmaContextArray, c->apuXmaContextArray);
    return S_OK;
}

STDAPI AcpHalReleaseShapeContexts(void) {
    if (engine_connected_count()) return ACP_E_STILL_CONNECTED;
    AcquireSRWLockExclusive(&g_space.lock);
    if (!g_space.contexts_allocated) {
        ReleaseSRWLockExclusive(&g_space.lock);
        return ACP_E_NOT_ALLOCATED;
    }
    engine_forget_contexts();
    g_ctx = Contexts{};
    decommit_inside(g_space.context_start, g_space.context_size);
    g_space.contexts_allocated = false;
    g_n.context_bytes.store(0, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_space.lock);
    xl::log("acphal!AcpHalReleaseShapeContexts -> S_OK");
    return S_OK;
}

// --- counters, test hooks ---------------------------------------------------------------------------------------
void acp::report(const char* when) {
    auto v = [](const Count& c) { return (unsigned long long)c.load(std::memory_order_relaxed); };
    if (!v(g_n.allocs) && !v(g_n.commands)) return;
    xl::log("acphal counters (%s): APU blocks %llu live (%llu KiB), %llu allocs, %llu failed, %llu bad frees, %llu "
            "decommits, %llu map calls; reserved %llu MiB, contexts %llu KiB; HALs %llu live; commands %llu (%llu "
            "rejected, %llu queue full), messages %llu (%llu dropped); frames %llu run, %llu late; XMA %llu enabled now, "
            "%llu frames walked, %llu output bytes, %llu errors; engine %.3f ms busy (%.2f us per run frame, max %.1f us)",
            when, v(g_n.blocks_live), v(g_n.bytes_live) >> 10, v(g_n.allocs), v(g_n.alloc_failed), v(g_n.free_invalid),
            v(g_n.decommits), v(g_n.map_calls), v(g_n.reserved_bytes) >> 20, v(g_n.context_bytes) >> 10,
            v(g_n.hals_live), v(g_n.commands), v(g_n.commands_rejected), v(g_n.queue_full), v(g_n.messages),
            v(g_n.messages_dropped), v(g_n.frames), v(g_n.frames_late), v(g_n.xma_enabled), v(g_n.xma_frames),
            v(g_n.xma_out_bytes), v(g_n.xma_errors), double(v(g_n.engine_ticks)) * g_ns_per_tick / 1e6,
            v(g_n.frames) ? double(v(g_n.frame_ticks)) * g_ns_per_tick / 1e3 / double(v(g_n.frames)) : 0.0,
            double(v(g_n.frame_ticks_max)) * g_ns_per_tick / 1e3);
}

// For acphal_test.exe: the counters, and giving back the whole address space (the console never does this; a test
// that ends with zero live objects proves the release paths).
extern "C" __declspec(dllexport) void XlAcpCounters(XlAcpStats* s) {
    s->blocks_live = g_n.blocks_live.load();
    s->bytes_live = g_n.bytes_live.load();
    s->hals_live = g_n.hals_live.load();
    s->context_bytes = g_n.context_bytes.load();
    s->commands = g_n.commands.load();
    s->messages = g_n.messages.load();
    s->frames = g_n.frames.load();
    s->xma_frames = g_n.xma_frames.load();
    s->xma_out_bytes = g_n.xma_out_bytes.load();
    s->xma_errors = g_n.xma_errors.load();
    s->engine_threads = g_n.engine_threads.load();
    s->reserved_bytes = g_n.reserved_bytes.load();
    s->frame_ticks = g_n.frame_ticks.load();
    s->ns_per_tick = g_ns_per_tick;
}
extern "C" __declspec(dllexport) HRESULT XlAcpDestroyHeaps() {
    if (engine_connected_count() || g_space.contexts_allocated || g_n.blocks_live.load()) return ACP_E_STILL_CONNECTED;
    AcquireSRWLockExclusive(&g_space.lock);
    if (g_space.base) VirtualFree(g_space.base, 0, MEM_RELEASE);
    g_space.base = nullptr;
    g_space.created = false;
    g_space.total = 0;
    g_n.reserved_bytes.store(0);
    ReleaseSRWLockExclusive(&g_space.lock);
    return S_OK;
}
extern "C" __declspec(dllexport) void XlAcpReport() { report("on request"); }

// The title imports this module, and this module imports xlrt.dll: that is how the runtime pieces get into the
// process before the title's first instruction. Starting them here places the path calls (see xlrt.cpp).
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) XlrtStart();
    if (reason == DLL_PROCESS_DETACH) report("at exit");
    return TRUE;
}
