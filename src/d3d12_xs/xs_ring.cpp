// Descriptor copies belong to a recording. Its ranges survive replay, and after
// Reset they survive independently on each queue that actually submitted it.
#include "xs_float_views.h"
#include "xs_buffer_uav.h"
#include "xs_cbv_words.h"
#include "xs.h"
#include "xs_dred_views.h"
#include <algorithm>
#include <bit>

namespace xs {
namespace {
constexpr uint32_t page_size = 128;
constexpr uint32_t revision_group = 64;
constexpr uint32_t entries_per_revision_page = 256;
struct EntryRevisions {
    std::atomic<uint64_t> versions[entries_per_revision_page];
    std::atomic<uint8_t> writers[entries_per_revision_page];   // RingWriter of each entry's last revision (diagnostics)
};
struct RevisionDirectory {
    uint32_t count;
    std::atomic<EntryRevisions*> pages[1];
};
struct Page { uint16_t pages, next; }; // first page of each run, 1-based links
struct Reader { Reader* next; host::ID3D12Fence* fence; uint64_t point; };
struct Copy {
    uint64_t revision, float_inputs, float_outputs, aliases;
    uint32_t index, span, offset;
    VolatileAliasProof* proof;
};
SRWLOCK recording_lock = SRWLOCK_INIT;
std::atomic<uint64_t> metadata_failures, cache_bytes;
std::atomic<uint64_t> copies, entries, hits, saved, full, unknown, outside, wraps, reclaimed, live, peak;
std::atomic<uint64_t> window_live[3], window_peak[3], window_copies[3];   // per heap window (README "Heap windows")
std::atomic<uint64_t> alias_snapshots, alias_proof_bytes, alias_checks, alias_rewrites;
std::atomic<uint64_t> alias_revision_bytes, alias_neighbor_writes, alias_rewrites_same_words;
// Lists refused at submission by the last writer of the first changed entry; [1]: the guest words were the copy's.
std::atomic<uint64_t> alias_rewrites_by[kRingWriters + 1][2];   // (the last row: guest words differ, no revision moved)
const char* const writer_names[kRingWriters + 1] = {
    "a device call of the title's", "a constant buffer view a bind made", "a bind's guest copy", "a bind's identity copy",
    "a bind's refusal", "the texture worker", "the title's own stores (no revision)"};
}
struct VolatileAliasProof {
    VolatileAliasProof* owned_next;
    VolatileAliasProof* used_next;
    DescriptorHeap* heap;
    uint64_t revision;
    uint32_t index, span;
    bool used;
    // Per-entry mirror revisions and then guest descriptor words follow the header.
};
static size_t guest_table_bytes(uint32_t span) { return size_t(span) * 32; }
static size_t proof_bytes(uint32_t span) {
    return sizeof(VolatileAliasProof) + size_t(span) * sizeof(uint64_t) + guest_table_bytes(span);
}
static const void* guest_table(const DescriptorHeap* heap, uint32_t index) {
    return heap->shadow + guest_table_bytes(index);
}
struct RingRecording {
    RingRecording* next;
    DescriptorHeap* heap;
    struct BindRing* ring;   // the ring of one window of `heap`
    Reader* readers;
    VolatileAliasProof* proofs;
    uint32_t runs, cursor, end, reserved, copied, shared, bins[5];
    uint32_t keys, capacity;
    Copy* table;
    Copy cache[32];
};
struct BindRing {
    SRWLOCK lock;
    uint32_t pages, hint, window;
    size_t bytes;
    Page* map;
    std::atomic<uint64_t>* versions;
    std::atomic<RevisionDirectory*> entry_versions;
    std::atomic<uint64_t>* channels;   // typed channel and conversion planes following the copied host descriptors
    std::atomic<uint64_t>* volume_formats;
    RingRecording* retired;
    Copy* spare[7]; // one empty table per size, 64 to 4096 keys
};

// One ring per host window; the ring of `h` (window 0, or the identity window) also holds the revision groups.
static BindRing* ring_alloc(uint32_t capacity, size_t group_count) {
    uint32_t pages = capacity / page_size;
    size_t prefix = (sizeof(BindRing) + pages * sizeof(Page) + 7) & ~size_t(7);
    const size_t channel_at = prefix + group_count * sizeof(std::atomic<uint64_t>);
    const size_t format_at = channel_at + size_t(pages) * page_size / 64 * ((ViewPlaneCount - TypedUint) * sizeof(std::atomic<uint64_t>));
    size_t bytes = format_at + volume_format_bytes(pages * page_size);
    auto* r = static_cast<BindRing*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!r) return nullptr;
    r->pages = pages;
    r->bytes = bytes;
    r->map = reinterpret_cast<Page*>(r + 1);
    r->versions = group_count ? reinterpret_cast<std::atomic<uint64_t>*>(reinterpret_cast<char*>(r) + prefix) : nullptr;
    r->channels = reinterpret_cast<std::atomic<uint64_t>*>(reinterpret_cast<char*>(r) + channel_at);
    r->volume_formats = reinterpret_cast<std::atomic<uint64_t>*>(reinterpret_cast<char*>(r) + format_at);
    mem::rows[mem::R_RECORDS].grow(bytes);
    return r;
}
bool ring_create(DescriptorHeap* h, uint32_t capacity) {
    BindRing* r = ring_alloc(capacity, (size_t(h->count) + revision_group - 1) / revision_group);
    if (!r) return false;
    h->ring = r;
    return true;
}
bool ring_create_window(DescriptorHeap* h, unsigned window, uint32_t capacity) {
    BindRing* r = h->ring;
    if (!r) return false;
    if (h->win[window].h != h->h) {
        if (!(r = ring_alloc(capacity, 0))) return false;
        r->versions = h->ring->versions;   // (the revision groups are the heap's, not the window's)
    }
    r->window = window;
    h->win[window].ring = r;
    return true;
}

static const BindRing* ring_slot(const List* list, uint64_t gpu, uint32_t first, uint32_t& slot) {
    const auto* heap = list->view_heap;
    const uint64_t base = list->windowed ? heap->win[list->window].gpu : heap->host_gpu;
    const auto* ring = list->windowed ? heap->win[list->window].ring : heap->ring;
    const uint64_t start = base + uint64_t(heap->ring_first) * heap->host_increment;
    if (!ring || gpu < start) return nullptr;
    const uint64_t offset = (gpu - start) / heap->host_increment + first;
    if (offset >= ring->pages * page_size) return nullptr;
    slot = uint32_t(offset);
    return ring;
}
uint64_t ring_view_plane(const List* list, uint64_t gpu, uint32_t first, unsigned plane) {
    uint32_t slot;
    const auto* ring = ring_slot(list, gpu, first, slot);
    return ring ? view_plane_mask(ring->channels, ring->pages * page_size, slot, plane - TypedUint) : 0;
}
unsigned ring_volume_format(const List* list, uint64_t gpu, uint32_t first) {
    uint32_t slot;
    const auto* ring = ring_slot(list, gpu, first, slot);
    return ring ? static_cast<uint8_t>(view_plane_mask(ring->volume_formats, ring->pages * page_size * 8, slot * 8, 0)) : 0;
}

void ring_changed(DescriptorHeap* heap, uint32_t index, uint32_t count, RingWriter who) {
    if (index >= heap->count || !count) return;
    const uint32_t end = index + (std::min)(count, heap->count - index) - 1;
    for (uint32_t i = index / revision_group; i <= end / revision_group; ++i)
        heap->ring->versions[i].fetch_add(1, std::memory_order_relaxed);
    auto* directory = heap->ring->entry_versions.load(std::memory_order_acquire);
    if (!directory) return;
    // Publish the group update first. A page installed after this writer saw no page starts after that notification.
    for (uint32_t i = index; i <= end;) {
        const uint32_t page = i / entries_per_revision_page;
        const uint32_t first = i % entries_per_revision_page;
        const uint32_t n = (std::min)(end - i + 1, entries_per_revision_page - first);
        if (auto* versions = directory->pages[page].load(std::memory_order_acquire)) {
            for (uint32_t slot = first; slot < first + n; ++slot) {
                versions->versions[slot].fetch_add(1, std::memory_order_relaxed);
                versions->writers[slot].store(who, std::memory_order_relaxed);
            }
        }
        i += n;
    }
}

static size_t revision_directory_bytes(uint32_t pages) {
    return offsetof(RevisionDirectory, pages) + size_t(pages) * sizeof(std::atomic<EntryRevisions*>);
}

static RevisionDirectory* watch_revisions(DescriptorHeap* heap, uint32_t index, uint32_t span) {
    auto* ring = heap->ring;   // the identity window owns the heap-wide directory
    const uint32_t first = index / entries_per_revision_page, last = (index + span - 1) / entries_per_revision_page;
    auto* directory = ring->entry_versions.load(std::memory_order_acquire);
    if (directory) {
        uint32_t page = first;
        while (page <= last && directory->pages[page].load(std::memory_order_acquire)) ++page;
        if (page > last) return directory;
    }
    AcquireSRWLockExclusive(&ring->lock);
    directory = ring->entry_versions.load(std::memory_order_relaxed);
    if (!directory) {
        const uint32_t pages = (heap->count - 1) / entries_per_revision_page + 1;
        const size_t bytes = revision_directory_bytes(pages);
        directory = static_cast<RevisionDirectory*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (directory) {
            directory->count = pages;
            ring->entry_versions.store(directory, std::memory_order_release);
            alias_revision_bytes.fetch_add(bytes, std::memory_order_relaxed);
            mem::rows[mem::R_RECORDS].grow(bytes);
        }
    }
    bool ready = directory != nullptr;
    if (directory) {
        for (uint32_t page = first; page <= last; ++page) {
            if (directory->pages[page].load(std::memory_order_relaxed)) continue;
            auto* versions = pool_new<EntryRevisions>();
            if (!versions) { ready = false; break; }
            directory->pages[page].store(versions, std::memory_order_release);
            alias_revision_bytes.fetch_add(sizeof(EntryRevisions), std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockExclusive(&ring->lock);
    return ready ? directory : nullptr;
}

static uint64_t entry_revision(const RevisionDirectory* directory, uint32_t entry) {
    const auto* page = directory->pages[entry / entries_per_revision_page].load(std::memory_order_relaxed);
    return page->versions[entry % entries_per_revision_page].load(std::memory_order_relaxed);
}

static unsigned entry_writer(const RevisionDirectory* directory, uint32_t entry) {
    const auto* page = directory ? directory->pages[entry / entries_per_revision_page].load(std::memory_order_relaxed) : nullptr;
    const unsigned who = page ? page->writers[entry % entries_per_revision_page].load(std::memory_order_relaxed) : kRingTitle;
    return who < kRingWriters ? who : kRingTitle;
}

static uint32_t cache_bin(uint32_t capacity) {
    unsigned long bit;
    _BitScanForward(&bit, capacity);
    return bit - 6;
}
static void drop_cache(Copy* p, uint32_t capacity) {
    HeapFree(GetProcessHeap(), 0, p);
    cache_bytes -= size_t(capacity) * sizeof(Copy);
    mem::rows[mem::R_RECORDS].grow(-int64_t(size_t(capacity) * sizeof(Copy)));
}
static void return_cache(BindRing* r, Copy* p, uint32_t capacity) { // lock held
    if (capacity > 4096 || r->spare[cache_bin(capacity)]) drop_cache(p, capacity);
    else r->spare[cache_bin(capacity)] = p;
}
static Copy& find_copy(Copy* table, uint32_t capacity, uint32_t index, uint32_t span, uint64_t aliases, bool check) {
    uint32_t hash = index * 0x9e3779b1u ^ span * 0x85ebca77u ^ uint32_t(aliases * 0xc2b2ae3d27d4eb4full >> 32);
    if (check) hash ^= 0x6d656d6f;
    hash ^= hash >> 16;
    for (uint32_t i = hash;; ++i) {
        Copy& c = table[i & (capacity-1)];
        if (!c.span || (c.index == index && c.span == span && c.aliases == aliases && bool(c.proof) == check)) return c;
    }
}
static bool grow_cache(RingRecording* rec) {
    BindRing* r = rec->ring;
    const uint32_t capacity = rec->capacity * 2;
    Copy* table = nullptr;
    if (capacity <= 4096) {
        AcquireSRWLockExclusive(&r->lock);
        table = std::exchange(r->spare[cache_bin(capacity)], nullptr);
        ReleaseSRWLockExclusive(&r->lock);
    }
    if (table) memset(table, 0, size_t(capacity)*sizeof(Copy));
    else {
        table = static_cast<Copy*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size_t(capacity)*sizeof(Copy)));
        if (!table) return false;
        cache_bytes += size_t(capacity)*sizeof(Copy);
        mem::rows[mem::R_RECORDS].grow(int64_t(capacity)*sizeof(Copy));
    }
    for (uint32_t i = 0; i < rec->capacity; ++i) {
        const Copy& c = rec->table[i];
        if (c.span) find_copy(table, capacity, c.index, c.span, c.aliases, bool(c.proof)) = c;
    }
    if (rec->table != rec->cache) {
        AcquireSRWLockExclusive(&r->lock);
        return_cache(r, rec->table, rec->capacity);
        ReleaseSRWLockExclusive(&r->lock);
    }
    rec->table = table;
    rec->capacity = capacity;
    return true;
}

static bool complete(RingRecording* rec) {
    for (Reader* p = rec->readers; p; p = p->next)
        if (p->fence->GetCompletedValue() < p->point) return false;
    return true;
}

static void free_record(BindRing* r, RingRecording* rec) {
    for (uint32_t link = rec->runs; link;) {
        uint32_t index = link - 1;
        Page run = r->map[index];
        memset(r->map + index, 0, run.pages * sizeof(Page));
        link = run.next;
    }
    while (rec->readers) {
        Reader* p = rec->readers;
        rec->readers = p->next;
        p->fence->Release();
        pool_delete(p);
    }
    live -= rec->reserved;
    window_live[r->window % 3] -= rec->reserved;
    reclaimed += rec->reserved;
    if (rec->table != rec->cache) return_cache(r, rec->table, rec->capacity);
    pool_delete(rec);
}

static void collect(BindRing* r) {
    for (RingRecording** p = &r->retired; *p;) {
        RingRecording* rec = *p;
        if (complete(rec)) {
            *p = rec->next;
            free_record(r, rec);
        } else {
            p = &rec->next;
        }
    }
}

static RingRecording* detach(List* list) {  // recording_lock held
    if (list->ring_link) {
        *list->ring_link = list->ring_next;
        if (list->ring_next) list->ring_next->ring_link = list->ring_link;
        list->ring_link = nullptr;
        list->ring_next = nullptr;
    }
    auto* head = list->ring_recordings;
    list->ring_recordings = nullptr;
    list->volatile_alias_proofs = nullptr;
    list->alias_params = 0;  // audit A2: the proofs bound now are freed with the recording (no dangling alias_proof)
    return head;
}
static void retire(RingRecording* head) {
    while (head) {
        RingRecording* rec = head;
        head = rec->next;
        while (rec->proofs) {   // CPU evidence ends with the recording. The GPU descriptors still retire by fence.
            auto* proof = rec->proofs;
            rec->proofs = proof->owned_next;
            const size_t bytes = proof_bytes(proof->span);
            HeapFree(GetProcessHeap(), 0, proof);
            alias_proof_bytes.fetch_sub(bytes, std::memory_order_relaxed);
            mem::rows[mem::R_RECORDS].grow(-int64_t(bytes));
        }
        DescriptorHeap* heap = rec->heap;
        BindRing* r = rec->ring;
        AcquireSRWLockExclusive(&r->lock);
        if (complete(rec)) {
            free_record(r, rec);
        } else {
            rec->next = r->retired;
            r->retired = rec;
        }
        ReleaseSRWLockExclusive(&r->lock);
        heap->Release();
    }
}

void ring_release(List* list) {
    AcquireSRWLockExclusive(&recording_lock);
    auto* head = detach(list);
    ReleaseSRWLockExclusive(&recording_lock);
    retire(head);
}
void ring_allocator_reset(Allocator* allocator) {
    AcquireSRWLockExclusive(&recording_lock);
    while (auto* list = allocator->ring_lists) {
        list->closed_by_us = true; // the host allocator no longer contains this recording
        auto* head = detach(list);
        retire(head);
    }
    ReleaseSRWLockExclusive(&recording_lock);
}

static void ring_destroy_one(BindRing* r) {
    // The final heap reference can go while a reset recording is in flight.
    while (r->retired) {
        RingRecording* rec = r->retired;
        for (Reader* p = rec->readers; p; p = p->next) {
            if (!cpu_wait_fence(p->fence, p->point, 5000, W_OWN)) {
                xl::log("d3d12_xs: descriptor heap release timed out waiting for queue point %llu", p->point);
                TerminateProcess(GetCurrentProcess(), ERROR_TIMEOUT);
            }
        }
        r->retired = rec->next;
        free_record(r, rec);
    }
    if (auto* directory = r->entry_versions.load(std::memory_order_relaxed)) {
        uint64_t bytes = revision_directory_bytes(directory->count);
        mem::rows[mem::R_RECORDS].grow(-int64_t(bytes));
        for (uint32_t i = 0; i < directory->count; ++i) {
            auto* page = directory->pages[i].load(std::memory_order_relaxed);
            if (!page) continue;
            pool_delete(page);
            bytes += sizeof(EntryRevisions);
        }
        alias_revision_bytes.fetch_sub(bytes, std::memory_order_relaxed);
        VirtualFree(directory, 0, MEM_RELEASE);
    }
    for (uint32_t i=0; i<7; ++i) if (r->spare[i]) drop_cache(r->spare[i], 64u << i);
    mem::rows[mem::R_RECORDS].grow(-int64_t(r->bytes));
    VirtualFree(r, 0, MEM_RELEASE);
}
void ring_destroy(DescriptorHeap* h) {
    for (unsigned w = 0; w < h->window_count; ++w) {   // the other windows' rings first (`h->ring` holds the revisions)
        if (h->win[w].ring && h->win[w].ring != h->ring) ring_destroy_one(h->win[w].ring);
        h->win[w].ring = nullptr;
    }
    if (h->ring) ring_destroy_one(h->ring);
    h->ring = nullptr;
}

void ring_submitted(List* list, Queue* q, uint64_t point) {
    for (RingRecording* rec = list->ring_recordings; rec; rec = rec->next) {
        BindRing* r = rec->ring;
        AcquireSRWLockExclusive(&r->lock);
        Reader* p = rec->readers;
        while (p && p->fence != q->progress) p = p->next;
        if (!p) {
            p = pool_new<Reader>();
            if (!p) {
                ++metadata_failures;
                ReleaseSRWLockExclusive(&r->lock);
                if (!cpu_wait_fence(q->progress, point, 5000, W_OWN))
                    TerminateProcess(GetCurrentProcess(), ERROR_TIMEOUT);
                continue;
            }
            q->progress->AddRef();
            p->fence = q->progress;
            p->next = rec->readers;
            rec->readers = p;
        }
        p->point = point;
        ReleaseSRWLockExclusive(&r->lock);
        if (g_world_profile)
            timing_ring(list, q, point, rec->reserved, rec->copied, rec->shared, rec->bins, live.load());
    }
}

static uint32_t find_run(BindRing* r, uint32_t pages, uint32_t begin, uint32_t limit) {
    for (uint32_t i = begin; i < limit && i + pages <= r->pages;) {
        uint32_t n = 0;
        while (n < pages && !r->map[i+n].pages) ++n;
        if (n == pages) return i;
        i += n + r->map[i+n].pages;
    }
    return UINT32_MAX;
}

static bool reserve(RingRecording* rec, uint32_t span) {
    BindRing* r = rec->ring;
    uint32_t pages = (span + page_size - 1) / page_size;
    AcquireSRWLockExclusive(&r->lock);
    collect(r);
    uint32_t i = find_run(r, pages, r->hint, r->pages);
    if (i == UINT32_MAX) i = find_run(r, pages, 0, r->hint);
    if (i != UINT32_MAX) {
        for (uint32_t j = 0; j < pages; ++j) r->map[i+j].pages = uint16_t(pages-j);
        r->map[i].next = uint16_t(rec->runs);
        rec->runs = i+1;
        rec->cursor = i * page_size;
        rec->end = (i+pages) * page_size;
        rec->reserved += pages * page_size;
        if (i < r->hint || i + pages == r->pages) ++wraps;
        r->hint = (i+pages) % r->pages;
        uint64_t now = live.fetch_add(pages * page_size) + pages * page_size;
        uint64_t high = peak.load();
        while (now > high && !peak.compare_exchange_weak(high, now)) {}
        now = window_live[r->window % 3].fetch_add(pages * page_size) + pages * page_size;
        high = window_peak[r->window % 3].load();
        while (now > high && !window_peak[r->window % 3].compare_exchange_weak(high, now)) {}
    }
    ReleaseSRWLockExclusive(&r->lock);
    return i != UINT32_MAX;
}

uint64_t ring_revision(DescriptorHeap* heap, uint32_t index, uint32_t span) {
    if (!heap->ring || !span || index >= heap->count || span > heap->count - index || span > kRingMaxTable) return 0;
    uint64_t version = 0;
    for (uint32_t i = index / revision_group; i <= (index + span - 1) / revision_group; ++i)
        version += heap->ring->versions[i].load(std::memory_order_relaxed);
    return version;
}

void ring_use_aliases(List* list) {
    for (uint64_t m = list->alias_params; m; m &= m - 1) {
        const auto param = std::countr_zero(m);
        auto* proof = list->compute_tables[param].alias_proof;
        if (!proof || proof->used) continue;
        proof->used = true;
        proof->used_next = list->volatile_alias_proofs;
        list->volatile_alias_proofs = proof;
    }
}

// What changed in a proof's range since its copy (the first changed entry; `slot` is its offset in the table).
enum class AliasChange { None, Revision, Words };
static AliasChange alias_change(const VolatileAliasProof& proof, uint32_t* slot) {
    auto* heap = proof.heap;
    const auto* saved_revisions = reinterpret_cast<const uint64_t*>(&proof + 1);
    const bool group_changed = ring_revision(heap, proof.index, proof.span) != proof.revision;
    if (group_changed) {
        const auto* directory = heap->ring->entry_versions.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < proof.span; ++i)
            if (saved_revisions[i] != entry_revision(directory, proof.index + i)) { *slot = i; return AliasChange::Revision; }
    }
    auto* current = static_cast<const uint32_t*>(guest_table(heap, proof.index));
    auto* saved = reinterpret_cast<const uint32_t*>(saved_revisions + proof.span);
    if (memcmp(current, saved, guest_table_bytes(proof.span))) {
        for (uint32_t i = 0; i < proof.span; ++i, current += 8, saved += 8) {
            // A native CBV or buffer descriptor owns only the low half of the slot. The title can use the other half
            // for bookkeeping, including a list link at byte 24.
            const size_t bytes = native_cbv(saved) || buffer_uav_tag(saved) ? 16 : 32;
            if (memcmp(current, saved, bytes)) { *slot = i; return AliasChange::Words; }
        }
    }
    if (group_changed) alias_neighbor_writes.fetch_add(1, std::memory_order_relaxed);
    return AliasChange::None;
}

// The guest words of the whole range equal the copy's (an entry was rewritten with the same descriptor).
static bool words_unchanged(const VolatileAliasProof& proof) {
    const auto* saved_revisions = reinterpret_cast<const uint64_t*>(&proof + 1);
    auto* current = static_cast<const uint32_t*>(guest_table(proof.heap, proof.index));
    auto* saved = reinterpret_cast<const uint32_t*>(saved_revisions + proof.span);
    for (uint32_t i = 0; i < proof.span; ++i, current += 8, saved += 8)
        if (memcmp(current, saved, native_cbv(saved) || buffer_uav_tag(saved) ? 16 : 32)) return false;
    return true;
}

static bool alias_unchanged(const VolatileAliasProof& proof) {
    uint32_t slot;
    return alias_change(proof, &slot) == AliasChange::None;
}

bool ring_check_aliases(const List* list) {
    uint32_t checked = 0;
    for (const auto* proof = list->volatile_alias_proofs; proof; proof = proof->used_next) {
        ++checked;
        uint32_t slot = 0;
        AcquireSRWLockShared(&proof->heap->mirror_lock);
        const AliasChange change = alias_change(*proof, &slot);
        ReleaseSRWLockShared(&proof->heap->mirror_lock);
        if (change == AliasChange::None) continue;
        const bool same_words = change == AliasChange::Revision && words_unchanged(*proof);
        if (same_words) alias_rewrites_same_words.fetch_add(1, std::memory_order_relaxed);
        // (the writer of the entry's LAST revision: an earlier one of another writer is not seen; diagnostics)
        const unsigned who = change == AliasChange::Revision
                                 ? entry_writer(proof->heap->ring->entry_versions.load(std::memory_order_acquire), proof->index + slot)
                                 : kRingWriters;
        alias_rewrites_by[who][same_words].fetch_add(1, std::memory_order_relaxed);
        if (alias_rewrites.fetch_add(1, std::memory_order_relaxed) < 32)
            xl::log("d3d12_xs: volatile raw UAV alias table entry %u span %u changed before submission (slot %u: %s, last "
                    "written by %s, guest words %s); command list left out", proof->index, proof->span, slot,
                    change == AliasChange::Revision ? "entry rewritten" : "guest words differ", writer_names[who],
                    same_words ? "equal" : "differ");
        alias_checks.fetch_add(checked, std::memory_order_relaxed);
        return false;
    }
    alias_checks.fetch_add(checked, std::memory_order_relaxed);
    return true;
}

static void copy_aliased_table(const DescriptorHeap* heap, host::D3D12_CPU_DESCRIPTOR_HANDLE to,
                               host::D3D12_CPU_DESCRIPTOR_HANDLE from, uint32_t span,
                               const host::D3D12_CPU_DESCRIPTOR_HANDLE* aliases, const uint32_t* slots, uint32_t count) {
    host::D3D12_CPU_DESCRIPTOR_HANDLE sources[2 * kRawAliasesPerTable + 1];
    UINT sizes[_countof(sources)];
    const uint32_t step = heap->host_increment;
    uint32_t ranges = 0, first = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (slots[i] > first) {
            sources[ranges] = {from.ptr + SIZE_T(first) * step};
            sizes[ranges++] = slots[i] - first;
        }
        sources[ranges] = aliases[i];
        sizes[ranges++] = 1;
        first = slots[i] + 1;
    }
    if (first < span) {
        sources[ranges] = {from.ptr + SIZE_T(first) * step};
        sizes[ranges++] = span - first;
    }
    g_host.device->CopyDescriptors(1, &to, &span, ranges, sources, sizes, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (g_dred_markers) dred::copy_ranges(1, &to, &span, ranges, sources, sizes, step);
}

// `aliases` (xs.h kRawAliasesPerTable): table slots whose copy takes the entry's raw alias instead (xs_alias.cpp); the
// copy is made only while the range still has the revision the table was bound with (`expected`), and every named slot
// has a valid alias, else nothing is bound and false returned. Copies with other aliases are other cache keys.
bool ring_table(List* list, DescriptorHeap* heap, uint32_t index, uint32_t span, uint64_t* gpu,
                uint64_t* revision, uint64_t aliases, uint64_t expected, unsigned window, VolatileAliasProof** proof) {
    if (!span || span == UINT32_MAX) { ++unknown; return false; }
    if (!heap->mirror || index >= heap->count || span > heap->count - index || span > kRingMaxTable ||
        window >= heap->window_count || !heap->win[window].ring) {
        ++outside;
        return false;
    }
    // The copy goes into the ring of the window the list has bound (README "Heap windows"; one window: `h`).
    const DescriptorHeap::Window& win = heap->win[window];
    RingRecording* rec = list->ring_recordings;
    while (rec && rec->ring != win.ring) rec = rec->next;
    if (!rec) {
        rec = pool_new<RingRecording>();
        if (!rec) { ++metadata_failures; return false; }
        rec->capacity = 32;
        rec->table = rec->cache;
        rec->heap = heap;
        rec->ring = win.ring;
        heap->AddRef();
        rec->next = list->ring_recordings;
        list->ring_recordings = rec;
        if (!rec->next) {
            AcquireSRWLockExclusive(&recording_lock);
            list->ring_link = &list->allocator->ring_lists;
            list->ring_next = *list->ring_link;
            if (list->ring_next) list->ring_next->ring_link = &list->ring_next;
            *list->ring_link = list;
            ReleaseSRWLockExclusive(&recording_lock);
        }
    }
    // The texture worker also rewrites mirror entries. Its revision and
    // descriptor are published together under this lock. Title writes to a
    // descriptor consumed on another recording thread require title ordering.
    AcquireSRWLockShared(&heap->mirror_lock);
    const uint64_t version = ring_revision(heap, index, span);
    if (revision) *revision = version;
    host::D3D12_CPU_DESCRIPTOR_HANDLE alias[kRawAliasesPerTable]{};
    uint32_t alias_slot[kRawAliasesPerTable]{}, alias_count = 0;
    if (aliases && version != expected) {
        ReleaseSRWLockShared(&heap->mirror_lock);
        return false;
    }
    for (unsigned a = 0, count = raw_alias_count(aliases); a < count; ++a) {   // (xs.h: the key's layout)
        const uint32_t slot = raw_alias_slot(aliases, a);
        if (alias_count == kRawAliasesPerTable || slot >= span ||
            alias_lookup(heap, index + slot, &alias[alias_count]) != RawUav::Alias) {
            ReleaseSRWLockShared(&heap->mirror_lock);
            return false;
        }
        alias_slot[alias_count++] = slot;
    }
    Copy* c = &find_copy(rec->table, rec->capacity, index, span, aliases, proof != nullptr);
    bool new_proof = false;
    if (g_world_profile) ++rec->bins[span==1 ? 0 : span<=8 ? 1 : span<=32 ? 2 : span<=128 ? 3 : 4];
    if (c->span && (proof ? alias_unchanged(*c->proof) : c->revision == version)) {
        ++hits;
        saved += span;
        rec->shared += span;
    } else {
        if (!c->span && rec->keys * 4 >= rec->capacity * 3) {
            if (!grow_cache(rec)) {
                ReleaseSRWLockShared(&heap->mirror_lock);
                ++metadata_failures;
                return false;
            }
            c = &find_copy(rec->table, rec->capacity, index, span, aliases, proof != nullptr);
        }
        if (span > rec->end - rec->cursor && !reserve(rec, span)) {
            ReleaseSRWLockShared(&heap->mirror_lock);
            if (full.fetch_add(1) < 4)
                xl::log("d3d12_xs: descriptor ring exhausted frame %llu list %p requested %u held by list %u live %llu",
                        counters.frames.load(), list, span, rec->reserved, live.load());
            return false;
        }
        VolatileAliasProof* snapshot = nullptr;
        if (proof) {
            const auto* directory = watch_revisions(heap, index, span);
            const size_t bytes = proof_bytes(span);
            if (directory) snapshot = static_cast<VolatileAliasProof*>(HeapAlloc(GetProcessHeap(), 0, bytes));
            if (!snapshot) {
                ReleaseSRWLockShared(&heap->mirror_lock);
                ++metadata_failures;
                return false;
            }
            *snapshot = {rec->proofs, nullptr, heap, version, index, span, false};
            auto* revisions = reinterpret_cast<uint64_t*>(snapshot + 1);
            for (uint32_t i = 0; i < span; ++i) revisions[i] = entry_revision(directory, index + i);
            memcpy(revisions + span, guest_table(heap, index), guest_table_bytes(span));
            rec->proofs = snapshot;
            alias_snapshots.fetch_add(1, std::memory_order_relaxed);
            alias_proof_bytes.fetch_add(bytes, std::memory_order_relaxed);
            mem::rows[mem::R_RECORDS].grow(bytes);
            new_proof = true;
        }
        if (!c->span) ++rec->keys;
        const uint64_t in_span = span >= 64 ? ~0ull : (1ull << span) - 1;
        *c = {version, float_view_mask(heap, index) & in_span, float_view_mask(heap, index, true) & in_span,
              aliases, index, span, rec->cursor, snapshot};
        const uint32_t channel_extent = rec->ring->pages * page_size;
        copy_volume_formats(rec->ring->volume_formats, channel_extent, c->offset, heap, index, span);
        for (uint32_t at = 0; at < span; at += 64) {
            const uint32_t n = (std::min)(64u, span - at);
            for (unsigned plane = TypedUint; plane < ViewPlaneCount; ++plane)
                write_view_plane(rec->ring->channels, channel_extent, c->offset + at, n,
                                 float_view_mask(heap, index + at, plane), plane - TypedUint);
        }
        for (uint32_t k = 0; k < alias_count; ++k) {
            write_view_plane(rec->ring->volume_formats, channel_extent * 8, (c->offset + alias_slot[k]) * 8, 8, 0, 0);
            for (unsigned plane = TypedUint; plane < ViewPlaneCount; ++plane)
                write_view_plane(rec->ring->channels, channel_extent, c->offset + alias_slot[k], 1, 0, plane - TypedUint);
            if (alias_slot[k] < 64) {
                c->float_inputs &= ~(1ull << alias_slot[k]);
                c->float_outputs &= ~(1ull << alias_slot[k]);
            }
        }
        rec->cursor += span;
        rec->copied += span;
        host::D3D12_CPU_DESCRIPTOR_HANDLE to{win.cpu + SIZE_T(heap->ring_first + c->offset) * heap->host_increment};
        host::D3D12_CPU_DESCRIPTOR_HANDLE from{heap->mirror_cpu + SIZE_T(index) * heap->host_increment};
        if (proof) {
            copy_aliased_table(heap, to, from, span, alias, alias_slot, alias_count);
        } else {
            g_host.device->CopyDescriptorsSimple(span, to, from, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (g_dred_markers) dred::copy(span, to, from, heap->host_increment);
            for (uint32_t k = 0; k < alias_count; ++k) {
                const host::D3D12_CPU_DESCRIPTOR_HANDLE at{to.ptr + SIZE_T(alias_slot[k]) * heap->host_increment};
                g_host.device->CopyDescriptorsSimple(1, at, alias[k], host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                if (g_dred_markers) dred::copy(1, at, alias[k], heap->host_increment);
            }
        }
        ++copies;
        ++window_copies[window % 3];
        entries += span;
    }
    list->bound_float_inputs = c->float_inputs;
    list->bound_float_outputs = c->float_outputs;
    *gpu = win.gpu + uint64_t(heap->ring_first + c->offset) * heap->host_increment;
    ReleaseSRWLockShared(&heap->mirror_lock);
    if (new_proof) {
        // Detect native stores since SetComputeRootDescriptorTable that the mirror had not seen. If they needed a
        // publication, this version of the copy must stay unused. No descriptor sync is needed on cache hits.
        descriptor_sync(heap, index, span);
        if (ring_revision(heap, index, span) != version || !alias_unchanged(*c->proof)) return false;
    }
    if (proof) *proof = c->proof;
    return true;
}

void ring_log() {
    xl::log("d3d12_xs volatile raw UAV alias tables: %llu snapshots, %llu live evidence bytes, %llu submission checks, "
            "%llu command lists refused after a rewrite", alias_snapshots.load(), alias_proof_bytes.load(),
            alias_checks.load(), alias_rewrites.load());
    xl::log("d3d12_xs volatile raw UAV alias revisions: %llu live bytes, %llu checks accepted neighboring writes, %llu "
            "refusals where a copied entry was rewritten with the same guest words",
            alias_revision_bytes.load(), alias_neighbor_writes.load(), alias_rewrites_same_words.load());
    for (unsigned who = 0; who <= kRingWriters; ++who) {
        const uint64_t same = alias_rewrites_by[who][1].load(), other = alias_rewrites_by[who][0].load();
        if (same | other)
            xl::log("d3d12_xs volatile raw UAV alias refusals at submission, first changed entry last written by %s: %llu "
                    "(%llu with the copy's guest words, %llu with other words)", writer_names[who], same + other, same, other);
    }
    xl::log("d3d12_xs ring index: allocated %llu bytes, metadata allocation failures %llu", cache_bytes.load(), metadata_failures.load());
    xl::log("d3d12_xs descriptor ring: copies %llu entries %llu, shared tables %llu entries %llu, exhausted %llu, unknown span %llu (0 entries reserved), invalid extent %llu, reserved live %llu peak %llu recycled %llu",
        copies.load(), entries.load(), hits.load(), saved.load(), full.load(), unknown.load(), outside.load(), live.load(), peak.load(), reclaimed.load());
    xl::log("d3d12_xs descriptor ring per heap window: copies %llu / %llu / %llu, reserved live %llu / %llu / %llu, peak %llu / %llu / %llu",
        window_copies[0].load(), window_copies[1].load(), window_copies[2].load(), window_live[0].load(), window_live[1].load(),
        window_live[2].load(), window_peak[0].load(), window_peak[1].load(), window_peak[2].load());
}
uint64_t ring_count(const char* name) {
    if (!name) return UINT64_MAX;
    if (!strcmp(name,"ring_binds")) return copies.load();
    if (!strcmp(name,"ring_entries")) return entries.load();
    if (!strcmp(name,"ring_hits")) return hits.load();
    if (!strcmp(name,"ring_laps")) return wraps.load();
    if (!strcmp(name,"ring_unknown")) return unknown.load();
    if (!strcmp(name,"ring_full")) return full.load();
    if (!strcmp(name,"ring_peak")) return peak.load();
    if (!strcmp(name,"ring_live")) return live.load();
    if (!strcmp(name,"raw_alias_snapshots")) return alias_snapshots.load();
    if (!strcmp(name,"raw_alias_checks")) return alias_checks.load();
    if (!strcmp(name,"raw_alias_submit_refused")) return alias_rewrites.load();
    if (!strcmp(name,"raw_alias_proof_bytes")) return alias_proof_bytes.load();
    if (!strcmp(name,"raw_alias_revision_bytes")) return alias_revision_bytes.load();
    if (!strcmp(name,"raw_alias_neighbor_writes")) return alias_neighbor_writes.load();
    if (!strcmp(name,"raw_alias_same_words")) return alias_rewrites_same_words.load();
    if (!strncmp(name,"raw_alias_refused_by",20) && name[20] >= '0' && name[20] < '0' + kRingWriters + 1 && !name[21])
        return alias_rewrites_by[name[20]-'0'][0].load() + alias_rewrites_by[name[20]-'0'][1].load();
    if (!strncmp(name,"ring_peak_window",16) && name[16] >= '0' && name[16] <= '2') return window_peak[name[16]-'0'].load();
    if (!strncmp(name,"ring_copies_window",18) && name[18] >= '0' && name[18] <= '2') return window_copies[name[18]-'0'].load();
    return windows_count(name);
}
}
