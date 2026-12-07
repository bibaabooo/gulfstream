// Raw title addresses. Only metadata crosses from xmem to the directory. The
// UAVs address the pool, group or ordinary chunk that already owns the title
// bytes.
//
// Publication never waits for the GPU (branch site4, 2026-12-04; README "Raw-window directory: publication without a
// wait"). Before, a changed directory was written over the one table of each heap, so every publication first waited on
// the CPU, inside the title's ExecuteCommandLists, for every queue's last reader (5 s, then the process ended). Now:
//   - A RECORDING binds a table header of its own (three descriptors: fast pool, directory, fast bounds) at its first
//     use of the window; the header is written at submission, when no execution reads it yet, with the directory as it
//     is then. A header is given to another recording only after every execution that read it has completed.
//   - The physical buffers' raw views (home slots) are shared by all headers of a heap and are STABLE: a slot keeps its
//     buffer for as long as any directory names it, and gets another buffer only after every batch submitted while a
//     directory named it has completed. Writing a slot no execution in flight reads is the only write there is.
//   - The directory's rows are copied once per (revision, header index) into a pooled upload buffer (the copy carries
//     the header's slot shift, xs.h); a buffer returns to the pool when the headers that show it are free.
//   - Chunk views the directory opened are closed behind the same readers.
// Readers are named by a fence of the queue (Queue::raw_fence) and the value signalled after their batch; "completed"
// is that fence's value, polled, never waited for. Two waits remain, both counted and named (CpuWaitSite W_RAW), both
// impossible for a GPU that is merely slow: the title executes the same closed recording again across a directory
// change while its earlier execution is still in flight (the one header would have to show two directories), and more
// physical buffers named or still read than there are home slots.
// Neither wait holds this file's lock (site4 fix S1, 2026-12-05): `settle` finds what the batch would wait for, copies
// those points, lets the lock go, waits, takes the lock again and looks again from the start (the directory may have
// moved meanwhile; nothing is assumed across the gap). Before, the wait held the lock: every submission with a raw list
// on ANY queue, every bind and every forget stood still behind it, so a queue parked at a gate that another thread
// opens only after its own raw submission froze both for the wait's limit and then ended the process. The submit path
// with recorded values (sync_execute) runs `prepare` before it takes the queue's submit lock, so such a wait holds no
// lock at all; only a change that falls between `prepare` and `begin` makes `begin` wait with that queue's submit lock
// held (counted: waits_queue_locked; it blocks that one queue's points and submissions, not the directory).
// A list cut at a wait (xs_cut.cpp) is several host lists given to the queue one after the other within one title
// submission. All its parts read the directory of the first (one directory per execution, as for a list that is not
// cut), so a change between two parts neither rewrites the header under the first part nor waits for it; from the
// first part to the last, the slots and chunk views that leave the directory are pinned and then go behind the last
// part as well.
#include "xl_mem.h"
#include "xs.h"
#include "xs_translate.h"
#include <algorithm>
#include <emmintrin.h>
#include <map>
#include <mutex>
#include <vector>

namespace xs {
namespace raw_window {
using Buffer = host::ID3D12Resource;
using Heap = host::ID3D12DescriptorHeap;
constexpr UINT kHomeSlots = slots - 3 * kHeaders;   // 3,715 physical buffers (slices) named or still read at once
constexpr size_t kPoolKeep = 8;                     // free directory buffers kept for the next copy
constexpr uint64_t kCacheBytes = 32ull << 20;       // copies of the current revision no header shows: kept up to this
constexpr unsigned kIdlePolls = 120;                // presents without a header in use before tables and buffers go
static_assert(kHomeSlots >= 1024 && 3 * kHeaders + kHomeSlots == slots);

// XL_RAW_TEST_EARLY (controls of xmem_vram_test --global-window-flight, never set in production; read once):
//   bit 0: a header and its directory copy count as free while executions that read them are in flight;
//   bit 1: a home slot is given another buffer while batches that may read it are in flight;
//   bit 2: a later part of a list cut at a wait takes the directory as it is then (its header rewritten under the
//          first part, without a wait);
//   bit 3: home slots that leave the directory between the parts of a cut list are not pinned (chunk views still are).
//   bit 4 (16): the remaining waits hold the directory's lock (before the fix round's S1);
//   bit 5 (32): the watch does not arm its exit before its diagnostics (before the re-audit's S3);
//   bit 6 (64): the submit path does not ask `ready` under its submit lock (before the re-audit's S2).
// With any, pooled directory buffers are never released (the control must read wrong bytes, not freed memory).
static const unsigned test_early = [] {
    wchar_t v[8];
    return GetEnvironmentVariableW(L"XL_RAW_TEST_EARLY", v, 8) ? (unsigned)_wtoi(v) : 0u;
}();
// XL_RAW_WAIT_LIMIT_S (default 60): how long one of the two remaining waits may last before the process ends. Far
// beyond the host's GPU timeout: a queue that has not moved for this long is parked for good, not slow.
static const uint64_t wait_limit_ms = [] {
    wchar_t v[16];
    const int s = GetEnvironmentVariableW(L"XL_RAW_WAIT_LIMIT_S", v, 16) ? _wtoi(v) : 60;
    return (uint64_t)(s < 1 ? 1 : s) * 1000;
}();
// XL_RAW_TEST_STALL_MS=<ms> (test only: xmem_vram_test --global-window-waits): the first submission sleeps this long
// inside the directory with its lock held, so that the census thread's watch (S3) must report it. Logged when set.
static const DWORD test_stall_ms = [] {
    wchar_t v[16];
    return GetEnvironmentVariableW(L"XL_RAW_TEST_STALL_MS", v, 16) ? (DWORD)_wtoi(v) : 0u;
}();

// XL_RAW_TRACE=1: every step of a submission's directory work is logged (diagnosis of a stall in it; off: one load).
static const bool trace_on = [] {
    wchar_t v[4];
    return GetEnvironmentVariableW(L"XL_RAW_TRACE", v, 4) == 1 && v[0] == L'1';
}();
#define RAW_TRACE(...) do { if (trace_on) xl::log("d3d12_xs raw directory trace: " __VA_ARGS__); } while (0)

// Readers: per queue fence the latest value that must complete. Each entry holds a reference on its fence, so a queue
// the title lets go meanwhile is still asked. A removed device reports every value as reached.
struct Point {
    host::ID3D12Fence* fence;
    uint64_t value;
};
struct Points {
    std::vector<Point> v;
    Points() = default;
    Points(Points&&) = default;
    Points& operator=(Points&&) = default;
    Points(const Points&) = delete;   // (a copy would share the references)
    Points& operator=(const Points&) = delete;
    void add(host::ID3D12Fence* fence, uint64_t value) {
        for (auto& p : v)
            if (p.fence == fence) {
                p.value = (std::max)(p.value, value);
                return;
            }
        fence->AddRef();
        v.push_back({fence, value});
    }
    // Whether every reader has completed; the ones that have are dropped.
    bool passed() {
        size_t kept = 0;
        for (auto& p : v) {
            if (p.fence->GetCompletedValue() >= p.value)
                p.fence->Release();
            else
                v[kept++] = p;
        }
        v.resize(kept);
        return v.empty();
    }
    void clear() {
        for (auto& p : v)
            p.fence->Release();
        v.clear();
    }
    void merge(const Points& o) {   // (each entry with a reference of its own)
        for (auto& p : o.v)
            add(p.fence, p.value);
    }
};
// One directory copy: the fast bounds (256 bytes), the row count and the rows with one header index's slot shift.
struct Meta {
    Buffer* buffer;
    uint32_t* words;      // mapped for its life
    uint64_t capacity, bytes, revision;
    uint32_t refs;        // headers that show it
    uint16_t index;
    bool current;         // of the current revision: kept for the next header of its index
};
enum : uint8_t { kFree, kBound, kRetiring };
struct Header {
    uint8_t state;
    uint64_t revision;    // the directory its descriptors show (0: not written since it was taken)
    uint64_t epoch;       // the recording that holds it (List::raw_epoch)
    const Allocator* allocator;
    Meta* meta;
    Points readers;       // the batches that read it since it was last written
};
struct Table {
    Heap* heap;
    UINT first;
    bool own;             // a private heap of an allocator (no view heap bound): goes with its last header
    uint64_t synced;      // the home slots written into this heap: every assignment up to this serial
    unsigned used, high, idle;
    Header headers[kHeaders];
};
struct Span {
    uint64_t end;
    Buffer* buffer;
    uint64_t offset;
    bool writable;
};
struct Chunk {
    HANDLE section;
    void* view;
    host::ID3D12Heap* heap;
    Buffer* buffer;
};
using Slice = std::pair<Buffer*, uint64_t>;
struct Slot {
    uint8_t state;        // kFree, kBound (a directory names it), kRetiring
    Buffer* buffer;       // not owned: its owner calls forget before it goes (chunks: `chunks` / `closing`)
    uint64_t offset, width, serial, build, left;   // left: when it left the directory (the order of `leaves`)
    Points readers;
};
struct Closing {
    Chunk chunk;
    uint32_t id;
    uint64_t left;
    Points readers;
};
struct Row {
    uint64_t base;
    uint32_t bytes, slot, offset, reserved;
};
static_assert(sizeof(Row) == 24);

static std::mutex lock, change_lock;
static std::map<Heap*, Table> tables;
static std::map<uint64_t, Span> spans;
static std::map<uint64_t, uint64_t> pending;
static std::map<uint32_t, Chunk> chunks;
static std::vector<Closing> closing;
static Points readers;                       // every batch that read a directory, the latest per queue
static std::vector<std::pair<Table*, unsigned>> batch;   // the headers of the batch between begin and submitted
static std::vector<Row> rows;                // the current revision, slots unshifted
static std::vector<Row> next_rows;           // a rebuild's rows; they become `rows` only when they differ (S4)
static bool stale;                           // a rebuild stopped for a home slot wait: the rows are built again
static std::map<Slice, uint32_t> slot_of;    // the slices a directory names
static std::vector<Slot> home;               // home slots ever used
static Meta* current_meta[kHeaders];
static std::vector<Meta*> pool;
static struct Fast {
    Buffer* buffer;
    uint64_t offset, width, base;
    uint32_t bytes;
    bool operator==(const Fast&) const = default;
} fast;
constexpr uint64_t slice_bytes = 0xffff0000ull; // page-aligned and representable by a raw byte offset and length
static uint64_t revision = 1, slot_serial, build, epochs;
// S4's test compares with the state at the end of the last COMPLETED build (re-audit S1, 2026-12-05): a build that
// stopped for a home slot may already have given slots (slot_serial) before the call that completes it starts, so "no
// slot given or retired since this call began" is not "since the directory was last whole". With a reused buffer pointer
// a slot given in the stopped build could otherwise keep a revision whose headers still name the destroyed buffer.
static uint64_t whole_serial, whole_leaves;
static bool have_version;
static unsigned headers_used, headers_retiring, slots_retiring, idle_polls;
// Cut lists between their first and their last part (`pins`), and how many slots and chunk views had left the
// directory when the oldest of them began (`pin_floor`): what left later may be read by their remaining parts.
static unsigned pins, batch_unpins;
static uint64_t leaves, pin_floor;
static bool pinned(uint64_t left) { return pins && left > pin_floor; }
static bool pinned_slot(uint64_t left) { return pinned(left) && !(test_early & 8); }
static std::atomic<bool> active;
static bool full;
static std::atomic<uint64_t> binds, refused, holds, publications, published_bytes, refreshed_pages, waits, misses, peak_rows;
static std::atomic<uint64_t> live_metadata, peak_metadata, live_chunks, live_tables, live_metas;
static std::atomic<uint64_t> header_full, seals, copies, buffers_made, peak_headers, slots_live, peak_slots, slot_writes,
    waits_replay, waits_slots, behind_headers, behind_slots, behind_chunks, wait_ms, parts_kept, chunks_back;
// site4 fix: waits that had to hold the queue's submit lock (S1), rebuilds whose rows came out as they were (S4), the
// watch's reports of a submission stuck inside the directory (S3), chunk views open or behind readers at once (S3), the
// queue fences the global readers still hold a reference on (S5).
static std::atomic<uint64_t> waits_queue_locked, kept_revisions, stuck_reports, peak_views, reader_fences;
// re-audit S2: how often the submit path found under its submit lock that begin would wait, and let the lock go first.
static std::atomic<uint64_t> ready_refusals;
// (nullview) The layer's OWN raw views (xl_va, xl_homes[], the directory) stay raw (ByteAddressBuffer in every
// translation; only the title's views became dword views in translator 118). A host raw view must start on 16 bytes
// (the runtime removes the device otherwise); counted where they are made, must read 0.
static std::atomic<uint64_t> raw_off16;
static std::atomic<void (*)()> test_after_prepare;   // XsTestRawAfterPrepare (test only)
// Chunk views open at once (named, or closed behind readers): each is a host heap, a 2 MiB view and a section handle
// that keeps the title's pages committed. Far above what the title needs (peak in the world logs: tens); a named
// failure, not growth without a bound (S3).
constexpr size_t kViewCap = 4096;
// The watch (S3): when the submission that holds the lock in begin/prepare took it (GetTickCount64; 0: none inside),
// and the step it is at. The census thread reads both without the lock (raw_window::watch).
static std::atomic<uint64_t> inside_since;
static std::atomic<const char*> inside_step;
static void step(const char* what) { inside_step.store(what, std::memory_order_relaxed); }
void say_switches();   // (the switches of the tests, logged at the first bind when set: audit N8)
constexpr uint64_t page = 65536;

static void state_log(const char* why) {
    unsigned bound = 0, retiring = 0;
    for (auto& [h, t] : tables)
        for (unsigned i = 0; i < t.high; ++i) {
            bound += t.headers[i].state == kBound;
            retiring += t.headers[i].state == kRetiring;
        }
    xl::log("d3d12_xs raw directory: %s: revision %llu, %zu rows; headers bound %u, behind readers %u (of %u) in %zu heaps; "
            "home slots named %llu, behind readers %u (of %u); chunk views open %zu, behind readers %zu; directory "
            "buffers %llu (%llu bytes, %zu pooled); cut lists between their parts %u, left since the oldest began %llu",
            why, revision, rows.size(), bound, retiring, kHeaders, tables.size(), slots_live.load(), slots_retiring,
            kHomeSlots, chunks.size(), closing.size(), live_metas.load(), live_metadata.load(), pool.size(), pins,
            pins ? leaves - pin_floor : 0ull);
}
[[noreturn]] static void fail(const char* why, HRESULT hr = S_OK) {
    xl::log("d3d12_xs raw directory: cannot submit safely: %s (hr 0x%08lx)", why, (unsigned long)hr);
    state_log("at the failure");
    stall_report(nullptr, 0, "the raw directory");
    // A failure here is often the first symptom of a lost device (an allocation on a removed device fails): report the
    // loss through the common path (reason, DRED with XL_D3D_DRED=1, counters) before ending (HANG-fable.md, 2026-12-04).
    host_device_check("raw directory");
    TerminateProcess(GetCurrentProcess(), ERROR_INVALID_DATA);
    abort();
}
template <class T> static void raise(std::atomic<uint64_t>& peak, T now) {
    if ((uint64_t)now > peak.load(std::memory_order_relaxed))
        peak.store((uint64_t)now, std::memory_order_relaxed);
}
// The readers so far that have not completed: what a slot or a chunk view that leaves the directory must outlive.
static Points readers_now() {
    readers.passed();
    reader_fences.store(readers.v.size(), std::memory_order_relaxed);
    Points now;
    for (auto& p : readers.v)
        now.add(p.fence, p.value);
    return now;
}
// One of the two waits that remain (see the head of this file), WITHOUT this file's lock (S1): the caller (settle) has
// let it go and takes it again afterwards. `points` are copies with references of their own. In slices: each slice that
// runs out says what parks the awaited queue (cpu_wait_fence -> stall_report) and looks at the device; the process ends
// only at the limit, counted from `from` (the first wait of this submission). `held`: the control XL_RAW_TEST_EARLY=16
// waits with the lock held, as before S1.
static void wait_unlocked(Points& points, uint64_t from, const char* why, bool held) {
    uint64_t said = 0;
    for (;;) {
        bool through = true;
        for (auto& p : points.v)
            if (p.fence->GetCompletedValue() < p.value && !cpu_wait_fence(p.fence, p.value, 1000, W_RAW)) {
                through = false;
                break;
            }
        if (through)
            return;
        const uint64_t elapsed = GetTickCount64() - from;
        if (elapsed >= said) {
            said = said ? said + 5000 : 5000;
            xl::log("d3d12_xs raw directory: the submission has waited %llu ms (without the directory's lock): %s",
                    elapsed, why);
            if (held)
                state_log("while waiting");
            else if (lock.try_lock()) {
                state_log("while waiting");
                lock.unlock();
            }
        }
        if (elapsed >= wait_limit_ms) {
            wait_ms += elapsed;
            if (!held)
                lock.lock();   // (fail reads the state under it; it ends the process)
            fail(why);
        }
    }
}

// Directory buffers (pooled). A buffer is in use (a header shows it, or it is the current revision's copy for its
// index), or free in the pool. At most kHeaders shown (the header budget), the unshown copies up to kCacheBytes, and
// kPoolKeep free ones.
static void meta_free(Meta* m) {
    live_metadata -= m->capacity;
    --live_metas;
    m->buffer->Release();
    delete m;
}
static void meta_release(Meta* m) {
    m->current = false;
    pool.push_back(m);
    while (pool.size() > kPoolKeep && !test_early) {
        meta_free(pool.front());
        pool.erase(pool.begin());
    }
}
static void meta_unref(Meta* m) {
    if (m && !--m->refs && !m->current)
        meta_release(m);
}
static Meta* meta_take(uint64_t bytes) {
    size_t best = pool.size();
    for (size_t i = 0; i < pool.size(); ++i)
        if (pool[i]->capacity >= bytes && (best == pool.size() || pool[i]->capacity < pool[best]->capacity))
            best = i;
    if (best != pool.size() && pool[best]->capacity <= 2 * bytes + (1u << 20)) {
        Meta* m = pool[best];
        pool.erase(pool.begin() + best);
        return m;
    }
    Meta* m = new Meta{};
    m->capacity = (bytes + bytes / 8 + 0x3ffff) & ~0x3ffffull;   // room for the directory to grow into
    host::D3D12_HEAP_PROPERTIES hp{};
    hp.Type = host::D3D12_HEAP_TYPE_UPLOAD;
    host::D3D12_RESOURCE_DESC d{};
    d.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = m->capacity;
    d.Height = d.DepthOrArraySize = d.SampleDesc.Count = d.MipLevels = 1;
    d.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (const HRESULT hr = g_host.device->CreateCommittedResource(&hp, host::D3D12_HEAP_FLAG_NONE, &d,
                                                                   host::D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                                   __uuidof(Buffer), (void**)&m->buffer);
        FAILED(hr))
        fail("metadata buffer allocation failed", hr);
    if (const HRESULT hr = m->buffer->Map(0, nullptr, (void**)&m->words); FAILED(hr))
        fail("metadata mapping failed", hr);
    ++buffers_made;
    ++live_metas;
    live_metadata += m->capacity;
    raise(peak_metadata, live_metadata.load());
    return m;
}
// The current revision's rows as header `index` reads them. Written once, before any header shows it.
static Meta* variant(unsigned index) {
    if (Meta* m = current_meta[index])
        return m;
    const uint64_t bytes = 256 + 16 + rows.size() * sizeof(Row);
    uint64_t unshown = 0;
    for (Meta* m : current_meta)
        unshown += m && !m->refs ? m->capacity : 0;
    if (unshown > kCacheBytes)
        for (Meta*& m : current_meta)
            if (m && !m->refs) {
                meta_release(m);
                m = nullptr;
            }
    Meta* m = meta_take(bytes);
    m->bytes = bytes;
    m->revision = revision;
    m->index = (uint16_t)index;
    m->current = true;
    m->refs = 0;
    uint32_t head[68]{};   // the bounds' 256 bytes, then the row count and three reserved words
    head[0] = (UINT)fast.base;
    head[1] = (UINT)(fast.base >> 32);
    head[2] = fast.bytes;
    head[64] = (UINT)rows.size();
    memcpy(m->words, head, sizeof head);
    Row* out = reinterpret_cast<Row*>(m->words + 68);
    const uint32_t shift = 3 * (kHeaders - 1 - index);
    for (size_t i = 0; i < rows.size(); ++i) {   // (write-combined memory: each row is stored once, never read)
        Row r = rows[i];
        r.slot += shift;
        out[i] = r;
    }
    _mm_sfence();   // out of the write-combining buffers before a descriptor names the copy and the host gets the batch
    current_meta[index] = m;
    ++copies;
    published_bytes += bytes;
    return m;
}

// Home slots.
static void slot_retire(uint32_t s, Points&& behind) {
    Slot& slot = home[s];
    slot_of.erase({slot.buffer, slot.offset});
    --slots_live;
    slot.buffer = nullptr;
    slot.readers.clear();
    slot.left = ++leaves;
    RAW_TRACE("home slot %u leaves the directory behind %zu readers (cut lists between their parts: %u)", s,
              behind.v.size(), pins);
    if ((test_early & 2) || (behind.v.empty() && (!pins || (test_early & 8)))) {
        behind.clear();
        slot.state = kFree;
        return;
    }
    slot.readers = std::move(behind);
    slot.state = kRetiring;
    ++slots_retiring;
    ++behind_slots;
}
// A buffer goes or a chunk view leaves the directory: no later directory names its slots, and a buffer made at the
// same address afterwards gets slots (and descriptors) of its own.
static void drop_slots(Buffer* buffer) {
    for (uint32_t s = 0; s < home.size(); ++s)
        if (home[s].state == kBound && home[s].buffer == buffer)
            slot_retire(s, readers_now());
}
static void free_header(Table& t, unsigned i) {
    Header& h = t.headers[i];
    if (h.state == kRetiring)
        --headers_retiring;
    meta_unref(h.meta);
    h.meta = nullptr;
    h.readers.clear();
    h.revision = h.epoch = 0;
    h.allocator = nullptr;
    h.state = kFree;
    --t.used;
    --headers_used;
    --holds;
    while (t.high && t.headers[t.high - 1].state == kFree)
        --t.high;
}
// The recording that held it ended: the header is free once every execution that read it has completed.
static void retire_header(Table& t, unsigned i) {
    Header& h = t.headers[i];
    if ((test_early & 1) || h.readers.passed()) {
        free_header(t, i);
        return;
    }
    h.state = kRetiring;
    ++headers_retiring;
    ++behind_headers;
}
static void close_chunk(Chunk& c) {
    RAW_TRACE("close a chunk view %p", c.view);
    --live_chunks;
    c.buffer->Release();
    c.heap->Release();
    // This independent view belongs only to the directory. Driver destruction
    // can be deferred briefly even after a fence has retired every reader.
    const auto until = GetTickCount64() + 250;
    while (!UnmapViewOfFile(c.view)) {
        if (GetTickCount64() >= until)
            fail("chunk view could not be unmapped");
        Sleep(1);
    }
    CloseHandle(c.section);
}
// A chunk view leaves the directory: closed once the batches so far have completed. Until then it stays open, and
// comes back (small_chunk) when the directory names its chunk again: never two host heaps over one chunk.
static void defer_chunk(uint32_t id, Chunk& c) {
    drop_slots(c.buffer);
    Points behind = readers_now();
    if (behind.v.empty() && !pins) {
        close_chunk(c);
        return;
    }
    closing.push_back({c, id, ++leaves, std::move(behind)});
    ++behind_chunks;
}
// What the readers have passed goes. Polls fences; never waits.
static void collect() {
    if (headers_retiring)
        for (auto& [heap, t] : tables)
            for (unsigned i = t.high; i-- > 0;)
                if (t.headers[i].state == kRetiring && t.headers[i].readers.passed())
                    free_header(t, i);
    for (auto i = tables.begin(); i != tables.end();) {
        if (i->second.own && !i->second.used) {
            i->first->Release();
            i = tables.erase(i);
            --live_tables;
        } else
            ++i;
    }
    if (slots_retiring)
        for (auto& slot : home)
            if (slot.state == kRetiring && !pinned_slot(slot.left) && slot.readers.passed()) {
                slot.state = kFree;
                --slots_retiring;
            }
    for (size_t i = 0; i < closing.size();) {
        if (!pinned(closing[i].left) && closing[i].readers.passed()) {
            close_chunk(closing[i].chunk);
            closing.erase(closing.begin() + i);
        } else
            ++i;
    }
}
// A free home slot, or kNoSlot with the points to wait for in `need` (the caller lets the lock go before it waits: S1).
constexpr uint32_t kNoSlot = ~0u;
static uint32_t slot_take(Points& need) {
    for (int round = 0;; ++round) {
        for (uint32_t s = 0; s < home.size(); ++s)
            if (home[s].state == kFree)
                return s;
        if (home.size() < kHomeSlots) {
            home.emplace_back();
            return (uint32_t)home.size() - 1;
        }
        if (round == 0) {
            collect();
            continue;
        }
        // Every slot is named or still read. Named ones are the directory's size: the budget. Read ones are a matter of
        // time: the one wait for home slots (counted, named). (Slots a cut list pins between its parts cannot be waited
        // for here: its thread needs this lock to end the pin. Only those left: the budget.)
        for (auto& slot : home)
            if (slot.state == kRetiring && !pinned_slot(slot.left)) {
                need.merge(slot.readers);
                return kNoSlot;
            }
        fail("physical descriptor budget exceeded");
    }
}
static uint32_t slot_for(const Slice& slice, Points& need) {
    auto [it, fresh] = slot_of.try_emplace(slice, 0u);
    if (!fresh) {
        home[it->second].build = build;
        return it->second;
    }
    slot_of.erase(it);   // (slot_take may collect: nothing of the map is held across it)
    const uint32_t s = slot_take(need);
    if (s == kNoSlot)
        return kNoSlot;
    Slot& slot = home[s];
    slot.state = kBound;
    slot.buffer = slice.first;
    slot.offset = slice.second;
    slot.width = slice.first->GetDesc().Width;
    slot.serial = ++slot_serial;
    slot.build = build;
    RAW_TRACE("home slot %u names buffer %p at %#llx", s, slot.buffer, slot.offset);
    slot_of.emplace(slice, s);
    raise(peak_slots, ++slots_live);
    return s;
}

static void interval(std::map<uint64_t, uint64_t>& ranges, uint64_t lo, uint64_t hi) {
    auto i = ranges.lower_bound(lo);
    if (i != ranges.begin() && std::prev(i)->second >= lo)
        --i;
    while (i != ranges.end() && i->first <= hi) {
        lo = (std::min)(lo, i->first);
        hi = (std::max)(hi, i->second);
        i = ranges.erase(i);
    }
    ranges.emplace(lo, hi);
}
void changed(uint64_t at, uint64_t bytes) {
    if (!bytes || !active.load(std::memory_order_acquire))
        return;
    std::lock_guard guard(change_lock);
    if (full)
        return;
    if (pending.size() >= 65536) {
        full = true;
        pending.clear();
        return;
    }
    interval(pending, at, at + bytes);
}
static void split(uint64_t at) {
    auto i = spans.upper_bound(at);
    if (i == spans.begin())
        return;
    --i;
    if (at <= i->first || at >= i->second.end)
        return;
    auto tail = i->second;
    tail.offset += uint64_t(at - i->first);
    i->second.end = at;
    spans.emplace(at, tail);
}
static bool joinable(uint64_t base, const Span& a, uint64_t next, const Span& b) {
    return a.end == next && a.buffer == b.buffer && a.writable == b.writable && b.end - base <= UINT32_MAX &&
           uint64_t(a.offset) + next - base == b.offset;
}
static void add(uint64_t at, Span s) {
    auto i = spans.lower_bound(at);
    if (i != spans.end() && joinable(at, s, i->first, i->second)) {
        s.end = i->second.end;
        i = spans.erase(i);
    }
    if (i != spans.begin()) {
        auto p = std::prev(i);
        if (joinable(p->first, p->second, at, s)) {
            p->second.end = s.end;
            return;
        }
    }
    spans.emplace_hint(i, at, s);
}
// The owner of `buffer` lets it go. It keeps the buffer alive past every batch submitted so far (a drain that got
// through, or a release behind a point of every queue taken after this call: xs_mem.cpp, xs_paged.cpp, xs_home.cpp), so
// nothing waits here: no later directory names the buffer, and its slots are not reused before those batches are done.
void forget(Buffer* buffer) {
    if (!buffer || !active.load(std::memory_order_acquire))
        return;
    std::lock_guard guard(lock);
    for (auto i = spans.begin(); i != spans.end();) {
        if (i->second.buffer == buffer) {
            changed(i->first, i->second.end - i->first);
            i = spans.erase(i);
        } else
            ++i;
    }
    drop_slots(buffer);
    collect();
}
static Buffer* small_chunk(uint64_t at, const xl_mem_info& q) {
    const uint32_t id = q.page / 32;
    auto it = chunks.find(id);
    xl_mem_info held{};
    if (!xl_mem_hold((void*)at, &held))
        return nullptr;
    Chunk c{};
    const bool same_page = held.page == q.page && held.section && !held.home && held.section_offset == q.section_offset;
    const bool reused = same_page && it != chunks.end() && CompareObjectHandles(it->second.section, held.section);
    // The view of this chunk that left the directory and still waits for its readers: it is taken back instead of a
    // second view and host heap over the same pages. (Measured 2026-12-04, xmem_vram_test --global-window-flight: with
    // 32 views of three chunks still open behind a held queue, the host's OpenExistingHeapFromAddress for one more
    // view of one of them did not return.)
    size_t back = closing.size();
    for (size_t i = 0; same_page && !reused && i < closing.size(); ++i)
        if (closing[i].id == id && CompareObjectHandles(closing[i].chunk.section, held.section)) {
            back = i;
            break;
        }
    if (same_page && !reused && back == closing.size())
        DuplicateHandle(GetCurrentProcess(), held.section, GetCurrentProcess(), &c.section, 0, FALSE, DUPLICATE_SAME_ACCESS);
    xl_mem_unhold(held.page);
    if (reused)
        return it->second.buffer;
    if (back != closing.size()) {
        c = closing[back].chunk;
        closing[back].readers.clear();
        closing.erase(closing.begin() + back);
        if (it != chunks.end()) {   // (the chunk number shows another section meanwhile: that view leaves)
            auto* old = it->second.buffer;
            for (auto s = spans.begin(); s != spans.end();) {
                if (s->second.buffer == old)
                    s = spans.erase(s);
                else
                    ++s;
            }
            defer_chunk(id, it->second);
        }
        chunks[id] = c;
        ++chunks_back;
        return c.buffer;
    }
    if (!c.section)
        return nullptr;
    if (it == chunks.end() && chunks.size() >= kHomeSlots)
        fail("ordinary chunk descriptor budget exceeded");
    if (chunks.size() + closing.size() >= kViewCap)
        fail("chunk views open or behind their readers exceed their cap (kViewCap)");
    raise(peak_views, chunks.size() + closing.size() + 1);
    RAW_TRACE("open a chunk view for chunk %u", id);
    c.view = MapViewOfFile(c.section, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    RAW_TRACE("the view %p: its heap", c.view);
    if (c.view)
        g_host.device->OpenExistingHeapFromAddress(c.view, __uuidof(host::ID3D12Heap), (void**)&c.heap);
    RAW_TRACE("the heap %p: its buffer", c.heap);
    if (c.heap) {
        host::D3D12_RESOURCE_DESC desc{};
        desc.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 32 * page;
        desc.Height = desc.MipLevels = desc.DepthOrArraySize = desc.SampleDesc.Count = 1;
        desc.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = host::D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        g_host.device->CreatePlacedResource(c.heap, 0, &desc, host::D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(Buffer),
                                            (void**)&c.buffer);
    }
    if (!c.buffer) {
        if (c.heap)
            c.heap->Release();
        if (c.view)
            UnmapViewOfFile(c.view);
        CloseHandle(c.section);
        return nullptr;
    }
    if (it != chunks.end()) {
        // An xmem chunk number can be recycled before a queued dirty run is
        // visited.
        auto* old = it->second.buffer;
        for (auto s = spans.begin(); s != spans.end();) {
            if (s->second.buffer == old)
                s = spans.erase(s);
            else
                ++s;
        }
        defer_chunk(id, it->second);
    }
    chunks[id] = c;
    ++live_chunks;
    return c.buffer;
}
static bool relevant(uint32_t cls) {
    return cls == XL_MEM_CLASS_SHARED_CACHED || cls == XL_MEM_CLASS_SHARED_WC || cls == XL_MEM_CLASS_PAGED_SHARED ||
           cls == XL_MEM_CLASS_PAGED_MIRRORED || cls == XL_MEM_CLASS_ALIAS;
}
static void refresh(uint64_t lo, uint64_t hi, std::map<uint32_t, Buffer*>& homes) {
    split(lo);
    split(hi);
    spans.erase(spans.lower_bound(lo), spans.lower_bound(hi));
    unsigned unstable_reads = 0;
    for (uint64_t at = lo; at < hi;) {
        xl_mem_info q{};
        uint64_t end = (std::min)(hi, (at | 65535ull) + 1);
        Buffer* buffer = nullptr;
        uint64_t offset = 0;
        bool write = false;
        const bool mapped_range = xl_mem_query((void*)at, &q);
        if (mapped_range && !q.range_changes && q.state == XL_MEM_AT_NOTHING)
            end = (std::min)(hi, (uintptr_t)q.range_base + q.range_size);
        if (mapped_range && relevant(q.cls) && (q.gpu_access & XL_MEM_GPU_READ)) {
            write = (q.gpu_access & XL_MEM_GPU_WRITE) != 0;
            if (q.state == XL_MEM_AT_PRIVATE || (q.state == XL_MEM_AT_ALIAS && q.page == ~0u && q.here)) {
                uint64_t source = (uintptr_t)q.here;
                if (q.state == XL_MEM_AT_PRIVATE && !q.range_changes)
                    end = (std::min)(hi, (uintptr_t)q.range_base + q.range_size);
                const Region* r = mem::pinned_region(source, 1, true);
                if (r && (r->kind == kRegionBar || r->kind == kRegionPinned)) {
                    uint64_t avail = region_size(r) - (source - r->base);
                    end = (std::min)(end, at + avail);
                    buffer = r->buffer;
                    offset = r->buffer_offset + source - r->base;
                }
            } else if (q.page != ~0u && q.section) {
                if (q.home) {
                    auto [it, new_home] = homes.try_emplace(q.home, nullptr);
                    if (new_home)
                        it->second = paged::raw_home(q.home);
                    buffer = it->second;
                    offset = q.home_offset;
                } else {
                    buffer = small_chunk(at, q);
                    offset = q.section_offset;
                }
            }
            if (q.state != XL_MEM_AT_NOTHING && !buffer) {
                // xmem removes a range before its synchronous release callback.
                // A map or release can therefore invalidate the snapshot while a
                // host buffer opens. Resolve the new identity before publishing.
                xl_mem_info latest{};
                if (!xl_mem_query((void*)at, &latest)) {
                    at = end;
                    unstable_reads = 0;
                    continue;
                }
                if (latest.range_id != q.range_id || latest.range_changes != q.range_changes || latest.state != q.state ||
                    latest.page != q.page || latest.section != q.section) {
                    if (++unstable_reads == 64)
                        fail("xmem mapping changed repeatedly during submission");
                    continue;
                }
                if (misses.fetch_add(1) < 12)
                    xl::log("d3d12_xs raw directory: uncovered address %#llx cls %u "
                            "state %u physical home %u",
                            at, q.cls, q.state, q.home);
                if (q.section || q.range_section || (q.kind & XL_MEM_BAR))
                    fail("live physical buffer could not be opened");
            }
        }
        if (end <= at)
            fail("invalid mapping extent");
        if (buffer)
            add(at, {end, buffer, offset, write});
        unstable_reads = 0;
        at = end;
    }
    refreshed_pages += (hi - lo + 65535) / page;
}
// The directory as the title's mappings are now: a new revision when its rows changed. Nothing the GPU may still read
// is touched: the rows of the revision before live on in the copies their headers show, the slots and chunk views that
// leave go behind the batches submitted so far.
// Returns false, with the points to wait for in `need`, when a new physical buffer finds no free home slot: the rows
// are built into `next_rows`, so the current revision stays whole, and the next call builds them again (`stale`). Slots
// given meanwhile stay named until a complete build retires the ones it does not name.
// S4: the rows are compared with the current ones; equal rows, the same fast pool and no home slot given or retired
// since the last COMPLETED build (whole_serial / whole_leaves; a stopped build's slots count) keep the revision (and with it every directory copy and every header's seal: a replay is not a wait).
static bool rebuild(Points& need) {
    std::map<uint64_t, uint64_t> dirty;
    bool initial;
    {
        std::lock_guard guard(change_lock);
        initial = full;
        full = false;
        dirty.swap(pending);
    }
    if (!initial && dirty.empty() && have_version && !stale)
        return true;
    if (initial) {
        spans.clear();
        std::vector<xl_mem_range> ranges(4096);
        size_t n = xl_mem_ranges(ranges.data(), ranges.size());
        while (n > ranges.size()) {
            if (n > (1u << 20))
                fail("range inventory exceeds xmem limit");
            ranges.resize(n);
            n = xl_mem_ranges(ranges.data(), ranges.size());
        }
        for (size_t j = 0; j < n; ++j)
            if (relevant(ranges[j].cls) && ((ranges[j].kind & XL_MEM_GPU_READ) || ranges[j].cls == XL_MEM_CLASS_ALIAS))
                interval(dirty, (uintptr_t)ranges[j].base, (uintptr_t)ranges[j].base + ranges[j].size);
    }
    std::map<uint32_t, Buffer*> homes;
    for (auto [lo, hi] : dirty) {
        RAW_TRACE("rebuild: refresh %#llx..%#llx", lo, hi);
        refresh(lo, hi, homes);
    }
    RAW_TRACE("rebuild: rows over %zu spans", spans.size());
    if (spans.size() > 1048576)
        fail("directory exceeds row budget");
    ++build;
    stale = true;   // (until the rows below are complete)
    next_rows.clear();
    next_rows.reserve(spans.size());
    Slice last{};
    uint32_t last_slot = 0;
    for (auto& [at, s] : spans) {
        for (uint64_t start = at, physical = s.offset; start < s.end;) {
            uint32_t offset = uint32_t(physical % slice_bytes);
            Slice slice{s.buffer, physical - offset};
            if (slice != last || next_rows.empty()) {
                last_slot = slot_for(slice, need);
                if (last_slot == kNoSlot)
                    return false;   // (nothing retired: slots this build has not reached yet are still named)
                last = slice;
            }
            UINT bytes = UINT((std::min)(s.end - start, slice_bytes - offset));
            if (next_rows.size() == 1048576)
                fail("directory exceeds row budget");
            next_rows.push_back({start, bytes, last_slot | (s.writable ? 0x80000000u : 0u), offset, 0});
            start += bytes;
            physical += bytes;
        }
    }
    stale = false;
    RAW_TRACE("rebuild: slots and chunk views that left");
    for (uint32_t s = 0; s < home.size(); ++s)
        if (home[s].state == kBound && home[s].build != build)
            slot_retire(s, readers_now());
    for (auto i = chunks.begin(); i != chunks.end();) {
        if (!slot_of.count({i->second.buffer, 0})) {
            defer_chunk(i->first, i->second);
            i = chunks.erase(i);
        } else
            ++i;
    }
    Fast next_fast{};
    for (const auto& row : next_rows) {
        if (row.bytes > next_fast.bytes && (row.slot >> 31) && !row.offset) {
            const Slot& slot = home[row.slot & 0x7fffffffu];
            next_fast.buffer = slot.buffer;
            next_fast.offset = slot.offset;
            next_fast.width = slot.width;
            next_fast.base = row.base;
            next_fast.bytes = row.bytes;
        }
    }
    const bool unchanged = have_version && slot_serial == whole_serial && leaves == whole_leaves &&
                           next_rows.size() == rows.size() &&
                           !memcmp(next_rows.data(), rows.data(), rows.size() * sizeof(Row)) && next_fast == fast;
    whole_serial = slot_serial;   // (this build is complete: the directory is whole again)
    whole_leaves = leaves;
    if (unchanged) {
        ++kept_revisions;   // the mappings changed, the directory did not (a remap to the same page, a protection change)
        return true;
    }
    rows.swap(next_rows);
    fast = next_fast;
    ++revision;
    for (Meta*& m : current_meta) {   // the copies of the revision before: with their headers, or back to the pool
        if (m) {
            m->current = false;
            if (!m->refs)
                meta_release(m);
            m = nullptr;
        }
    }
    have_version = true;
    ++publications;
    if (rows.size() > peak_rows)
        peak_rows = rows.size();
    return true;
}
static void write_uav(Buffer* buffer, uint64_t offset, uint64_t width, host::D3D12_CPU_DESCRIPTOR_HANDLE cpu) {
    host::D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = host::DXGI_FORMAT_R32_TYPELESS;
    u.ViewDimension = host::D3D12_UAV_DIMENSION_BUFFER;
    u.Buffer.Flags = host::D3D12_BUFFER_UAV_FLAG_RAW;
    if (offset & 15) raw_off16.fetch_add(1, std::memory_order_relaxed);
    u.Buffer.FirstElement = offset / 4;
    u.Buffer.NumElements = buffer ? UINT((std::min)(slice_bytes, width - offset) / 4) : 1;
    g_host.device->CreateUnorderedAccessView(buffer, nullptr, &u, cpu);
}
// Header `i` of `t` shows the current revision for the batch about to be submitted, and the heap has every home slot
// that revision names. Never waits: settle has waited (without the lock) for the readers of every header it rewrites. Only descriptors no execution in flight reads are written: the header's own three (its earlier
// readers have completed, or it was never read) and home slots assigned since the heap was last brought up to date (a
// slot is assigned only after everything that could read its entry has completed).
static void seal(Table& t, unsigned i, bool later_part) {
    Header& h = t.headers[i];
    const UINT stride = g_host.increment[0];
    const auto start = t.heap->GetCPUDescriptorHandleForHeapStart();
    if (h.revision != revision && later_part && h.revision && !(test_early & 4)) {
        ++parts_kept;   // a later part of a cut list: the directory of its first part (pinned since then)
        RAW_TRACE("a later part keeps revision %llu (now %llu)", h.revision, revision);
    } else if (h.revision != revision) {
        // settle has waited for these readers (without the lock) in this same hold of the lock; only a control skips it
        if (h.revision && !(test_early & 5) && !h.readers.passed())
            fail("a table header would be rewritten under its readers (settle missed it)");
        h.readers.clear();
        Meta* m = variant(i);
        if (h.meta != m) {
            ++m->refs;
            meta_unref(h.meta);
            h.meta = m;
        }
        host::D3D12_CPU_DESCRIPTOR_HANDLE cpu{start.ptr + SIZE_T(t.first + 3 * i) * stride};
        write_uav(fast.buffer, fast.offset, fast.width, cpu);
        cpu.ptr += stride;
        host::D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = host::DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = host::D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.FirstElement = 64;
        srv.Buffer.NumElements = (UINT)(m->bytes / 4) - 64;
        srv.Buffer.Flags = host::D3D12_BUFFER_SRV_FLAG_RAW;
        g_host.device->CreateShaderResourceView(m->buffer, &srv, cpu);
        cpu.ptr += stride;
        host::D3D12_CONSTANT_BUFFER_VIEW_DESC bounds{m->buffer->GetGPUVirtualAddress(), 256};
        g_host.device->CreateConstantBufferView(&bounds, cpu);
        h.revision = revision;
        ++seals;
    }
    if (t.synced != slot_serial) {
        for (uint32_t s = 0; s < home.size(); ++s) {
            const Slot& slot = home[s];
            if (slot.state == kBound && slot.serial > t.synced) {
                write_uav(slot.buffer, slot.offset, slot.width,
                          {start.ptr + SIZE_T(t.first + 3 * kHeaders + s) * stride});
                ++slot_writes;
            }
        }
        t.synced = slot_serial;
    }
}
// No header is held: every batch that read a directory has completed. The GPU-side memory goes; the rows stay for
// the next bind unless a chunk view went with it.
static void teardown() {
    for (Meta*& m : current_meta)
        if (m) {
            meta_release(m);
            m = nullptr;
        }
    while (!pool.empty() && !test_early) {
        meta_free(pool.back());
        pool.pop_back();
    }
    // Pinned/group spans are non-owning and their owners call forget before
    // destruction. Keep them across allocator resets. Revisit only chunks
    // whose independent views we are closing and subsequent mapping events.
    for (auto i = spans.begin(); !chunks.empty() && i != spans.end();) {
        bool own = false;
        for (const auto& [id, c] : chunks)
            if (c.buffer == i->second.buffer) {
                own = true;
                break;
            }
        if (own) {
            changed(i->first, i->second.end - i->first);
            i = spans.erase(i);
        } else
            ++i;
    }
    for (auto& [id, c] : chunks)
        defer_chunk(id, c);
    chunks.clear();
    if (spans.empty()) {
        // Nothing is tracked while inactive (changed and forget return at once), so nothing may be remembered: the
        // slots would name buffers that go unseen. No header is held, so no execution reads a slot.
        for (auto& slot : home)
            if (slot.state == kBound) {
                slot.state = kFree;
                slot.buffer = nullptr;
                --slots_live;
            }
        slot_of.clear();
        rows.clear();
        fast = {};
        have_version = false;
        std::lock_guard changes(change_lock);
        active.store(false, std::memory_order_release);
        pending.clear();
        full = true;
    }
}
void poll(bool final) {
    if (!live_tables.load(std::memory_order_relaxed) && !live_metas.load(std::memory_order_relaxed) &&
        !live_chunks.load(std::memory_order_relaxed) && !reader_fences.load(std::memory_order_relaxed))
        return;
    if (final)
        lock.lock();
    else if (!lock.try_lock())
        return;   // a submission or a bind holds it: the next present looks again
    // S5: the queue fences of readers that have passed are let go (each entry holds a reference: after a queue's last
    // batch it would otherwise stay referenced until the end, unseen by any counter).
    readers.passed();
    reader_fences.store(readers.v.size(), std::memory_order_relaxed);
    collect();
    for (auto i = tables.begin(); i != tables.end();) {
        Table& t = i->second;
        if (!t.used && (final || ++t.idle >= kIdlePolls)) {   // a heap no recording has used for a few seconds
            i->first->Release();
            i = tables.erase(i);
            --live_tables;
        } else
            ++i;
    }
    if (!tables.empty())
        idle_polls = 0;
    else if (final || ++idle_polls >= kIdlePolls)
        teardown();   // (not at the first idle present: a title that is idle between two frames would pay for new
                      // buffers and tables every frame)
    if (final && (headers_used || slots_retiring || !closing.empty() || !readers.v.empty()))
        state_log("everything was asked to go; kept behind its readers");
    lock.unlock();
}
uint64_t test_counter(const char* name) {
    if (!name || strncmp(name, "raw_", 4))
        return ~0ull;
    struct Named {
        const char* name;
        const std::atomic<uint64_t>* value;
    };
    const Named named[] = {
        {"raw_binds", &binds}, {"raw_refused", &refused}, {"raw_header_full", &header_full},
        {"raw_publications", &publications}, {"raw_waits", &waits}, {"raw_waits_replay", &waits_replay},
        {"raw_waits_slots", &waits_slots}, {"raw_headers", &holds}, {"raw_peak_headers", &peak_headers},
        {"raw_slots", &slots_live}, {"raw_peak_slots", &peak_slots}, {"raw_slot_writes", &slot_writes},
        {"raw_seals", &seals}, {"raw_copies", &copies}, {"raw_buffers_made", &buffers_made},
        {"raw_buffers", &live_metas}, {"raw_metadata", &live_metadata}, {"raw_peak_metadata", &peak_metadata},
        {"raw_chunks", &live_chunks}, {"raw_behind_headers", &behind_headers}, {"raw_behind_slots", &behind_slots},
        {"raw_behind_chunks", &behind_chunks}, {"raw_tables", &live_tables}, {"raw_parts_kept", &parts_kept}, {"raw_chunks_back", &chunks_back},
        {"raw_waits_queue_locked", &waits_queue_locked}, {"raw_kept_revisions", &kept_revisions},
        {"raw_ready_refusals", &ready_refusals},
        {"raw_stuck_reports", &stuck_reports}, {"raw_peak_views", &peak_views}, {"raw_reader_fences", &reader_fences},
        {"raw_wait_ms", &wait_ms},
    };
    for (const auto& n : named)
        if (!strcmp(name, n.name))
            return n.value->load();
    return ~0ull;
}
void log() {
    xl::log("d3d12_xs global window: %llu bindings, %llu commands refused, %llu "
            "live allocator holds; directory publications %llu, metadata bytes "
            "%llu, pages refreshed %llu, peak rows %llu, reader waits %llu, "
            "uncovered mappings %llu, live metadata %llu bytes, live chunk views %llu; raw host views of the layer not on 16 "
            "bytes %llu (must be 0)",
            binds.load(), refused.load(), holds.load(), publications.load(), published_bytes.load(), refreshed_pages.load(),
            peak_rows.load(), waits.load(), misses.load(), live_metadata.load(), live_chunks.load(), raw_off16.load());
    xl::log("d3d12_xs global window, publication without a wait: table headers held %llu (peak %llu of %u; binds refused "
            "for none free %llu), headers written %llu, directory copies %llu into %llu buffers made (%llu live, peak "
            "%llu bytes); home slots named %llu (peak %llu of %u), slot descriptors written %llu; released behind their "
            "readers: headers %llu, home slots %llu, chunk views %llu (taken back while still open %llu); later parts of cut lists that kept their first "
            "part's directory across a change %llu; waits that remain (without the directory's lock): a recording "
            "executed again across a change %llu, no free home slot %llu (%llu ms in all; with a queue's submit lock "
            "held %llu); rebuilds that kept the revision (rows unchanged) %llu; chunk views at once peak %llu (cap %zu); "
            "submissions reported stuck inside the directory %llu; queue fences still referenced by readers %llu",
            holds.load(), peak_headers.load(), kHeaders, header_full.load(), seals.load(), copies.load(),
            buffers_made.load(), live_metas.load(), peak_metadata.load(), slots_live.load(), peak_slots.load(), kHomeSlots,
            slot_writes.load(), behind_headers.load(), behind_slots.load(), behind_chunks.load(), chunks_back.load(),
            parts_kept.load(),
            waits_replay.load(), waits_slots.load(), wait_ms.load(), waits_queue_locked.load(), kept_revisions.load(),
            peak_views.load(), kViewCap, stuck_reports.load(), reader_fences.load());
}
} // namespace raw_window

struct WindowBindings {
    raw_window::Heap* fallback = nullptr;
};

// The allocator is reset or ends: its recordings cannot be executed again; their headers go behind their readers.
void home::release_global(Allocator* a) {
    using namespace raw_window;
    auto* b = a->global_bindings;
    if (!b)
        return;
    std::lock_guard guard(lock);
    for (auto& [heap, t] : tables)
        for (unsigned i = t.high; i-- > 0;)
            if (t.headers[i].state == kBound && t.headers[i].allocator == a)
                retire_header(t, i);
    if (b->fallback)
        b->fallback->Release();   // (its table keeps a reference of its own until its headers are free)
    delete b;
    a->global_bindings = nullptr;
    collect();
}
namespace raw_window {
void recording_reset(List* l) {
    std::lock_guard guard(lock);
    for (auto& [heap, t] : tables)
        for (unsigned i = t.high; i-- > 0;)
            if (t.headers[i].state == kBound && t.headers[i].epoch == l->raw_epoch)
                retire_header(t, i);
    l->raw_epoch = 0;
    collect();
}
} // namespace raw_window
bool set_global_window(List* l, bool compute) {
    using namespace raw_window;
    if (l->global_version[compute])
        return true;
    auto* root = compute ? l->root_compute : l->root_graphics;
    if (!root || root->global_param == 0xff || !l->allocator) {
        ++refused;
        ++l->calls.standin_draws;
        static auto v = xsb::verdict("global address window unavailable");
        ++g_skipped_by_verdict[v & 511];
        return false;
    }
    std::lock_guard guard(lock);
    if (headers_retiring)
        collect();   // (before the heap's table is looked up: a private heap's table goes with its last header)
    auto*& b = l->allocator->global_bindings;
    if (!b)
        b = new WindowBindings;
    raw_window::Heap* h = nullptr;
    UINT first = 0;
    if (l->view_heap) {
        h = windows_host_heap(l);   // (heap windows: the window the list has bound; each has its slots)
        first = l->view_heap->host_total - slots;
    } else {
        if (!b->fallback) {
            host::D3D12_DESCRIPTOR_HEAP_DESC desc{host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots,
                                                  host::D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
            if (FAILED(g_host.device->CreateDescriptorHeap(&desc, __uuidof(raw_window::Heap), (void**)&b->fallback)))
                fail("private descriptor heap allocation failed");
        }
        h = b->fallback;
    }
    auto [it, fresh] = tables.try_emplace(h);
    Table& t = it->second;
    if (fresh) {
        h->AddRef();
        t.heap = h;
        t.first = first;
        t.own = !l->view_heap;
        ++live_tables;
    }
    // The recording's header in this heap: the one it holds, else the lowest free one (the copy of the directory for
    // that index is the likeliest to exist already).
    unsigned index = kHeaders;
    for (unsigned i = 0; l->raw_epoch && i < t.high; ++i)
        if (t.headers[i].state == kBound && t.headers[i].epoch == l->raw_epoch) {
            index = i;
            break;
        }
    if (index == kHeaders) {
        for (unsigned i = 0; headers_used < kHeaders && i < kHeaders; ++i)
            if (t.headers[i].state == kFree) {
                index = i;
                break;
            }
        if (index == kHeaders) {
            // Every header is held by a live recording or still read by an execution in flight. Nothing waits here (a
            // recording thread must not wait for the GPU): the use is left out by name, counted.
            if (header_full.fetch_add(1) < 4) {
                state_log("no free table header for a recording: its use of the window is left out");
                stall_report(nullptr, 0, "the raw directory's table headers");
            }
            if (fresh && !t.used && t.own) {
                h->Release();
                tables.erase(it);
                --live_tables;
            }
            ++refused;
            ++l->calls.standin_draws;
            static auto v = xsb::verdict("global address window: no free table header");
            ++g_skipped_by_verdict[v & 511];
            return false;
        }
        if (!l->raw_epoch)
            l->raw_epoch = ++epochs;
        Header& header = t.headers[index];
        header.state = kBound;
        header.epoch = l->raw_epoch;
        header.allocator = l->allocator;
        header.revision = 0;
        ++t.used;
        t.high = (std::max)(t.high, index + 1);
        ++headers_used;
        raise(peak_headers, ++holds);
    }
    t.idle = 0;
    if (!l->view_heap) {
        raw_window::Heap* heaps[] = {h, l->sampler_heap ? l->sampler_heap->h : nullptr};
        hs::heaps(l, heaps[1] ? 2 : 1, heaps);
    }
    if (!active.exchange(true)) {
        static std::atomic<bool> said;
        if (!said.exchange(true))
            say_switches();
        std::lock_guard changes(change_lock);
        full = true;
    }
    auto gpu = h->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += uint64_t(first + 3 * index) * g_host.increment[0];
    UINT p = root->global_param;
    hs::table(l, compute, p, gpu.ptr);
    l->global_version[compute] = 1;
    l->recorded_global = true;
    ++binds;
    return true;
}
namespace raw_window {
static bool reads_window(const List* l) { return l->recorded_global && !l->host_empty && !l->gpu_left_out; }
// The readers a batch would have to wait for before its headers can show the current revision: a recording executed
// again across a change while its earlier execution is in flight (seal's condition; a later part of a cut list keeps
// its first part's directory and waits for nothing). `parts` null: every list as a first part (prepare).
static void replay_readers(List* const* first, List* const* end, const uint8_t* parts, Points& need) {
    for (; first != end; ++first, parts += parts != nullptr) {
        const List* l = *first;
        if (!reads_window(l) || !l->raw_epoch)
            continue;
        const bool later_part = parts && (*parts & 1) != 0;
        for (auto& [heap, t] : tables)
            for (unsigned i = 0; i < t.high; ++i) {
                Header& h = t.headers[i];
                if (h.state != kBound || h.epoch != l->raw_epoch || h.revision == revision || !h.revision)
                    continue;
                if ((later_part && !(test_early & 4)) || (test_early & 5))
                    continue;
                if (!h.readers.passed())
                    need.merge(h.readers);
            }
    }
}
void say_switches() {
    if (test_early)
        xl::log("d3d12_xs raw directory: XL_RAW_TEST_EARLY=%u is set: a CONTROL of the tests (bits: 1 headers, 2 home "
                "slots, 4 later parts, 8 pins, 16 waits with the lock held, 32 no armed exit, 64 no ready check); never in a "
                "real run", test_early);
    if (test_stall_ms)
        xl::log("d3d12_xs raw directory: XL_RAW_TEST_STALL_MS=%lu is set: the first submission sleeps inside the "
                "directory (a test of its watch)", test_stall_ms);
}
// With the lock held: collect, rebuild, and until nothing is left to wait for, wait WITHOUT the lock (S1) and look
// again. Returns with the lock held and no wait left for this batch. `queue_locked`: the caller holds the queue's
// submit lock (counted when a wait must happen there anyway).
static void settle(List* const* first, List* const* end, const uint8_t* parts, bool queue_locked) {
    uint64_t from = 0;
    for (;;) {
        step("collect");
        collect();
        step("rebuild");
        Points need;
        const char* why;
        std::atomic<uint64_t>* counter;
        if (!rebuild(need)) {
            counter = &waits_slots;
            why = "every home slot is named or still read by executions in flight (a physical buffer left the directory "
                  "and its slot is not free yet)";
        } else {
            step("replays");
            replay_readers(first, end, parts, need);
            counter = &waits_replay;
            why = "a closed recording is executed again across a directory change while its earlier execution is still "
                  "in flight (its one table header cannot show two directories)";
        }
        if (need.v.empty()) {
            if (from)
                wait_ms += GetTickCount64() - from;
            return;
        }
        if (!from) {
            from = GetTickCount64();
            ++waits;
            ++*counter;
            if (queue_locked)
                ++waits_queue_locked;
        }
        const bool held = (test_early & 16) != 0;   // the control: wait with the lock, as before S1
        RAW_TRACE("settle: wait for %zu readers%s", need.v.size(), held ? " with the lock held (control)" : "");
        if (!held) {
            inside_since.store(0, std::memory_order_relaxed);
            lock.unlock();
        }
        wait_unlocked(need, from, why, held);
        need.clear();
        if (!held) {
            lock.lock();
            inside_since.store(GetTickCount64(), std::memory_order_relaxed);
        }
    }
}
static void enter(const char* what) {
    lock.lock();
    inside_since.store(GetTickCount64(), std::memory_order_relaxed);
    step(what);
}
static void leave() {
    inside_since.store(0, std::memory_order_relaxed);
    lock.unlock();
}
// Before a submission takes the queue's submit lock (sync_execute): the waits its lists' headers need, with no lock
// held at all. begin repeats the check; it waits only if the directory changed in between (waits_queue_locked).
void prepare(List* const* lists, UINT count) {
    if (!active.load(std::memory_order_acquire))
        return;
    bool any = false;
    for (UINT i = 0; i < count && !any; ++i)
        any = reads_window(lists[i]) && lists[i]->raw_epoch;
    if (!any)
        return;
    enter("prepare");
    settle(lists, lists + count, nullptr, false);
    leave();
    if (void (*hook)() = test_after_prepare.load(std::memory_order_acquire))
        hook();   // (test only: a directory change right after prepare, XsTestRawAfterPrepare)
}
// On the submit path with the queue's submit lock held, before the batch's first list goes to the host (re-audit S2,
// 2026-12-05): would begin have to wait (a change since prepare made a replayed recording's header wait for its earlier
// execution, or a rebuild stops for a home slot)? If so, sync_execute lets the submit lock go, runs prepare (the wait
// with no lock held) and asks again: nothing of the batch was given to the host yet, so the submit lock is free to go.
// What then remains for begin's queue-locked wait is a change in the microseconds between this and begin. The rebuild
// done here is the one begin would do (begin finds the directory current). XL_RAW_TEST_EARLY bit 64: never asks (the
// control: the wait under the queue's submit lock, as before).
bool ready(List* const* lists, UINT count) {
    if (!active.load(std::memory_order_acquire) || (test_early & 64))
        return true;
    bool any = false;
    for (UINT i = 0; i < count && !any; ++i)
        any = reads_window(lists[i]) && lists[i]->raw_epoch;
    if (!any)
        return true;
    enter("ready");
    collect();
    Points need;
    const bool built = rebuild(need);
    if (built)
        replay_readers(lists, lists + count, nullptr, need);
    const bool clear = built && need.v.empty();
    need.clear();
    leave();
    if (!clear)
        ++ready_refusals;
    return clear;
}
// Before the host gets a batch with lists that read the directory: the directory as the mappings are now, in the header
// of every such recording. The lock is held until submitted(): a directory change cannot fall between a header's
// writing and the batch's place among the readers.
void begin(Queue*, List* const* first, List* const* end, const uint8_t* parts, bool queue_locked) {
    RAW_TRACE("begin: lock");
    enter("begin");
    if (test_stall_ms) {
        static std::atomic<bool> slept;
        if (!slept.exchange(true)) {
            step("test stall (XL_RAW_TEST_STALL_MS)");
            Sleep(test_stall_ms);
        }
    }
    RAW_TRACE("begin: collect (headers behind readers %u, slots %u, chunk views %zu)", headers_retiring, slots_retiring,
              closing.size());
    settle(first, end, parts, queue_locked);
    RAW_TRACE("begin: seal (revision %llu, %zu rows)", revision, rows.size());
    step("seal");
    batch.clear();
    batch_unpins = 0;
    for (; first != end; ++first, ++parts) {
        List* l = *first;
        if (!reads_window(l))
            continue;
        const bool later_part = (*parts & 1) != 0, more_parts = (*parts & 2) != 0;
        bool any = false;
        for (auto& [heap, t] : tables)
            for (unsigned i = 0; l->raw_epoch && i < t.high; ++i)
                if (t.headers[i].state == kBound && t.headers[i].epoch == l->raw_epoch) {
                    seal(t, i, later_part);
                    batch.emplace_back(&t, i);
                    any = true;
                }
        if (!any)
            fail("recorded allocator lost its address table");
        if (!later_part && more_parts && !pins++)
            pin_floor = leaves;   // the first part of a cut list: what leaves the directory from now on is pinned
        batch_unpins += later_part && !more_parts;
    }
    step("the host's ExecuteCommandLists");
    RAW_TRACE("begin: done (%zu headers in the batch)", batch.size());
}
// The batch is on the queue and `value` of its raw fence is signalled behind it.
void submitted(Queue* q, uint64_t value) {
    for (auto [t, i] : batch)
        t->headers[i].readers.add(q->raw_fence, value);
    readers.add(q->raw_fence, value);
    reader_fences.store(readers.v.size(), std::memory_order_relaxed);
    RAW_TRACE("submitted: queue serial %u, reader value %llu", q->serial, value);
    if (batch_unpins) {
        // The last part of a cut list: what left the directory since its first part may have been read by any part.
        for (auto& slot : home)
            if (slot.state == kRetiring && pinned_slot(slot.left))
                slot.readers.add(q->raw_fence, value);
        for (auto& c : closing)
            if (pinned(c.left))
                c.readers.add(q->raw_fence, value);
        pins -= (std::min)(pins, batch_unpins);
    }
    leave();
}
// The census thread, about once a second (S3): a submission inside the directory (begin to submitted, prepare) for
// XL_STALL_REPORT_S seconds is reported once with the step it is at, and the process ends at XL_RAW_WAIT_LIMIT_S. Its
// waits for readers do not count (they let the lock go and clear the mark; they have their own limit). What this
// catches is a host call that does not return under the lock (OpenExistingHeapFromAddress, 2026-12-04) or a wait of
// another module there (paged::raw_home, pinned_region: bounded themselves).
// The exit is ARMED before any diagnostic runs (re-audit S3, 2026-12-05): stall_report and host_device_check (DRED,
// debug messages, with the probe every thread's stack) may need what the hung host call holds, and the watchdog must not
// stand still behind the hang it exists to end. A thread of its own sleeps to the deadline and ends the process by name
// unless the submission has left the directory by then (at the report: the limit plus 2 s; at the limit: 3 s, for the
// diagnostics, unconditionally). Latency: the census thread runs at THREAD_PRIORITY_LOWEST and calls this about once a
// second between its own work (a census takes up to a few hundred ms every 30 s), so a report or exit may come that much
// late; the armed thread runs at normal priority.
// XL_RAW_TEST_WATCH_HANG=1 (test only: xmem_vram_test --global-window-watch-limit): the watch's diagnostics never
// return, as if they waited for the hung call; only the armed exit can end the process.
static const bool test_watch_hang = [] {
    wchar_t v[4];
    return GetEnvironmentVariableW(L"XL_RAW_TEST_WATCH_HANG", v, 4) == 1 && v[0] == L'1';
}();
struct Armed {
    uint64_t since, deadline;
    bool always;
};
static DWORD WINAPI armed_exit(void* p) {
    const Armed a = *static_cast<Armed*>(p);
    delete static_cast<Armed*>(p);
    for (;;) {
        if (!a.always && inside_since.load(std::memory_order_relaxed) != a.since)
            return 0;   // it left the directory: nothing to end
        const uint64_t now = GetTickCount64();
        if (now >= a.deadline)
            break;
        Sleep((DWORD)(std::min)(a.deadline - now, (uint64_t)250));
    }
    xl::log("d3d12_xs raw directory: cannot submit safely: a submission has been inside the directory past the limit "
            "(%llu ms); the process ends now (the watch's armed exit)", wait_limit_ms);
    TerminateProcess(GetCurrentProcess(), ERROR_INVALID_DATA);
    return 0;
}
static void arm_exit(uint64_t since, uint64_t deadline, bool always) {
    if (test_early & 32)
        return;   // the control: no armed exit (as before the re-audit)
    if (HANDLE t = CreateThread(nullptr, 0, armed_exit, new Armed{since, deadline, always}, 0, nullptr)) {
        CloseHandle(t);
        return;
    }
    if (always) {   // no thread: end now rather than risk the diagnostics
        xl::log("d3d12_xs raw directory: cannot submit safely: a submission has been inside the directory past the limit");
        TerminateProcess(GetCurrentProcess(), ERROR_INVALID_DATA);
    }
}
void watch() {
    static const uint64_t report_ms = [] {
        wchar_t v[16];
        const int s = GetEnvironmentVariableW(L"XL_STALL_REPORT_S", v, 16) ? _wtoi(v) : 10;
        return (uint64_t)(s < 1 ? 1 : s) * 1000;
    }();
    static uint64_t said;
    const uint64_t since = inside_since.load(std::memory_order_relaxed);
    if (!since)
        return;
    const uint64_t ms = GetTickCount64() - since;
    const char* at = inside_step.load(std::memory_order_relaxed);
    static uint64_t armed;
    if (ms >= report_ms && said != since) {
        said = since;
        if (armed != since) {
            armed = since;
            arm_exit(since, since + wait_limit_ms + 2000, false);   // (the report below may block)
        }
        if (stuck_reports.fetch_add(1) < 4) {
            xl::log("d3d12_xs raw directory: a submission has been inside the directory for %llu ms (at: %s); the "
                    "process ends at %llu ms",
                    ms, at ? at : "?", wait_limit_ms);
            if (test_watch_hang)
                Sleep(INFINITE);   // (test: the diagnostics wait for the hung call)
            stall_report(nullptr, 0, "a submission inside the raw directory");
        }
    }
    if (ms >= wait_limit_ms) {
        xl::log("d3d12_xs raw directory: cannot submit safely: a submission has been inside the directory for %llu ms "
                "(at: %s)", ms, at ? at : "?");
        arm_exit(since, GetTickCount64() + 3000, true);
        if (test_watch_hang)
            Sleep(INFINITE);
        host_device_check("raw directory");
        TerminateProcess(GetCurrentProcess(), ERROR_INVALID_DATA);
    }
}
} // namespace raw_window
} // namespace xs
// Test only (xmem_vram_test --global-window-waits-locked): called once after every prepare that had lists reading the
// directory, with no lock held; null turns it off.
extern "C" void XsTestRawAfterPrepare(void (*hook)()) { xs::raw_window::test_after_prepare.store(hook, std::memory_order_release); }
