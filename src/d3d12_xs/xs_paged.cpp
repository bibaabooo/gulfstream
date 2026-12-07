// d3d12_xs: page-mapped title memory on the host GPU with zero copies (docs\unified-memory-design.md 14.5).
//
// The title shows physical pages at addresses of its mappable graphics ranges (PAGED_SHARED, PAGED_MIRRORED) and of
// its alias range (CopyPageMappingsBatchX). xmem stores those pages in HOMES: a page group is one section for a
// batch of consecutive pages up to 1 GiB, a range home is one section for the title's whole PAGED_SHARED placeholder (pages
// stored by address). Each home has ONE view of xmem's. Here:
//   - a home the GPU needs is opened over that view with OpenExistingHeapFromAddress and one buffer over it.
//     With XL_PAGED_PIN=run, a page group's buffer is opened over a second view of just the required linear run.
//     Those views acquire their own section reference and retire with the last region and its GPU frame.
//     In whole-group mode both kinds of home are queued when created, so pinning can overlap title initialization;
//     the opener takes a home a title thread waits for first, then the oldest (per-home waits in the log line);
//   - every run of 64 KiB title slots whose pages are consecutive bytes of one opened home is ONE region of the address
//     map (kRegionPaged): host GPU address = home buffer + home offset. A region is made where a use finds nothing
//     (binds, views, placed buffers: `want` / `wait`), as long as the run goes, and merged
//     with a neighbour that continues it; so a bind costs what a bind into a pool costs, two table reads;
//   - xmem's mapping events (after the title's map, unmap and alias calls, outside xmem's locks) check the slots they
//     name: a region a slot no longer matches leaves the map (its record stays while placed buffers are ranges of it,
//     the `holds`), and is made again at the next use. Remapping under a descriptor that was written before keeps
//     the old storage (the console would show the new page): counted as `remapped under a region`;
//   - a range's RELEASING takes its slots out synchronously; a home's RELEASING (its last page went) takes its regions
//     out, drains the title's queues (bounded) and closes buffer and heap before xmem unmaps the view.
// The lock: g_lock, never held while calling into xmem anything but its lock-free questions (xl_mem_query), never
// while waiting for the GPU (CONTRACT.md 3). Region slots are reused only after their frame retired (xs_vram.cpp).
//
// Different from the archived layer (copies of title memory into host buffers, found by scanning) and from XCL (an
// arena of its own that the title's pages are copied into): the host GPU reads the title's own page bytes, the only
// work at run time is two table reads per bind and a query per changed slot per mapping call.
#include "xs.h"
#include "xl_mem.h"

#include <deque>
#include <map>
#include <tuple>
#include <vector>

namespace xs {
namespace paged {

enum : uint8_t { kNone = 0, kPending, kOpening, kOpen, kFailed };
struct Home {
    bool known = false;            // xmem told us about it (CREATED or the start-up list) and it has not gone
    bool cancel = false;           // RELEASING came while the worker opens it
    uint8_t state = kNone;
    uint32_t kind = 0;             // XL_MEM_HOME_GROUP / XL_MEM_HOME_RANGE
    uint64_t generation = 0;       // an id can be reused while its old run views retire
    void* view = nullptr;
    uint64_t size = 0;
    void* title_base = nullptr;
    host::ID3D12Heap* heap = nullptr;
    host::ID3D12Resource* buffer = nullptr;
    uint64_t gpu = 0;
    double open_ms = 0;
    std::vector<uint32_t> regions; // paged regions of this home (in the map, or out of it and still held)
    // Demand (Fable audit S2, 2026-12-03): title threads waiting for this home now. Belongs to the id, not to one
    // generation: a waiter on a home that went decrements the same slot (record_home never resets it).
    uint32_t waiters = 0;
    // Fable audit P1 (2026-12-03): a bind or view found this generation pending and could not wait (want): the opener
    // takes it after homes with waiters, before the rest. Sticky for the generation (record_home clears it).
    bool wanted = false;
    uint32_t waits = 0, timeouts = 0;   // this generation: title-thread waits that ended, of them timed out
    uint64_t longest_wait_ns = 0;       // this generation
    uint64_t open_seq = 0;              // the opener's count when it opened this generation (0: not opened)
};
static const uint32_t kMaxHomes = 4096;   // xmem's ids are below this
static Home g_homes[kMaxHomes];
static std::vector<uint32_t> g_orphans;   // held regions whose home went (their placed buffers keep the host buffer)
static SRWLOCK g_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_work = CONDITION_VARIABLE_INIT, g_done = CONDITION_VARIABLE_INIT;
static HANDLE g_worker;
static bool g_on, g_pin_groups;
// XL_PAGED_DEMAND=0 (control of xmem_vram_test --home-priority): the opener ignores waiting title threads and wanted homes
// and takes the pending homes oldest first. Default: homes a title thread waits for first, then homes a bind or view
// wanted, then oldest generation. XL_PAGED_WANT=0 (control of the fixture's second check): wants are not remembered.
static bool g_demand = true, g_want = true;
// Test runs only: XL_PAGED_TEST_ANY_GENERATION=1 lets a title thread's wait go on when its home went and the id came back
// as another home (the order before audit P2: the control of xmem_vram_test --home-priority's reuse check).
static bool g_any_generation;
// Test runs only (GULFSTREAM_XMEM_TEST=1 at start): while XL_PAGED_TEST_HOLD=1 is in the environment the opener takes no
// home (runs and closes still go), so that a fixture can queue homes and waiters in a known order.
static bool g_test_hold_switch;
static uint64_t g_open_seq;                 // under g_lock
static uint64_t g_longest_wait_ns;          // under g_lock: the longest title-thread wait for a home since start
static bool g_grow = true;   // XL_PAGED_GROW=0: a region found for a use never grows at its end (D30's control)
// Under g_lock: home `h` is still the generation a waiter began with (audit P2). XL_PAGED_TEST_ANY_GENERATION: the old
// test (known only), for the fixture's control.
static std::atomic<uint64_t> g_wait_home_went;   // waits that ended because their home went (its id maybe reused)
static bool same_home(const Home& h, uint64_t generation) {
    return h.known && (h.generation == generation || g_any_generation);
}


// The cached backing of a region. Different title aliases of the same section
// extent share a host buffer. A retired region can still be read by a list
// recorded before its removal, so keep the backing until that frame retires.
using RunKey = std::tuple<uint64_t, uint64_t, uint64_t>; // home generation, section offset, byte count
struct Run {
    RunKey key{};
    uint32_t home = 0, refs = 0;
    uint8_t state = kNone;
    bool retiring = false;
    uint64_t frame = 0;
    uint64_t gpu = 0;
    void* view = nullptr;
    host::ID3D12Heap* heap = nullptr;
    host::ID3D12Resource* buffer = nullptr;
};
static constexpr uint32_t kMaxRuns = 20000;
static Run g_runs[kMaxRuns + 1];
static uint32_t g_run_next = 1;
static uint64_t g_generation;
static std::map<RunKey, uint32_t> g_run_map;
static std::vector<uint32_t> g_run_free, g_run_retired;
static std::deque<uint32_t> g_run_pending;
static std::atomic<bool> g_have_retired_runs;
static std::atomic<uint64_t> g_run_opened, g_run_failed, g_run_closed, g_run_unmap_retry, g_run_limited;
static std::atomic<uint64_t> g_run_waits, g_run_wait_ns;
static constexpr uint64_t kOpenUs[] = {50, 100, 200, 400, 800, 1000, 1500, 2000, 4000, 8000, 16000, 64000};
static uint64_t g_run_open_hist[ARRAYSIZE(kOpenUs) + 1]; // under g_lock

static std::atomic<uint64_t> g_homes_seen, g_opened, g_open_failed, g_closed, g_open_ns, g_cancelled;
static std::atomic<uint64_t> g_wants, g_waits, g_wait_ns, g_wait_timeouts, g_spans, g_no_home, g_home_closed_want;
static std::atomic<uint64_t> g_built, g_grown, g_merged, g_invalid, g_queries, g_build_ns;
static std::atomic<uint64_t> g_map_events, g_map_slots, g_map_ns, g_remapped, g_range_releases, g_held_orphans;
static std::atomic<uint64_t> g_drains, g_drain_ns, g_shrunk;

static uint64_t ticks() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}
static uint64_t ns_since(uint64_t from) {
    static const uint64_t f = [] {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        return (uint64_t)q.QuadPart;
    }();
    return (ticks() - from) * 1000000000ull / f;
}

static bool visible(uint32_t cls) {
    return cls == XL_MEM_CLASS_PAGED_SHARED || cls == XL_MEM_CLASS_PAGED_MIRRORED || cls == XL_MEM_CLASS_ALIAS;
}

// What the slot at `a` (64 KiB aligned) shows: the home and the offset in it of its first byte. False: nothing of a
// home there (no page, private memory, a page in a chunk of its own, not a GPU-visible range).
static bool slot_target(uint64_t a, uint32_t* home, uint64_t* offset) {
    xl_mem_info q;
    g_queries.fetch_add(1, std::memory_order_relaxed);
    if (!xl_mem_query((const void*)(uintptr_t)a, &q) || !visible(q.cls) || !q.home || q.home >= kMaxHomes ||
        (q.state != XL_MEM_AT_PAGE && q.state != XL_MEM_AT_ALIAS)) {
        return false;
    }
    *home = q.home;
    *offset = q.home_offset - q.page_offset;
    return true;
}

static inline Region* region_w(uint32_t index) { return const_cast<Region*>(region_at(index)); }
static inline bool is_paged(uint32_t index) {
    const Region* r = region_at(index);
    return r && r->kind == kRegionPaged;
}

static uint64_t section_offset(const Region& r) {
    return r.buffer_offset + (r.run ? std::get<1>(g_runs[r.run].key) : 0);
}

static void run_retire(uint32_t id) {
    if (!id) return;
    Run& run = g_runs[id];
    run.frame = counters.frames.load(std::memory_order_relaxed);
    if (!run.retiring) {
        run.retiring = true;
        g_run_retired.push_back(id);
        g_have_retired_runs.store(true, std::memory_order_release);
    }
}

static void list_drop(std::vector<uint32_t>& list, uint32_t index) {
    for (size_t i = 0; i < list.size(); i++) {
        if (list[i] == index) {
            list[i] = list.back();
            list.pop_back();
            return;
        }
    }
}

// Under g_lock: region `index` leaves the map. Its record goes too unless placed buffers are ranges of it.
static void invalidate(uint32_t index) {
    Region* r = region_w(index);
    const uint64_t size = region_size(r);
    if (size) {
        region_unmap(index);
        region_grow(index, 0);   // a list's cached pointer to it finds nothing any more
        mem::rows[mem::R_PAGED_REGIONS].grow(-(int64_t)size);
        g_invalid.fetch_add(1, std::memory_order_relaxed);
    }
    if (!r->holds) {
        if (r->home < kMaxHomes) {
            list_drop(g_homes[r->home].regions, index);
        }
        list_drop(g_orphans, index);
        mem::rows[mem::R_PAGED_REGIONS].drop(0);
        if (r->run && !--g_runs[r->run].refs) run_retire(r->run);
        region_remove(index);
    }
}

// Under g_lock: region `index` keeps [base, at) and the rest leaves the map (a mapping event changed the slot at `at`;
// audit pagemap #1: before, the whole region left the map for one changed slot, and every bind into the run after any
// mapping call of the title missed once). The tail's slots are cleared before the size shrinks, so that a lock-free
// reader never finds a slot naming a region whose size excludes it; the tail is made again at its next use.
static void shrink(uint32_t index, uint64_t at) {
    Region* r = region_w(index);
    const uint64_t size = region_size(r);
    if (at <= r->base) {
        invalidate(index);
        return;
    }
    if (at - r->base >= size) {
        return;
    }
    for (uint64_t a = at; a < r->base + size; a += 65536) {
        if (region_slot(a) == index) {
            region_slots_set(a, a + 65536, 0);
        }
    }
    region_grow(index, at - r->base);
    mem::rows[mem::R_PAGED_REGIONS].grow(-(int64_t)(r->base + size - at));
    g_shrunk.fetch_add(1, std::memory_order_relaxed);
}

static bool uses_runs(const Home& home) {
    return home.kind == XL_MEM_HOME_GROUP && !g_pin_groups;
}

// Under g_lock. Compute the current linear extent across neighbour regions
// too. Rebuild rather than enlarging the descriptor of a heap already in use.
static uint32_t build_run(uint64_t address, uint64_t bytes, uint32_t* opening) {
    constexpr uint64_t page = 65536;
    const uint64_t base = address & ~(page - 1);
    uint32_t home_id;
    uint64_t offset;
    if (!slot_target(base, &home_id, &offset)) return 0;
    Home& home = g_homes[home_id];
    if (!home.known || !uses_runs(home)) return 0;
    const uint32_t current = region_slot(base);
    if (current) {
        if (!is_paged(current)) return 0;
        const Region* r = region_at(current);
        if (r->home == home_id && section_offset(*r) + base - r->base == offset &&
            address - r->base < region_size(r) && bytes <= region_size(r) - (address - r->base)) {
            return current;
        }
    }
    auto matches = [home_id](uint64_t at, uint64_t expected) {
        uint32_t h;
        uint64_t o;
        const uint32_t i = region_slot(at);
        return (!i || is_paged(i)) && slot_target(at, &h, &o) && h == home_id && o == expected;
    };
    uint64_t lo = base, hi = base + page, first = offset, end = offset + page;
    while (lo >= page && first >= page && matches(lo - page, first - page)) {
        lo -= page;
        first -= page;
    }
    while (end < home.size && matches(hi, end)) {
        hi += page;
        end += page;
    }
    if (bytes > hi - address) {
        g_spans++;
        return 0;
    }
    const RunKey key{home.generation, first, end - first};
    auto found = g_run_map.find(key);
    uint32_t id;
    if (found != g_run_map.end()) {
        id = found->second;
    } else {
        if (!g_run_free.empty()) {
            id = g_run_free.back();
            g_run_free.pop_back();
        } else if (g_run_next <= kMaxRuns) {
            id = g_run_next++;
        } else {
            if (g_run_limited++ == 0) xl::log("d3d12_xs paged: %u run heaps; run table full", kMaxRuns);
            return 0;
        }
        Run& run = g_runs[id];
        run.key = key;
        run.home = home_id;
        run.state = kPending;
        g_run_map.emplace(key, id);
        g_run_pending.push_back(id);
        WakeConditionVariable(&g_work);
    }
    Run& run = g_runs[id];
    if (run.state != kOpen) {
        if (run.state == kPending || run.state == kOpening) *opening = id;
        return 0;
    }
    xl_mem_info q{};
    if (!xl_mem_query((const void*)(uintptr_t)base, &q)) return 0;
    Region region;
    region.base = lo;
    region.size = hi - lo;
    region.host_gpu = run.gpu;
    region.buffer = run.buffer;
    region.home = home_id;
    region.range_id = q.range_id;
    region.kind = kRegionPaged;
    region.run = id;
    const uint32_t index = region_add(region, false);
    if (!index) return 0;
    for (uint64_t at = lo; at < hi;) {
        const uint32_t previous = region_slot(at);
        if (!previous) {
            at += page;
            continue;
        }
        const Region* old = region_at(previous);
        const uint64_t next = old->base + region_size(old);
        invalidate(previous);
        at = next > at ? next : at + page;
    }
    if (!region_slots_set(lo, hi, index)) {
        region_remove(index);
        return 0;
    }
    home.regions.push_back(index);
    run.refs++;
    mem::rows[mem::R_PAGED_REGIONS].make((int64_t)(hi - lo));
    if (current) g_grown++;
    g_built++;
    return index;
}

// Under g_lock: the right neighbour of paged region `index` (which ends at `hi`) continues it: it is taken in (its
// slots now name `index`), and goes.
static bool take_right(uint32_t index, uint64_t hi) {
    const uint32_t right = region_slot(hi);
    if (right && right != index && is_paged(right)) {
        Region* r = region_w(right);
        Region* me = region_w(index);
        const uint64_t rsize = region_size(r), msize = region_size(me);
        if (r->home == me->home && r->base == hi && r->buffer_offset == me->buffer_offset + msize && rsize &&
            region_slots_set(hi, hi + rsize, index)) {
            region_grow(index, msize + rsize);
            // the old one: out (its slots are ours now; region_unmap clears only slots that still name it)
            region_grow(right, 0);
            if (!r->holds) {
                list_drop(g_homes[me->home].regions, right);
                mem::rows[mem::R_PAGED_REGIONS].drop(0);
                region_remove(right);
            }
            g_merged.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

// Under g_lock (D30): paged region `index` of open home `h` grows at its end over the slots after it that continue its
// run and lie in no region, then takes in a neighbour that continues it: what a region made now would cover. Slots
// are named before the size grows (a lock-free reader finds either the old size or the new). A region can end
// before its run does: it was made while a mapping call of the title was half done (the slots after it still showed
// other pages; the call's mapping event then finds the region right, only short), or a mapping event cut it at a
// slot that shows the run again since. Before, `build` returned such a region as it was, and a view that needed more
// than it got no host buffer (a null view: writes lost, reads 0) at every use until the title remapped that slot.
static bool grow(uint32_t index, uint32_t h) {
    const Home& H = g_homes[h];
    Region* me = region_w(index);
    const uint64_t size = region_size(me);
    const uint64_t end = me->base + size;
    uint64_t hi = end, ohi = me->buffer_offset + size;
    for (;;) {
        uint32_t h2;
        uint64_t o2;
        if (ohi + 65536 > H.size || region_slot(hi) || !slot_target(hi, &h2, &o2) || h2 != h || o2 != ohi) {
            break;
        }
        hi += 65536;
        ohi += 65536;
    }
    if (hi != end) {
        if (!region_slots_set(end, hi, index)) return false;
        region_grow(index, hi - me->base);
        mem::rows[mem::R_PAGED_REGIONS].grow((int64_t)(hi - end));
        g_grown.fetch_add(1, std::memory_order_relaxed);
    }
    return take_right(index, hi);   // a merged neighbour may itself end before the view does
}

// Under g_lock: the paged region at `address`, made (or grown) now if the page there lives in an opened home, as far
// as its run goes up to the next neighbour. 0: none.
static uint32_t build(uint64_t address) {
    const uint64_t a0 = address & ~0xFFFFull;
    uint32_t h = 0;
    uint64_t o0 = 0;
    if (!slot_target(a0, &h, &o0)) {
        g_no_home.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    Home& H = g_homes[h];
    if (!H.known || H.state != kOpen) {
        return 0;
    }
    const uint32_t cur = region_slot(a0);
    if (cur) {
        const Region* r = region_at(cur);
        if (r->kind != kRegionPaged) {
            return 0;   // a region of another kind is there (it is not ours to change)
        }
        const uint64_t size = region_size(r);
        if (r->home == h && a0 - r->base < size && r->buffer_offset + (a0 - r->base) == o0) {
            return cur;
        }
        invalidate(cur);   // stale (a mapping event is on its way, or this is the race it would catch)
    }
    const uint64_t from = ticks();
    // The run: consecutive slots whose pages are consecutive bytes of H, not in another region.
    uint64_t lo = a0, olo = o0, hi = a0 + 65536, ohi = o0 + 65536;
    for (;;) {
        uint32_t h2;
        uint64_t o2;
        if (olo < 65536 || lo < 65536 || region_slot(lo - 65536) || !slot_target(lo - 65536, &h2, &o2) || h2 != h ||
            o2 != olo - 65536) {
            break;
        }
        lo -= 65536;
        olo -= 65536;
    }
    for (;;) {
        uint32_t h2;
        uint64_t o2;
        if (ohi + 65536 > H.size || region_slot(hi) || !slot_target(hi, &h2, &o2) || h2 != h || o2 != ohi) {
            break;
        }
        hi += 65536;
        ohi += 65536;
    }
    // The left neighbour continues it: it grows (its base and host address stay); else a region of its own.
    uint32_t index = 0;
    const uint32_t left = lo >= 65536 ? region_slot(lo - 65536) : 0;
    if (left && is_paged(left)) {
        Region* l = region_w(left);
        const uint64_t lsize = region_size(l);
        if (l->home == h && l->base + lsize == lo && l->buffer_offset + lsize == olo && lsize) {
            if (!region_slots_set(lo, hi, left)) return 0;
            region_grow(left, hi - l->base);
            mem::rows[mem::R_PAGED_REGIONS].grow((int64_t)(hi - lo));
            g_grown.fetch_add(1, std::memory_order_relaxed);
            index = left;
        }
    }
    if (!index) {
        Region region;
        region.base = lo;
        region.size = hi - lo;
        region.host_gpu = H.gpu + olo;
        region.buffer = H.buffer;
        region.buffer_offset = olo;
        region.home = h;
        region.kind = kRegionPaged;
        xl_mem_info q;
        if (xl_mem_query((const void*)(uintptr_t)a0, &q)) {
            region.range_id = q.range_id;
        }
        index = region_add(region, false);
        if (!index) {
            return 0;
        }
        if (!region_slots_set(lo, hi, index)) {
            region_remove(index);
            return 0;
        }
        H.regions.push_back(index);
        mem::rows[mem::R_PAGED_REGIONS].make((int64_t)(hi - lo));
        g_built.fetch_add(1, std::memory_order_relaxed);
    }
    take_right(index, hi);
    g_build_ns.fetch_add(ns_since(from), std::memory_order_relaxed);
    return index;
}

static HRESULT open_buffer(void* view, uint64_t size, host::ID3D12Heap** heap, host::ID3D12Resource** buffer) {
    xl_mem_note_busy(1);
    HRESULT hr = g_host.device->OpenExistingHeapFromAddress(view, __uuidof(host::ID3D12Heap), (void**)heap);
    xl_mem_note_busy(-1);
    XS_PROBE("paged: OpenExistingHeapFromAddress", view, hr);
    if (FAILED(hr)) return hr;
    const uint64_t heap_size = (*heap)->GetDesc().SizeInBytes;
    if (heap_size < size) return E_INVALIDARG;
    host::D3D12_RESOURCE_DESC d{};
    d.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = host::D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    hr = g_host.device->CreatePlacedResource(*heap, 0, &d, host::D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              __uuidof(host::ID3D12Resource), (void**)buffer);
    XS_PROBE("paged: CreatePlacedResource", size, hr);
    return hr;
}

// Called outside g_lock by the worker. A run view holds its own section
// reference. A concurrent home release cancels publication, without draining.
static void open_run(uint32_t id) {
    Run& run = g_runs[id];
    const auto [generation, offset, size] = run.key;
    const uint64_t from = ticks();
    void* view = xl_mem_run_view(run.home, offset, size);
    host::ID3D12Heap* heap = nullptr;
    host::ID3D12Resource* buffer = nullptr;
    const HRESULT hr = view ? open_buffer(view, size, &heap, &buffer) : HRESULT_FROM_WIN32(ERROR_INVALID_ADDRESS);
    const uint64_t gpu = SUCCEEDED(hr) ? buffer->GetGPUVirtualAddress() : 0;
    const uint64_t elapsed = ns_since(from);
    AcquireSRWLockExclusive(&g_lock);
    const Home& home = g_homes[run.home];
    const bool publish = SUCCEEDED(hr) && home.known && home.generation == generation;
    run.view = view;
    run.heap = heap;
    run.buffer = buffer;
    run.gpu = gpu;
    run.state = publish ? kOpen : kFailed;
    if (view) mem::rows[mem::R_RUN_HEAPS].make((int64_t)size);
    if (publish) {
        const size_t bucket = std::lower_bound(std::begin(kOpenUs), std::end(kOpenUs), (elapsed + 999) / 1000) - kOpenUs;
        g_run_open_hist[bucket]++;
        g_run_opened++;
    } else if (FAILED(hr) && home.known && home.generation == generation && g_run_failed++ < 16) {
        xl::log("d3d12_xs paged: run heap open failed for group %u offset %#llx size %#llx: %#lx",
                run.home, offset, size, hr);
    }
    run_retire(id);   // also handles opens whose requesting thread lost a remap
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_done);
}

// Takes a bounded batch from the retirement list. D3D12 releases and view
// unmaps run outside the lock. Retry an unmap the driver's deferred destruction
// still holds, retaining the ledger charge until the view actually goes away.
static size_t take_closes(uint32_t* closes, size_t capacity) {
    size_t count = 0;
    for (size_t i = 0; i < g_run_retired.size() && count < capacity;) {
        const uint32_t id = g_run_retired[i];
        Run& run = g_runs[id];
        if (!run.refs && !frame_retired(run.frame)) {
            ++i;
            continue;
        }
        g_run_retired[i] = g_run_retired.back();
        g_run_retired.pop_back();
        run.retiring = false;
        if (!run.refs) {
            const auto found = g_run_map.find(run.key);
            if (found != g_run_map.end() && found->second == id) g_run_map.erase(found);
            run.state = kNone;
            closes[count++] = id;
        }
    }
    g_have_retired_runs.store(!g_run_retired.empty(), std::memory_order_release);
    return count;
}

static void close_runs(const uint32_t* ids, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const uint32_t id = ids[i];
        Run& run = g_runs[id];
        if (run.buffer) run.buffer->Release();
        if (run.heap) run.heap->Release();
        const bool gone = !run.view || xl_mem_run_unview(run.view);
        AcquireSRWLockExclusive(&g_lock);
        if (gone) {
            if (run.view) {
                mem::rows[mem::R_RUN_HEAPS].drop((int64_t)std::get<2>(run.key));
                g_run_closed++;
            }
            run = {};
            g_run_free.push_back(id);
        } else {
            run.buffer = nullptr;
            run.heap = nullptr;
            run_retire(id);
            if (g_run_unmap_retry++ == 0) xl::log("d3d12_xs paged: delayed unmap of a run view, error %lu", GetLastError());
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// The opener: one thread of ours; a home is opened outside g_lock (80-550 us per MiB: F9, README), its view stays
// valid meanwhile because the home's RELEASING waits for the open to end.
// ---------------------------------------------------------------------------------------------------------------
static DWORD WINAPI opener(void*) {
    for (;;) {
        AcquireSRWLockExclusive(&g_lock);
        uint32_t id = 0;
        uint32_t run = 0, closes[64];
        size_t close_count = 0;
        for (;;) {
            if (!g_run_pending.empty()) {
                run = g_run_pending.front();
                g_run_pending.pop_front();
                Run& request = g_runs[run];
                const Home& home = g_homes[request.home];
                if (!home.known || home.generation != std::get<0>(request.key)) {
                    request.state = kFailed;
                    run_retire(run);
                    run = 0;
                    WakeAllConditionVariable(&g_done);
                    continue;
                }
                request.state = kOpening;
                break;
            }
            close_count = take_closes(closes, ARRAYSIZE(closes));
            if (close_count) break;
            // Which pending home: one a title thread waits for first, then one a bind or view wanted (audit P1), then
            // the oldest generation (Fable audit S2: the eager queue made a title wait behind unrelated pins). 4096
            // entries, on this thread, once per open.
            wchar_t hold[4];
            const bool held = g_test_hold_switch && GetEnvironmentVariableW(L"XL_PAGED_TEST_HOLD", hold, 4) == 1 && hold[0] == L'1';
            for (uint32_t i = 1; i < kMaxHomes && !held; i++) {
                const Home& c = g_homes[i];
                if (!c.known || c.state != kPending) continue;
                if (!id) {
                    id = i;
                    continue;
                }
                const Home& b = g_homes[id];
                const bool cw = g_demand && c.waiters, bw = g_demand && b.waiters;
                const bool cn = g_demand && c.wanted, bn = g_demand && b.wanted;
                if (cw != bw ? cw : cn != bn ? cn : c.generation < b.generation) id = i;
            }
            if (id) {
                break;
            }
            SleepConditionVariableSRW(&g_work, &g_lock, held ? 5 : INFINITE, 0);
        }
        if (run || close_count) {
            ReleaseSRWLockExclusive(&g_lock);
            if (run) open_run(run);
            else close_runs(closes, close_count);
            continue;
        }
        Home& H = g_homes[id];
        H.state = kOpening;
        const uint64_t generation = H.generation;
        void* view = H.view;
        const uint64_t size = H.size;
        ReleaseSRWLockExclusive(&g_lock);

        const uint64_t from = ticks();
        host::ID3D12Heap* heap = nullptr;
        host::ID3D12Resource* buffer = nullptr;
        HRESULT hr = open_buffer(view, size, &heap, &buffer);
        const uint64_t ns = ns_since(from);
        AcquireSRWLockExclusive(&g_lock);
        if (!H.known || H.generation != generation || H.cancel || FAILED(hr)) {
            // Release the unpublished objects before telling xmem its view can go. A timed-out
            // release may already have removed the home and handed its id out again.
            ReleaseSRWLockExclusive(&g_lock);
            if (buffer) {
                buffer->Release();
            }
            if (heap) {
                heap->Release();
            }
            buffer = nullptr;
            heap = nullptr;
            AcquireSRWLockExclusive(&g_lock);
            if (!H.known || H.generation != generation) {
                ReleaseSRWLockExclusive(&g_lock);
                WakeAllConditionVariable(&g_done);
                g_cancelled++;
                continue;
            }
        }
        H.open_ms = ns / 1e6;
        if (H.cancel) {
            H.state = kNone;
            H.cancel = false;
            g_cancelled++;
        } else if (FAILED(hr)) {
            H.state = kFailed;
            g_open_failed++;
            xl::log("d3d12_xs paged: home %u (%s, %.1f MiB at %p) NOT opened as a host heap: %#lx; uses of its pages stay "
                    "unresolved",
                    id, H.kind == XL_MEM_HOME_RANGE ? "range home" : "page group", size / 1048576.0, view, hr);
        } else {
            H.heap = heap;
            H.buffer = buffer;
            H.gpu = buffer->GetGPUVirtualAddress();
            H.state = kOpen;
            H.open_seq = ++g_open_seq;
            g_opened++;
            g_open_ns += ns;
            mem::rows[mem::R_HOMES_PINNED].make((int64_t)size);
            static std::atomic<long> said;
            if (said.fetch_add(1) < 40) {
                xl::log("d3d12_xs paged: home %u (%s, %.1f MiB, xmem's view %p, title placeholder %p) opened as a host heap "
                        "in %.1f ms (%.0f us/MiB): host buffer at GPU %#llx; %u title threads wait for it",
                        id, H.kind == XL_MEM_HOME_RANGE ? "range home" : "page group", size / 1048576.0, view,
                        H.title_base, ns / 1e6, ns / 1e3 / (size / 1048576.0), H.gpu, H.waiters);
            }
        }
        ReleaseSRWLockExclusive(&g_lock);
        WakeAllConditionVariable(&g_done);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// xmem's events
// ---------------------------------------------------------------------------------------------------------------
static void record_home(const xl_mem_home* h) {   // under g_lock
    if (!h || !h->id || h->id >= kMaxHomes) {
        return;
    }
    Home& H = g_homes[h->id];
    if (H.known && H.view == h->view) {
        return;   // seen twice (the start-up list and an event): contract 7
    }
    H.known = true;
    H.generation = ++g_generation;
    H.cancel = false;
    H.kind = h->kind;
    H.view = h->view;
    H.size = h->size;
    H.title_base = h->title_base;
    H.heap = nullptr;
    H.buffer = nullptr;
    H.gpu = 0;
    H.state = kNone;
    H.waits = H.timeouts = 0;
    H.longest_wait_ns = 0;
    H.open_seq = 0;
    H.wanted = false;
    g_homes_seen++;
    if (h->kind == XL_MEM_HOME_RANGE || (h->kind == XL_MEM_HOME_GROUP && g_pin_groups)) {
        // Enqueue before xmem hands out the page numbers. The callback neither pins memory nor waits.
        H.state = kPending;
        WakeConditionVariable(&g_work);
    }
}

typedef BOOLEAN(NTAPI* ShutdownFn)();
static bool shutting_down() {
    static ShutdownFn fn = (ShutdownFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress");
    return fn && fn();
}

// A home's heap and buffer go (after the drain, or behind a point when the drain timed out).
struct HomeGone {
    uint32_t id;
    host::ID3D12Heap* heap;
    host::ID3D12Resource* buffer;
    uint64_t size;
    size_t regions;
};
static std::atomic<uint64_t> g_homes_deferred;
// Open homes that left the table and whose heap has not gone yet (deferred behind a point, or being closed): still in
// the ledger's row, counted on the table's side by audit() (drainfix audit N2). Under g_lock, with the row.
static int64_t g_closing, g_closing_bytes;
static void home_close_now(const HomeGone& g) {
    g.buffer->Release();
    g.heap->Release();
    XS_PROBE("paged: home's heap released", g.id, g.size);
    const bool locked = shutting_down() ? TryAcquireSRWLockExclusive(&g_lock) : (AcquireSRWLockExclusive(&g_lock), true);
    mem::rows[mem::R_HOMES_PINNED].drop((int64_t)g.size);
    g_closing--;
    g_closing_bytes -= (int64_t)g.size;
    if (locked) {
        ReleaseSRWLockExclusive(&g_lock);
    }
    g_closed++;
    xl::log("d3d12_xs paged: home %u (%.1f MiB) released by xmem: %zu regions out of the map, heap closed", g.id,
            g.size / 1048576.0, g.regions);
}
static void home_close(void* context) {
    home_close_now(*(HomeGone*)context);
    HeapFree(GetProcessHeap(), 0, context);
}

static void home_releasing(uint32_t id) {
    if (!id || id >= kMaxHomes) {
        return;
    }
    const bool shutdown = shutting_down();
    if (shutdown) {
        if (!TryAcquireSRWLockExclusive(&g_lock)) {
            return;   // a thread that died holding it at exit: nothing of ours is waited for at shutdown
        }
    } else {
        AcquireSRWLockExclusive(&g_lock);
    }
    Home& H = g_homes[id];
    if (!H.known) {
        ReleaseSRWLockExclusive(&g_lock);
        return;   // contract 7: a home never recorded
    }
    if (H.state == kPending) {
        H.state = kNone;
    }
    // An open in progress ends first (it finishes without the title: bounded by the open itself).
    const uint64_t from = ticks();
    while (H.state == kOpening && !shutdown && ns_since(from) < 10000000000ull) {
        H.cancel = true;
        SleepConditionVariableSRW(&g_done, &g_lock, 100, 0);
    }
    // Its regions leave the map; held ones (placed buffers are ranges of them) stay as orphans until their last unhold.
    std::vector<uint32_t> regions;
    regions.swap(H.regions);
    for (uint32_t index : regions) {
        Region* r = region_w(index);
        if (r->holds) {
            const uint64_t size = region_size(r);
            if (size) {
                region_unmap(index);
                region_grow(index, 0);
                mem::rows[mem::R_PAGED_REGIONS].grow(-(int64_t)size);
                g_invalid.fetch_add(1, std::memory_order_relaxed);
            }
            r->home = kMaxHomes;   // (no home's list has it)
            g_orphans.push_back(index);
            g_held_orphans++;
        } else {
            r->home = kMaxHomes;
            invalidate(index);
        }
    }
    host::ID3D12Heap* heap = H.heap;
    host::ID3D12Resource* buffer = H.buffer;
    const uint64_t size = H.size;
    const bool was_open = H.state == kOpen;
    H.heap = nullptr;
    H.buffer = nullptr;
    H.state = kNone;
    H.known = false;
    if (was_open) {
        g_closing++;
        g_closing_bytes += (int64_t)size;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (was_open) {
        // The GPU may still read the buffer: the title's queues drain (bounded; not at process shutdown, where the
        // contract forbids waiting and the process takes everything with it). Then ours goes before xmem unmaps the
        // view; placed buffers that are still ranges of it keep it (xmem then retries the unmap: audit finding 4).
        // When the drain times out (a queue parked at a gate) the heap goes only once a point of every queue has
        // completed (release_after_point): it keeps the view, so xmem's unmap is refused and retried as for a held
        // home (a zombie view, the same path as above).
        HomeGone gone{id, heap, buffer, size, regions.size()};
        if (!shutdown) {
            raw_window::forget(buffer);
            const uint64_t d0 = ticks();
            const bool drained = queues_drain("a page home is released");
            g_drains++;
            g_drain_ns += ns_since(d0);
            if (!drained && !drain_timeout_free()) {
                if (HomeGone* later = (HomeGone*)HeapAlloc(GetProcessHeap(), 0, sizeof(HomeGone))) {
                    *later = gone;
                    g_homes_deferred++;
                    release_after_point(home_close, later, "a page home's heap");
                } else {
                    xl::log("d3d12_xs paged: no memory to release home %u behind a point: its heap is kept (counted as "
                            "closing for good)", id);
                }
                return;
            }
        }
        home_close_now(gone);
    }
}

uint64_t test_counter(const char* name) {
    if (!name) return ~0ull;
    if (!strcmp(name, "paged_homes_closed")) return g_closed.load();
    if (!strcmp(name, "paged_homes_deferred")) return g_homes_deferred.load();
    if (!strcmp(name, "paged_homes_opened")) return g_opened.load();
    if (!strcmp(name, "paged_wait_home_went")) return g_wait_home_went.load();
    if (!strcmp(name, "paged_wait_timeouts")) return g_wait_timeouts.load();
    // xmem_vram_test --home-priority: "paged_waiters" (title threads waiting for a home now), "paged_longest_wait_us",
    // "paged_open_seq:<id>", "paged_home_waits:<id>", "paged_home_timeouts:<id>" (this generation of home <id>; a home
    // not known: ~0 - 1)
    // "paged_home_wanted:<id>" (1: a bind or view wanted this generation while it was queued; audit P1)
    const bool seq = !strncmp(name, "paged_open_seq:", 15), waits = !strncmp(name, "paged_home_waits:", 17),
               timeouts = !strncmp(name, "paged_home_timeouts:", 20), wanted = !strncmp(name, "paged_home_wanted:", 18);
    if (!strcmp(name, "paged_waiters") || !strcmp(name, "paged_longest_wait_us") || seq || waits || timeouts || wanted) {
        uint64_t v = 0;
        AcquireSRWLockShared(&g_lock);
        if (!strcmp(name, "paged_waiters")) {
            for (uint32_t i = 1; i < kMaxHomes; i++) v += g_homes[i].waiters;
        } else if (!strcmp(name, "paged_longest_wait_us")) {
            v = g_longest_wait_ns / 1000;
        } else {
            const uint32_t id = (uint32_t)strtoul(strchr(name, ':') + 1, nullptr, 10);
            const Home* h = id && id < kMaxHomes && g_homes[id].known ? &g_homes[id] : nullptr;
            v = !h ? ~0ull - 1 : seq ? h->open_seq : waits ? h->waits : wanted ? (uint64_t)h->wanted : h->timeouts;
        }
        ReleaseSRWLockShared(&g_lock);
        return v;
    }
    return ~0ull;
}

static void on_home(void*, uint32_t what, const xl_mem_home* h) {
    if (!h) {
        return;
    }
    if (what == XL_MEM_HOME_CREATED) {
        AcquireSRWLockExclusive(&g_lock);
        record_home(h);
        ReleaseSRWLockExclusive(&g_lock);
    } else if (what == XL_MEM_HOME_RELEASING) {
        home_releasing(h->id);
    }
}

// After the title's map, unmap or alias call: the slots it changed are checked against their regions.
static void on_map(void*, void* address, size_t pages, uint32_t) {
    const uint64_t from = ticks();
    const uint64_t a = (uint64_t)(uintptr_t)address & ~0xFFFFull;
    g_map_events.fetch_add(1, std::memory_order_relaxed);
    g_map_slots.fetch_add(pages, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_lock);
    for (size_t i = 0; i < pages; i++) {
        const uint64_t s = a + ((uint64_t)i << 16);
        const uint32_t index = region_slot(s);
        if (!index || !is_paged(index)) {
            continue;
        }
        const Region* r = region_at(index);
        uint32_t h;
        uint64_t o;
        const uint64_t size = region_size(r);
        if (size && s - r->base < size && slot_target(s, &h, &o) && h == r->home &&
            o == section_offset(*r) + (s - r->base)) {
            continue;   // the same page again (or the same bytes of its home)
        }
        g_remapped.fetch_add(1, std::memory_order_relaxed);
        shrink(index, s);   // the part before the changed slot still shows what it showed
    }
    ReleaseSRWLockExclusive(&g_lock);
    raw_window::changed(a, uint64_t(pages) << 16);
    g_map_ns.fetch_add(ns_since(from), std::memory_order_relaxed);
}

void on_range(uint32_t what, const xl_mem_range* range) {
    if (!g_on || !range || what != XL_MEM_RANGE_RELEASING || !visible(range->cls)) {
        return;
    }
    // Contract 4: everything keyed by its addresses is gone before this returns.
    if (shutting_down()) {
        if (!TryAcquireSRWLockExclusive(&g_lock)) {
            return;   // nothing of ours is waited for at process exit
        }
    } else {
        AcquireSRWLockExclusive(&g_lock);
    }
    g_range_releases++;
    const uint64_t base = (uint64_t)(uintptr_t)range->base;
    for (uint64_t s = base & ~0xFFFFull; s < base + range->size; s += 65536) {
        const uint32_t index = region_slot(s);
        if (index && is_paged(index)) {
            invalidate(index);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// ---------------------------------------------------------------------------------------------------------------
// Uses
// ---------------------------------------------------------------------------------------------------------------
// Under g_lock, released by the condition variable while the opener runs.
// Recompute the extent after waking because the title can remap it meanwhile.
static uint32_t wait_run(uint64_t address, uint64_t bytes) {
    const uint64_t from = ticks();
    uint32_t opening = 0;
    uint32_t index = build_run(address, bytes, &opening);
    if (!opening) return index;
    RunKey key = g_runs[opening].key;
    do {
        if (ns_since(from) >= 3000000000ull) {
            g_wait_timeouts++;
            break;
        }
        SleepConditionVariableSRW(&g_done, &g_lock, 100, 0);
        if (g_runs[opening].key == key && (g_runs[opening].state == kPending || g_runs[opening].state == kOpening)) continue;
        opening = 0;
        index = build_run(address, bytes, &opening);
        if (opening) key = g_runs[opening].key;
    } while (opening);
    g_run_waits++;
    g_run_wait_ns += ns_since(from);
    return index;
}

// Under g_lock: a title thread's wait for home `h` (of `generation` when it began) ended after `ns`.
static void note_wait(Home& h, uint64_t generation, uint64_t ns, bool timed_out) {
    if (ns > g_longest_wait_ns) g_longest_wait_ns = ns;
    if (timed_out) g_wait_timeouts++;
    if (!h.known || h.generation != generation) return;   // the home went meanwhile (its id may be someone else's now)
    h.waits++;
    h.timeouts += timed_out;
    if (ns > h.longest_wait_ns) h.longest_wait_ns = ns;
    if (timed_out && h.timeouts <= 4) {
        xl::log("d3d12_xs paged: a title thread waited %.1f ms for home %u (%s, %.1f MiB, state %u) and went on without it",
                ns / 1e6, (uint32_t)(&h - g_homes), h.kind == XL_MEM_HOME_RANGE ? "range home" : "page group",
                h.size / 1048576.0, h.state);
    }
}

host::ID3D12Resource* raw_home(uint32_t id) {
    if (!g_on || !id || id >= kMaxHomes) return nullptr;
    AcquireSRWLockExclusive(&g_lock);
    Home& h = g_homes[id];
    if (h.known && h.state == kNone) {
        h.state = kPending;
        WakeConditionVariable(&g_work);
    }
    const uint64_t from = ticks();
    const uint64_t generation = h.generation;
    bool waited = false, timed_out = false;
    h.waiters++;
    // Audit P2: the home this thread asked for is this generation's; one that went and whose id came back is another.
    while (same_home(h, generation) && (h.state == kPending || h.state == kOpening)) {
        if (ns_since(from) >= 3000000000ull) {
            timed_out = true;
            break;
        }
        if (!waited) WakeConditionVariable(&g_work);   // the opener re-chooses with this waiter counted
        waited = true;
        SleepConditionVariableSRW(&g_done, &g_lock, 50, 0);
    }
    h.waiters--;
    if (waited || timed_out) note_wait(h, generation, ns_since(from), timed_out);
    if (waited && !same_home(h, generation)) g_wait_home_went++;
    auto* buffer = h.known && h.generation == generation && h.state == kOpen ? h.buffer : nullptr;
    ReleaseSRWLockExclusive(&g_lock);
    return buffer;
}

const Region* want(uint64_t address) {
    if (!g_on) {
        return nullptr;
    }
    xl_mem_info q;
    if (!xl_mem_query((const void*)(uintptr_t)address, &q) || !visible(q.cls) || !q.home || q.home >= kMaxHomes) {
        return nullptr;
    }
    g_wants.fetch_add(1, std::memory_order_relaxed);
    uint32_t index = 0;
    AcquireSRWLockExclusive(&g_lock);
    Home& H = g_homes[q.home];
    if (H.known && uses_runs(H)) {
        index = wait_run(address, 1);
    } else if (H.known && H.state == kNone) {
        H.state = kPending;
        H.wanted = g_want;
        WakeConditionVariable(&g_work);
    } else if (H.known && H.state == kPending) {
        H.wanted = g_want;   // audit P1: a bind of a queued home is demand too (the opener ranks it after waiters)
    } else if (H.known && H.state == kOpen) {
        index = build(address);
    }
    ReleaseSRWLockExclusive(&g_lock);
    // (lock-free readers take it from here as from the map: its slot is retired, never rewritten, until frames passed)
    return region_at(index);
}

const Region* wait(uint64_t address, uint64_t bytes, bool hold) {
    if (!g_on) {
        return nullptr;
    }
    xl_mem_info q;
    if (!xl_mem_query((const void*)(uintptr_t)address, &q) || !visible(q.cls)) {
        return nullptr;
    }
    if (!q.home || q.home >= kMaxHomes) {
        g_no_home.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const uint64_t from = ticks();
    bool waited = false;
    AcquireSRWLockExclusive(&g_lock);
    Home& H = g_homes[q.home];
    if (H.known && uses_runs(H)) {
        const uint32_t index = wait_run(address, bytes);
        Region* r = region_w(index);
        if (r && hold) {
            r->holds++;
            r->buffer->AddRef();
        }
        ReleaseSRWLockExclusive(&g_lock);
        return r;
    }
    if (H.known && H.state == kNone) {
        H.state = kPending;
        WakeConditionVariable(&g_work);
    }
    // A creation call waits for the home's heap (start-up only: each home is opened once), bounded. Counted as a waiter
    // of the home: the opener takes homes with waiters first.
    const uint64_t generation = H.generation;
    bool timed_out = false;
    H.waiters++;
    while (same_home(H, generation) && (H.state == kPending || H.state == kOpening)) {   // (audit P2, as raw_home)
        if (ns_since(from) > 3000000000ull) {
            timed_out = true;
            break;
        }
        if (!waited) WakeConditionVariable(&g_work);   // the opener re-chooses with this waiter counted
        waited = true;
        SleepConditionVariableSRW(&g_done, &g_lock, 100, 0);
    }
    H.waiters--;
    if (waited || timed_out) note_wait(H, generation, ns_since(from), timed_out);
    if (waited && !same_home(H, generation)) g_wait_home_went++;
    const uint32_t index = H.known && H.generation == generation && H.state == kOpen ? build(address) : 0;
    const Region* r = region_at(index);
    // A view can span several short regions separated by unclaimed pages. Only retry after
    // consuming a right neighbour. A real discontinuity or the end of the home stops the scan.
    while (r && bytes > r->base + region_size(r) - address) {
        if (g_grow && grow(index, r->home)) continue;
        if (bytes > r->base + region_size(r) - address) {
            g_spans.fetch_add(1, std::memory_order_relaxed);
            r = nullptr;
        }
        break;
    }
    if (r && hold) {   // under the lock: the region cannot go between finding it and holding it
        region_w(index)->holds++;
        r->buffer->AddRef();
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (waited) {
        g_waits++;
        g_wait_ns += ns_since(from);
    }
    return r;
}

void region_hold(uint32_t index) {
    AcquireSRWLockExclusive(&g_lock);
    if (is_paged(index)) {
        region_w(index)->holds++;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void region_unhold(uint32_t index) {
    if (!index) {
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    Region* r = region_w(index);
    if (r->kind == kRegionPaged && r->holds && !--r->holds && !region_size(r)) {
        invalidate(index);   // out of the map already: the record goes
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void frame() {
    region_reap();
    if (g_have_retired_runs.load(std::memory_order_acquire)) {
        AcquireSRWLockExclusive(&g_lock);
        WakeConditionVariable(&g_work);
        ReleaseSRWLockExclusive(&g_lock);
    }
}

void start() {
    wchar_t value[8];
    if (GetEnvironmentVariableW(L"XL_PAGED", value, 8) && value[0] == L'0') {
        xl::log("d3d12_xs paged: XL_PAGED=0: page-mapped memory is not opened (its uses stay unresolved)");
        return;
    }
    const bool requested_runs = GetEnvironmentVariableW(L"XL_PAGED_PIN", value, ARRAYSIZE(value)) == 3 &&
                                wcscmp(value, L"run") == 0;
    g_pin_groups = !xl_mem_run_heaps_validated || !requested_runs;
    if (GetEnvironmentVariableW(L"XL_PAGED_DEMAND", value, ARRAYSIZE(value)) && value[0] == L'0') {
        g_demand = false;
        xl::log("d3d12_xs paged: XL_PAGED_DEMAND=0 (control only): the opener takes pending homes oldest first, ignoring "
                "title threads that wait");
    }
    if (GetEnvironmentVariableW(L"XL_PAGED_WANT", value, ARRAYSIZE(value)) && value[0] == L'0') {
        g_want = false;
        xl::log("d3d12_xs paged: XL_PAGED_WANT=0 (control only): binds and views of a queued home are not remembered as "
                "demand");
    }
    g_test_hold_switch = GetEnvironmentVariableW(L"GULFSTREAM_XMEM_TEST", value, ARRAYSIZE(value)) == 1 && value[0] == L'1';
    g_any_generation = g_test_hold_switch &&
                       GetEnvironmentVariableW(L"XL_PAGED_TEST_ANY_GENERATION", value, ARRAYSIZE(value)) == 1 && value[0] == L'1';
    if (GetEnvironmentVariableW(L"XL_PAGED_GROW", value, ARRAYSIZE(value)) && value[0] == L'0') {
        g_grow = false;
        xl::log("d3d12_xs paged: XL_PAGED_GROW=0 (control only): regions found too short for a use do not grow");
    }
    if (requested_runs && g_pin_groups) {
        xl::log("d3d12_xs paged: TODO D30 root view spans during remaps; using whole page groups");
    }
    g_worker = CreateThread(nullptr, 0, opener, nullptr, 0, nullptr);
    SetThreadDescription(g_worker, L"xs page home opener");
    xl_mem_on_home(on_home, nullptr);
    xl_mem_on_map(on_map, nullptr);
    // Homes made before the device (the title's first batches come before it) are in the list; an event meanwhile is
    // recorded once (record_home de-duplicates by id and view).
    static xl_mem_home all[kMaxHomes];
    AcquireSRWLockExclusive(&g_lock);
    g_on = true;
    size_t n = xl_mem_homes(all, kMaxHomes);
    n = n < kMaxHomes ? n : kMaxHomes;
    for (size_t i = 0; i < n; i++) {
        record_home(&all[i]);
    }
    ReleaseSRWLockExclusive(&g_lock);
    xl::log("d3d12_xs paged: %zu homes existed before the device; pin mode %s", n, g_pin_groups ? "group" : "run");
}

void log() {
    const RegionStats s = region_stats();
    uint32_t open = 0, known = 0;
    uint64_t open_bytes = 0, regions = 0;
    AcquireSRWLockShared(&g_lock);
    for (uint32_t i = 1; i < kMaxHomes; i++) {
        known += g_homes[i].known;
        if (g_homes[i].known && g_homes[i].state == kOpen) {
            open++;
            open_bytes += g_homes[i].size;
        }
        regions += g_homes[i].regions.size();
    }
    const size_t orphans = g_orphans.size();
    auto open_percentile = [](uint64_t pct) {
        const uint64_t total = g_run_opened.load();
        uint64_t accumulated = 0;
        for (size_t i = 0; total && i < ARRAYSIZE(kOpenUs); ++i) {
            accumulated += g_run_open_hist[i];
            if (accumulated * 100 >= total * pct) return kOpenUs[i];
        }
        return total ? kOpenUs[ARRAYSIZE(kOpenUs) - 1] + 1 : 0;
    };
    const uint64_t p50 = open_percentile(50), p99 = open_percentile(99);
    const size_t retired_runs = g_run_retired.size();
    const auto& run_row = mem::rows[mem::R_RUN_HEAPS];
    // Title-thread waits by home (Fable audit S2): the homes whose current generation was waited for, at most 16.
    char by_home[1280];
    size_t used = 0;
    uint32_t listed = 0, more = 0;
    by_home[0] = 0;
    for (uint32_t i = 1; i < kMaxHomes; i++) {
        const Home& h = g_homes[i];
        if (!h.known || !h.waits) continue;
        if (listed == 16) {
            more++;
            continue;
        }
        const int k = snprintf(by_home + used, sizeof by_home - used,
                               "%s%u (%.0f MiB, open %.1f ms): %u waits, longest %.1f ms, %u timed out", listed ? "; " : "",
                               i, h.size / 1048576.0, h.open_ms, h.waits, h.longest_wait_ns / 1e6, h.timeouts);
        if (k > 0) used = used + (size_t)k < sizeof by_home ? used + (size_t)k : sizeof by_home - 1;
        listed++;
    }
    // Audit P3: range homes have no size cap (the title's whole PAGED_SHARED placeholder): each one's open time, at
    // most 16 (the rest counted with their total).
    char ranges[1024];
    size_t ranges_used = 0;
    uint32_t range_listed = 0, range_more = 0;
    double range_more_ms = 0;
    ranges[0] = 0;
    for (uint32_t i = 1; i < kMaxHomes; i++) {
        const Home& h = g_homes[i];
        if (!h.known || h.kind != XL_MEM_HOME_RANGE) continue;
        if (range_listed == 16) {
            range_more++;
            range_more_ms += h.open_ms;
            continue;
        }
        const int k = snprintf(ranges + ranges_used, sizeof ranges - ranges_used, "%s%u (%.0f MiB, %s %.1f ms)",
                               range_listed ? "; " : "", i, h.size / 1048576.0,
                               h.state == kOpen ? "opened in" : h.state == kFailed ? "FAILED after" : "not open,", h.open_ms);
        if (k > 0) ranges_used = ranges_used + (size_t)k < sizeof ranges ? ranges_used + (size_t)k : sizeof ranges - 1;
        range_listed++;
    }
    const double longest_wait_ms = g_longest_wait_ns / 1e6;
    ReleaseSRWLockShared(&g_lock);
    const uint64_t events = g_map_events.load();
    xl::log("d3d12_xs paged: homes known %u, open %u (%.1f MiB as host heaps), opened %llu in %.1f ms, failed %llu, closed "
            "%llu, cancelled %llu; regions %llu (+%zu held orphans) built %llu, grown %llu, merged %llu, out of the map %llu "
            "(remapped %llu); slot queries %llu, %.1f ms building; wants %llu, waits %llu (%.1f ms, %llu timed out), views "
            "past a run %llu, uses of pages with no home %llu; mapping events %llu (%llu slots, %.2f us each), range "
            "releases %llu; drains %llu (%.1f ms); regions shrunk by a mapping event %llu; the map: %llu regions live (peak %llu), %llu retired waiting, %llu "
            "slots reused, %llu reaped",
            known, open, open_bytes / 1048576.0, g_opened.load(), g_open_ns.load() / 1e6, g_open_failed.load(),
            g_closed.load(), g_cancelled.load(), regions, orphans, g_built.load(), g_grown.load(), g_merged.load(),
            g_invalid.load(), g_remapped.load(), g_queries.load(), g_build_ns.load() / 1e6, g_wants.load(), g_waits.load(),
            g_wait_ns.load() / 1e6, g_wait_timeouts.load(), g_spans.load(), g_no_home.load(), events, g_map_slots.load(),
            events ? g_map_ns.load() / 1e3 / events : 0.0, g_range_releases.load(), g_drains.load(),
            g_drain_ns.load() / 1e6, g_shrunk.load(), s.live, s.peak, s.retired, s.reused, s.reaped);
    xl::log("d3d12_xs paged: title-thread waits for homes: longest %.1f ms, %llu timed out, %llu ended because the home "
            "went; by home: %s (%u more homes)",
            longest_wait_ms, g_wait_timeouts.load(), g_wait_home_went.load(), listed ? by_home : "none", more);
    xl::log("d3d12_xs paged: range homes (open time each): %s (%u more, %.1f ms)", range_listed ? ranges : "none", range_more,
            range_more_ms);
    xl::log("d3d12_xs paged runs: %lld live (%.1f MiB pinned), %zu retirement entries, %llu opened, %llu closed, "
            "%llu failed, %llu limit hits, %llu delayed unmaps; open p50/p99 bucket upper bound %llu/%llu us; "
            "title-thread waits %llu (%.2f ms)",
            (long long)run_row.objects.load(), run_row.bytes.load() / 1048576.0, retired_runs,
            g_run_opened.load(), g_run_closed.load(), g_run_failed.load(), g_run_limited.load(), g_run_unmap_retry.load(),
            p50, p99, g_run_waits.load(), g_run_wait_ns.load() / 1e6);
}

// The identities: every home's region list against the map and the ledger; open homes against the ledger.
size_t audit() {
    size_t bad = 0;
    int64_t objects = 0, bytes = 0, open = 0, open_bytes = 0;
    AcquireSRWLockShared(&g_lock);
    for (uint32_t i = 1; i < kMaxHomes; i++) {
        const Home& H = g_homes[i];
        if (H.known && H.state == kOpen) {
            open++;
            open_bytes += (int64_t)H.size;
        }
        for (uint32_t index : H.regions) {
            const Region* r = region_at(index);
            const uint64_t size = region_size(r);
            objects++;
            bytes += (int64_t)size;
            bool ok = r->kind == kRegionPaged && r->home == i && H.known && (size || r->holds) &&
                      (!r->run || (g_runs[r->run].refs && g_runs[r->run].state == kOpen &&
                                   std::get<0>(g_runs[r->run].key) == H.generation));
            for (uint64_t a = r->base; ok && a < r->base + size; a += 65536) {
                ok = region_slot(a) == index;
            }
            if (!ok) {
                if (bad < 8) {
                    xl::log("d3d12_xs AUDIT: paged region %u (%#llx + %#llx, home %u) is not what home %u's list says "
                            "(kind %u, its slots in the map, holds %u)",
                            index, r->base, size, r->home, i, r->kind, r->holds);
                }
                bad++;
            }
        }
    }
    for (uint32_t index : g_orphans) {
        const Region* r = region_at(index);
        objects++;
        if (region_size(r) || !r->holds) {
            bad++;
        }
    }
    open += g_closing;   // released by xmem, their heaps not gone yet (deferred behind a point)
    open_bytes += g_closing_bytes;
    ReleaseSRWLockShared(&g_lock);
    const xl::LedgerKind& rr = mem::rows[mem::R_PAGED_REGIONS];
    const xl::LedgerKind& hr = mem::rows[mem::R_HOMES_PINNED];
    if (rr.objects.load() != objects || rr.bytes.load() != bytes) {
        xl::log("d3d12_xs AUDIT: paged regions: the ledger says %lld / %lld bytes, the homes' lists %lld / %lld",
                (long long)rr.objects.load(), (long long)rr.bytes.load(), (long long)objects, (long long)bytes);
        bad++;
    }
    if (hr.objects.load() != open || hr.bytes.load() != open_bytes) {
        xl::log("d3d12_xs AUDIT: homes opened as host heaps: the ledger says %lld / %lld bytes, the table %lld / %lld",
                (long long)hr.objects.load(), (long long)hr.bytes.load(), (long long)open, (long long)open_bytes);
        bad++;
    }
    return bad;
}

}  // namespace paged
}  // namespace xs
