// d3d12_xs: textures in title memory (docs\unified-memory-design.md D8, step 4 of its build order).
//
// The title makes its surface textures without resource objects: CreatePlacedRawShaderResourceViewX names a
// description and the address of the texels in its memory (a pool or mapped pages). Console texels lie in the console
// GPU's tiled layouts and cannot be sampled in place (L4), so a texture that is VIEWED becomes exactly one host
// texture in VRAM (a block of xs::vram) and gets ONE upload: on an upload worker of ours, the console's layout is
// turned into the host's by the console SDK's own layout library (xg_xs.dll, XGTextureAddressComputer::
// CopyFromSubresource, one computer per distinct description), written into a staging buffer, copied on a copy queue
// of ours. BCn and every other format the host has are passed through as they are.
//   - When: at the first view (nothing is uploaded that nobody views), and again only when the memory module's journal
//     says the bytes under it changed (DirectStorage wrote them: XL_MEM_WRITTEN; pages mapped or aliased there). No
//     scan, no per-frame copy. (CPU writes of the title into a pool are not journaled yet: the write watch, design X4.)
//   - Ordering (D10): a submission of the title makes its host queue wait (GPU side, never the title's thread) for
//     the uploads submitted so far; a wait is only ever on a value our copy queue was already asked to signal.
//   - Textures the GPU writes (render targets, depth, unordered access placed at that address) are not uploaded: the
//     raw view shows the placed resource's host texture.
//   - Lifetime: a host texture lives while a descriptor shows it. A record whose every descriptor slot the title has
//     written over (and that no untracked copy pinned) and that was not viewed for kOrphanFrames is dropped by the
//     worker's sweep (gc_slice), its memory freed when the GPU is done with it; a later view makes it again. Before
//     (until 2026-11-30) such records kept their host texture for the whole run: the title streams textures through
//     the same memory, so every texture it ever showed stayed in VRAM (55,391 = 16.5 GiB after 4 minutes, 21 GiB of
//     process video memory against a budget of 14 GiB, then the device was removed).
//   - Budget: textures live in GPU blocks under vram::limit(). Eviction is ON (XL_TEXTURE_EVICT=0 turns it off;
//     XL_TEXTURE_BUDGET_MB lowers the limit to test it): when a new texture would pass the limit, the textures not USED
//     (table binds over their descriptors, xs.h bound_frame) for 120 frames go, least recently used first, chosen in
//     one pass (descriptors pointed at a null view, memory freed when their frame is retired and our copy fence has
//     passed their last upload); a texture viewed again is uploaded again (counted). Bytes above the limit that no
//     victim could free are counted ("over budget").
//   - The worker reads title memory with every physical page held (xl_mem_hold) and under an access-violation guard;
//     a page that is not there sends the record to "waiting" until the journal says it came.
// Different from the archived layer, which kept host textures as a cache refreshed by watching title memory every
// frame (and filled the card): here the record knows its bytes, the journal says when they change, and a texture
// costs VRAM only while it is viewed.
#include "xs_dred_views.h"
#include "xs.h"
#include "xs_cast.h"

#include <xg_xs.h>

#include <algorithm>
#include <intrin.h>
#include <map>

#include "xl_mem.h"
#include "xs_detile.h"
#include "xs_grow.h"

namespace xs {

host::DXGI_FORMAT host_format(DXGI_FORMAT format);

namespace {

struct Texture {
    uint64_t address, key;
    D3D12_RESOURCE_DESC desc;     // the console's description (as the title passed it)
    host::DXGI_FORMAT format;     // the host texture's: the TYPELESS format of the view's family (section 16 D24.1: one
                                  // host texture per address and layout; the view's format lives in its slots)
    host::ID3D12Resource* h;
    vram::Place place;
    uint64_t host_bytes, title_bytes;
    uint64_t ready;               // value of our upload fence when its last upload is done
    uint32_t last_view;           // frame
    uint32_t uploads;
    uint32_t slot_list;           // the descriptor slots that show it (or will: g_slots), 0: none
    uint32_t slots_n, slots_clean; // slots in the list; how many were left at the last sweep of stale ones
    uint32_t asked_frame;         // frame and time its current upload was asked for (first view, journal entry)
    uint64_t asked_ticks;
    uint64_t restore_ticks;       // first request after demotion, preserved across placement retries
    bool pinned;                  // a copy carried it where no slot of ours tracks it: its host object is never
                                  // released while the record lives, and afterwards only with that heap (finding 2)
    DescriptorHeap* pin_heap;     // the heap of those copies; kPinAnyHeap: more than one (kept until the end)
    bool shown;                   // its host texture is complete and in its slots; until then they hold a null view
    bool budget_wait;             // its host texture was refused for the VRAM budget: the sweep asks again when there
                                  // is room (kFailed meanwhile; its slots hold a null view)
    bool budget_counted;          // a current budget shortage is counted once per record
    bool demoted;                 // the last complete image was returned to the RAM-home path
    uint64_t budget_need;         // actual host placement size for pressure retries
    uint32_t page_lo, page_hi;    // physical pages under its last read (XL_MEM_PAGES_WRITTEN entries), lo > hi: none
    uint64_t read_epoch;          // xl_mem_epoch() when its last read began: older journal entries are in that read
    uint8_t state;                // kNone, kQueued, kCurrent, kFailed, kWaiting, kDirty, kSyncing
    bool live, in_queue;
    uint32_t next_free;
    // X4 (docs\unified-memory-design.md 15.2): the page chains' nodes of its last read (each holds one watch count in
    // xmem on its page), the sequence of the newest XL_MEM_CPU_DIRTY entry over them, whether that read was fully
    // watched, whether it waits in the sync thread's dirty list, and the value of the sync thread's copy fence when its
    // last re-upload by the sync thread is done (kAfterSync while that copy is being recorded).
    uint32_t head;
    uint64_t dirty_seq;
    bool watched, in_dirty;
    uint32_t unmap_generation;    // increments when Unmap announces a completed write to unwatched memory
    uint64_t sync_ready;
    // Section 16 (D24, D25): journal sequences of its last view or copy (xl_mem_epoch() then), of the last write over its
    // bytes and of the last such write with exact extents (supersede, D24.4); when that write was seen (write -> current
    // latency) and when it began to wait for DirectStorage requests pending on its pages; its block list (compaction);
    // its address-index nodes; the format of its first view (twins).
    uint64_t view_seq, stale_seq, exact_seq, stale_ticks, park_ticks;
    uint32_t blk_next, blk_prev, blk;   // records in the same vram block (blk: the block + 1, 0: none)
    uint32_t visit, addr_head;
    uint16_t view_format;
    bool twin, moving, parked, demoting;
    // Audit X4C (#6, #12, #16; docs\unified-memory-design.md 15.9): where its bytes come from (kClsRaw / kClsStreamed /
    // kClsCpu, below); stale by a CPU write (a streamed record: read again only when declared again or written by the
    // layer, not for a live slot alone); lent as a copy source since its last sync (counts as shown for the round); the
    // frame of its last completed upload, the time it was last viewed (the sweep's grace in time), when it became kDirty
    // and when a CPU write made it stale (the valve and the census).
    uint8_t cls;
    bool cpu_stale, lent, uploads_said;
    uint32_t up_frame, cstale_frame;
    uint64_t last_view_ticks, dirty_ticks, cstale_ticks;
};
static_assert(sizeof(Texture) == 352, "Texture record layout must stay 352 bytes");
// Classes (audit X4C #6), set from what the record's bytes are:
//   kClsCpu      a placed texture the GPU does not write (step A's path): the title's CPU fills it (the video planes).
//                X4 in full: a CPU write -> kDirty -> the next sync round, ordered by a ticket; its pages are armed
//                XL_MEM_WATCH_URGENT (their hits take tickets).
//   kClsStreamed a raw view whose bytes arrived through the layer (a page written by DirectStorage: xmem's
//                XL_MEM_PAGE_LAYER_WRITTEN at its read, or a WRITTEN / PAGES_WRITTEN entry over it). A CPU write over it
//                means its memory has a new owner (or a page neighbour was written): D24.2, kStale (cpu_stale), its pages
//                not armed again, read once only when the title declares it again or the layer writes its bytes again
//                (D24.3 without "a live slot"); a stale record with a live slot that is not declared again within 30
//                frames (or 2 s) is uploaded once by the worker (the valve: counted, logged; a steady rate falsifies the
//                class rule).
//   kClsRaw      a raw view never written through the layer: treated as CPU-filled, but re-read by the upload worker
//                (kStale, D24.3: when it is used), unordered and paced, no ticket.
// XL_SYNC_SELECT=shown restores the choice before the audit (every CPU-written shown record through the sync rounds).
enum : uint8_t { kClsRaw = 0, kClsStreamed, kClsCpu };
// kDirty: the host texture is older than the title's bytes (a watched page was written since its read began); shown
// as it is until the sync thread re-uploads it at the next submission. kSyncing: the sync thread owns it (reading it).
// kStale (section 16 D24.2): DirectStorage or a mapping changed bytes under its host texture; read again ONCE, when it is
// shown (a live slot) or viewed / copied again, and no request is pending on its pages (D24.3).
enum : uint8_t { kNone = 0, kQueued, kCurrent, kFailed, kWaiting, kDirty, kSyncing, kStale };
const uint64_t kAfterSync = ~0ull - 1;   // sync_ready / a deferred release: "the sync round that records it"
// Audit X4C #10: the copy value of a host texture whose record was dropped while kQueued: the upload worker may be filling
// it (or will execute an open list with a copy into it): its next flush patches the value (under g_lock), or the worker
// does when it is idle with nothing recorded (then every list was executed).
const uint64_t kAfterBatch = ~0ull - 2;

const uint32_t kMax = 1u << 17;
const uint32_t kMaxChunks = (uint32_t)(((size_t)kMax * sizeof(Texture) + 65535) >> 16);
uint32_t g_records_max = kMax, g_hash_cap = 2 * kMax;
bool g_records_old;               // XL_TEXTURE_RECORDS_OLD=1 (the control of xstest --records)
Texture* g_tex;                   // reserved for kMax, committed in 64 KiB chunks following the live count
uint32_t g_count = 1, g_committed, g_free;
uint32_t g_records_live, g_records_peak, g_first_free_word, g_evict_rec_cursor = 1;
size_t g_tex_committed_bytes;
uint8_t g_tex_chunk[kMaxChunks];
uint16_t g_tex_chunk_live[kMaxChunks];
uint32_t g_tex_empty_chunks;
uint64_t g_live_bits[kMax / 64];  // bit i == 1 iff record i (1 .. g_records_max - 1) is live
std::atomic<uint64_t> g_records_evicted, g_records_trimmed, g_hash_exhausted;
uint32_t* g_hash;                 // key -> index, open addressing, 2 x g_records_max (no tombstones: backward-shift)
SRWLOCK g_lock = SRWLOCK_INIT;    // creation, views, the worker's picks; never a draw or a bind
void lock_x();     // the worker's way to take g_lock (at normal priority while it holds it)
void unlock_x();
// Descriptor copies against host-texture drops (finding 7 of the second audit): a copy holds g_drop_lock SHARED from
// the claim of its destination through the host copy to texture_slots_copied; every path that may drop a host texture
// (journal unmaps, eviction, range release) takes it EXCLUSIVE before g_lock. So no texture a copy carries can go
// between the host's copy and its tracking, and the texture lock itself is never held across a host copy (holding
// g_lock there made title views wait up to 58 ms in the game). Order: g_drop_lock, then g_lock.
SRWLOCK g_drop_lock = SRWLOCK_INIT;
HANDLE g_upload_wake, g_budget_event;
DWORD g_budget_cookie;
uint32_t* g_queue;                // indices to upload
uint32_t g_queue_n;
uint32_t* g_park;                 // queued records waiting for DirectStorage requests on their pages (section 16 D24.3)
uint32_t g_park_n;

// The upload side.
host::ID3D12CommandQueue* g_copy_queue;
host::ID3D12CommandAllocator* g_copy_allocator;
host::ID3D12GraphicsCommandList* g_copy_list;
host::ID3D12Fence* g_fence;
std::atomic<uint64_t> g_submitted;   // the last value our copy queue was asked to signal
host::ID3D12Resource* g_staging;
uint8_t* g_staging_cpu;
const uint64_t kStaging = 64ull << 20;
HANDLE g_worker;

// Counters.
std::atomic<uint64_t> g_views_target_unrealized;
std::atomic<uint64_t> g_views_target_no_match;   // srvfix2 S2: raw views whose description no target at their address has
// Placed textures the GPU does not write (xs.h, placed_cpu_texture; design 15.6 step A): views that came here, those
// that turned GPU-written (copy or resolve destination), their record's host texture moved to them, records ended by
// it (slots shown null across format families), copies that read a record's host texture (or a GPU-written twin) and
// copies that found none yet.
std::atomic<uint64_t> g_placed_views, g_placed_then_gpu, g_placed_moved, g_placed_retired, g_placed_lent,
    g_placed_lend_missed, g_placed_retired_null, g_placed_over_limit, g_placed_cpu_unmaps;
std::atomic<uint64_t> g_views_waiting, g_dropped_unmapped, g_dropped_released;
std::atomic<uint64_t> g_records_uncommitted;   // record table growth refused (commit failed): views get no record
std::atomic<uint64_t> g_unpublished_returns, g_unpublished_bytes;
std::atomic<uint64_t> g_views, g_views_null_format, g_views_not_title, g_views_target, g_views_target_cast, g_textures_made, g_make_failed;
static std::atomic<uint64_t> g_views_target_castable;   // of g_views_target: through castable formats (xs_cast.h)
std::atomic<uint64_t> g_uploads, g_upload_bytes, g_reuploads, g_detile_ns, g_copy_ns, g_upload_failed, g_too_large;
std::atomic<uint64_t> g_gathered, g_evictions, g_eviction_bytes, g_reupload_after_eviction, g_not_evictable;
std::atomic<uint64_t> g_restored, g_restored_bytes;
std::atomic<uint64_t> g_restore_ms[16], g_restore_max_ns;
std::atomic<uint64_t> g_demoted_retained;
std::atomic<uint64_t> g_waits, g_journal_entries, g_journal_hits, g_journal_lost, g_over_budget;
std::atomic<uint64_t> g_frame_uploads[2], g_frame_upload_bytes[2];
uint64_t g_budget_override;
// The title's thread: time in texture_view (all of it; the part in xg_layout; the part making host textures).
std::atomic<uint64_t> g_view_ns, g_view_max_ns, g_view_layout_ns, g_view_make_ns, g_view_makes;
// ... and how the views' times spread: below 0.25, 0.5, 1, 2, 4, 8, 16, 32 us and above (one relaxed add per view).
std::atomic<uint64_t> g_view_spread[9];
// De-tiling (xs_detile.cpp): texel bytes and time per swizzle mode of mip 0, ours [0] and the library's [1] (fallback).
std::atomic<uint64_t> g_mode_bytes[2][32], g_mode_ns[2][32], g_fallbacks, g_plans_made, g_plans_refused, g_plan_ns,
    g_plan_cache_cleared;
// Host textures made on the worker (the title's thread only makes the record and writes a null view): how many, how
// long the worker spent; views that showed a null view until their texture was ready, the frames they waited and the
// latency from the ask (first view or journal entry) to the texture being usable; made on the calling thread anyway
// (beyond the visible heap; slot pool full).
std::atomic<uint64_t> g_worker_makes, g_worker_make_ns, g_views_pending, g_published, g_null_frames, g_null_frames_max,
    g_latency_ns, g_latency_max_ns, g_latencies, g_made_on_caller, g_slots_full, g_slot_writes, g_slot_lost,
    g_copies_tracked, g_copies_pending, g_frame_bytes_max, g_release_waits, g_slot_writes_beyond, g_slots_swept;

// Census of what the title uploads (by the worker, from the layout library's answer): per dimension, swizzle mode of
// mip 0 and format, with the modes of all its mips, sizes, mips, arrays and where the texels live.
struct CensusRow {
    uint32_t key, count, bpe, modes, mips_many, arrays, odd, in_pinned, gathered, max_w, max_h, min_w, min_h, max_mips;
    uint64_t bytes;
};
CensusRow g_census[256];
uint32_t g_census_n;
SRWLOCK g_census_lock = SRWLOCK_INIT;
void census_add(const Texture& t, const detile::Plan* plan, XGTextureAddressComputer* c, bool gathered) {
    uint32_t mode0 = 31, modes = 0, bpe = 0;
    if (plan) {
        mode0 = plan->mip[0].mode;
        bpe = plan->bpe;
        for (uint32_t m = 0; m < plan->mips; m++) {
            modes |= 1u << (plan->mip[m].mode & 31);
        }
    } else {
        XG_RESOURCE_LAYOUT layout;
        if (!c || FAILED(c->GetResourceLayout(&layout))) {
            return;
        }
        const XG_PLANE_LAYOUT& p = layout.Plane[0];
        mode0 = (uint32_t)p.MipLayout[0].SwizzleMode & 31;
        bpe = p.BytesPerElement;
        for (uint32_t m = 0; m < layout.MipLevels && m < 15; m++) {
            modes |= 1u << ((uint32_t)p.MipLayout[m].SwizzleMode & 31);
        }
    }
    const uint32_t key = (uint32_t)t.desc.Dimension | mode0 << 4 | (uint32_t)t.desc.Format << 12;
    const Region* r = region_find(t.address);
    AcquireSRWLockExclusive(&g_census_lock);
    uint32_t i = 0;
    while (i < g_census_n && g_census[i].key != key) {
        i++;
    }
    if (i == g_census_n && g_census_n < 256) {
        g_census[g_census_n++] = {key, 0, bpe, 0, 0, 0, 0, 0, 0, 0, 0, ~0u, ~0u, 0, 0};
    }
    if (i < g_census_n) {
        CensusRow& row = g_census[i];
        const uint32_t w = (uint32_t)t.desc.Width, h = t.desc.Height;
        row.count++;
        row.bytes += t.title_bytes;
        row.modes |= modes;
        row.mips_many += t.desc.MipLevels > 1;
        row.arrays += t.desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D && t.desc.DepthOrArraySize > 1;
        row.odd += (w & (w - 1)) != 0 || (h & (h - 1)) != 0;
        row.in_pinned += r && r->kind == kRegionPinned;
        row.gathered += gathered;
        row.max_w = w > row.max_w ? w : row.max_w;
        row.max_h = h > row.max_h ? h : row.max_h;
        row.min_w = w < row.min_w ? w : row.min_w;
        row.min_h = h < row.min_h ? h : row.min_h;
        row.max_mips = t.desc.MipLevels > row.max_mips ? t.desc.MipLevels : row.max_mips;
    }
    ReleaseSRWLockExclusive(&g_census_lock);
}

host::DXGI_FORMAT typeless_of(host::DXGI_FORMAT f);

// Seven 64-bit words mixed (the byte-wise hash was 56 dependent multiplies on the title's thread per view).
uint64_t key_of(uint64_t address, const D3D12_RESOURCE_DESC* d) {
    static_assert(sizeof *d == 56);
    uint64_t k = 0x9E3779B97F4A7C15ull ^ address;
    for (int i = 0; i < 7; i++) {
        uint64_t w;
        memcpy(&w, (const uint8_t*)d + 8 * i, 8);
        k = (k ^ w) * 0xff51afd7ed558ccdull;
        k ^= k >> 29;
    }
    return k ? k : 1;
}

// D3D12_RESOURCE_DESC has 4 bytes of padding after Dimension [4..7] and 4 bytes of tail padding after Flags [52..55],
// plus fields (Alignment, SampleDesc.Quality, non-layout Flags) that never change a raw or CPU-filled texture's bytes
// in console memory or its host resource. Hashing raw stack descriptions made per-call keys from uninitialised padding,
// and hashing raw resource->Format split UNORM/SRGB/UINT resource descriptions of the same format family.
constexpr D3D12_RESOURCE_FLAGS kLayoutFlags =
    (D3D12_RESOURCE_FLAGS)(0x1 | 0x2 | 0x4 | 0x300000 | 0x400000 | 0x800000 | 0x80000000u);

D3D12_RESOURCE_DESC clean_desc(const D3D12_RESOURCE_DESC* in) {
    if (g_records_old) {
        return *in;
    }
    D3D12_RESOURCE_DESC d{};
    d.Dimension = in->Dimension;
    d.Alignment = 0;
    d.Width = in->Width;
    d.Height = in->Height;
    d.DepthOrArraySize = in->DepthOrArraySize;
    d.MipLevels = in->MipLevels;
    d.Format = in->Format;
    d.SampleDesc.Count = in->SampleDesc.Count ? in->SampleDesc.Count : 1;
    d.SampleDesc.Quality = 0;
    d.Layout = in->Layout;
    d.Flags = (D3D12_RESOURCE_FLAGS)(in->Flags & kLayoutFlags);
    return d;
}
bool same_layout_desc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels && a.Layout == b.Layout &&
           a.Flags == b.Flags && typeless_of(host_format(a.Format)) == typeless_of(host_format(b.Format));
}
uint64_t canonical_key(uint64_t address, const D3D12_RESOURCE_DESC* raw, host::DXGI_FORMAT format) {
    if (g_records_old) {
        const uint64_t k = key_of(address, raw) ^ ((uint64_t)format * 0x9E3779B97F4A7C15ull);
        return k ? k : 1;
    }
    D3D12_RESOURCE_DESC kd = clean_desc(raw);
    kd.Format = (DXGI_FORMAT)typeless_of(host_format(kd.Format));
    const uint64_t k = key_of(address, &kd) ^ ((uint64_t)format * 0x9E3779B97F4A7C15ull);
    return k ? k : 1;
}

// Compact 4-way cache of recently demoted keys (64 KiB): preserves restore telemetry (g_restored, g_restore_ms) while
// letting demoted records return to the free bitmap immediately instead of pinning kMax / 4 (32,768) Texture records.
struct DemotedSet { uint64_t keys[4]; };
constexpr uint32_t kDemotedSets = 2048;
DemotedSet g_demoted_sets[kDemotedSets];
void demoted_remember(uint64_t key) {
    uint64_t* s = g_demoted_sets[(uint32_t)(key >> 32) & (kDemotedSets - 1)].keys;
    for (int k = 0; k < 4; k++) {
        if (s[k] == key) return;
    }
    s[3] = s[2];
    s[2] = s[1];
    s[1] = s[0];
    s[0] = key;
}
bool demoted_take(uint64_t key) {
    uint64_t* s = g_demoted_sets[(uint32_t)(key >> 32) & (kDemotedSets - 1)].keys;
    for (int k = 0; k < 4; k++) {
        if (s[k] == key) {
            s[k] = 0;
            return true;
        }
    }
    return false;
}

// Lock-free ring of descriptor Slot indices overwritten by the title (texture_slots_claim): drained under g_lock so
// records without a host texture whose last slot was overwritten return to the free bitmap on the next view.
constexpr uint32_t kClaimedRing = 4096;
std::atomic<uint32_t> g_claimed_slots[kClaimedRing];
std::atomic<uint32_t> g_claimed_write;
uint32_t g_claimed_read;
void drain_claimed_slots();
uint32_t evict_record_locked();

inline bool tex_live(uint32_t i) {
    return i > 0 && i < g_records_max && ((g_live_bits[i >> 6] >> (i & 63)) & 1ull) != 0;
}
template <class F>
void for_each_live(F&& fn) {
    const uint32_t words = g_records_max >> 6;
    for (uint32_t w = 0; w < words; ++w) {
        for (uint64_t bits = g_live_bits[w]; bits;) {
            unsigned long bit = 0;
            _BitScanForward64(&bit, bits);
            bits &= bits - 1;
            const uint32_t i = (w << 6) + (uint32_t)bit;
            if (tex_live(i)) {
                fn(i);
            }
        }
    }
}

Texture* tex(uint32_t i) { return &g_tex[i]; }

bool tex_commit_for(uint32_t i) {
    const uint32_t c0 = (uint32_t)(((size_t)i * sizeof(Texture)) >> 16);
    const uint32_t c1 = (uint32_t)((((size_t)i * sizeof(Texture) + sizeof(Texture) - 1)) >> 16);
    for (uint32_t c = c0; c <= c1; c++) {
        if (!g_tex_chunk[c]) {
            const size_t before = g_tex_committed_bytes;
            if (!chunk_commit_at(g_tex, g_tex_chunk, &g_tex_committed_bytes, c, g_records_max, sizeof(Texture))) {
                g_records_uncommitted.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            mem::rows[mem::R_TABLES].grow((int64_t)(g_tex_committed_bytes - before));
            g_tex_empty_chunks++;
        }
    }
    for (uint32_t c = c0; c <= c1; c++) {
        if (g_tex_chunk_live[c]++ == 0) {
            g_tex_empty_chunks--;
        }
    }
    g_committed = (uint32_t)(g_tex_committed_bytes / sizeof(Texture));
    return true;
}
void tex_decommit_chunk(uint32_t c) {
    if (g_tex_chunk[c] && g_tex_chunk_live[c] == 0) {
        const size_t dropped = chunk_decommit_at(g_tex, g_tex_chunk, &g_tex_committed_bytes, c, g_records_max, sizeof(Texture));
        if (dropped) {
            mem::rows[mem::R_TABLES].grow(-(int64_t)dropped);
            g_tex_empty_chunks--;
            g_committed = (uint32_t)(g_tex_committed_bytes / sizeof(Texture));
        }
    }
}
void tex_trim_empty_chunks(uint32_t keep_empty) {
    if (g_records_old || g_tex_empty_chunks <= keep_empty) {
        return;
    }
    const uint32_t chunks = (uint32_t)(((size_t)g_records_max * sizeof(Texture) + 65535) >> 16);
    for (uint32_t c = chunks; c-- > 0 && g_tex_empty_chunks > keep_empty;) {
        tex_decommit_chunk(c);
    }
}
void tex_release_index(uint32_t k) {
    const uint32_t w = k >> 6;
    g_live_bits[w] &= ~(1ull << (k & 63));
    if (w < g_first_free_word) {
        g_first_free_word = w;
    }
    g_records_live--;
    if (g_records_old) {
        g_tex[k].next_free = g_free;
        g_free = k;
        return;
    }
    const uint32_t c0 = (uint32_t)(((size_t)k * sizeof(Texture)) >> 16);
    const uint32_t c1 = (uint32_t)((((size_t)k * sizeof(Texture) + sizeof(Texture) - 1)) >> 16);
    for (uint32_t c = c0; c <= c1; c++) {
        if (--g_tex_chunk_live[c] == 0) {
            g_tex_empty_chunks++;
            if (g_tex_empty_chunks > 2) {
                tex_decommit_chunk(c);
            }
        }
    }
}

uint32_t take_index() {
    if (g_records_old) {
        uint32_t i = 0;
        if (g_free) {
            i = g_free;
            g_free = g_tex[i].next_free;
        } else {
            if (g_count >= g_records_max) {
                return 0;
            }
            const size_t before = committed_bytes(g_committed, sizeof(Texture));
            if (g_count >= g_committed && !grow_commit(g_tex, &g_committed, g_records_max, sizeof(Texture))) {
                g_records_uncommitted.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            const size_t after = committed_bytes(g_committed, sizeof(Texture));
            if (after > before) {
                mem::rows[mem::R_TABLES].grow((int64_t)(after - before));
            }
            g_tex_committed_bytes = after;
            i = g_count++;
        }
        g_live_bits[i >> 6] |= 1ull << (i & 63);
        if (++g_records_live > g_records_peak) {
            g_records_peak = g_records_live;
        }
        return i;
    }
    const uint32_t words = g_records_max >> 6;
    uint32_t found = 0;
    for (uint32_t w = g_first_free_word; w < words; ++w) {
        const uint64_t used = g_live_bits[w] | (w == 0 ? 1ull : 0ull);
        if (used != ~0ull) {
            unsigned long bit = 0;
            _BitScanForward64(&bit, ~used);
            found = (w << 6) + (uint32_t)bit;
            g_first_free_word = w;
            break;
        }
    }
    if (!found) {
        found = evict_record_locked();
        if (!found) {
            return 0;
        }
    }
    if (!tex_commit_for(found)) {
        return 0;
    }
    g_live_bits[found >> 6] |= 1ull << (found & 63);
    if (++g_records_live > g_records_peak) {
        g_records_peak = g_records_live;
    }
    if (found >= g_count) {
        g_count = found + 1;
    }
    if (g_records_live >= g_records_max * 3 / 4 && g_upload_wake) {
        SetEvent(g_upload_wake);
    }
    return found;
}

inline uint32_t hash_slot(uint64_t key) {
    return (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 32) & (g_hash_cap - 1);
}

// Under g_lock. 0: none.
uint32_t find_record(uint64_t key, uint64_t address, const D3D12_RESOURCE_DESC& clean, host::DXGI_FORMAT format) {
    const uint32_t mask = g_hash_cap - 1;
    for (uint32_t h = hash_slot(key), n = 0; n < g_hash_cap; h = (h + 1) & mask, n++) {
        const uint32_t i = g_hash[h];
        if (!i) {
            return 0;
        }
        if (i != ~0u && tex_live(i) && g_tex[i].key == key &&
            (g_records_old || (g_tex[i].address == address && g_tex[i].format == format &&
                               same_layout_desc(g_tex[i].desc, clean)))) {
            return i;
        }
    }
    g_hash_exhausted.fetch_add(1, std::memory_order_relaxed);
    return 0;
}
void insert(uint32_t index) {
    const uint32_t mask = g_hash_cap - 1;
    for (uint32_t h = hash_slot(g_tex[index].key), n = 0; n < g_hash_cap; h = (h + 1) & mask, n++) {
        if (!g_hash[h] || g_hash[h] == ~0u) {
            g_hash[h] = index;
            return;
        }
    }
    g_hash_exhausted.fetch_add(1, std::memory_order_relaxed);
}
void hash_remove(uint32_t index, uint64_t key) {
    const uint32_t mask = g_hash_cap - 1;
    uint32_t hole = ~0u;
    for (uint32_t h = hash_slot(key), n = 0; n < g_hash_cap; h = (h + 1) & mask, n++) {
        const uint32_t cur = g_hash[h];
        if (!cur) {
            return;
        }
        if (cur == index) {
            hole = h;
            break;
        }
    }
    if (hole == ~0u) {
        return;
    }
    if (g_records_old) {
        g_hash[hole] = ~0u;
        return;
    }
    for (uint32_t next = (hole + 1) & mask;; next = (next + 1) & mask) {
        const uint32_t mv = g_hash[next];
        if (!mv) {
            g_hash[hole] = 0;
            return;
        }
        const uint32_t home = hash_slot(g_tex[mv].key);
        if (((next - home) & mask) >= ((next - hole) & mask)) {
            g_hash[hole] = mv;
            hole = next;
        }
    }
}

// Placed resources the GPU writes (render target, depth, unordered access) by title address: a raw view of that
// address shows their host texture. Exact addresses, open addressing, under g_lock.
struct Target { uint64_t address; Resource* r; };
Target* g_targets;
const uint32_t kTargets = 1u << 14;

// Under g_lock (shared is enough): the GPU-written resource placed at exactly this address, or null.
Resource* target_at(uint64_t address) {
    for (uint32_t h = (uint32_t)(address >> 12) & (kTargets - 1), n = 0; n < kTargets && g_targets[h].address;
         h = (h + 1) & (kTargets - 1), n++) {
        if (g_targets[h].address == address && g_targets[h].r) {
            return g_targets[h].r;
        }
    }
    return nullptr;
}
// srvfix2 S2 (audit srvfix): the title places several GPU-written targets at one address (aliasing is free on the
// console), and a raw view names its texels by address AND description. A target serves a raw view only when the view's
// resource description is the target's (dimension, width, height, depth or array size, mips with 0 = the full chain,
// samples), the view's dimension, mip range and array range lie inside it, and its format is one the target's host
// texture takes (target_view_format_ok). Format and layout bits of the description are not compared: the format by
// family/cast (as before), the layout is the host's own on the host texture. XL_TARGET_ALIAS_MATCH=0 (control only):
// the first live target at the address, whatever its description (srvfix's behaviour).
bool g_alias_match = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_TARGET_ALIAS_MATCH", v, 4) == 1 && v[0] == L'0');   // 0 (control only): a raw view takes the first live target at its address, whatever its description
}();
uint32_t full_chain(uint64_t width, uint32_t height, uint32_t depth) {
    uint64_t m = (std::max)(width, (uint64_t)(std::max)(height, depth));
    uint32_t n = 1;
    while (m > 1) m >>= 1, n++;
    return n;
}
bool target_fits_view(const Resource* r, const D3D12_RESOURCE_DESC* d, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* v) {
    const uint32_t samples = d->SampleDesc.Count ? d->SampleDesc.Count : 1;
    if (r->dimension != (unsigned)d->Dimension || r->width != d->Width || r->height != d->Height ||
        r->depth_or_array != d->DepthOrArraySize || r->samples != samples)
        return false;
    const uint32_t depth = r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? r->depth_or_array : 1;
    const uint32_t mips = r->mips ? (uint32_t)r->mips : full_chain(r->width, (uint32_t)r->height, depth);
    if ((d->MipLevels ? d->MipLevels : full_chain(d->Width, d->Height, depth)) != mips) return false;
    const uint32_t slices = r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : r->depth_or_array;
    auto mip_range = [&](UINT most, UINT levels) { return most < mips && (levels == UINT_MAX || (levels && levels <= mips - most)); };
    auto slice_range = [&](UINT first, UINT count) { return first < slices && count && (count == UINT_MAX || count <= slices - first); };
    switch (v->ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        return r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && samples == 1 &&
               mip_range(v->Texture1D.MostDetailedMip, v->Texture1D.MipLevels);
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        return r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && samples == 1 &&
               mip_range(v->Texture1DArray.MostDetailedMip, v->Texture1DArray.MipLevels) &&
               slice_range(v->Texture1DArray.FirstArraySlice, v->Texture1DArray.ArraySize);
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        return r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && samples == 1 &&
               mip_range(v->Texture2D.MostDetailedMip, v->Texture2D.MipLevels);
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        return r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && samples == 1 &&
               mip_range(v->Texture2DArray.MostDetailedMip, v->Texture2DArray.MipLevels) &&
               slice_range(v->Texture2DArray.FirstArraySlice, v->Texture2DArray.ArraySize);
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        return r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && samples > 1;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
        return r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && samples > 1 &&
               slice_range(v->Texture2DMSArray.FirstArraySlice, v->Texture2DMSArray.ArraySize);
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        return r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && mip_range(v->Texture3D.MostDetailedMip, v->Texture3D.MipLevels);
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        return r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && samples == 1 && slices >= 6 &&
               mip_range(v->TextureCube.MostDetailedMip, v->TextureCube.MipLevels);
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        return r->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && samples == 1 &&
               mip_range(v->TextureCubeArray.MostDetailedMip, v->TextureCubeArray.MipLevels) &&
               v->TextureCubeArray.NumCubes && v->TextureCubeArray.First2DArrayFace < slices &&
               v->TextureCubeArray.NumCubes <= (slices - v->TextureCubeArray.First2DArrayFace) / 6;
    default:
        return false;
    }
}
// Under g_lock (shared is enough): the target at exactly `address` that serves this raw view (a realised one first:
// the one the GPU has been writing), or null; `*aliases`: how many live targets are placed there, `*fitting`: how many
// of them have the view's description (whatever the format).
Resource* target_for_view(uint64_t address, const D3D12_RESOURCE_DESC* d, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* v,
                          host::DXGI_FORMAT format, uint32_t* aliases, uint32_t* fitting) {
    *aliases = *fitting = 0;
    Resource* unrealized = nullptr;
    for (uint32_t h = (uint32_t)(address >> 12) & (kTargets - 1), n = 0; n < kTargets && g_targets[h].address;
         h = (h + 1) & (kTargets - 1), n++) {
        Resource* r = g_targets[h].r;
        if (g_targets[h].address != address || !r) continue;
        ++*aliases;
        if (!g_alias_match) return *fitting = 1, r;   // (control: the first live one)
        if (!target_fits_view(r, d, v)) continue;
        ++*fitting;
        if (!target_view_format_ok(r, format)) continue;
        if (r->h) return r;
        if (!unrealized) unrealized = r;
    }
    return unrealized;
}

// Under g_lock (exclusive): r is GPU-written at its address from now on.
void target_insert(Resource* r) {
    for (uint32_t h = (uint32_t)(r->address >> 12) & (kTargets - 1), n = 0; n < kTargets; h = (h + 1) & (kTargets - 1), n++) {
        if (!g_targets[h].address || g_targets[h].r == nullptr) {
            g_targets[h] = {r->address, r};
            break;
        }
    }
}

// XL_TEXTURE_PROBE=1 (development, default off; xl-scratch\claude-xcluma\REPORT.md item 3, branch drainfix 2026-12-02):
// two measurements for the picture, logged with the texture counters (every 30 s and at the end). Off: one load and a
// predictable branch per placed target, raw view, upload and present; nothing allocated.
//  (a) raw views (no target placed at exactly their address) whose console range [address, address + size) overlaps a
//      live GPU-written target placed elsewhere: target_at matches exact addresses only, so such a view shows the
//      title's bytes under the target, not what the GPU wrote there (counted: overlapping, and wholly inside one);
//  (b) every 300 presents the worker re-hashes up to 32 shown, current raw records (kClsRaw, at most 32 MiB in all) and
//      compares with the hash of the bytes their last upload read: a difference while the record is still current and
//      no journal entry came since is memory that changed without the layer seeing it (GPU writes through buffer views
//      or copies into pool / paged memory, or a CPU write the journal missed).
// g_probe_lock is a leaf (nothing else is taken while it is held); g_lock may be held when it is taken.
bool g_probe;
SRWLOCK g_probe_lock = SRWLOCK_INIT;
struct ProbeTarget { uint64_t end; const Resource* r; };
std::multimap<uint64_t, ProbeTarget>* g_probe_targets;   // by start address
uint64_t g_probe_span;                                     // the longest interval so far
struct ProbeHash { uint64_t key, hash, bytes; };
ProbeHash* g_probe_hash;                                   // by record index (g_records_max entries)
std::atomic<bool> g_probe_due;
uint32_t g_probe_cursor = 1;                               // the worker's round-robin position
std::atomic<uint64_t> g_probe_views, g_probe_overlap, g_probe_inside, g_probe_runs, g_probe_checked, g_probe_same,
    g_probe_changed_unjournaled, g_probe_changed_journaled, g_probe_unreadable, g_probe_read_bytes, g_probe_hashed;

// The console's size of a GPU-written resource (asked before any lock: the layout library may be slow on a miss).
uint64_t probe_size_of(const Resource* r) {
    D3D12_RESOURCE_DESC cd{};
    cd.Dimension = (D3D12_RESOURCE_DIMENSION)r->dimension;
    cd.Width = r->width;
    cd.Height = (UINT)r->height;
    cd.DepthOrArraySize = r->depth_or_array;
    cd.MipLevels = (UINT16)r->mips;
    cd.Format = (DXGI_FORMAT)r->format;
    cd.SampleDesc.Count = r->samples ? r->samples : 1;
    cd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    cd.Flags = (D3D12_RESOURCE_FLAGS)r->flags;
    uint64_t size = 0, alignment = 0;
    return xg_layout(&cd, &size, &alignment) ? size : 0;
}
void probe_target_add(const Resource* r, uint64_t size) {
    if (!size) {
        return;
    }
    AcquireSRWLockExclusive(&g_probe_lock);
    auto range = g_probe_targets->equal_range(r->address);
    bool known = false;
    for (auto it = range.first; it != range.second && !known; ++it) {
        known = it->second.r == r;
    }
    if (!known) {
        g_probe_targets->insert({r->address, {r->address + size, r}});
        g_probe_span = size > g_probe_span ? size : g_probe_span;
    }
    ReleaseSRWLockExclusive(&g_probe_lock);
}
void probe_target_remove(const Resource* r) {
    AcquireSRWLockExclusive(&g_probe_lock);
    auto range = g_probe_targets->equal_range(r->address);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second.r == r) {
            g_probe_targets->erase(it);
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_probe_lock);
}
// (a): a raw view of [address, address + size) that found no target at its address.
void probe_view(uint64_t address, uint64_t size) {
    g_probe_views.fetch_add(1, std::memory_order_relaxed);
    if (!size) {
        return;
    }
    bool overlap = false, inside = false;
    AcquireSRWLockShared(&g_probe_lock);
    const uint64_t from = address > g_probe_span ? address - g_probe_span : 0;
    for (auto it = g_probe_targets->lower_bound(from); it != g_probe_targets->end() && it->first < address + size; ++it) {
        if (it->second.end > address && it->first != address) {
            overlap = true;
            inside |= it->first <= address && it->second.end >= address + size;
        }
    }
    ReleaseSRWLockShared(&g_probe_lock);
    if (overlap) {
        g_probe_overlap.fetch_add(1, std::memory_order_relaxed);
        g_probe_inside.fetch_add(inside, std::memory_order_relaxed);
    }
}
uint64_t probe_hash_bytes(const uint8_t* p, uint64_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    uint64_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) {
        h = (h ^ p[i]) * 0x100000001B3ull;
    }
    return h;
}

XGTextureAddressComputer* computer_for(const D3D12_RESOURCE_DESC* d) {
    typedef HRESULT(__cdecl * Create)(const XG_RESOURCE_DESC*, XGTextureAddressComputer**);
    static Create create = [] {
        HMODULE library = LoadLibraryW(L"xg_xs.dll");
        return library ? (Create)GetProcAddress(library, "XGCreateTextureComputer") : (Create) nullptr;
    }();
    if (!create) {
        return nullptr;
    }
    XG_RESOURCE_DESC x;
    static_assert(sizeof x == sizeof *d);
    memcpy(&x, d, sizeof x);
    XGTextureAddressComputer* c = nullptr;
    return SUCCEEDED(create(&x, &c)) ? c : nullptr;
}

void host_desc_of(const D3D12_RESOURCE_DESC* in, host::D3D12_RESOURCE_DESC* d) {
    memset(d, 0, sizeof *d);
    d->Dimension = (host::D3D12_RESOURCE_DIMENSION)in->Dimension;
    d->Width = in->Width;
    d->Height = in->Height;
    d->DepthOrArraySize = in->DepthOrArraySize;
    d->MipLevels = in->MipLevels;
    d->Format = host_format(in->Format);
    d->SampleDesc.Count = 1;
    d->Layout = host::D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d->Flags = host::D3D12_RESOURCE_FLAG_NONE;
}

// Whether two formats have the same bytes per element block (asked of the host once per pair: the footprint of a
// small texture in each).
bool same_bits(host::DXGI_FORMAT a, host::DXGI_FORMAT b, const D3D12_RESOURCE_DESC* like) {
    static std::atomic<uint8_t> known[256][256];   // 0 unknown, 1 same, 2 different
    if ((unsigned)a > 255 || (unsigned)b > 255) {
        return false;
    }
    uint8_t k = known[a][b].load(std::memory_order_relaxed);
    if (!k) {
        UINT64 total[2] = {0, 0};
        for (int i = 0; i < 2; i++) {
            host::D3D12_RESOURCE_DESC d{};
            d.Dimension = host::D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = 64;
            d.Height = 64;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = i ? b : a;
            d.SampleDesc.Count = 1;
            total[i] = UINT64_MAX;
            g_host.device->GetCopyableFootprints(&d, 0, 1, 0, nullptr, nullptr, nullptr, &total[i]);
        }
        k = total[0] != UINT64_MAX && total[0] == total[1] ? 1 : 2;
        known[a][b].store(k, std::memory_order_relaxed);
    }
    (void)like;
    return k == 1;
}

// Whether a view in `view` is valid on a host resource in `resource`: only when the resource is typeless and the view's
// format is of its family.
bool same_family(host::DXGI_FORMAT view, host::DXGI_FORMAT resource) {
    static const struct { uint8_t typeless, first, last; } families[] = {
        {1, 1, 4},    {5, 5, 8},    {9, 9, 14},   {15, 15, 18}, {19, 19, 22}, {23, 23, 26}, {27, 27, 32},
        {33, 33, 38}, {39, 39, 43}, {44, 44, 47}, {48, 48, 52}, {53, 53, 59}, {60, 60, 64}, {70, 70, 72},
        {73, 73, 75}, {76, 76, 78}, {79, 79, 81}, {82, 82, 84}, {90, 90, 91}, {94, 94, 96}, {97, 97, 99}};
    for (const auto& f : families) {
        if ((unsigned)resource == f.typeless) {
            return (unsigned)view >= f.first && (unsigned)view <= f.last;
        }
    }
    return (unsigned)resource == 87 && (unsigned)view == 87;
}

// Section 16 D24.1: the typeless format of a view format's family (the host texture is made in it, so that sRGB and
// linear, UNORM and UINT views of the same bytes share one host texture); a format without a family is its own.
// Depth formats are left as they are (never a raw view's format). The table is exact (same_family's lists R11G11B10
// with R10G10B10A2, which cannot be cast).
host::DXGI_FORMAT typeless_of(host::DXGI_FORMAT f) {
    static const uint8_t to[128] = {
        0, 1, 1, 1, 1, 5, 5, 5, 5, 9, 9, 9, 9, 9, 9, 15, 15, 15, 15, 19, 20, 21, 22, 23, 23, 23, 26, 27, 27, 27, 27, 27, 27,
        33, 33, 33, 33, 33, 33, 39, 40, 39, 39, 39, 44, 45, 46, 47, 48, 48, 48, 48, 48, 53, 53, 55, 53, 53, 53, 53, 60, 60,
        60, 60, 60, 65, 66, 67, 68, 69, 70, 70, 70, 73, 73, 73, 76, 76, 76, 79, 79, 79, 82, 82, 82, 85, 86, 90, 92, 89, 90,
        90, 92, 92, 94, 94, 94, 97, 97, 97, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115,
        116, 117, 118, 119, 120, 121, 122, 123, 124, 125, 126, 127};
    return (unsigned)f < 128 ? (host::DXGI_FORMAT)to[(unsigned)f] : f;
}

// Section 16 D25.1: the owner charges HEAP bytes. limit = budget - max(outside, 1 GiB) - 512 MiB with outside = the
// process's video memory minus every heap of the VRAM owner (vram::heap_bytes). Before (16.1 T2) outside was usage minus
// the PLACED bytes, so every hole the sweep left in our blocks counted as foreign memory and the limit fell by what the
// sweep freed: 188,864 textures were refused while 6 GiB of our own blocks were free. XL_TEXTURE_LIMIT_OLD=1 restores
// that formula (the control of xstest --blocks). Tests: XL_VRAM_TEST_BUDGET_MB / XL_VRAM_TEST_OUTSIDE_MB stand for the
// OS's budget and for the video memory outside the owner (read again with every refresh).
uint64_t ticks();
uint64_t ns_since(uint64_t from);
bool g_limit_old;
bool g_valve_legacy;
std::atomic<uint64_t> g_last_limit, g_budget_epoch, g_budget_events, g_reservations, g_reservation_failures;
uint64_t budget_limit() {
    if (const uint64_t cap = g_budget_override ? g_budget_override : vram::explicit_limit()) {
        g_last_limit.store(cap, std::memory_order_relaxed);
        return cap;
    }
    thread_local uint64_t cached, cached_at, cached_epoch;
    const uint64_t epoch = g_budget_epoch.load(std::memory_order_relaxed);
    if (!cached_at || cached_epoch != epoch || ns_since(cached_at) > 100000000ull) {
        vram::Budget b = vram::budget();
        wchar_t v[24];
        const uint64_t heaps = vram::heap_bytes();
        if (GetEnvironmentVariableW(L"XL_VRAM_TEST_BUDGET_MB", v, 24)) {
            b.budget = (uint64_t)_wtoi64(v) << 20;
            b.usage = heaps + (GetEnvironmentVariableW(L"XL_VRAM_TEST_OUTSIDE_MB", v, 24) ? (uint64_t)_wtoi64(v) << 20 : 0);
        }
        const uint64_t owner = g_limit_old ? vram::in_use() : heaps;
        const uint64_t outside = b.usage > owner ? b.usage - owner : 0;
        const uint64_t reserve = (outside > (1024ull << 20) ? outside : (1024ull << 20)) + (512ull << 20);
        cached = b.budget > reserve ? b.budget - reserve : 0;   // (nothing fits when the outside takes it all)
        cached_epoch = epoch;
        cached_at = ticks();
    }
    g_last_limit = cached;
    return cached;
}
// Eviction (finding 8) only when asked for: XL_TEXTURE_EVICT=1, or XL_TEXTURE_BUDGET_MB (a test of it) unless
// XL_TEXTURE_EVICT=0. Off, a texture is never dropped for room: VRAM above the budget is counted ("over budget") and
// the system's own residency handles it. When on, the victim is the texture not USED for the longest time (by table
// binds: xs.h bound_frame), not the one viewed longest ago (a texture viewed once and sampled every frame used to be
// evicted after 120 frames and stayed null).
bool g_evict;
// Root signatures that index the descriptor heap directly (SM 6.6 ResourceDescriptorHeap): no table names what they
// read, so there is no use signal: eviction keeps every texture (counted).
std::atomic<uint64_t> g_evict_refused_indexed;

// Host objects of pinned records whose range went (finding 2): a descriptor copy we could not track may still show
// them, so they stay until the heap of that copy goes (texture_heap_gone), or to the end when copies went to more than
// one heap. Counted; their bytes stay in the ledger's texture row (audit_textures counts them).
struct Kept { host::ID3D12Resource* h; vram::Place place; uint64_t bytes, ready, sync_ready; DescriptorHeap* heap; };
Kept g_kept[1024];
uint32_t g_kept_n;
uint64_t g_kept_bytes;
std::atomic<uint64_t> g_kept_total, g_kept_full, g_pinned_unmapped_kept, g_kept_released;
// Host textures that went (evicted, dropped with their pages, ended with their range, moved by compaction) are freed
// when nothing can read them any more. Two things can: work the GPU has not done yet, and RECORDINGS of the title no
// queue has been given yet: a table bound through the bind ring is a copy of the descriptors as they were at the
// bind, and the null views the slots got when the texture went do not reach that copy. So an entry goes when
//   (a) the frame in which it went is retired (xs_sync.cpp frame_retired: what was recorded in that frame has
//       completed on every queue; the same life the bind ring gives a recording), or, when the title does not
//       present (a second without a retired frame),
//   (b) no recording of the title was pending at some moment after it went (xs_list.cpp g_recordings_pending) and a
//       point of every queue taken after that moment has completed (queues_point: no wait, asked again each round),
// and our own copy queue has passed its last upload (finding 10) and the sync thread's copy fence its re-upload (X4
// C2; kAfterSync until that round is submitted, patched then under g_lock).
// The old 4,096-entry table drained while holding g_lock and could release objects still named
// by a pending recording. The X4 ticket worker also needs that lock to make progress. The old
// drain is available only as the negative control of xstest --defer.
// The list: address space for kDeferredMax entries, committed in 64 KiB steps as the high-water mark rises (as the
// slot pool); entries are in the order they went, so a round stops at the first one whose frame is not retired.
struct Deferred { host::ID3D12Resource* h; vram::Place place; uint64_t frame, bytes, ticks, copy_value, sync_value, serial; };
const uint32_t kDeferredMax = 1u << 20, kDeferredOld = 4096;
Deferred* g_deferred;
uint32_t g_deferred_n, g_deferred_committed, g_deferred_peak;
uint64_t g_deferred_serial;         // of the latest entry
bool g_defer_drain;                 // XL_TEXTURE_DEFER_DRAIN=1
// (b): the point taken when no recording was pending, and the latest entry it covers.
uint64_t g_quiet_values[64], g_quiet_covers, g_quiet_asked_ticks;
uint32_t g_quiet_serials[64];
bool g_quiet_asked;
std::atomic<uint64_t> g_deferred_drains, g_deferred_full, g_deferred_copy_waits, g_deferred_abandoned, g_deferred_by_frame,
    g_deferred_by_point, g_deferred_points, g_deferred_held_by_recordings;
uint64_t g_deferred_bytes;   // bytes of host textures that went but are not freed yet (still in vram::in_use)
uint64_t g_deferred_bytes_peak;
host::ID3D12Fence* g_sync_fence;        // tickets: title queues wait for it on the GPU (D21)
std::atomic<uint64_t> g_sync_asked, g_drains_skipped;
bool copy_done(uint64_t value) {
    return !value || (value != kAfterBatch && (!g_fence || g_fence->GetCompletedValue() >= value));
}
host::ID3D12Fence* g_sync_copy_fence;   // X4 C2: the sync thread's copy fence (its rounds only; values never predicted)
bool sync_copy_done(uint64_t value) {
    return !value || (value != kAfterSync && (!g_sync_copy_fence || g_sync_copy_fence->GetCompletedValue() >= value));
}
std::atomic<uint64_t> g_deferred_copy_timeouts;
bool copy_wait(uint64_t value) {
    if (value == kAfterBatch) {
        return false;
    }
    if (copy_done(value)) {
        return true;
    }
    g_deferred_copy_waits++;
    static thread_local HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (int tries = 0; tries < 2 && !copy_done(value); tries++) {
        g_fence->SetEventOnCompletion(value, event);
        WaitForSingleObject(event, 1000);
    }
    if (!copy_done(value)) {
        g_deferred_copy_timeouts++;
        xl::log("d3d12_xs textures: our copy queue did not reach %llu within 2 s (at %llu): the texture is kept",
                value, g_fence->GetCompletedValue());
        host_device_check("texture copy fence");
        probe::stall("our copy queue did not reach its value");
        return false;
    }
    return true;
}
// The same for the sync thread's copy fence; a value still kAfterSync (its round is being recorded) is not waited for.
bool sync_copy_wait(uint64_t value) {
    if (sync_copy_done(value)) {
        return true;
    }
    if (value == kAfterSync) {
        return false;
    }
    static thread_local HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (int tries = 0; tries < 2 && !sync_copy_done(value); tries++) {
        g_sync_copy_fence->SetEventOnCompletion(value, event);
        WaitForSingleObject(event, 1000);
    }
    if (!sync_copy_done(value)) {
        g_deferred_copy_timeouts++;
        host_device_check("texture sync copy fence");
        return false;
    }
    return true;
}
void deferred_free(Deferred& d) {
    d.h->Release();
    vram::release(d.place);
    g_deferred_bytes -= d.bytes < g_deferred_bytes ? d.bytes : g_deferred_bytes;
}
// XL_TEXTURE_DEFER_DRAIN=1 only (the control): everything goes after one drain of the title's queues, as it did.
void deferred_drain_all() {
    queues_drain("deferred texture releases full");
    g_deferred_drains++;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < g_deferred_n; i++) {
        Deferred& d = g_deferred[i];
        if (copy_wait(d.copy_value) && sync_copy_wait(d.sync_value)) {
            deferred_free(d);
        } else {
            g_deferred[kept++] = d;
        }
    }
    g_deferred_n = kept;
}
// Under g_lock: the worker's flush executed the copies recorded so far as `value` (or, with nothing recorded, every list
// was executed): entries of records dropped while queued get that value (audit X4C #10).
void after_batch_patch(uint64_t value) {
    for (uint32_t i = 0; i < g_deferred_n; i++) {
        if (g_deferred[i].copy_value == kAfterBatch) {
            g_deferred[i].copy_value = value;
        }
    }
    for (uint32_t i = 0; i < g_kept_n; i++) {
        if (g_kept[i].ready == kAfterBatch) {
            g_kept[i].ready = value;
        }
    }
}
// Under g_lock, by the worker (every 4 ms or at a wake). Never waits.
void deferred_run() {
    if (!g_deferred_n) {
        g_quiet_asked = false;
        return;
    }
    // (b): the entries a completed point covers; a new point when the oldest entry has waited a second.
    uint64_t covered = 0;
    if (g_quiet_asked && queues_point_done(g_quiet_values, g_quiet_serials)) {
        covered = g_quiet_covers;
        g_quiet_asked = false;
    }
    if (!g_quiet_asked && !covered && !frame_retired(g_deferred[0].frame) && ns_since(g_deferred[0].ticks) > 1000000000ull &&
        ns_since(g_quiet_asked_ticks) > 100000000ull) {
        g_quiet_asked_ticks = ticks();
        if (g_sync_fence && g_sync_fence->GetCompletedValue() < g_sync_asked.load()) {
            g_drains_skipped++;   // A queue waiting on the ticket cannot complete a new point yet.
        } else if (g_recordings_pending.load(std::memory_order_acquire) == 0) {
            // Every recording that existed when these entries went has been given to its queue: the point lies behind.
            g_quiet_covers = g_deferred_serial;
            queues_point(g_quiet_values, g_quiet_serials);
            g_quiet_asked = true;
            g_deferred_points++;
        } else {
            g_deferred_held_by_recordings++;
        }
    }
    uint32_t kept = 0, i = 0;
    for (; i < g_deferred_n; i++) {
        Deferred& d = g_deferred[i];
        const bool by_frame = frame_retired(d.frame);
        if (!by_frame && d.serial > covered) {
            break;   // in order: nothing behind it is retired or covered either
        }
        if (copy_done(d.copy_value) && sync_copy_done(d.sync_value)) {
            (by_frame ? g_deferred_by_frame : g_deferred_by_point)++;
            deferred_free(d);
        } else {
            g_deferred[kept++] = d;   // our own copy still writes it
        }
    }
    if (kept != i) {
        memmove(g_deferred + kept, g_deferred + i, (size_t)(g_deferred_n - i) * sizeof(Deferred));
        g_deferred_n -= i - kept;
    }
}
void defer_release(host::ID3D12Resource* h, vram::Place place, uint64_t bytes, uint64_t ready, uint64_t sync_ready) {
    if (g_defer_drain && g_deferred_n >= kDeferredOld) {
        g_deferred_full++;
        deferred_drain_all();
    }
    if (g_deferred && g_deferred_n == g_deferred_committed && g_deferred_n < kDeferredMax) {
        const uint32_t step = 65536 / sizeof(Deferred);
        const uint32_t more = kDeferredMax - g_deferred_committed < step ? kDeferredMax - g_deferred_committed : step;
        if (VirtualAlloc(g_deferred + g_deferred_committed, (size_t)more * sizeof(Deferred), MEM_COMMIT, PAGE_READWRITE)) {
            g_deferred_committed += more;
            mem::rows[mem::R_TABLES].grow((int64_t)more * sizeof(Deferred));
        }
    }
    if (!g_deferred || g_deferred_n == g_deferred_committed) {
        // No room for the entry (a million wait, or no memory): this one is never freed (counted and said; a leak, not
        // a GPU fault).
        if (g_deferred_abandoned++ == 0) {
            xl::log("d3d12_xs textures: no room to defer a release (%u entries wait): the host texture is kept for good",
                    g_deferred_n);
        }
        return;
    }
    g_deferred[g_deferred_n++] = {h, place, counters.frames.load(), bytes, ticks(), ready, sync_ready, ++g_deferred_serial};
    g_deferred_peak = g_deferred_n > g_deferred_peak ? g_deferred_n : g_deferred_peak;
    g_deferred_bytes += bytes;
    g_deferred_bytes_peak = g_deferred_bytes > g_deferred_bytes_peak ? g_deferred_bytes : g_deferred_bytes_peak;
}

// The descriptor slots of records (pooled, bounded): where a texture is shown, with the view's description, so that
// the worker can write it there when the texture is ready and eviction can point them at a null view.
// Every write into such a slot, by any thread of ours, happens under g_lock and only while the heap's texture_of entry
// still names the record; it holds kSlotBusy in that entry while it writes. A write of the title into the slot
// (xs_device.cpp, texture_slots_claim) first waits out a busy entry and sets it to 0, so the title's write is always
// the last one: a late write of ours can never cover the title's.
// A heap's texture_of entry names the SLOT (not the record): a slot is live exactly while its entry names it, so a
// record never has two live slots for one entry (finding 8: no duplicates), a copy finds the source's slot and record
// in one read, and a slot the title wrote over is stale without anybody touching the record (swept when the record's
// list has doubled since the last sweep: amortised O(1) per view, where every view used to walk the whole list).
struct Slot {
    DescriptorHeap* heap;
    uint32_t index, next, record;
    host::D3D12_SHADER_RESOURCE_VIEW_DESC desc;
};
// The pool's size (2026-11-30, branch gates): a slot is live while its heap entry names it, so the live slots are at
// most the entries of the heaps that show textures (this title: a shader-visible heap of 1,245,184 entries plus its
// CPU heaps), and the stale ones (entries the title wrote over) wait for a sweep: per record when its list has doubled,
// and in gc_slice. 65,536 was far too few for this title (fix1 run: 63,825 live at the end, 26,582 views and copies
// found it full and stayed null or were pinned). Now the ADDRESS SPACE for 4,194,304 slots (256 MiB, 64 bytes each) is
// reserved once and committed in 64 KiB steps as the high-water mark rises (no allocation per view, nothing moves:
// slot numbers stay valid); the RAM cost is the high-water mark, in the ledger's table row and in the log. Full stays
// possible in principle (more than 4 M slots): counted, said once, and the view or copy is shown null or pinned.
// XL_TEXTURE_SLOTS=<n> sets a smaller pool (tests: the negative control with the old 65,536).
const uint32_t kSlotsMax = 1u << 22, kSlotBusy = 0x80000000u;
static_assert(kSlotsMax < kSlotBusy, "slot numbers share the entry with the busy bit");
uint32_t g_slots_cap = kSlotsMax;  // the pool's capacity (set once in start())
Slot* g_slots;                    // reserved for g_slots_cap, committed as it grows
uint32_t g_slots_top = 1, g_slots_committed, g_slots_free, g_slots_live, g_slots_peak;
std::atomic<bool> g_slots_full_said;

// Entries of a heap the texture path tracks: all of them, also those beyond the host part that live in the CPU-only
// mirror only (heaps larger than the host allows; xs_list.cpp, bind ring): mirror_count (= host_count when the heap
// has no ring).
inline uint32_t tracked(const DescriptorHeap* heap) { return heap->mirror_count; }
DescriptorHeap* const kPinAnyHeap = (DescriptorHeap*)~(uintptr_t)0;

std::atomic<uint32_t>& owner_of(DescriptorHeap* heap, uint32_t index) {
    static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t));
    return *(std::atomic<uint32_t>*)&heap->texture_of[index];
}

uint32_t slot_take() {
    uint32_t i = g_slots_free;
    if (i) {
        g_slots_free = g_slots[i].next;
    } else {
        if (g_slots_top >= g_slots_cap) {
            g_slots_full++;
            if (!g_slots_full_said.exchange(true)) {
                xl::log("d3d12_xs textures: the descriptor slot pool is FULL (%u slots, %u live, %.1f MiB committed): views "
                        "and copies from now on that find no slot stay null or are pinned (counted as \"pool full\")",
                        g_slots_cap, g_slots_live, g_slots_committed * (double)sizeof(Slot) / 1048576.0);
            }
            return 0;
        }
        if (g_slots_top >= g_slots_committed) {
            if (!VirtualAlloc(g_slots + g_slots_committed, 65536, MEM_COMMIT, PAGE_READWRITE)) {
                g_slots_full++;
                if (!g_slots_full_said.exchange(true)) {
                    xl::log("d3d12_xs textures: the descriptor slot pool could not commit 64 KiB more at %u slots "
                            "(error %lu): counted as \"pool full\"", g_slots_committed, GetLastError());
                }
                return 0;
            }
            g_slots_committed += 65536 / sizeof(Slot);
            mem::rows[mem::R_TABLES].grow(65536);
        }
        i = g_slots_top++;
    }
    if (++g_slots_live > g_slots_peak) {
        g_slots_peak = g_slots_live;
    }
    return i;
}
void slot_put(uint32_t i) {
    g_slots[i].next = g_slots_free;
    g_slots[i].heap = nullptr;
    g_slots_free = i;
    g_slots_live--;
}

bool slot_live(uint32_t k) {
    const Slot& s = g_slots[k];
    return s.heap && s.heap->texture_of && (owner_of(s.heap, s.index).load(std::memory_order_relaxed) & ~kSlotBusy) == k;
}

// A table may reach at most kRingMaxTable (4,096) entries past its base, and a slot that never held a real texture
// view (!t.h || !t.shown) was never sampled. Previously this scanned bound[0 .. index >> 12] even for null views,
// hitting bound[0] every frame and resetting last_view so the sweep skipped dead records.
void remember_slot_bind(Texture& t, const Slot& s) {
    if (!g_records_old && (!t.h || !t.shown)) return;
    const uint32_t frame = (uint32_t)counters.frames.load(std::memory_order_relaxed);
    if (frame == t.last_view) return;
    const auto* bound = s.heap->bound_frame.load(std::memory_order_acquire);
    uint32_t newest = t.last_view;
    const uint32_t top = s.index >> 12;
    const uint32_t first = !g_records_old && top > 1 ? top - 1 : 0;
    for (uint32_t p = first; bound && p <= top && newest < frame; ++p) {
        const uint32_t f = bound[p].load(std::memory_order_relaxed);
        if (f > newest) newest = f;
    }
    if (newest > t.last_view) {
        t.last_view = newest;
        t.last_view_ticks = ticks();
    }
}

void prune_record_slots(Texture& t, std::atomic<uint64_t>& swept) {
    for (uint32_t* link = &t.slot_list; *link;) {
        const uint32_t k = *link;
        if (!slot_live(k)) {
            remember_slot_bind(t, g_slots[k]);
            *link = g_slots[k].next;
            slot_put(k);
            t.slots_n--;
            swept++;
            continue;
        }
        link = &g_slots[k].next;
    }
    t.slots_clean = t.slots_n;
}

// Under g_lock: writes slot k's record's view (or a null view when `h` is null) into its entry while the entry still
// names the slot; afterwards it names the slot (`keep`) or nothing. False: the title has written the entry since.
bool slot_write(uint32_t k, host::ID3D12Resource* h, const host::D3D12_SHADER_RESOURCE_VIEW_DESC* desc, bool keep) {
    DescriptorHeap* heap = g_slots[k].heap;
    const uint32_t index = g_slots[k].index;
    if (!heap || !heap->texture_of || index >= tracked(heap)) {
        return false;
    }
    if (!desc) {
        desc = &g_slots[k].desc;
    }
    uint32_t expect = k;
    if (!owner_of(heap, index).compare_exchange_strong(expect, k | kSlotBusy, std::memory_order_acquire)) {
        return false;
    }
    host::D3D12_SHADER_RESOURCE_VIEW_DESC null{};
    if (!h) {
        null.ViewDimension = desc ? desc->ViewDimension : host::D3D12_SRV_DIMENSION_TEXTURE2D;
        null.Format = desc && desc->Format ? desc->Format : host::DXGI_FORMAT_R8G8B8A8_UNORM;
        null.Shader4ComponentMapping = 0x1688;
        null.Texture2D.MipLevels = 1;   // the same place in every texture dimension's description
        if (null.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2DARRAY || null.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE1DARRAY ||
            null.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
            null.Texture2DArray.ArraySize = 1;
            if (null.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
                null.TextureCubeArray.NumCubes = 1;
            }
        }
        desc = &null;
    }
    // Entries the bind ring copies (beyond the host part, and those a table starting below it may reach) are written
    // under the heap's mirror lock: a ring copy on a recording thread never reads one half-written.
    const bool locked = heap->ring != nullptr;  // a raw-compatible snapshot may include a direct table
    if (locked) {
        AcquireSRWLockExclusive(&heap->mirror_lock);
    }
    if (heap->mirror) {
        // The view once into the mirror, then into every host window that shows the entry (README "Heap windows": a
        // texture published after a table's bind is seen by the draw, as on the console).
        XS_PROBE_CALL("slot_write: CreateShaderResourceView (a texture record's view, or its null view)", h, desc->Format, desc->ViewDimension, desc->Texture2D.MostDetailedMip | (uint64_t)desc->Texture2D.MipLevels << 32, g_host.device->CreateShaderResourceView(h, desc, {heap->mirror_cpu + (SIZE_T)index * heap->host_increment}));
        if (g_dred_markers) {
            dred::write({heap->mirror_cpu + (SIZE_T)index * heap->host_increment}, h, desc);
        }
        heap_fan_out(heap, index, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_slot_writes_beyond += index >= heap->host_count;   // (not in `h`: other windows, or the ring copies it)
    } else if (index < heap->host_count) {
        g_host.device->CreateShaderResourceView(h, desc, {heap->host_cpu + (SIZE_T)index * heap->host_increment});
        if (g_dred_markers) {
            dred::write({heap->host_cpu + (SIZE_T)index * heap->host_increment}, h, desc);
        }
    } else {
        g_slot_writes_beyond++;
    }
    note_float_view(heap, index, *desc, h != nullptr);
    if (locked) {
        if (heap->has_alias_pages()) alias_clear(heap, index, 1);
        ring_changed(heap, index, 1, kRingTexture);
        ReleaseSRWLockExclusive(&heap->mirror_lock);
    }
    owner_of(heap, index).store(keep ? k : 0, std::memory_order_release);
    g_slot_writes++;
    return true;
}

// Under g_lock: the record shows its texture at (heap, index) with `desc` (a slot the title just wrote the view into,
// or a copy of one). Returns the slot (0: the pool is full). An entry that names a slot of this record already keeps
// that slot (its description updated).
uint32_t slot_add(Texture& t, uint32_t i, DescriptorHeap* heap, uint32_t index, const host::D3D12_SHADER_RESOURCE_VIEW_DESC& desc) {
    if (!heap->texture_of) {
        const size_t entries = (size_t)tracked(heap) + (tracked(heap) >> 12) + 1;   // + the bind frames (xs.h)
        uint32_t* table = (uint32_t*)VirtualAlloc(nullptr, sizeof(uint32_t) * entries, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!table) {
            return 0;
        }
        mem::rows[mem::R_TABLES].grow((int64_t)(sizeof(uint32_t) * entries));   // xs_resource.cpp gives it back
        // Frames are counted from 0: "never bound" is 0 as well; a texture viewed in frame f counts as used then.
        heap->texture_of = table;
        heap->bound_frame.store((std::atomic<uint32_t>*)(table + tracked(heap)), std::memory_order_release);
    }
    const uint32_t named = owner_of(heap, index).load(std::memory_order_relaxed) & ~kSlotBusy;
    if (named && g_slots[named].record == i && g_slots[named].heap == heap && g_slots[named].index == index) {
        g_slots[named].desc = desc;
        return named;
    }
    if (t.slots_n >= 2 * t.slots_clean + 8) {   // sweep the stale ones (the title wrote over them)
        prune_record_slots(t, g_slots_swept);
    }
    const uint32_t k = slot_take();   // counts and says a full pool
    if (!k) {
        return 0;
    }
    g_slots[k] = {heap, index, t.slot_list, i, desc};
    t.slot_list = k;
    t.slots_n++;
    owner_of(heap, index).store(k, std::memory_order_release);
    return k;
}

// Under g_lock: the record's slots all go back to the pool (their descriptors are left as they are).
void slots_free(Texture& t) {
    while (t.slot_list) {
        const uint32_t k = t.slot_list;
        t.slot_list = g_slots[k].next;
        slot_put(k);
    }
    t.slots_n = t.slots_clean = 0;
}

void defer_release(host::ID3D12Resource* h, vram::Place place, uint64_t bytes, uint64_t ready, uint64_t sync_ready);
void enqueue(uint32_t index);
void record_free(uint32_t k);

// ---------------------------------------------------------------------------------------------------------------
// X4 C1 (docs\unified-memory-design.md 15.2, 15.6): page chains. Every read of a record's bytes that held physical
// pages makes one node per (record, page) and puts it at the head of the page's chain BEFORE it arms the pages
// (xl_mem_watch_add) and reads; when the read ends, its nodes replace the record's nodes of the read before, whose
// pages' counts end (xl_mem_watch_end) afterwards, outside every lock of the module. So a page under a live record
// never passes through a count of 0, and an XL_MEM_CPU_DIRTY entry finds every record that read the page, also one
// whose read is still in progress (its nodes are in the chain already: dirty_seq, checked when the read ends). Nodes of
// records that end (drop, eviction, the sweep, a range release, a move to a GPU-written resource) leave their chains
// under g_lock; their pages go on the end list and are ended by the worker or the sync thread (never a title thread).
// Pooled 16-byte nodes, the chain heads by physical page index; both reserved once and committed as they grow (ledger
// rows textures.page_nodes and tables). This also resolves the TODO "a page index" for PAGES_WRITTEN.
// ---------------------------------------------------------------------------------------------------------------
// Section 16 (S2): each node also holds the byte range [lo, hi1 + 1) its record covers in that page (exact write extents
// mark stale only the records whose bytes they overlap), and whether it holds a watch count in xmem (kNodeCounted in
// `page`: nodes are made for every read of physical pages, armed only when X4 watches the read).
struct PageNode { uint32_t record, page, next_rec, next_page; uint16_t lo, hi1; };
const uint32_t kNodeCounted = 0x80000000u, kNodePage = 0x7FFFFFFFu;
const uint32_t kNodesMax = 1u << 22;            // 64 MiB of address space, committed in 64 KiB steps
const uint32_t kChainPages = 1u << 22;          // physical page indices covered (256 GiB of page space)
const uint32_t kHeadsPerChunk = 65536 / sizeof(uint32_t);
PageNode* g_nodes;
uint32_t g_nodes_top = 1, g_nodes_committed, g_nodes_free, g_nodes_live, g_nodes_peak;
uint32_t* g_page_head;                          // kChainPages heads, committed per 64 KiB (16,384 pages)
uint8_t g_head_committed[kChainPages / kHeadsPerChunk];
uint32_t* g_end_pages;                          // pages whose nodes went; ended outside the lock (ends_flush)
uint32_t g_end_n, g_end_committed;
bool g_watch_on = true;   // XL_TEXTURE_WATCH=0: nothing is armed and nothing is re-uploaded for CPU writes (before X4)
bool g_sync_on = true;    // XL_TEXTURE_SYNC=0: a written record goes to the upload worker's queue (step C1 alone)
bool g_select_shown;      // XL_SYNC_SELECT=shown: every CPU-written shown record through the sync rounds (before audit X4C)
// Audit X4C #6: hits per class (records a CPU write marked), of them on records whose last upload is older than 120
// frames; streamed records made stale by a CPU write, raw ones read again for it (and their bytes); census: a stale
// streamed record declared again with its description within 60 frames (an update), a new record's first read over pages
// of one (memory reused); the valve.
std::atomic<uint64_t> g_cls_hits[3], g_cls_old_hits[3], g_streamed_stale, g_raw_reuploads, g_raw_reupload_bytes,
    g_census_update, g_census_reuse, g_stale_valve, g_cstale_full;
void cstale_push(uint32_t i);
std::atomic<uint64_t> g_watch_reads, g_watch_unwatchable, g_watch_unwatchable_bytes, g_watch_nodes_full,
    g_cpu_dirty_entries, g_cpu_dirty_marked, g_cpu_reuploads, g_dirty_during_read, g_watch_add_ns, g_watch_end_ns,
    g_tail_zero_reads, g_ends, g_dirty_list_full, g_ends_later;

// Under g_lock: the chain head of `page` (committed when `make`), null when there is none.
uint32_t* page_head(uint32_t page, bool make) {
    if (page >= kChainPages || !g_page_head) {
        return nullptr;
    }
    const uint32_t chunk = page / kHeadsPerChunk;
    if (!g_head_committed[chunk]) {
        if (!make || !VirtualAlloc(g_page_head + (size_t)chunk * kHeadsPerChunk, 65536, MEM_COMMIT, PAGE_READWRITE)) {
            return nullptr;
        }
        g_head_committed[chunk] = 1;
        mem::rows[mem::R_TABLES].grow(65536);
    }
    return &g_page_head[page];
}
// Under g_lock: a node from the pool (0: the pool is full or cannot grow: the read is not watched, counted).
uint32_t node_take() {
    uint32_t k = g_nodes_free;
    if (k) {
        g_nodes_free = g_nodes[k].next_rec;
    } else {
        if (!g_nodes || g_nodes_top >= kNodesMax) {
            return 0;
        }
        if (g_nodes_top >= g_nodes_committed) {
            if (!VirtualAlloc(g_nodes + g_nodes_committed, 65536, MEM_COMMIT, PAGE_READWRITE)) {
                return 0;
            }
            g_nodes_committed += 65536 / sizeof(PageNode);
        }
        k = g_nodes_top++;
    }
    if (++g_nodes_live > g_nodes_peak) {
        g_nodes_peak = g_nodes_live;
    }
    mem::rows[mem::R_PAGE_NODES].make((int64_t)sizeof(PageNode));
    return k;
}
void node_put(uint32_t k) {
    g_nodes[k].next_rec = g_nodes_free;
    g_nodes[k].record = 0;
    g_nodes_free = k;
    g_nodes_live--;
    mem::rows[mem::R_PAGE_NODES].drop((int64_t)sizeof(PageNode));
}
// Under g_lock: node k leaves its page's chain (chains are short: the records that read one page).
void page_unlink(uint32_t k) {
    for (uint32_t* link = page_head(g_nodes[k].page & kNodePage, false); link && *link; link = &g_nodes[*link].next_page) {
        if (*link == k) {
            *link = g_nodes[k].next_page;
            return;
        }
    }
}
// Under g_lock: a list of nodes (chained by next_rec) goes: out of their chains, their pages onto the end list.
void nodes_drop(uint32_t first) {
    while (first) {
        const uint32_t k = first;
        first = g_nodes[k].next_rec;
        page_unlink(k);
        if (!(g_nodes[k].page & kNodeCounted)) {
            node_put(k);   // never armed: nothing to end in xmem
            continue;
        }
        if (g_end_n >= g_end_committed &&
            VirtualAlloc(g_end_pages + g_end_committed, 65536, MEM_COMMIT, PAGE_READWRITE)) {
            g_end_committed += 65536 / sizeof(uint32_t);
            mem::rows[mem::R_TABLES].grow(65536);
        }
        if (g_end_n < g_end_committed) {
            g_end_pages[g_end_n++] = g_nodes[k].page & kNodePage;
        }   // else (no memory for the list): the count stays (I13: the page costs faults, never a missed write)
        node_put(k);
    }
}
// Under g_lock: the record's nodes go (it ends, or its host texture does: nothing to keep current any more).
void record_unwatch(Texture& t) {
    nodes_drop(t.head);
    t.head = 0;
    t.watched = false;
}
// ---------------------------------------------------------------------------------------------------------------
// Section 16 (S2): the address index. Journal entries by ADDRESS (XL_MEM_WRITTEN with its exact bytes, MAPPED, ALIASED,
// COMMITTED, UNMAPPED, RELEASED) find the records over their bytes here instead of walking every record under g_lock
// (16.1 T4: 404,226 entries walked every record; the title's thread waited up to 2.0 s for a raw view). One node per
// (record, 64 KiB of title address) from the record's making to its end; buckets by address, chains short.
// ---------------------------------------------------------------------------------------------------------------
struct AddrNode { uint32_t apage, record, next, next_rec; };
const uint32_t kAddrBuckets = 1u << 20, kAddrMax = 1u << 23;
AddrNode* g_anodes;
uint32_t* g_abucket;
uint32_t g_anodes_top = 1, g_anodes_committed, g_anodes_free, g_anodes_live;
uint32_t g_visit;
std::atomic<uint64_t> g_addr_full;
inline uint32_t abucket(uint32_t apage) { return (apage * 0x9E3779B1u) >> 12; }
// Under g_lock: the record's address pages go into the index (made once, with the record).
void addr_link(uint32_t i) {
    Texture& t = g_tex[i];
    t.addr_head = 0;
    if (!g_anodes || !g_abucket) {
        return;
    }
    const uint64_t end = t.address + (t.title_bytes ? t.title_bytes : 1);
    for (uint64_t ap = t.address >> 16; ap <= (end - 1) >> 16; ap++) {
        uint32_t k = g_anodes_free;
        if (k) {
            g_anodes_free = g_anodes[k].next;
        } else {
            if (g_anodes_top >= kAddrMax) {
                g_addr_full++;
                return;   // (counted; a record past the index is found by nobody's entry: its pages' chains still are)
            }
            if (g_anodes_top >= g_anodes_committed) {
                if (!VirtualAlloc(g_anodes + g_anodes_committed, 65536, MEM_COMMIT, PAGE_READWRITE)) {
                    g_addr_full++;
                    return;
                }
                g_anodes_committed += 65536 / sizeof(AddrNode);
                mem::rows[mem::R_TABLES].grow(65536);
            }
            k = g_anodes_top++;
        }
        const uint32_t b = abucket((uint32_t)ap);
        g_anodes[k] = {(uint32_t)ap, i, g_abucket[b], t.addr_head};
        g_abucket[b] = k;
        t.addr_head = k;
        g_anodes_live++;
    }
}
// Under g_lock: the record's nodes leave the index.
void addr_unlink(uint32_t i) {
    Texture& t = g_tex[i];
    for (uint32_t k = t.addr_head; k;) {
        const uint32_t next = g_anodes[k].next_rec;
        for (uint32_t* link = &g_abucket[abucket(g_anodes[k].apage)]; *link; link = &g_anodes[*link].next) {
            if (*link == k) {
                *link = g_anodes[k].next;
                break;
            }
        }
        g_anodes[k].next = g_anodes_free;
        g_anodes_free = k;
        g_anodes_live--;
        k = next;
    }
    t.addr_head = 0;
}
// Under g_lock: fn(index) once for every live record whose bytes [address, address + title_bytes) overlap [a, e).
template <class F>
void records_over(uint64_t a, uint64_t e, F&& fn, uint32_t use_stamp = 0) {
    if (!g_abucket || e <= a) {
        return;
    }
    const uint32_t stamp = use_stamp ? use_stamp : (++g_visit ? g_visit : ++g_visit);
    for (uint64_t ap = a >> 16; ap <= (e - 1) >> 16; ap++) {
        for (uint32_t k = g_abucket[abucket((uint32_t)ap)]; k;) {
            const AddrNode n = g_anodes[k];
            k = n.next;   // (fn may end the record: its nodes go, this one included)
            if (n.apage != (uint32_t)ap || !tex_live(n.record)) {
                continue;
            }
            Texture& t = g_tex[n.record];
            if (t.visit == stamp || !t.live) {
                continue;
            }
            t.visit = stamp;
            if (t.address < e && a < t.address + (t.title_bytes ? t.title_bytes : 1)) {
                fn(n.record);
            }
        }
    }
}

// Section 16 D25.3: the records placed in each vram block (compaction moves a block's records out). Under g_lock.
uint32_t g_blk_head[vram::kMaxBlocksPublic];
void blk_link(uint32_t i) {
    Texture& t = g_tex[i];
    if (t.blk || !t.place.valid() || t.place.block >= vram::kMaxBlocksPublic) {
        return;
    }
    t.blk = t.place.block + 1u;
    t.blk_prev = 0;
    t.blk_next = g_blk_head[t.place.block];
    if (t.blk_next) {
        g_tex[t.blk_next].blk_prev = i;
    }
    g_blk_head[t.place.block] = i;
}
void blk_unlink(uint32_t i) {
    Texture& t = g_tex[i];
    if (!t.blk) {
        return;
    }
    if (t.blk_prev) {
        g_tex[t.blk_prev].blk_next = t.blk_next;
    } else {
        g_blk_head[t.blk - 1] = t.blk_next;
    }
    if (t.blk_next) {
        g_tex[t.blk_next].blk_prev = t.blk_prev;
    }
    t.blk = t.blk_next = t.blk_prev = 0;
}

// Under no lock of the module: the counts of nodes that went end in xmem (system calls under its stripes).
void lock_x();
void unlock_x();
void ends_flush() {
    static thread_local uint32_t batch[4096];
    for (;;) {
        lock_x();
        const uint32_t n = g_end_n < 4096 ? g_end_n : 4096;
        g_end_n -= n;
        memcpy(batch, g_end_pages + g_end_n, n * sizeof(uint32_t));
        unlock_x();
        if (!n) {
            return;
        }
        const uint64_t from = ticks();
        // Audit X4C #8 (b): a last end whose stripe a title thread holds is left for later instead of waited for: those
        // pages go back on the end list (ended at the next flush; their count meanwhile costs a fault, never a miss).
        const size_t left = xl_mem_watch_end_some(batch, n);
        g_watch_end_ns += ns_since(from);
        g_ends += n - left;
        if (left) {
            lock_x();
            for (size_t i = 0; i < left; i++) {
                if (g_end_n < g_end_committed) {
                    g_end_pages[g_end_n++] = batch[i];
                }
            }
            unlock_x();
            g_ends_later += left;
            return;   // (tried again by the next flush)
        }
    }
}

// Under g_lock: the host texture of record `victim` goes: the slots that still show it get a null view, its memory is
// freed when the GPU is done with it (deferred_run). Never for a pinned record (its callers keep those).
void drop_host(uint32_t victim) {
    Texture& t = g_tex[victim];
    record_unwatch(t);
    for (uint32_t k = t.slot_list; k; k = g_slots[k].next) {
        slot_write(k, nullptr, nullptr, false);
    }
    slots_free(t);
    blk_unlink(victim);
    // A queued record may be in the worker's open list (audit X4C #10): its value is that list's, patched at its flush.
    defer_release(t.h, t.place, t.host_bytes, t.state == kQueued || t.demoting ? kAfterBatch : t.ready, t.sync_ready);
    mem::rows[mem::R_TEXTURES].drop((int64_t)t.host_bytes);
    t.h = nullptr;
    t.place = {};
    t.state = kNone;
    t.shown = false;
}

// Under g_lock: a pinned record ends (its range goes): its tracked slots get a null view, its host object is kept for
// the copies we could not track (finding 2).
void keep_pinned(uint32_t k) {
    Texture& t = g_tex[k];
    for (uint32_t s = t.slot_list; s; s = g_slots[s].next) {
        slot_write(s, nullptr, nullptr, false);
    }
    slots_free(t);
    blk_unlink(k);
    const uint64_t ready = t.state == kQueued || t.demoting ? kAfterBatch : t.ready;   // (audit X4C #10)
    if (g_kept_n < 1024) {
        g_kept[g_kept_n++] = {t.h, t.place, t.host_bytes, ready, t.sync_ready, t.pin_heap};
        g_kept_bytes += t.host_bytes;
        g_kept_total++;
    } else {
        // Bounded: beyond 1,024 kept objects the usual rule applies again (deferred by retirement), counted.
        g_kept_full++;
        defer_release(t.h, t.place, t.host_bytes, ready, t.sync_ready);
        mem::rows[mem::R_TEXTURES].drop((int64_t)t.host_bytes);
    }
    t.h = nullptr;
    t.place = {};
    t.pinned = false;
    t.pin_heap = nullptr;
}
// Under g_lock: the record is shown by a descriptor copy in `heap` that no slot of ours tracks.
void pin(Texture& t, DescriptorHeap* heap) {
    if (!t.pinned) {
        g_not_evictable++;
    }
    t.pin_heap = !t.pinned || t.pin_heap == heap ? heap : kPinAnyHeap;
    t.pinned = true;
}

// Under g_lock: the record's texture is complete: every slot that still shows the record gets its view.
void publish(uint32_t i) {
    Texture& t = g_tex[i];
    if (t.demoted) {
        t.demoted = false;
        g_demoted_retained--;
        g_restored++;
        g_restored_bytes += t.host_bytes;
        if (t.restore_ticks) {
            const uint64_t ns = ns_since(t.restore_ticks);
            unsigned bucket = 0;
            for (uint64_t edge = 1000000; bucket < 15 && ns > edge; edge *= 2) ++bucket;
            g_restore_ms[bucket]++;
            uint64_t max = g_restore_max_ns.load(std::memory_order_relaxed);
            while (ns > max && !g_restore_max_ns.compare_exchange_weak(max, ns, std::memory_order_relaxed)) {}
            t.restore_ticks = 0;
        }
    }
    const bool first = !t.shown;
    t.shown = true;
    for (uint32_t k = t.slot_list; k && first; k = g_slots[k].next) {
        if (!slot_write(k, t.h, nullptr, true)) {
            g_slot_lost++;   // the title wrote the slot meanwhile
        }
    }
    const uint64_t frames = counters.frames.load() - t.asked_frame;
    if (first) {
        g_null_frames += frames;
        uint64_t most = g_null_frames_max.load();
        while (frames > most && !g_null_frames_max.compare_exchange_weak(most, frames)) {
        }
    }
    const uint64_t ns = ns_since(t.asked_ticks);
    g_latency_ns += ns;
    g_latencies++;
    uint64_t most = g_latency_max_ns.load();
    while (ns > most && !g_latency_max_ns.compare_exchange_weak(most, ns)) {
    }
    g_published++;
}

// Section 16 D29.3 in its S1/S2 form (the valve): when a texture finds neither a hole nor room for a block under the
// limit, records that NO descriptor shows (no live slot, not pinned, not being read or moved) give up their host
// textures, the oldest view first (view_seq). Their bytes are still the title's pages in RAM (no page is GPU-homed
// before S5), so nothing is read back: viewed again, they upload as at their first view. Shown textures are never
// dropped (16.1 T9: no use signal among them; a null view is a wrong picture). Before: eviction by table binds, which
// never ran with this title's heap-indexing root signatures, and a refusal for every texture over the cap.
// The freed places come back after their frame retired: the texture that asked is refused this time (counted) and asked
// again by the sweep when there is room (budget_wait).
struct Candidate { uint64_t seq; uint32_t index; uint64_t viewed_at; };
Candidate* g_candidates;   // kMax entries, reserved with the table, committed as it is used
std::atomic<uint64_t> g_evict_passes, g_evict_pass_ns, g_budget_refused, g_budget_retried;
std::atomic<uint64_t> g_budget_waited, g_demoted, g_demoted_bytes;
std::atomic<uint64_t> g_demotion_reads, g_demotion_read_bytes, g_demotion_failures, g_demotion_stale;
uint32_t g_evict_dry_frame = ~0u;
uint64_t g_evict_dry_ticks;
bool shown_now(const Texture& t);
constexpr uint32_t kVramUseFrames = 8;
bool recently_used(const Texture& t, uint32_t frame) {
    return frame - t.last_view < kVramUseFrames && ns_since(t.last_view_ticks) < 1000000000ull;
}
std::atomic<uint64_t> g_vram_live, g_vram_cache, g_vram_holds, g_vram_sampled_at;
std::atomic<uint64_t> g_vram_target, g_vram_target_passes, g_vram_target_bytes, g_vram_target_demotions;
std::atomic<uint64_t> g_vram_target_ns, g_vram_target_max_ns;
uint64_t g_vram_target_override;
bool g_vram_target_on = true;
uint32_t g_target_candidates, g_target_next;
bool g_target_sorted;

bool idle_texture(const Texture& t, uint32_t frame) {
    return t.live && t.h && (g_records_old ? !t.slot_list : !shown_now(t)) && !t.pinned && !t.moving &&
           t.cls != kClsCpu && !recently_used(t, frame) && (t.state == kCurrent || t.state == kStale) && t.shown;
}

void sample_texture_vram() {
    TextureVram sample{};
    const uint32_t frame = (uint32_t)counters.frames.load(std::memory_order_relaxed);
    AcquireSRWLockShared(&g_lock);
    sample.live = g_kept_bytes;   // untracked copies can still show these
    ReleaseSRWLockShared(&g_lock);
    g_target_candidates = g_target_next = 0;
    g_target_sorted = false;
    // A worker snapshot for the HUD and census. Release the lock between
    // bitmap slices so a world-load census does not block descriptor creation.
    const uint32_t words = g_records_max >> 6;
    for (uint32_t w0 = 0; w0 < words; w0 += 32) {
        AcquireSRWLockShared(&g_lock);
        const uint32_t w_end = (std::min)(words, w0 + 32);
        for (uint32_t w = w0; w < w_end; ++w) {
            for (uint64_t bits = g_live_bits[w]; bits; bits &= bits - 1) {
                unsigned long bit = 0;
                _BitScanForward64(&bit, bits);
                const uint32_t i = (w << 6) + (uint32_t)bit;
                const Texture& t = g_tex[i];
                if (!t.live || !t.h) continue;
                if (shown_now(t) || recently_used(t, frame)) {
                    sample.live += t.host_bytes;
                } else if (idle_texture(t, frame)) {
                    sample.cache += t.host_bytes;
                    if (g_vram_target_on && g_candidates) {
                        g_candidates[g_target_candidates++] = {t.view_seq, i, t.last_view_ticks};
                    }
                } else {
                    sample.holds += t.host_bytes;
                }
            }
        }
        ReleaseSRWLockShared(&g_lock);
    }
    g_vram_live.store(sample.live, std::memory_order_relaxed);
    g_vram_cache.store(sample.cache, std::memory_order_relaxed);
    g_vram_holds.store(sample.holds, std::memory_order_relaxed);
    g_vram_sampled_at.store(ticks(), std::memory_order_release);

    if (g_vram_target_on) {
        const vram::Budget b = vram::budget();
        const uint64_t owner = vram::heap_bytes(), placed = vram::in_use();
        const uint64_t outside = b.usage > owner ? b.usage - owner : 0;
        constexpr uint64_t headroom = 384ull << 20, margin = 512ull << 20;
        const uint64_t need = (placed > sample.cache ? placed - sample.cache : 0) + outside;
        const uint64_t ceiling = b.budget > margin ? b.budget - margin : 0;
        g_vram_target.store((std::min)(ceiling, g_vram_target_override ? g_vram_target_override : need + headroom),
                            std::memory_order_relaxed);
    }
}

uint64_t texture_vram_in_use() {
    const uint64_t held = vram::in_use();   // everything the VRAM owner holds: blocks, pool homes, target tiles
    return held > g_deferred_bytes ? held - g_deferred_bytes : 0;
}
// Under g_lock and g_drop_lock: frees at least `bytes` of slot-less host textures if there are that many.
void valve(uint64_t bytes) {
    if (!g_candidates) {
        return;
    }
    const uint32_t now = (uint32_t)counters.frames.load();
    if (now == g_evict_dry_frame && ns_since(g_evict_dry_ticks) < 100000000ull) {
        return;   // a pass found too little in this frame already: one pass per frame (or per 100 ms without presents)
    }
    const uint64_t from = ticks();
    uint32_t n = 0;
    for_each_live([&](uint32_t i) {
        Texture& t = g_tex[i];
        if (t.live && t.h && !t.pinned && !t.moving && t.state != kQueued && t.state != kSyncing && !shown_now(t)) {
            g_candidates[n++] = {t.view_seq, i, t.last_view_ticks};
        }
    });
    std::sort(g_candidates, g_candidates + n, [](const Candidate& a, const Candidate& b) { return a.seq < b.seq; });
    uint64_t freed = 0;
    for (uint32_t k = 0; k < n && freed < bytes; k++) {
        const uint32_t idx = g_candidates[k].index;
        freed += g_tex[idx].host_bytes;
        g_eviction_bytes += g_tex[idx].host_bytes;
        drop_host(idx);
        if (!g_records_old) {
            record_free(idx);
        }
        g_evictions++;
    }
    g_evict_passes++;
    g_evict_pass_ns += ns_since(from);
    if (freed < bytes) {
        g_evict_dry_frame = now;
        g_evict_dry_ticks = ticks();
    }
}

uint32_t kOrphanFrames = 120;
// Audit X4C #16: the grace is also a time (XL_TEXTURE_ORPHAN_MS, 4 s), whichever is shorter: at 1.3 frames a second
// 120 frames were 92 s, dead host textures stayed and the cap refused new ones.
uint64_t g_orphan_ns = 4000000000ull;
bool orphaned(const Texture& t, uint32_t now) {
    return now - t.last_view >= kOrphanFrames || ns_since(t.last_view_ticks) >= g_orphan_ns;
}
bool g_sweep_on = true;
const uint32_t kSweepSlice = 4096;
uint32_t g_sweep_cursor = 1;
std::atomic<uint64_t> g_orphans_dropped, g_orphan_bytes, g_orphan_records, g_sweep_slots, g_sweeps, g_sweep_ns;

// True when a record without a host texture is not actively being uploaded or synced outside g_lock.
bool idle_without_host(const Texture& t) {
    return !t.h && !t.pinned && !t.lent && !t.moving && t.state != kSyncing &&
           (t.state != kQueued || ((t.in_queue || t.parked) && t.cls != kClsCpu));
}

// Under g_lock exclusive: reaps dead Slot nodes reported lock-free by texture_slots_claim, and immediately frees any
// host-less record whose last descriptor slot was just overwritten.
void drain_claimed_slots() {
    const uint32_t w = g_claimed_write.load(std::memory_order_relaxed);
    if (w - g_claimed_read > kClaimedRing) {
        g_claimed_read = w - kClaimedRing;
    }
    while (g_claimed_read != w) {
        const uint32_t s = g_claimed_slots[g_claimed_read & (kClaimedRing - 1)].exchange(0, std::memory_order_acquire);
        g_claimed_read++;
        if (!s || s >= g_slots_top || !g_slots[s].heap) {
            continue;
        }
        const uint32_t r = g_slots[s].record;
        if (!tex_live(r)) {
            continue;
        }
        Texture& t = g_tex[r];
        if (t.h) {   // only host-less records are freed here; a shown texture's long slot list is not walked per view
            continue;
        }
        prune_record_slots(t, g_slots_swept);
        if (!g_records_old && !t.slots_n && idle_without_host(t)) {
            record_free(r);
            g_orphan_records++;
        }
    }
}

// Under g_lock exclusive ONLY (no g_drop_lock): fallback when all g_records_max - 1 indices are live. Never drops a
// host texture (that requires g_drop_lock); reclaims either (1) any host-less record whose slots were overwritten, or
// (2) the oldest host-less record holding only stale ring descriptors (preferring orphaned ones).
uint32_t evict_record_locked() {
    drain_claimed_slots();
    const uint32_t words = g_records_max >> 6;
    for (uint32_t w = g_first_free_word; w < words; ++w) {
        const uint64_t used = g_live_bits[w] | (w == 0 ? 1ull : 0ull);
        if (used != ~0ull) {
            unsigned long bit = 0;
            _BitScanForward64(&bit, ~used);
            g_first_free_word = w;
            return (w << 6) + (uint32_t)bit;
        }
    }
    const uint32_t start_w = (g_evict_rec_cursor < g_records_max ? g_evict_rec_cursor : 1u) >> 6;
    const uint32_t now = (uint32_t)counters.frames.load(std::memory_order_relaxed);
    uint32_t best = 0, looked = 0;
    uint64_t best_seq = ~0ull;
    bool best_orphan = false;
    for (uint32_t step = 0; step < words; ++step) {
        const uint32_t w = (start_w + step) % words;
        for (uint64_t bits = g_live_bits[w]; bits;) {
            unsigned long bit = 0;
            _BitScanForward64(&bit, bits);
            bits &= bits - 1;
            const uint32_t k = (w << 6) + (uint32_t)bit;
            if (!tex_live(k)) continue;
            Texture& t = g_tex[k];
            if (!idle_without_host(t)) continue;
            prune_record_slots(t, g_slots_swept);
            if (!t.slots_n) {
                g_evict_rec_cursor = k + 1;
                record_free(k);
                g_orphan_records++;
                return k;
            }
            if (looked < 512) {
                looked++;
                const bool orph = orphaned(t, now);
                if (!best || (orph && !best_orphan) || (orph == best_orphan && t.view_seq < best_seq)) {
                    best = k;
                    best_seq = t.view_seq;
                    best_orphan = orph;
                }
            }
        }
    }
    if (best && tex_live(best)) {
        Texture& v = g_tex[best];
        for (uint32_t s = v.slot_list; s; s = g_slots[s].next) {
            slot_write(s, nullptr, nullptr, false);
        }
        slots_free(v);
        g_evict_rec_cursor = best + 1;
        record_free(best);
        g_records_evicted++;
        return best;
    }
    return 0;
}

void gc_slice() {
    const uint64_t from = ticks();
    const uint32_t now = (uint32_t)counters.frames.load();
    if (!g_records_old) {
        drain_claimed_slots();
    }
    const uint32_t words = g_records_max >> 6;
    uint32_t visited = 0;
    for (uint32_t step = 0; step < words && visited < kSweepSlice && ((visited & 63) || ns_since(from) < 500000ull); ++step) {
        if (g_sweep_cursor >= g_records_max) {
            g_sweep_cursor = 1;
        }
        const uint32_t w = g_sweep_cursor >> 6;
        uint64_t bits = g_live_bits[w] & (~0ull << (g_sweep_cursor & 63));
        if (!bits) {
            g_sweep_cursor = (w + 1) << 6;
            continue;
        }
        while (bits && visited < kSweepSlice && ((visited & 63) || ns_since(from) < 500000ull)) {
            unsigned long bit = 0;
            _BitScanForward64(&bit, bits);
            bits &= bits - 1;
            const uint32_t k = (w << 6) + (uint32_t)bit;
            g_sweep_cursor = k + 1;
            if (!tex_live(k)) continue;
            visited++;
            Texture& t = g_tex[k];
            if (!t.live || t.pinned || t.state == kQueued || t.state == kSyncing || t.moving) {
                continue;
            }
            prune_record_slots(t, g_sweep_slots);
            if (t.budget_wait && t.slots_n && t.state == kFailed && !t.h) {
                const vram::TextureBlocks tb = vram::texture_blocks();
                const uint64_t want = t.budget_need ? t.budget_need : t.title_bytes + (t.title_bytes >> 2);
                const bool settled = t.budget_need && !t.budget_counted && !g_deferred_bytes &&
                                     ns_since(t.asked_ticks) >= 100000000ull;
                if (settled || tb.bytes - tb.used >= want || vram::heap_bytes() + want <= budget_limit()) {
                    t.budget_wait = false;
                    g_budget_retried++;
                    enqueue(k);
                    continue;
                }
            }
            if (!g_records_old && t.cls == kClsCpu && t.h && !t.slots_n && !t.lent &&
                (t.state == kCurrent || t.state == kDirty || t.state == kStale) && orphaned(t, now)) {
                g_orphans_dropped++;
                g_orphan_bytes += t.host_bytes;
                drop_host(k);
                record_free(k);
                g_orphan_records++;
                continue;
            }
            if (g_records_old) {
                if (t.h || t.slots_n || (t.demoted && g_demoted_retained.load() <= g_records_max / 4) || !orphaned(t, now)) {
                    continue;
                }
            } else {
                if (t.h || t.slots_n || t.lent) {
                    continue;
                }
            }
            record_free(k);
            g_orphan_records++;
        }
    }
    tex_trim_empty_chunks(g_records_live ? 1 : 0);
    g_sweeps++;
    g_sweep_ns += ns_since(from);
}

// The host texture of a record (placed in a texture block, section 16 D25), made without g_lock held (`locked`: the
// caller holds it). `refused`: no hole took it and the limit has no room for a block; the valve was asked to make room
// for the next try.
bool make_host(const Texture& t, host::ID3D12Resource** out, vram::Place* place, uint64_t* bytes,
               bool* refused, uint64_t* pressure) {
    *refused = false;
    host::D3D12_RESOURCE_DESC d;
    host_desc_of(&t.desc, &d);
    d.Format = t.format;
    host::D3D12_RESOURCE_ALLOCATION_INFO info{};
    info.SizeInBytes = UINT64_MAX;
    d.Alignment = 4096;
    info = g_host.device->GetResourceAllocationInfo(0, 1, &d);
    if (info.SizeInBytes == UINT64_MAX) {
        d.Alignment = 0;
        info = g_host.device->GetResourceAllocationInfo(0, 1, &d);
    }
    if (info.SizeInBytes == UINT64_MAX) {
        return false;
    }
    host::ID3D12Heap* heap = nullptr;
    uint64_t offset = 0;
    const uint64_t limit = budget_limit();
    // XL_TEXTURE_LIMIT_OLD=1 (the control): the rule before section 16 too: placed bytes + the texture against the
    // limit, holes or not.
    // Audit X4C #16: a placed CPU-filled texture (the video planes: 37 MiB for three sets) is never refused for the
    // budget (a null view there is the green or black video), placed past the limit if it must be (counted).
    const bool must = t.cls == kClsCpu;
    HRESULT hr = !must && g_limit_old && g_evict && texture_vram_in_use() + info.SizeInBytes > limit
                     ? E_OUTOFMEMORY
                     : vram::place_texture(info.SizeInBytes, info.Alignment, limit, !g_evict || must, place, &heap, &offset);
    if (SUCCEEDED(hr) && must && vram::heap_bytes() > limit) {
        g_placed_over_limit++;
    }
    if (hr == E_OUTOFMEMORY && g_evict) {
        if (!g_valve_legacy && !g_limit_old) {
            if (vram::trim_texture_spares()) {
                hr = vram::place_texture(info.SizeInBytes, info.Alignment, budget_limit(), false, place, &heap, &offset);
            }
            if (hr == E_OUTOFMEMORY) {
                *pressure = info.SizeInBytes;
                return false;
            }
        } else {
            AcquireSRWLockExclusive(&g_drop_lock);
            lock_x();
            valve(info.SizeInBytes < (64ull << 20) ? (64ull << 20) : info.SizeInBytes);
            unlock_x();
            ReleaseSRWLockExclusive(&g_drop_lock);
            g_budget_refused++;
            g_over_budget++;
            *refused = true;
            return false;
        }
    }
    if (FAILED(hr)) {
        return false;
    }
    if (!g_evict && vram::heap_bytes() > limit) {
        g_over_budget++;   // eviction off (the A/B): placed past the limit, counted
    }
    if (FAILED(g_host.device->CreatePlacedResource(heap, offset, &d, host::D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   __uuidof(host::ID3D12Resource), (void**)out))) {
        vram::release(*place);
        *place = {};
        *out = nullptr;
        return false;
    }
    *bytes = info.SizeInBytes;
    return true;
}
// Under g_lock: a texture made for record `t` becomes its host texture.
void adopt(Texture& t, host::ID3D12Resource* h, vram::Place place, uint64_t bytes) {
    t.h = h;
    t.place = place;
    t.host_bytes = bytes;
    blk_link((uint32_t)(&t - g_tex));
    mem::rows[mem::R_TEXTURES].make((int64_t)bytes);
    g_textures_made++;
}

// Under g_lock: the record itself ends (out of the hash without tombstones, back to the free bitmap, empty 64 KiB
// chunks decommitted). Its host texture and slots are dealt with before (drop_host, keep_pinned, slots_free).
void record_free(uint32_t k) {
    Texture& t = g_tex[k];
    const uint64_t key = t.key;
    if (t.demoted) {
        t.demoted = false;
        g_demoted_retained--;
        if (!g_records_old) {
            demoted_remember(key);
        }
    }
    record_unwatch(t);   // X4: its pages' counts end (outside the lock, ends_flush)
    addr_unlink(k);
    blk_unlink(k);
    hash_remove(k, key);
    t.live = false;
    t.in_queue = false;
    t.parked = false;
    t.state = kNone;
    tex_release_index(k);
}

// Under g_lock: the record of (address, description, format), made when there is none (0: the table is full).
uint32_t record_take(uint64_t address, uint64_t key, const D3D12_RESOURCE_DESC* resource, host::DXGI_FORMAT format,
                     bool layout_ok, uint64_t layout_size) {
    if (!g_records_old) {
        drain_claimed_slots();
    }
    const D3D12_RESOURCE_DESC clean = clean_desc(resource);
    uint32_t i = find_record(key, address, clean, format);
    if (!i) {
        i = take_index();
        if (i) {
            Texture& t = g_tex[i];
            t = {};
            t.address = address;
            t.key = key;
            t.desc = clean;
            t.format = format;
            t.live = true;
            if (!g_records_old && demoted_take(key)) {
                t.demoted = true;
                g_demoted_retained++;
            }
            t.page_lo = ~0u;
            t.title_bytes = layout_ok ? layout_size : 0;
            t.view_seq = xl_mem_epoch();
            t.last_view_ticks = ticks();
            insert(i);
            addr_link(i);
        }
    }
    return i;
}

void enqueue(uint32_t index) {
    Texture& t = g_tex[index];
    if (t.in_queue) {   // still in the queue (e.g. unmapped and mapped again in one drain): queued again, not dropped
        t.state = kQueued;
        return;
    }
    if (t.state == kQueued || g_queue_n >= g_records_max) {
        return;
    }
    t.state = kQueued;
    t.in_queue = true;
    t.asked_frame = (uint32_t)counters.frames.load();
    t.asked_ticks = ticks();
    if (t.demoted && !t.restore_ticks) t.restore_ticks = t.asked_ticks;
    g_queue[g_queue_n++] = index;
    SetEvent(g_upload_wake);
}

// ---------------------------------------------------------------------------------------------------------------
// The worker: uploads, and the journal.
// ---------------------------------------------------------------------------------------------------------------
uint64_t ticks() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}
uint64_t ns_since(uint64_t from) {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    return (ticks() - from) * 1000000000ull / (uint64_t)f.QuadPart;
}

// The title's bytes of a texture, readable, with every physical page under them HELD (xl_mem_hold, audit finding
// 1): the title may unmap or free its pages while the worker reads them (it does so whenever it likes on its own
// threads); a held page stays readable (a zombie if freed) until the unhold after the read. Private memory needs no
// hold: it lives as long as its range, and a release of the range waits for the worker's read (texture_range_
// released). Pages are walked in 64 KiB steps with one hold each (two lock-free lookups and an atomic: ~50 ns, 1,024
// for the largest texture); the hold itself is the lookup, so there is no window between "where is it" and "keep it".
// Returns the address itself when the bytes are one stretch the layer can read, else they are gathered into scratch
// (pages scattered in the window; the holds are let go right after the gather). Null: not readable now; `*missing`
// says a page is not there (nothing mapped yet, an alias that shows nothing): the record waits for the journal.
// Two rules for the end of a texture (2026-11-30, X4 for the intro video): (1) the read stops where the texels the
// de-tiler copies end (texel_end of the plan; the console's size has padding after them that is never sampled); (2) the
// last 64 KiB page of a texture whose console size ends INSIDE that page may be missing: its bytes are read as zeros
// (counted). The video's luma planes are 3840 x 2160 R8 in 4 KiB tiles: 8,355,840 bytes = 127.5 pages, and the title
// maps 127 (it sizes them as 3840 x 2160 rounded up to pages); the half page holds the bottom 48 rows of the last
// eight tiles (x 3328..3839, rows 2112..2159). Without (2) the texture waited for that page for ever and stayed null. A
// missing page anywhere else (a whole page, or the last page of a texture that ends on a page boundary) still makes
// the record wait (xstest --cpu-texture, its negative control); a MAPPED / ALIASED entry over the zero tail uploads the
// record again as for any page.
// X4 (design 15.2, I10): when every page is held, the read's nodes go into the page chains and the pages are armed
// (xl_mem_watch_add) BEFORE the bytes are read; the caller's epoch was taken before that.
bool guarded_call(void (*fn)(void*), void* context);
template <class F>
bool guarded(F& f);
const uint32_t kHeldMax = 4096;   // 256 MiB of pages: more than any texture that fits the staging buffer
std::atomic<uint64_t> g_holds, g_alias_unheld, g_missing_pages, g_lost_requeued, g_pages_written_hits, g_failed_retried;

// Plans of the de-tiler by description, one cache per reading thread (no lock: the design's "plan cache with a shared
// lock" would have to keep a plan alive while another thread empties the cache; the sync thread sees a handful of
// descriptions, so a cache of its own costs a few plans). Bounded: emptied when full (counted). `end`: where the bytes
// the plan reads end (texel_end).
struct PlanSlot { uint64_t hash; D3D12_RESOURCE_DESC desc; detile::Plan* plan; uint64_t end; };
const uint32_t kPlanSlots = 2048;
struct PlanCache { PlanSlot* slots; uint32_t n; uint64_t bytes; };

// A reading thread's state (the upload worker's, the sync thread's): until X4 C2 these were the worker's globals
// (design 15.2: "title_bytes / fill take a context instead of the worker's globals").
struct Run { const uint8_t* here; uint64_t bytes; };   // here == null: zeros (a last page the title never mapped)
struct ReadCtx {
    uint32_t held[kHeldMax];                    // holds of the read in progress
    uint16_t held_lo[kHeldMax], held_hi1[kHeldMax];   // the record's bytes in each held page (section 16 chains)
    uint32_t held_n;
    uint32_t page_lo, page_hi;                  // physical pages under it (PAGES_WRITTEN, finding 6)
    Run runs[kHeldMax];
    uint8_t* scratch;                           // gathered title bytes of textures over scattered pages
    size_t scratch_bytes;
    uint8_t* fallback;                          // the layout library's output (descriptions without a plan)
    size_t fallback_bytes;
    PlanCache plans;
    host::ID3D12GraphicsCommandList* list;      // the copies are recorded here,
    host::ID3D12Resource* staging;              // from this upload buffer, inside [staging_lo, staging_hi)
    uint8_t* staging_cpu;
    uint64_t staging_lo, staging_hi;
    // X4: the watch of the read in progress.
    uint32_t nodes;                             // its new nodes (chained by next_rec), in the page chains already
    bool watched;                               // every page of the read is fully watched
    bool unheld;                                // a run without a page to hold (private memory): not watchable
    bool zero_tail;                             // the read took a never-mapped last page as zeros
};
ReadCtx g_wctx;   // the upload worker's
ReadCtx g_sctx;   // the sync thread's

void holds_release(ReadCtx& c) {
    for (uint32_t i = 0; i < c.held_n; i++) {
        xl_mem_unhold(c.held[i]);
    }
    c.held_n = 0;
}
// The reading threads' cached buffers (the gather buffer; the layout library's output for descriptions without a plan):
// grown in 1 MiB steps, kept, in the ledger's staging row and in xmem's commit report (finding 14: they were neither).
bool buffer_room(uint8_t*& buffer, size_t& have, uint64_t bytes) {
    if (bytes <= have) {
        return true;
    }
    const int64_t before = (int64_t)have;
    if (buffer) {
        VirtualFree(buffer, 0, MEM_RELEASE);
    }
    const uint64_t want = (bytes + 0xFFFFF) & ~0xFFFFFull;
    buffer = (uint8_t*)VirtualAlloc(nullptr, want, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    have = buffer ? (size_t)want : 0;
    const int64_t delta = (int64_t)have - before;
    mem::rows[mem::R_STAGING].grow(delta);
    xl_mem_report_commit(XL_COMMIT_STAGING, delta);
    return buffer != nullptr;
}

// Under g_lock: a list of new nodes that never got their count (the read did not arm): out of their chains, no end.
void nodes_forget(uint32_t first) {
    while (first) {
        const uint32_t k = first;
        first = g_nodes[k].next_rec;
        page_unlink(k);
        node_put(k);
    }
}
// Under g_lock: the census of #6 at a record's first read over layer-written pages: does a page's chain hold a record a
// CPU write made stale within the last 60 frames (its memory reused for this one)?
void census_first_read(const ReadCtx& c, uint32_t index) {
    const uint32_t now = (uint32_t)counters.frames.load();
    for (uint32_t i = 0; i < c.held_n; i++) {
        const uint32_t* head = page_head(c.held[i], false);
        for (uint32_t k = head ? *head : 0; k; k = g_nodes[k].next_page) {
            if (!tex_live(g_nodes[k].record)) continue;
            const Texture& o = g_tex[g_nodes[k].record];
            if (g_nodes[k].record != index && o.live && o.cpu_stale && now - o.cstale_frame < 60) {
                g_census_reuse++;
                return;
            }
        }
    }
}
// The valve's list (#6): streamed records a CPU write made stale while shown. The worker looks at each after 30 frames
// (or 1 s): still stale from that write, still shown, not superseded and not declared again: uploaded once (counted,
// the first 32 said: a steady rate falsifies the class rule).
struct CStale { uint32_t index; uint64_t key, seq; };
const uint32_t kCStale = 8192;
CStale g_cstale[kCStale];
uint32_t g_cstale_n;
void cstale_push(uint32_t i) {
    if (g_cstale_n >= kCStale) {
        g_cstale_full++;
        return;
    }
    g_cstale[g_cstale_n++] = {i, g_tex[i].key, g_tex[i].stale_seq};
}
std::atomic<long> g_valve_said;
void cstale_check() {   // under g_lock (the worker)
    const uint32_t now = (uint32_t)counters.frames.load();
    for (uint32_t k = 0; k < g_cstale_n;) {
        if (!tex_live(g_cstale[k].index)) {
            g_cstale[k] = g_cstale[--g_cstale_n];
            continue;
        }
        Texture& t = g_tex[g_cstale[k].index];
        const bool same = t.live && t.key == g_cstale[k].key && t.cpu_stale && t.state == kStale && t.stale_seq == g_cstale[k].seq;
        if (same && now - t.cstale_frame < 30 && ns_since(t.cstale_ticks) < 1000000000ull) {
            k++;
            continue;
        }
        if (same && t.view_seq <= t.stale_seq && shown_now(t)) {
            g_stale_valve++;
            if (g_valve_said.fetch_add(1) < 32) {
                xl::log("d3d12_xs textures: valve: a streamed texture a CPU write made stale is still shown after %u frames "
                        "(%.0f ms) and was not declared again: uploaded once (%#llx %llu x %u x %u, %u mips, format %u, %llu "
                        "bytes; uploads %u, last %u frames ago)", now - t.cstale_frame, ns_since(t.cstale_ticks) / 1e6,
                        t.address, (uint64_t)t.desc.Width, t.desc.Height, t.desc.DepthOrArraySize, t.desc.MipLevels,
                        (unsigned)t.desc.Format, t.title_bytes, t.uploads, now - t.up_frame);
            }
            enqueue(g_cstale[k].index);
        }
        g_cstale[k] = g_cstale[--g_cstale_n];
    }
}
// X4 (I10): the read's nodes into the page chains, then the held pages armed. Not under g_lock (system calls).
void watch_begin(ReadCtx& c, uint32_t index, uint64_t key) {
    c.nodes = 0;
    c.watched = false;
    if (!c.held_n || !g_nodes) {
        return;
    }
    // Section 16: the nodes are the page chains of every read of physical pages (exact write extents find their records
    // through them); they are armed (a watch count each) only when X4 watches the read.
    const bool arm = g_watch_on && !c.unheld;
    bool made = false;
    // Audit X4C #6: a page the layer wrote last (xmem's XL_MEM_PAGE_LAYER_WRITTEN; a CPU write clears it) makes a raw
    // view streamed; asked before the lock (one load a page).
    bool layer = false;
    for (uint32_t i = 0; i < c.held_n && !layer; i++) {
        uint32_t flags = 0;
        layer = xl_mem_page_state(c.held[i], &flags, nullptr) && (flags & XL_MEM_PAGE_LAYER_WRITTEN);
    }
    uint8_t cls = kClsRaw;
    lock_x();
    if (tex_live(index) && g_tex[index].live && g_tex[index].key == key) {
        Texture& t = g_tex[index];
        made = true;
        if (t.cls != kClsCpu) {
            if (!t.uploads && layer && t.cls == kClsRaw) {
                census_first_read(c, index);   // (a cpu-stale record over the same pages: memory reused)
            }
            t.cls = layer || t.cls == kClsStreamed ? kClsStreamed : kClsRaw;
        }
        cls = t.cls;
        for (uint32_t i = 0; i < c.held_n; i++) {
            uint32_t* head = page_head(c.held[i], true);
            const uint32_t k = head ? node_take() : 0;
            if (!k) {
                made = false;
                break;
            }
            g_nodes[k] = {index, c.held[i] | (arm ? kNodeCounted : 0u), c.nodes, *head, c.held_lo[i], c.held_hi1[i]};
            *head = k;
            c.nodes = k;
        }
        if (!made) {
            nodes_forget(c.nodes);
            c.nodes = 0;
            g_watch_nodes_full++;
        }
    }
    unlock_x();
    if (!made || !arm) {
        return;
    }
    const uint64_t from = ticks();
    // CPU-filled pages are urgent: their hits take a ticket at the next submission (#6); the others' are drained by the
    // upload worker (no ticket). XL_SYNC_SELECT=shown: every hit takes a ticket (the choice before the audit).
    const size_t full = xl_mem_watch_add2(c.held, c.held_n, cls == kClsCpu || g_select_shown ? XL_MEM_WATCH_URGENT : 0);
    g_watch_add_ns += ns_since(from);
    g_watch_reads++;
    // Not fully watched (a view the title protected itself, a refused protect, a cut view list, a kernel read that
    // pended: kPending): the record is unwatchable (design 15.8 "Open for step C"): its nodes end with the read.
    c.watched = full == c.held_n;
}
// Under g_lock, when a read ends: its nodes replace the record's (a filled read of the same record that was fully
// watched), or go. A filled read that could not be watched leaves the record unwatched (counted: textures.unwatchable).
// Section 16: the nodes of an unwatchable read stay too (they are the record's page chains); t.watched says whether CPU
// writes are seen (I12).
void watch_finish(ReadCtx& c, Texture& t, bool same, bool filled) {
    if (same && filled && c.nodes) {
        nodes_drop(t.head);
        t.head = c.nodes;
        t.watched = c.watched;
    } else {
        nodes_drop(c.nodes);
        if (same && filled) {
            record_unwatch(t);
        }
    }
    if (same && filled && !t.watched && g_watch_on) {
        g_watch_unwatchable++;
        g_watch_unwatchable_bytes += t.title_bytes;
        // (the first 16 said: a texture the title's CPU rewrites there is never seen, e.g. a glyph atlas in a pool)
        static std::atomic<long> said;
        if (said.fetch_add(1) < 16) {
            xl::log("d3d12_xs textures X4: unwatchable: %#llx %llu x %u x %u, %u mips, format %u, %llu bytes (%s)", t.address,
                    (uint64_t)t.desc.Width, t.desc.Height, t.desc.DepthOrArraySize, t.desc.MipLevels, (unsigned)t.desc.Format,
                    t.title_bytes, c.unheld ? "private memory or an alias of it: no page to watch" : "a page not fully watched");
        }
    }
    c.nodes = 0;
    c.watched = false;
}

// Where the bytes a plan's copy reads end (an upper bound; the console's size is larger by its padding): for every mip
// and slice the largest offset of an element plus one element (block modes: the end of the block the element lies in).
uint64_t texel_end(const detile::Plan* plan) {
    uint64_t end = 0;
    for (uint32_t m = 0; m < plan->mips; m++) {
        const detile::Mip& q = plan->mip[m];
        const uint32_t mask = q.mask;
        auto top = [&](uint32_t at, uint32_t n) {
            uint32_t most = 0;
            for (uint32_t i = 0; i < n; i++) {
                const uint32_t v = plan->table[at + i] & ~mask;
                most = v > most ? v : most;
            }
            return (uint64_t)most;
        };
        const uint64_t base = (q.c & ~(uint64_t)mask) + top(q.x, q.w) + top(q.y, q.h) + top(q.z, q.d) +
                              top(q.s, q.slices) + (mask ? (uint64_t)mask + 1 : plan->bpe);
        end = base > end ? base : end;
    }
    return end;
}

const uint8_t* title_bytes(ReadCtx& c, const Texture& t, uint32_t index, uint64_t bytes, bool* missing) {
    *missing = false;
    c.held_n = 0;
    c.page_lo = ~0u;
    c.page_hi = 0;
    c.unheld = false;
    c.zero_tail = false;
    Run* runs = c.runs;
    uint32_t n = 0;
    const uint64_t end = t.address + t.title_bytes;
    for (uint64_t off = 0; off < bytes;) {
        const uint64_t at = t.address + off;
        uint64_t step = 0x10000 - (at & 0xFFFF);
        step = step < bytes - off ? step : bytes - off;
        xl_mem_info info;
        const uint8_t* here = nullptr;
        bool zeros = false;
        if (xl_mem_hold((const void*)(uintptr_t)at, &info)) {
            if (c.held_n >= kHeldMax) {   // larger than staging: never asked for (fill checks the size first)
                xl_mem_unhold(info.page);
                holds_release(c);
                return nullptr;
            }
            c.held_lo[c.held_n] = (uint16_t)(at & 0xFFFF);
            c.held_hi1[c.held_n] = (uint16_t)((at & 0xFFFF) + step - 1);
            c.held[c.held_n++] = info.page;
            g_holds++;
            c.page_lo = info.page < c.page_lo ? info.page : c.page_lo;
            c.page_hi = info.page > c.page_hi ? info.page : c.page_hi;
            here = (const uint8_t*)info.here;
        } else if (info.range_base && info.state == XL_MEM_AT_PRIVATE) {
            // Private memory is one stretch to its range's end: take it in one step.
            here = (const uint8_t*)(uintptr_t)at;
            const uint64_t to_end = (uint64_t)(uintptr_t)info.range_base + info.range_size - at;
            step = to_end < bytes - off ? to_end : bytes - off;
            c.unheld = true;
        } else if (info.range_base && info.state == XL_MEM_AT_ALIAS && info.page == ~0u) {
            // An alias of private memory: no page to hold; the snapshot (counted). TODO: the source range's release
            // does not wait for this read (the address map's work, design D7).
            xl_mem_info q;
            if (xl_mem_query((const void*)(uintptr_t)at, &q) && q.here) {
                here = (const uint8_t*)q.here;
                g_alias_unheld++;
                c.unheld = true;
            }
        } else if (off && t.cls == kClsCpu && info.range_base && info.state == XL_MEM_AT_NOTHING && (end & 0xFFFF) &&
                   (at & ~0xFFFFull) == ((end - 1) & ~0xFFFFull)) {
            // (audit X4C #13: only for a placed CPU-filled texture; a streamed one whose last page is not mapped YET
            // waits for it as for any page)
            zeros = true;   // rule (2) above: the never-mapped last page of a texture that ends inside it
        }
        if (!here && !zeros) {
            *missing = true;   // nothing there (yet): the record waits for MAPPED / ALIASED / WRITTEN
            g_missing_pages++;
            holds_release(c);
            return nullptr;
        }
        if (zeros) {
            runs[n++] = {nullptr, step};
            c.zero_tail = true;
        } else if (n && runs[n - 1].here && runs[n - 1].here + runs[n - 1].bytes == here) {
            runs[n - 1].bytes += step;
        } else {
            runs[n++] = {here, step};
        }
        off += step;
    }
    if (c.zero_tail) {
        g_tail_zero_reads++;
    }
    watch_begin(c, index, t.key);   // I10: armed before a byte is read
    // A texture in a pool whose home is video memory (xs_home.cpp, step B): read through the GPU into scratch, never
    // with plain CPU reads there (0.045 GiB/s). The hook for the texture code: home::in_bar / home::bar_read.
    const bool bar = runs[0].here && home::in_bar(runs[0].here);
    if (n == 1 && runs[0].here && !bar) {
        return runs[0].here;   // read in place; the holds go after the read (fill's caller)
    }
    if (!buffer_room(c.scratch, c.scratch_bytes, bytes)) {
        holds_release(c);
        return nullptr;
    }
    auto gather = [&] {
        uint64_t at = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (!runs[i].here) {
                memset(c.scratch + at, 0, runs[i].bytes);
            } else if (!(bar && home::bar_read(runs[i].here, runs[i].bytes, c.scratch + at))) {
                memcpy(c.scratch + at, runs[i].here, runs[i].bytes);
            }
            at += runs[i].bytes;
        }
    };
    const bool read = guarded(gather);
    holds_release(c);
    if (!read) {
        return nullptr;
    }
    g_gathered++;
    return c.scratch;
}

void plans_clear(PlanCache& pc) {
    for (uint32_t i = 0; i < kPlanSlots; i++) {
        if (pc.slots[i].plan) {
            detile::plan_free(pc.slots[i].plan);
        }
        pc.slots[i] = {};
    }
    mem::rows[mem::R_TABLES].grow(-(int64_t)pc.bytes);
    pc.n = 0;
    pc.bytes = 0;
}
const detile::Plan* plan_for(PlanCache& pc, const D3D12_RESOURCE_DESC* d, uint64_t* end) {
    *end = 0;
    if (!pc.slots) {
        pc.slots = (PlanSlot*)VirtualAlloc(nullptr, sizeof(PlanSlot) * kPlanSlots, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!pc.slots) {
            return nullptr;
        }
        mem::rows[mem::R_TABLES].grow((int64_t)(sizeof(PlanSlot) * kPlanSlots));
    }
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < sizeof *d; i++) {
        hash = (hash ^ ((const uint8_t*)d)[i]) * 0x100000001b3ull;
    }
    hash |= 1;
    uint32_t h = (uint32_t)(hash >> 40) & (kPlanSlots - 1);
    for (; pc.slots[h].hash; h = (h + 1) & (kPlanSlots - 1)) {
        if (pc.slots[h].hash == hash && !memcmp(&pc.slots[h].desc, d, sizeof *d)) {
            *end = pc.slots[h].end;
            return pc.slots[h].plan;   // null: refused before (the library copies it)
        }
    }
    if (pc.n >= kPlanSlots * 3 / 4 || pc.bytes > (32ull << 20)) {
        plans_clear(pc);
        g_plan_cache_cleared++;
        h = (uint32_t)(hash >> 40) & (kPlanSlots - 1);
    }
    char why[200];
    const uint64_t from = ticks();
    detile::Plan* plan = detile::plan_make(d, why, sizeof why);
    g_plan_ns += ns_since(from);
    if (plan) {
        g_plans_made++;
        pc.bytes += plan->bytes;
        mem::rows[mem::R_TABLES].grow((int64_t)plan->bytes);
        *end = texel_end(plan);
    } else {
        static std::atomic<long> said;
        if (said.fetch_add(1) < 16) {
            xl::log("d3d12_xs textures: no de-tiling plan for dimension %d, %llu x %u x %u, %u mips, format %u, layout %#x: %s "
                    "(the layout library copies it)", (int)d->Dimension, (uint64_t)d->Width, d->Height, d->DepthOrArraySize,
                    d->MipLevels, (unsigned)d->Format, (unsigned)d->Layout, why);
        }
        g_plans_refused++;
    }
    pc.slots[h] = {hash, *d, plan, *end};
    pc.n++;
    return plan;
}

// One texture into the reading thread's staging window from `*used` on; records its copies. kNoRoom: it did not fit
// (flush first); kTooLarge: larger than the whole window.
// The title's tiled texels are de-tiled straight into the staging buffer (write-combined: the copy walks the output
// in order, one pass, no copy in between) by a plan of xs_detile.cpp; a description without a plan goes through the
// layout library's CopyFromSubresource into cached memory first (its scattered writes would each be slow in
// write-combined memory), counted as a fallback.
enum Fill { kFilled, kNoRoom, kFailedFill, kMissingFill, kTooLarge };
Fill fill(ReadCtx& c, Texture& t, uint32_t index, uint64_t* used) {
    host::D3D12_RESOURCE_DESC d;
    host_desc_of(&t.desc, &d);
    d.Format = t.format;
    const UINT subresources = d.MipLevels * (d.Dimension == host::D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d.DepthOrArraySize);
    if (subresources > 512) {
        return kFailedFill;
    }
    host::D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[512];
    UINT rows[512];
    UINT64 row_bytes[512], total = 0;
    const uint64_t base = (*used + 511) & ~511ull;
    g_host.device->GetCopyableFootprints(&d, 0, subresources, base, layouts, rows, row_bytes, &total);
    if (total == UINT64_MAX) {
        return kFailedFill;
    }
    if (total > c.staging_hi - c.staging_lo) {
        g_too_large++;
        return kTooLarge;
    }
    if (base + total > c.staging_hi) {
        return kNoRoom;
    }
    uint64_t end = 0;
    const detile::Plan* plan = plan_for(c.plans, &t.desc, &end);
    // The plan must describe exactly the host's subresources, and each must fit the host's footprint.
    bool fits = plan && plan->mips * plan->slices == subresources && plan->size <= t.title_bytes;
    for (UINT s = 0; fits && s < subresources; s++) {
        const detile::Mip& q = plan->mip[s % plan->mips];
        fits = (uint64_t)q.w * plan->bpe <= row_bytes[s] && q.h <= rows[s] && q.d <= layouts[s].Footprint.Depth;
    }
    // With a plan only the bytes its copy reads are read (rule (1) above); the layout library reads the whole size.
    const uint64_t read_bytes = fits && end && end < t.title_bytes ? end : t.title_bytes;
    const uint64_t gathered_before = g_gathered.load();
    bool missing = false;
    const uint8_t* src = title_bytes(c, t, index, read_bytes, &missing);
    if (!src) {
        return missing ? kMissingFill : kFailedFill;
    }
    // From here on the pages are held (or gathered): every return lets them go.
    struct Unhold {
        ReadCtx& c;
        ~Unhold() { holds_release(c); }
    } unhold{c};
    if (g_probe && t.cls == kClsRaw) {   // XL_TEXTURE_PROBE (b): the hash of the bytes this upload reads
        uint64_t hash = 0;
        auto h = [&] { hash = probe_hash_bytes(src, read_bytes); };
        if (guarded(h)) {
            AcquireSRWLockExclusive(&g_probe_lock);
            g_probe_hash[index] = {t.key, hash, read_bytes};
            ReleaseSRWLockExclusive(&g_probe_lock);
            g_probe_hashed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    XGTextureAddressComputer* computer = fits ? nullptr : computer_for(&t.desc);
    census_add(t, fits ? plan : nullptr, computer, g_gathered.load() != gathered_before);
    const uint32_t mode = plan ? plan->mip[0].mode & 31 : 31;
    const uint64_t from = ticks();
    uint64_t texels = 0;
    if (fits) {
        auto copy = [&] {
            for (UINT s = 0; s < subresources; s++) {
                const host::D3D12_PLACED_SUBRESOURCE_FOOTPRINT& f = layouts[s];
                const uint32_t mip = s % plan->mips, slice = s / plan->mips;
                const detile::Mip& q = plan->mip[mip];
                detile::copy_rows(*plan, mip, slice, src, c.staging_cpu + f.Offset, f.Footprint.RowPitch,
                                  (uint64_t)f.Footprint.RowPitch * rows[s], 0, q.h * q.d);
                texels += (uint64_t)q.w * q.h * q.d * plan->bpe;
            }
        };
        if (!guarded(copy)) {
            return kFailedFill;
        }
    } else {
        g_fallbacks++;
        if (!computer) {
            return kFailedFill;
        }
        // The library's path: into cached memory, then streamed into staging.
        uint64_t biggest = 0;
        for (UINT s = 0; s < subresources; s++) {
            const uint64_t b = (uint64_t)layouts[s].Footprint.RowPitch * rows[s] * layouts[s].Footprint.Depth;
            biggest = b > biggest ? b : biggest;
        }
        uint8_t* scratch = buffer_room(c.fallback, c.fallback_bytes, biggest) ? c.fallback : nullptr;
        HRESULT hr = scratch ? S_OK : E_OUTOFMEMORY;
        for (UINT s = 0; s < subresources && SUCCEEDED(hr); s++) {
            const host::D3D12_PLACED_SUBRESOURCE_FOOTPRINT& f = layouts[s];
            auto copy = [&] { hr = computer->CopyFromSubresource(scratch, 0, s, 0, src, f.Footprint.RowPitch, f.Footprint.RowPitch * rows[s]); };
            if (!guarded(copy)) {
                hr = E_ABORT;
                break;
            }
            if (FAILED(hr)) {
                static std::atomic<long> said;
                if (said.fetch_add(1) < 8) {
                    xl::log("d3d12_xs textures: xg_xs CopyFromSubresource refused subresource %u of %llu x %u format %u: %#lx", s,
                            (uint64_t)t.desc.Width, t.desc.Height, (unsigned)t.desc.Format, hr);
                }
                break;
            }
            memcpy(c.staging_cpu + f.Offset, scratch, (size_t)f.Footprint.RowPitch * rows[s] * f.Footprint.Depth);
            texels += row_bytes[s] * rows[s] * f.Footprint.Depth;
        }
        computer->Release();
        if (FAILED(hr)) {
            return kFailedFill;
        }
    }
    const uint64_t ns = ns_since(from);
    g_detile_ns += ns;
    g_mode_bytes[fits ? 0 : 1][mode] += texels;
    g_mode_ns[fits ? 0 : 1][mode] += ns;
    for (UINT s = 0; s < subresources; s++) {
        host::D3D12_TEXTURE_COPY_LOCATION to{}, src_loc{};
        to.pResource = t.h;
        to.Type = host::D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.SubresourceIndex = s;
        src_loc.pResource = c.staging;
        src_loc.Type = host::D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src_loc.PlacedFootprint = layouts[s];
        c.list->CopyTextureRegion(&to, 0, 0, 0, &src_loc, nullptr);
    }
    *used = base + total;
    return kFilled;
}

// The worker runs below normal, but title threads wait for g_lock (views, copies, range releases) and for the
// worker's read of a range (texture_range_released): without priority inheritance a busy machine could starve it
// while it holds them (audit of af2b0a6, finding 4). So the worker takes g_lock at normal priority and drops back after
// (two system calls per hold, ~1 us; a handful of holds per upload), and a release that has to wait for the worker's
// read raises it to normal until the read is done.
thread_local bool t_worker;
std::atomic<uint64_t> g_worker_boosts, g_claim_yields, g_journal_midbatch;
void lock_x() {
    if (t_worker) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    }
    AcquireSRWLockExclusive(&g_lock);
}
void unlock_x() {
    ReleaseSRWLockExclusive(&g_lock);
    if (t_worker) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    }
}
// The title's bytes are read under an exception guard as the last line of defence (a private range released after the
// bounded wait below): a fault ends that one read (counted), not the process.
std::atomic<uint64_t> g_read_faults;
bool guarded_call(void (*fn)(void*), void* context) {
    __try {
        fn(context);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        g_read_faults++;
        return false;
    }
}
template <class F>
bool guarded(F& f) {
    return guarded_call([](void* c) { (*(F*)c)(); }, &f);
}

// The title bytes the worker is reading (one record's); a release of a range over them waits (texture_range_released).
uint64_t g_busy_from, g_busy_to;
std::atomic<bool> g_upload_stopped;   // the copy queue has not finished a batch: no upload until it has (g_stuck_value)
uint64_t g_stuck_value;               // the fence value of that batch
uint32_t g_stuck_n;                   // its records (g_done), published when it completes
uint32_t g_done[1024];
uint64_t g_done_key[1024];
std::atomic<uint64_t> g_stalls_recovered;
// XL_TEXTURE_TEST_STALL_MS=<n> (tests only): before the first upload batch our copy queue waits on a fence of ours that a
// CPU thread signals after n ms (bounded: the CPU always signals it), to exercise the flush timeout without a hung GPU.
host::ID3D12Fence* g_test_stall;
DWORD g_test_stall_ms;
std::atomic<bool> g_ready;            // start() made every object of the upload side
std::atomic<uint64_t> g_views_no_upload_side;
std::atomic<uint64_t> g_flush_timeouts;
CONDITION_VARIABLE g_busy_done = CONDITION_VARIABLE_INIT;
void not_busy() {
    lock_x();
    g_busy_from = g_busy_to = 0;
    unlock_x();
    WakeAllConditionVariable(&g_busy_done);
}

// Under g_lock: whether a change under a record's bytes sends it (back) to the queue: a host texture older than the
// title's bytes, a record waiting for its pages, or one whose last try failed (finding 6; a record without a layout never
// uploads).
bool retry_on_change(const Texture& t, uint64_t sequence = ~0ull) {
    // An entry numbered before the epoch read when the record's last read began describes a change that read saw.
    return t.live && t.title_bytes && t.state != kQueued && t.state != kSyncing && sequence >= t.read_epoch &&
           ((t.h && (t.state == kCurrent || t.state == kDirty || t.state == kStale)) || t.state == kWaiting || t.state == kFailed);
}
// Section 16 D24.3: a record is read again only when it is used: shown by a live slot (or an untracked copy), or viewed
// or copied since its bytes changed. Before, every record with a slot in its list (also slots the title had written
// over long ago) or viewed within 120 frames was uploaded again at every write: 3.5 bytes uploaded per byte streamed
// (16.1 T4) and the X4 run's 10 GiB of uploads during the world's loading. A record not wanted now stays kStale and is
// read when it is viewed again (texture_view, a tracked copy).
bool shown_now(const Texture& t);
bool wanted(const Texture& t) { return t.pinned || t.view_seq > t.stale_seq || shown_now(t); }

bool superseded_now(uint32_t a);
void end_superseded(uint32_t a, const Texture& B);
std::atomic<uint64_t> g_marked_stale, g_marked_exact, g_orphans_at_write, g_orphan_write_bytes, g_stale_shown,
    g_superseded, g_superseded_shown, g_superseded_bytes, g_overlap_live, g_twins, g_parked, g_park_timeouts,
    g_paced, g_pagelist_bytes, g_written_bytes, g_compact_moves, g_compact_bytes, g_compact_ns, g_compact_pinned,
    g_compact_blocks, g_compact_no_room, g_compact_empty_retire, g_compact_empty_restore;
bool g_supersede_on = true;   // XL_TEXTURE_SUPERSEDE=0: D24.4 off (the control of xstest --supersede)
bool g_pending_on = true;     // XL_TEXTURE_PENDING=0: uploads do not wait for DirectStorage requests (the control)

// Under g_lock and g_drop_lock: the journal entry `seq` wrote bytes under record i (`exact`: its extent is the bytes
// written, else whole pages: MAPPED, ALIASED, COMMITTED, entries without an extent).
void mark_written(uint32_t i, uint64_t seq, bool exact) {
    if (!tex_live(i)) {
        return;
    }
    Texture& t = g_tex[i];
    if (!t.live) {
        return;
    }
    if (t.state == kSyncing) {
        if (seq >= t.read_epoch) {
            t.dirty_seq = seq > t.dirty_seq ? seq : t.dirty_seq;   // the sync read decides
        }
        return;
    }
    if (t.state == kQueued || seq < t.read_epoch) {
        return;   // its read is still to come (the worker reads after this entry), or its last read saw the write
    }
    t.stale_seq = seq > t.stale_seq ? seq : t.stale_seq;
    if (exact) {
        t.exact_seq = seq > t.exact_seq ? seq : t.exact_seq;
        g_marked_exact++;
        if (superseded_now(i)) {
            return;   // D24.4 in the other order: B's upload read these bytes before this entry was read
        }
    }
    if (t.state == kWaiting || t.state == kFailed) {
        if (g_records_old) {
            if (retry_on_change(t, seq) && (t.view_seq > t.stale_seq || t.pinned || shown_now(t) ||
                                            !orphaned(t, (uint32_t)counters.frames.load()))) {
                g_failed_retried += t.state == kFailed;
                enqueue(i);
            }
            return;
        }
        prune_record_slots(t, g_slots_swept);
        if (!t.h && !t.slots_n && !t.pinned && !t.lent && !t.moving) {
            record_free(i);
            g_orphan_records++;
            return;
        }
        if (retry_on_change(t, seq) && (t.view_seq > t.stale_seq || t.pinned || t.slots_n || t.lent)) {
            g_failed_retried += t.state == kFailed;
            enqueue(i);
        }
        return;
    }
    if (!t.h && !t.pinned && !t.lent && !t.moving && !shown_now(t) &&
        (!g_records_old || (t.demoted && orphaned(t, (uint32_t)counters.frames.load())))) {
        slots_free(t);
        record_free(i);
        return;
    }
    if (!t.h || (t.state != kCurrent && t.state != kDirty && t.state != kStale)) {
        return;
    }
    // D24.5: a record no descriptor shows, not viewed or copied for kOrphanFrames, ends at the first write over its bytes
    // (its bytes have a new owner; no upload, no read back).
    if (g_sweep_on && !t.pinned && !t.moving && !shown_now(t) && orphaned(t, (uint32_t)counters.frames.load())) {
        g_orphans_at_write++;
        g_orphan_write_bytes += t.host_bytes;
        g_orphans_dropped++;
        g_orphan_bytes += t.host_bytes;
        drop_host(i);
        record_free(i);
        return;
    }
    if (t.state != kStale) {
        t.state = kStale;
        t.stale_ticks = ticks();
        g_marked_stale++;
    }
    if (t.pinned || shown_now(t)) {
        g_stale_shown++;
        g_journal_hits++;
        g_reuploads++;
        enqueue(i);   // read once, when no request is pending on its pages (the worker's pick)
    }
}

// Under g_lock: whether a DirectStorage request is pending on a page under the record (xcrdapi counts from Submit to
// done): then its upload waits (D24.3), so a texture written by several requests is read once, after the last.
bool pages_pending(const Texture& t) {
    for (uint64_t off = 0; off < t.title_bytes; off += 0x10000 - ((t.address + off) & 0xFFFF)) {
        xl_mem_info info;
        uint16_t pending = 0;
        if (xl_mem_query((const void*)(uintptr_t)(t.address + off), &info) && info.page != ~0u &&
            xl_mem_page_state(info.page, nullptr, &pending) && pending) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------------------------------------------
// X4 C2 (design 15.2, 15.4, D19-D21): the sync thread's state. Declared here: the journal and the worker use it.
// ---------------------------------------------------------------------------------------------------------------
SRWLOCK g_copy_lock = SRWLOCK_INIT;     // leaf: ExecuteCommandLists + Signal pairs on our copy queue (worker, sync)
HANDLE g_sync_thread, g_sync_event;
std::atomic<uint64_t> g_sync_done, g_sync_seen, g_sync_wanted;
std::atomic<bool> g_sync_ready;
uint64_t g_sync_queued;                 // the highest ticket value a signal was asked for (GPU or CPU; g_copy_lock)
uint64_t g_sync_forced;                 // the last value the watchdog signalled from the CPU (D21's bound; g_copy_lock)
host::ID3D12Fence* g_sync_sig_fence;    // counts the GPU signals of the ticket fence (audit X4C #5; g_copy_lock)
uint64_t g_sync_gpu_sigs;               // ... asked so far (g_copy_lock)
uint64_t g_sync_wait_ms = 100;          // XL_SYNC_WAIT_MS
DWORD g_sync_test_stall_ms;             // XL_SYNC_TEST_STALL_MS (tests): the first round sleeps before its signal
DWORD g_sync_test_hold_ms;              // XL_SYNC_TEST_HOLD_MS (tests): the first round sleeps before it reads its ticket
bool g_sync_point_all;                  // XL_SYNC_POINT_ALL=1: every ticket's point is waited for (before audit X4C #4)
bool g_watchdog_on = true;              // XL_SYNC_WATCHDOG=0: D21's bound on the upload worker again (before audit X4C #5)
DWORD g_test_busy_ms;                   // XL_TEXTURE_TEST_BUSY_MS (tests): the worker sleeps once while a ticket is out
struct Ticket { host::ID3D12Fence* progress; uint64_t point, point_ticket, ticks; };
const uint32_t kTickets = 64;
Ticket g_tickets[kTickets];
SRWLOCK g_ticket_lock = SRWLOCK_INIT;   // leaf
uint32_t* g_dirty;                      // records marked kDirty since the last round (under g_lock; t.in_dirty)
uint32_t g_dirty_n;
uint64_t g_sbusy_from, g_sbusy_to;      // the bytes the sync thread is reading (a range release waits for them)
std::atomic<uint64_t> g_sync_rounds, g_sync_empty_rounds, g_sync_tickets, g_sync_gpu_waits, g_sync_records,
    g_sync_bytes, g_sync_fallback, g_sync_forced_n, g_sync_point_waits, g_sync_point_late, g_sync_lapped,
    g_sync_point_skipped, g_sync_unpublished, g_sync_tick_drains, g_sync_tick_marked,
    g_sync_tickets_lost, g_sync_other_queues, g_sync_round_ns, g_sync_deferred;
// Latencies (ticket asked -> its signal asked) and the submitting thread's cost of a ticket, in ns: rings of the last
// 4,096 for the percentiles at the end (written by one thread each: the sync thread; the ticket's thread under
// g_ticket_lock).
const uint32_t kLat = 4096;
uint64_t g_lat_ring[kLat], g_cost_ring[kLat];
std::atomic<uint64_t> g_lat_n, g_cost_n;

// Under g_lock: the record waits for the next sync round (it was marked kDirty).
void dirty_push(uint32_t i) {
    Texture& t = g_tex[i];
    if (t.in_dirty) {
        return;
    }
    if (!g_dirty || g_dirty_n >= g_records_max) {
        // (audit X4C #14: never silent) the record stays kDirty; a view or a tracked copy pushes it again
        if (g_dirty_list_full++ == 0) {
            xl::log("d3d12_xs textures: sync: the dirty list is FULL (%u records): a written record waits for its next view",
                    g_dirty_n);
        }
        return;
    }
    g_dirty[g_dirty_n++] = i;
    t.in_dirty = true;
}
// Under g_lock: an XL_MEM_CPU_DIRTY entry (the title's CPU began to write watched page `page`): every record whose
// nodes name the page learns it (dirty_seq; a read in progress checks it when it ends); a current one that read the
// page before the write is marked: kDirty for the sync thread (C2), or straight back to the worker's queue (C1 alone).
// Audit X4C #6: the sync thread acts on CPU-filled records (kClsCpu), the upload worker on the others; both learn
// dirty_seq for every record (I12 at the end of whichever read is in progress). XL_SYNC_SELECT=shown: the sync thread
// takes every class as before the audit. Without the sync thread (C1 alone) the worker takes all.
bool sync_takes(const Texture& t) { return g_sync_on && (t.cls == kClsCpu || g_select_shown); }
void cpu_written(uint32_t i, uint64_t sequence, bool may_end = true);
uint32_t cpu_dirty(uint64_t sequence, uint32_t page, bool by_sync) {
    g_cpu_dirty_entries += by_sync || !g_sync_on;
    uint32_t marked_shown = 0;
    const uint32_t* head = page_head(page, false);
    for (uint32_t k = head ? *head : 0; k; k = g_nodes[k].next_page) {
        const uint32_t i = g_nodes[k].record;
        if (!tex_live(i)) {   // a read context's node may still name a freed (and decommitted) record
            continue;
        }
        Texture& t = g_tex[i];
        if (!t.live) {
            continue;
        }
        t.dirty_seq = sequence > t.dirty_seq ? sequence : t.dirty_seq;
        if (sequence < t.read_epoch || t.state != kCurrent || !t.h || sync_takes(t) != by_sync) {
            continue;   // a read that began after the write, or one in progress (it checks dirty_seq at its end)
        }
        g_cpu_dirty_marked++;
        g_cls_hits[t.cls < 3 ? t.cls : 0]++;
        g_cls_old_hits[t.cls < 3 ? t.cls : 0] += counters.frames.load() - t.up_frame > 120;
        const bool shown = t.cls == kClsCpu && shown_now(t);
        cpu_written(i, sequence, !by_sync);   // (the sync thread holds no g_drop_lock: it only marks kDirty)
        marked_shown += shown;
    }
    return marked_shown;
}
// Under g_lock (and g_drop_lock for the worker): a CPU write made record i older than the title's bytes (it was
// kCurrent, or its read just ended with a write in it). By class (#6).
// `may_end`: the caller holds g_drop_lock too (the journal), so an orphan may end here.
void cpu_written(uint32_t i, uint64_t sequence, bool may_end) {
    Texture& t = g_tex[i];
    if (sync_takes(t)) {
        t.state = kDirty;   // costs nothing until it is shown (texture_view / a copy / a round pushes it)
        t.dirty_ticks = ticks();
        dirty_push(i);
        return;
    }
    if (!g_sync_on) {
        if (retry_on_change(t, sequence)) {
            g_cpu_reuploads++;
            enqueue(i);   // C1: correct, unordered (a frame late)
        }
        return;
    }
    // D24.5 as for a layer write: a record no descriptor shows, not viewed for the grace, ends (its memory has a new
    // owner; no upload).
    if (may_end && g_sweep_on && !t.pinned && !t.moving && !shown_now(t) && orphaned(t, (uint32_t)counters.frames.load())) {
        g_orphans_at_write++;
        g_orphan_write_bytes += t.host_bytes;
        g_orphans_dropped++;
        g_orphan_bytes += t.host_bytes;
        drop_host(i);
        record_free(i);
        return;
    }
    t.state = kStale;
    t.stale_seq = sequence > t.stale_seq ? sequence : t.stale_seq;
    t.stale_ticks = ticks();
    g_marked_stale++;
    if (t.cls == kClsStreamed) {
        if (t.view_seq > sequence) {
            // declared again after the write (before this entry was read): the title says it is a texture there now
            g_census_update++;
            enqueue(i);
            return;
        }
        // D24.2: not read again for a live slot alone; the valve looks at it after 30 frames (or 1 s) if it is shown
        t.cpu_stale = true;
        t.cstale_frame = (uint32_t)counters.frames.load();
        t.cstale_ticks = ticks();
        g_streamed_stale++;
        if (shown_now(t)) {
            cstale_push(i);
        }
        return;
    }
    // kClsRaw: read again by the worker when it is used (D24.3), unordered, paced; its read arms the pages again
    static std::atomic<long> said;
    if (!t.uploads_said && said.fetch_add(1) < 16) {
        t.uploads_said = true;
        xl::log("d3d12_xs textures X4: the title's CPU rewrites a raw texture (read again by the worker): %#llx %llu x %u x "
                "%u, %u mips, format %u, %llu bytes", t.address, (uint64_t)t.desc.Width, t.desc.Height,
                t.desc.DepthOrArraySize, t.desc.MipLevels, (unsigned)t.desc.Format, t.title_bytes);
    }
    if (wanted(t)) {
        g_raw_reuploads++;
        g_raw_reupload_bytes += t.host_bytes;
        g_cpu_reuploads++;
        enqueue(i);
    }
}

// Under g_lock and g_drop_lock: one journal entry (the upload worker's; XL_MEM_CPU_DIRTY is the sync thread's when it
// runs). Section 16 (S2): entries find their records through the page chains (pages written by number, with the
// write's byte extent: only records whose bytes it overlaps) or the address index (entries by address); no walk of
// every record, no upload at the write (mark_written).
uint32_t g_hits[16384];
void journal_entry(const xl_mem_change& c) {
    if (c.what == XL_MEM_CPU_DIRTY) {
        if (!g_select_shown || !g_sync_on) {
            cpu_dirty(c.sequence, c.page, false);   // the classes the sync thread does not take (#6)
        }
        return;
    }
    uint32_t n = 0;
    if (c.what == XL_MEM_PAGES_WRITTEN) {
        if (c.page == ~0u || !c.count) {
            return;
        }
        const uint64_t ext = (uint64_t)(uintptr_t)c.address;
        const uint32_t lo0 = ext ? (uint32_t)(ext & 0xFFFFFFFFu) : 0, end_last = ext ? (uint32_t)(ext >> 32) : 65536;
        g_pagelist_bytes += c.count * 65536 - lo0 - (65536 - end_last);
        const uint32_t stamp = ++g_visit ? g_visit : ++g_visit;
        for (uint64_t p = 0; p < c.count; p++) {
            const uint32_t lo = p == 0 ? lo0 : 0, end = p + 1 == c.count ? end_last : 65536;
            const uint32_t* head = page_head(c.page + (uint32_t)p, false);
            for (uint32_t k = head ? *head : 0; k && n < 16384; k = g_nodes[k].next_page) {
                const PageNode& node = g_nodes[k];
                if (tex_live(node.record) && node.lo < end && lo <= node.hi1 &&
                    g_tex[node.record].visit != stamp) {   // the bytes overlap (a freed record's chunk may be decommitted)
                    g_tex[node.record].visit = stamp;
                    g_hits[n++] = node.record;
                }
            }
        }
        g_pages_written_hits += n;
        for (uint32_t i = 0; i < n; i++) {
            if (!tex_live(g_hits[i])) continue;
            if (g_tex[g_hits[i]].cls == kClsRaw) {
                g_tex[g_hits[i]].cls = kClsStreamed;   // its bytes came through the layer (#6)
            }
            mark_written(g_hits[i], c.sequence, true);
        }
        return;
    }
    if (!c.address || (c.what != XL_MEM_WRITTEN && c.what != XL_MEM_MAPPED && c.what != XL_MEM_ALIASED &&
                       c.what != XL_MEM_COMMITTED && c.what != XL_MEM_UNMAPPED && c.what != XL_MEM_RELEASED)) {
        return;
    }
    const uint64_t a = (uint64_t)(uintptr_t)c.address;
    const uint64_t e = a + (c.what == XL_MEM_WRITTEN ? c.count : c.count << 16);
    if (c.what == XL_MEM_WRITTEN) {
        g_written_bytes += c.count;
    }
    records_over(a, e, [&](uint32_t i) {
        if (n < 16384) {
            g_hits[n++] = i;
        }
    });
    for (uint32_t h = 0; h < n; h++) {
        const uint32_t k = g_hits[h];
        if (!tex_live(k)) continue;
        Texture& t = g_tex[k];
        if (c.what == XL_MEM_UNMAPPED || c.what == XL_MEM_RELEASED) {
            // The bytes under textures went away: their host textures go (viewed again later, uploaded again).
            if (g_records_old) {
                if (t.live && t.h && t.state != kQueued && t.state != kSyncing && !t.moving) {
                    if (t.pinned) {
                        t.state = kWaiting;
                        g_pinned_unmapped_kept++;
                        continue;
                    }
                    drop_host(k);
                    g_dropped_unmapped++;
                }
                continue;
            }
            if (!t.live || t.state == kSyncing || t.moving) {
                continue;
            }
            if (t.h) {
                if (t.pinned) {
                    // An untracked copy shows its host texture: it stays (stale bytes, a valid resource) and is
                    // uploaded again when pages are there again (finding 2).
                    t.state = kWaiting;
                    g_pinned_unmapped_kept++;
                    continue;
                }
                drop_host(k);
                record_free(k);
                g_dropped_unmapped++;
            } else if (idle_without_host(t)) {
                prune_record_slots(t, g_slots_swept);
                if (c.what == XL_MEM_RELEASED || !t.slots_n) {
                    for (uint32_t s = t.slot_list; s; s = g_slots[s].next) {
                        slot_write(s, nullptr, nullptr, false);
                    }
                    slots_free(t);
                    record_free(k);
                    g_orphan_records++;
                }
            }
            continue;
        }
        if (c.what == XL_MEM_WRITTEN && t.cls == kClsRaw) {
            t.cls = kClsStreamed;   // its bytes came through the layer (#6)
        }
        // A first mapping of a view still waiting for its pages is not an exact overwrite: it must not let an overlapping
        // record viewed later supersede (end) this one while its descriptors are live (review of branch records, #3).
        const bool exact = c.what == XL_MEM_WRITTEN ||
                           (!g_records_old && (c.what == XL_MEM_MAPPED || c.what == XL_MEM_ALIASED) && t.state != kWaiting);
        mark_written(k, c.sequence, exact);
    }
}

// D21's bound, checked by the upload worker every few ms: a ticket the sync thread has not signalled within
// XL_SYNC_WAIT_MS is signalled from the CPU (a late texture, counted and said, instead of a hung queue). Only when every
// signal of the ticket fence asked of the GPU so far has run, so that no lower value can land after the CPU's (the sync
// thread signals max(ticket, forced) from then on).
// Audit X4C #5 (b): the bound is a watchdog thread of its own at normal priority ("xs ticket watchdog"), asleep unless a
// ticket is outstanding (woken by every ticket); before, the check ran between the upload worker's batches on a
// below-normal thread that blocked for seconds (flushes, drains, journal walks): p99 2.6 s in the user's run.
HANDLE g_watchdog_event;
uint64_t g_ask_ticks[64];   // when each ticket (by value % 64) was asked (under g_ticket_lock)
std::atomic<uint64_t> g_sync_force_refused;
void sync_force() {
    AcquireSRWLockExclusive(&g_copy_lock);
    const uint64_t now_done = g_sync_fence->GetCompletedValue(), want = g_sync_asked.load(std::memory_order_acquire);
    bool forced = false;
    if (want > now_done && g_sync_sig_fence->GetCompletedValue() >= g_sync_gpu_sigs) {
        g_sync_fence->Signal(want);
        XS_PROBE("texture: ticket fence CPU Signal (forced)", want, now_done);
        g_sync_forced = want;
        g_sync_queued = want > g_sync_queued ? want : g_sync_queued;
        forced = true;
    } else if (want > now_done) {
        g_sync_force_refused++;   // a GPU signal is still queued: it lands first (then the fence is looked at again)
    }
    ReleaseSRWLockExclusive(&g_copy_lock);
    if (forced) {
        const uint64_t n = ++g_sync_forced_n;
        if (n <= 8) {
            xl::log("d3d12_xs textures: sync: ticket %llu not signalled by the sync thread within %llu ms: signalled from "
                    "the CPU (textures of that submission are late; forced %llu times)", want, g_sync_wait_ms, n);
        }
    }
}
// XL_SYNC_WATCHDOG=0 (the control of xstest --x4fix watchdog): the check between the upload worker's batches, as before.
void sync_force_on_worker() {
    static uint64_t target, since;
    const uint64_t asked = g_sync_asked.load(std::memory_order_acquire), done = g_sync_fence->GetCompletedValue();
    if (done >= target || !since) {
        target = asked;
        since = ticks();
        return;
    }
    if (ns_since(since) >= g_sync_wait_ms * 1000000ull) {
        sync_force();
        target = g_sync_asked.load();
        since = ticks();
    }
}
DWORD WINAPI watchdog_main(void*) {
    if (!g_watchdog_on) {
        return 0;
    }
    HANDLE fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (;;) {
        WaitForSingleObject(g_watchdog_event, INFINITE);
        for (;;) {
            const uint64_t asked = g_sync_asked.load(std::memory_order_acquire), done = g_sync_fence->GetCompletedValue();
            if (done >= asked || done == UINT64_MAX) {
                break;
            }
            AcquireSRWLockShared(&g_ticket_lock);
            const uint64_t oldest = g_ask_ticks[(done + 1) % 64];   // (overwritten after 64 more tickets: a later time)
            ReleaseSRWLockShared(&g_ticket_lock);
            const uint64_t waited_ms = ns_since(oldest) / 1000000ull;
            if (waited_ms >= g_sync_wait_ms) {
                sync_force();
                if (g_sync_fence->GetCompletedValue() <= done) {
                    Sleep(1);   // a GPU signal is still queued (or the device is gone): look again shortly
                }
                continue;
            }
            g_sync_fence->SetEventOnCompletion(done + 1, fence_event);
            WaitForSingleObject(fence_event, (DWORD)(g_sync_wait_ms - waited_ms) + 1);
        }
    }
}

// Section 16 D24.4, supersede. Under g_lock and g_drop_lock, when record B's upload is complete: every other record A
// whose bytes intersect B's (in the page chains, byte ranges per page) and that has A.view_seq <= A.exact_seq <
// B.view_seq ends: A's own bytes were written (an exact extent), the title declared B over them since, and it has not
// declared A again: no valid program samples A. Slots null, host texture released (deferred), nothing read back.
// Records viewed after the write stay (overlap_live: sub-views, twins in other families). XL_TEXTURE_SUPERSEDE=0 off.
// Records ended with a live slot (stale descriptors the title still has) are counted and the first 32 said.
std::atomic<long> g_supersede_said;
void supersede(uint32_t b) {
    if (!tex_live(b)) {
        return;
    }
    Texture& B = g_tex[b];
    if (!g_supersede_on || !B.live || (g_records_old && !B.head)) {
        return;
    }
    uint32_t victims[256], nv = 0;
    const uint32_t stamp = ++g_visit ? g_visit : ++g_visit;
    B.visit = stamp;
    for (uint32_t k = B.head; k; k = g_nodes[k].next_rec) {
        const PageNode& mine = g_nodes[k];
        const uint32_t* head = page_head(mine.page & kNodePage, false);
        for (uint32_t j = head ? *head : 0; j; j = g_nodes[j].next_page) {
            const PageNode& other = g_nodes[j];
            if (!tex_live(other.record)) continue;
            Texture& A = g_tex[other.record];
            if (A.visit == stamp || other.lo > mine.hi1 || mine.lo > other.hi1) {
                continue;
            }
            A.visit = stamp;
            if (!A.live || A.state == kSyncing || A.moving ||
                (A.state == kQueued && !A.h && !A.in_queue && !A.parked)) {
                continue;
            }
            if (A.exact_seq && A.view_seq <= A.exact_seq && A.exact_seq < B.view_seq) {
                if (nv < 256) {
                    victims[nv++] = other.record;
                }
            } else {
                g_overlap_live++;
            }
        }
    }
    if (!g_records_old && B.title_bytes) {
        records_over(
            B.address, B.address + B.title_bytes,
            [&](uint32_t idx) {
                Texture& A = g_tex[idx];
                if (!A.live || A.state == kSyncing || A.moving ||
                    (A.state == kQueued && !A.h && !A.in_queue && !A.parked)) {
                    return;
                }
                if (A.exact_seq && A.view_seq <= A.exact_seq && A.exact_seq < B.view_seq) {
                    if (nv < 256) {
                        victims[nv++] = idx;
                    }
                } else {
                    g_overlap_live++;
                }
            },
            stamp);
    }
    const Texture snap = B;
    for (uint32_t v = 0; v < nv; v++) {
        if (tex_live(victims[v])) {
            end_superseded(victims[v], snap);
        }
    }
}
void end_superseded(uint32_t a, const Texture& B) {
    {
        Texture& A = g_tex[a];
        const bool shown = shown_now(A);
        g_superseded++;
        g_superseded_bytes += A.host_bytes;
        if (shown) {
            g_superseded_shown++;
            if (g_supersede_said.fetch_add(1) < 32) {
                xl::log("d3d12_xs textures: superseded a texture a descriptor still shows: %#llx %llu x %u x %u, %u mips, "
                        "format %u (viewed at %llu, written at %llu) by %#llx %llu x %u x %u, %u mips, format %u (viewed at %llu)",
                        A.address, (uint64_t)A.desc.Width, A.desc.Height, A.desc.DepthOrArraySize, A.desc.MipLevels,
                        (unsigned)A.desc.Format, A.view_seq, A.exact_seq, B.address, (uint64_t)B.desc.Width, B.desc.Height,
                        B.desc.DepthOrArraySize, B.desc.MipLevels, (unsigned)B.desc.Format, B.view_seq);
            }
        }
        if (A.h && A.pinned) {
            keep_pinned(a);
        } else if (A.h) {
            drop_host(a);
        } else {
            for (uint32_t s = A.slot_list; s; s = g_slots[s].next) {
                slot_write(s, nullptr, nullptr, false);
            }
            slots_free(A);
        }
        record_free(a);
    }
}

// The same rule from A's side, when the write's entry is read AFTER B's upload completed (the worker reads the journal
// between batches: B viewed right after the write can be uploaded first). B must be current and must have read its
// bytes after the write (read_epoch > A.exact_seq). Under g_lock and g_drop_lock.
void end_superseded(uint32_t a, const Texture& B);
bool superseded_now(uint32_t a) {
    if (!tex_live(a)) {
        return false;
    }
    Texture& A = g_tex[a];
    if (!g_supersede_on || !A.live || (g_records_old && !A.head) || !A.exact_seq || A.view_seq > A.exact_seq ||
        A.state == kSyncing || A.moving || (A.state == kQueued && !A.h && !A.in_queue && !A.parked)) {
        return false;
    }
    for (uint32_t k = A.head; k; k = g_nodes[k].next_rec) {
        const PageNode& mine = g_nodes[k];
        const uint32_t* head = page_head(mine.page & kNodePage, false);
        for (uint32_t j = head ? *head : 0; j; j = g_nodes[j].next_page) {
            const PageNode& other = g_nodes[j];
            if (!tex_live(other.record)) continue;
            const Texture& B = g_tex[other.record];
            if (other.record == a || other.lo > mine.hi1 || mine.lo > other.hi1 || !B.live || B.state != kCurrent || !B.shown) {
                continue;
            }
            if (B.read_epoch > A.exact_seq && B.view_seq > A.exact_seq) {
                const Texture snap = B;
                end_superseded(a, snap);
                return true;
            }
        }
    }
    if (!g_records_old && A.title_bytes) {
        uint32_t winner = 0;
        records_over(A.address, A.address + A.title_bytes, [&](uint32_t idx) {
            if (winner || idx == a) return;
            const Texture& B = g_tex[idx];
            if (B.live && B.state == kCurrent && B.shown && B.read_epoch > A.exact_seq && B.view_seq > A.exact_seq) {
                winner = idx;
            }
        });
        if (winner && tex_live(winner)) {
            const Texture snap = g_tex[winner];
            end_superseded(a, snap);
            return true;
        }
    }
    return false;
}

// Write -> current latency (S0): from the journal entry that made a shown record stale to its upload being complete.
const uint32_t kW2c = 4096;
uint64_t g_w2c_ring[kW2c];
std::atomic<uint64_t> g_w2c_n;

// Section 16 D25.4: uploads are paced, at most XL_TEXTURE_PACE_MB (64) of copies per present (or per 33 ms without
// presents: the tests), shown records first (16.1 T4: 245 MiB in one frame).
uint64_t g_pace_limit = 64ull << 20;
std::atomic<uint64_t> g_pace_used;
uint64_t g_pace_at;
// D25.3: compaction, at most XL_VRAM_COMPACT_MB (16) per present (or per 33 ms), while holes pass 15 % of the texture
// blocks. XL_VRAM_COMPACT=0 off, =hold paused (read every 100 ms: the tests).
bool g_compact_on = true;
uint64_t g_compact_limit = 16ull << 20;
std::atomic<uint64_t> g_compact_used;
uint32_t g_evac = ~0u;
uint8_t g_noevac[vram::kMaxBlocksPublic];   // blocks whose remaining records are all pinned: never evacuated again
void budgets_refill() {
    g_pace_used.store(0);
    g_compact_used.store(0);
    g_pace_at = ticks();
}

// One step of compaction (the upload worker, between upload batches; the copy list is open and empty): records of the
// block under evacuation get a new place (best fit elsewhere), a VRAM -> VRAM copy on our copy queue, then, under the
// locks, their slots are rewritten (slot_write: a title write always wins) and the old place is freed after the frame
// in which the slots changed is retired and our copy is done (defer_release). Pinned records (copies we could not
// track) are not moved; a block of only those is left alone for good. A record that changed meanwhile keeps its place.
bool compact_flush(uint64_t value, HANDLE event);
void compact_step(HANDLE event) {
    if (!g_compact_on || g_compact_used.load() >= g_compact_limit) {
        return;
    }
    static uint64_t hold_checked;
    static bool hold;
    if (ns_since(hold_checked) > 100000000ull) {
        wchar_t v[8] = {};
        hold = GetEnvironmentVariableW(L"XL_VRAM_COMPACT", v, 8) && v[0] == L'h';
        hold_checked = ticks();
    }
    if (hold) {
        return;
    }
    if (g_evac == ~0u) {
        // Blocks without records hold only places waiting for the GPU (deferred): they empty by themselves.
        static uint8_t skip[vram::kMaxBlocksPublic];
        lock_x();
        for (uint32_t b = 0; b < vram::kMaxBlocksPublic; b++) {
            skip[b] = g_noevac[b] || !g_blk_head[b];
        }
        unlock_x();
        // 12 %: D25.3 says 15 % of the block bytes, which allows 1.18 x the placed bytes; 16.7's check is 1.15 x.
        g_evac = vram::evacuate_pick(12, skip);
        if (g_evac == ~0u) {
            return;
        }
        g_compact_blocks++;
    }
    struct Move {
        uint32_t i;
        uint64_t key, bytes, prior_ready;
        host::ID3D12Resource *old, *nh;
        vram::Place op, np;
        D3D12_RESOURCE_DESC desc;
        host::DXGI_FORMAT format;
    };
    static Move moves[256];
    uint32_t n = 0, any = 0, unpinned = 0;
    bool complete_scan = true;
    uint64_t room = g_compact_limit - g_compact_used.load();
    AcquireSRWLockExclusive(&g_drop_lock);
    lock_x();
    const uint64_t value = g_submitted.load() + 1;   // the value this step's copies will signal (only this worker counts)
    uint32_t i = g_blk_head[g_evac];
    for (; i && n < 256; i = g_tex[i].blk_next) {
        Texture& t = g_tex[i];
        any++;
        if (t.pinned) {
            complete_scan = false; // eligibility may change even without a texture placement
            g_compact_pinned++;
            continue;
        }
        unpinned++;
        if (!t.h || !t.shown || t.moving || t.state == kQueued || t.state == kSyncing || t.state == kDirty) {
            complete_scan = false;
            continue;
        }
        if (n && t.host_bytes > room) {
            complete_scan = false;
            break;
        }
        t.moving = true;
        const uint64_t prior_ready = t.ready;
        t.ready = value > t.ready ? value : t.ready;   // a drop meanwhile waits for this copy (defer_release)
        t.h->AddRef();
        moves[n++] = {i, t.key, t.host_bytes, prior_ready, t.h, nullptr, t.place, {}, t.desc, t.format};
        room -= t.host_bytes < room ? t.host_bytes : room;
    }
    if (i) complete_scan = false;
    unlock_x();
    ReleaseSRWLockExclusive(&g_drop_lock);
    if (!any || (!unpinned && any)) {
        if (any) {
            g_noevac[g_evac] = 1;   // only pinned records left
        }
        vram::evacuate_end();   // empty of records: its last places are freed by the deferred list, then it goes back
        g_evac = ~0u;
        return;
    }
    const uint64_t from = ticks();
    uint32_t copies = 0;
    bool no_fit_only = true;
    for (uint32_t m = 0; m < n; m++) {
        Move& mv = moves[m];
        host::D3D12_RESOURCE_DESC d;
        host_desc_of(&mv.desc, &d);
        d.Format = mv.format;
        d.Alignment = 4096;
        host::D3D12_RESOURCE_ALLOCATION_INFO info = g_host.device->GetResourceAllocationInfo(0, 1, &d);
        if (info.SizeInBytes == UINT64_MAX) {
            d.Alignment = 0;
            info = g_host.device->GetResourceAllocationInfo(0, 1, &d);
        }
        host::ID3D12Heap* heap = nullptr;
        uint64_t offset = 0;
        if (info.SizeInBytes == UINT64_MAX) { no_fit_only = false; g_compact_no_room++; continue; }
        const HRESULT placed = vram::place_texture(info.SizeInBytes, info.Alignment, 0, false, &mv.np, &heap, &offset, true);
        if (FAILED(placed)) { no_fit_only &= placed == E_OUTOFMEMORY; g_compact_no_room++; continue; }
        no_fit_only = false;
        if (FAILED(g_host.device->CreatePlacedResource(heap, offset, &d, host::D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                       __uuidof(host::ID3D12Resource), (void**)&mv.nh))) {
            vram::release(mv.np);
            mv.nh = nullptr;
            continue;
        }
        g_copy_list->CopyResource(mv.nh, mv.old);
        copies++;
    }
    const bool done = copies ? compact_flush(value, event) : true;
    if (!copies && n) {
        vram::evacuate_end(no_fit_only && complete_scan);   // exact no-fit: another candidate, until layout changes
        g_evac = ~0u;
    }
    AcquireSRWLockExclusive(&g_drop_lock);
    lock_x();
    uint64_t moved = 0;
    uint32_t restored = 0;
    bool retire_empty = false;
    for (uint32_t m = 0; m < n; m++) {
        Move& mv = moves[m];
        const bool alive = tex_live(mv.i);
        const bool same = alive && g_tex[mv.i].live && g_tex[mv.i].key == mv.key && g_tex[mv.i].h == mv.old && g_tex[mv.i].moving;
        // No GPU commands were recorded. While holding both locks, withdraw
        // reservations from unchanged records; a drop that captured this
        // value is the ONLY reason to retire an empty batch. This avoids a
        // GPU/CPU signal on every dry allocator attempt.
        if (!copies) {
            if (same) {
                if (g_tex[mv.i].ready == value) {
                    g_tex[mv.i].ready = mv.prior_ready;
                    ++restored;
                }
            } else {
                retire_empty = true;
            }
        }
        if (same && mv.nh && done && !g_tex[mv.i].pinned) {
            Texture& t = g_tex[mv.i];
            blk_unlink(mv.i);
            t.h = mv.nh;
            t.place = mv.np;
            blk_link(mv.i);
            for (uint32_t k = t.slot_list; k; k = g_slots[k].next) {
                if (slot_live(k)) {
                    slot_write(k, mv.nh, nullptr, true);
                }
            }
            defer_release(mv.old, mv.op, 0, value, t.sync_ready);   // (bytes 0: the record's row moves with it)
            t.ready = value;
            moved += mv.bytes;
            g_compact_moves++;
        } else if (mv.nh) {
            if (done) {
                mv.nh->Release();
                vram::release(mv.np);
            } else {
                defer_release(mv.nh, mv.np, 0, value, 0);   // the copy may still write it
            }
        }
        if (alive && g_tex[mv.i].live && g_tex[mv.i].key == mv.key) {
            g_tex[mv.i].moving = false;
        }
        mv.old->Release();
    }
    unlock_x();
    ReleaseSRWLockExclusive(&g_drop_lock);
    if (restored) g_compact_empty_restore.fetch_add(restored, std::memory_order_relaxed);
    if (retire_empty) {
        // The worker alone advances this upload fence. A CPU signal may
        // retire an empty reservation only after the previous value completed.
        AcquireSRWLockExclusive(&g_copy_lock);
        const HRESULT hr = g_fence->GetCompletedValue() >= g_submitted.load()
            ? g_fence->Signal(value) : g_copy_queue->Signal(g_fence, value);
        if (SUCCEEDED(hr)) {
            g_submitted.store(value);
            g_compact_empty_retire++;
        }
        ReleaseSRWLockExclusive(&g_copy_lock);
        if (FAILED(hr)) {
            xl::log("d3d12_xs compaction: empty retirement signal failed %08x", hr);
            host_device_check("texture compaction empty retirement");
            // A dropped record now owns a reservation we cannot promise. Do
            // not continue with an unsignalled lifetime fence.
            TerminateProcess(GetCurrentProcess(), uint32_t(hr));
        }
    }
    g_compact_bytes += moved;
    g_compact_used += moved ? moved : 1;
    g_compact_ns += ns_since(from);
}

// The compaction step's copies: executed on our copy queue with the value the step predicted, waited for (bounded, as an
// upload batch; a batch that does not finish pauses uploads the same way).
bool compact_flush(uint64_t value, HANDLE event) {
    own_close(g_copy_list, "the texture copy list (compaction)");
    host::ID3D12CommandList* lists[1] = {g_copy_list};
    AcquireSRWLockExclusive(&g_copy_lock);
    g_copy_queue->ExecuteCommandLists(1, lists);
    g_copy_queue->Signal(g_fence, value);
    XS_PROBE("texture: copy queue ExecuteCommandLists", value, 0);
    g_submitted.store(value);
    ReleaseSRWLockExclusive(&g_copy_lock);
    for (int tries = 0; tries < 5 && g_fence->GetCompletedValue() < value; tries++) {
        g_fence->SetEventOnCompletion(value, event);
        if (WaitForSingleObject(event, 2000) != WAIT_OBJECT_0) {
            g_flush_timeouts++;
            host_device_check("texture compaction");
        }
    }
    if (g_fence->GetCompletedValue() < value) {
        xl::log("d3d12_xs textures: our copy queue did not finish a compaction batch in 10 s: uploads pause until it has");
        g_stuck_value = value;
        g_stuck_n = 0;
        g_upload_stopped.store(true);
        return false;
    }
    g_copy_allocator->Reset();
    g_copy_list->Reset(g_copy_allocator, nullptr);
    return true;
}

// D29: the routing here is by texture and live slots. D3D12TranslationLayer
// trims pageable heaps using submitted fences. These heaps hold intermixed
// textures, so release a placement only after its slots and frames are clear.
struct Demotion {
    uint32_t record;
    uint64_t key;
    host::ID3D12Resource* image;
    bool copied;
};
Demotion g_demotion_batch[512];
uint32_t g_demotion_inflight;
vram::Place g_demotion_readback;
host::ID3D12Resource* g_demotion_buffer;
const uint8_t* g_demotion_cpu;
uint64_t g_demotion_at;
std::atomic<uint64_t> g_demotion_samples;

// The original title pages stay authoritative in S6, and filling the host
// image uses those pages on restore. Maintenance needs no GPU-to-CPU copy.
// drop_host retires the old placement through the existing queue fences, and
// the record itself goes back to the free bitmap immediately (its key stays in
// g_demoted_sets so a later view still counts as a restore).
void demote_texture(uint32_t index) {
    Texture& t = g_tex[index];
    const uint64_t key = t.key;
    g_demoted++;
    g_demoted_bytes += t.host_bytes;
    g_demotion_stale += t.state == kStale;
    g_evictions++;
    g_eviction_bytes += t.host_bytes;
    drop_host(index);
    if (g_records_old) {
        t.demoted = true;
        g_demoted_retained++;
    } else {
        demoted_remember(key);
        if (!t.pinned && !t.moving && t.state != kQueued && t.state != kSyncing) {
            record_free(index);
        }
    }
}

void trim_records_pressure() {
    if (g_records_old || !g_candidates || g_upload_stopped.load(std::memory_order_relaxed)) return;
    const uint32_t high = g_records_max * 3 / 4;
    AcquireSRWLockShared(&g_lock);
    const uint32_t cur = g_records_live;
    ReleaseSRWLockShared(&g_lock);
    if (cur < high) return;
    AcquireSRWLockExclusive(&g_drop_lock);
    lock_x();
    drain_claimed_slots();
    if (g_records_live >= high) {
        // Reap host-less records whose slots were all overwritten (e.g. bursts exceeding kClaimedRing) before
        // demoting uploaded VRAM textures.
        for_each_live([&](uint32_t i) {
            Texture& t = g_tex[i];
            if (!idle_without_host(t)) return;
            prune_record_slots(t, g_slots_swept);
            if (!t.slots_n) {
                record_free(i);
                g_orphan_records++;
            }
        });
    }
    if (g_records_live >= high) {
        const uint32_t now = (uint32_t)counters.frames.load(std::memory_order_relaxed);
        uint32_t n = 0;
        for_each_live([&](uint32_t i) {
            const Texture& t = g_tex[i];
            if (t.live && t.h && t.shown && !t.pinned && !t.moving && t.state != kQueued && t.state != kSyncing &&
                !shown_now(t) && !recently_used(t, now) && (t.cls != kClsCpu || (!t.lent && orphaned(t, now)))) {
                g_candidates[n++] = {t.view_seq, i, t.last_view_ticks};
            }
        });
        if (n) {
            g_target_candidates = g_target_next = 0;
            g_target_sorted = false;
            std::sort(g_candidates, g_candidates + n, [](const Candidate& a, const Candidate& b) {
                return a.seq == b.seq ? a.viewed_at < b.viewed_at : a.seq < b.seq;
            });
            for (uint32_t k = 0; k < n && k < 512 && g_records_live >= high; ++k) {
                const uint32_t idx = g_candidates[k].index;
                if (tex_live(idx) && g_tex[idx].h && !shown_now(g_tex[idx])) {
                    demote_texture(idx);
                    g_records_trimmed++;
                }
            }
        }
    }
    unlock_x();
    ReleaseSRWLockExclusive(&g_drop_lock);
}

void trim_to_target() {
    if (!g_vram_target_on || g_upload_stopped.load(std::memory_order_relaxed)) return;
    uint64_t target = g_vram_target.load(std::memory_order_relaxed);
    if (!target || g_target_next == g_target_candidates) return;
    static uint64_t checked_at;
    static uint32_t checked_frame = ~0u;
    const uint32_t frame = (uint32_t)counters.frames.load(std::memory_order_relaxed);
    if (checked_at && ns_since(checked_at) < (checked_frame == frame ? 100000000ull : 33000000ull)) return;
    checked_frame = frame;
    checked_at = ticks();
    const auto budget = vram::budget();
    const uint64_t ceiling = budget.budget > (512ull << 20) ? budget.budget - (512ull << 20) : 0;
    target = (std::min)(target, ceiling);
    g_vram_target.store(target, std::memory_order_relaxed);
    if (!budget.budget) return;
    const uint64_t held = (std::max)(budget.usage, vram::heap_bytes());
    if (held <= target) return;
    if (vram::trim_texture_spares()) return;
    AcquireSRWLockShared(&g_lock);
    const uint64_t retiring = g_deferred_bytes;
    ReleaseSRWLockShared(&g_lock);
    if (held - target <= retiring) return;

    constexpr uint64_t pace = 64ull << 20;
    constexpr uint32_t max_count = 256;
    const uint64_t want = (std::min)(pace, held - target - retiring);
    if (!g_target_sorted) {
        std::sort(g_candidates, g_candidates + g_target_candidates, [](const Candidate& a, const Candidate& b) {
            return a.viewed_at == b.viewed_at ? a.seq < b.seq : a.viewed_at < b.viewed_at;
        });
        g_target_sorted = true;
    }
    const uint32_t picks = (std::min)(g_target_candidates, g_target_next + max_count);
    uint64_t released = 0, demoted = 0;
    bool paced = false;
    while (g_target_next < picks && released < want && !paced) {
        // Limit exclusive lock holds independently of the byte limit.
        AcquireSRWLockExclusive(&g_drop_lock);
        lock_x();
        const uint32_t next = (std::min)(g_target_next + 16, picks);
        const uint32_t now = (uint32_t)counters.frames.load(std::memory_order_relaxed);
        for (; g_target_next < next && released < want; ++g_target_next) {
            const Candidate& candidate = g_candidates[g_target_next];
            if (!tex_live(candidate.index)) continue;
            Texture& t = g_tex[candidate.index];
            if (!idle_texture(t, now) || t.view_seq != candidate.seq || t.last_view_ticks != candidate.viewed_at) continue;
            if (released && t.host_bytes > pace - released) {
                paced = true;   // the oldest remaining texture gets first pick next frame
                break;
            }
            released += t.host_bytes;
            demote_texture(candidate.index);
            demoted++;
        }
        unlock_x();
        ReleaseSRWLockExclusive(&g_drop_lock);
    }
    g_vram_target_bytes += released;
    g_vram_target_demotions += demoted;
    g_vram_target_passes++;
    const uint64_t ns = ns_since(checked_at);
    g_vram_target_ns += ns;
    uint64_t max = g_vram_target_max_ns.load(std::memory_order_relaxed);
    while (ns > max && !g_vram_target_max_ns.compare_exchange_weak(max, ns, std::memory_order_relaxed)) {}
}

bool demotion_buffer() {
    if (g_demotion_buffer) return true;
    host::ID3D12Heap* heap = nullptr;
    uint64_t offset = 0;
    if (FAILED(vram::place(vram::READBACK, kStaging, 65536, &g_demotion_readback, &heap, &offset))) {
        g_demotion_failures++;
        return false;
    }
    void* cpu = nullptr;
    uint32_t region = 0;
    vram::block_buffer(g_demotion_readback, &g_demotion_buffer, &cpu, &region);
    g_demotion_cpu = static_cast<const uint8_t*>(cpu);
    return true;
}

void demotion_done(uint32_t count, bool copied) {
    AcquireSRWLockExclusive(&g_drop_lock);
    lock_x();
    for (uint32_t i = 0; i < count; ++i) {
        const Demotion& move = g_demotion_batch[i];
        if (!tex_live(move.record)) continue;
        Texture& t = g_tex[move.record];
        if (t.live && t.key == move.key && t.h == move.image && t.moving) {
            t.moving = false;
            t.demoting = false;
            const bool stale = t.state == kStale;
            if ((stale || (t.state == kCurrent && copied && move.copied)) && !shown_now(t) && t.cls != kClsCpu) {
                demote_texture(move.record);
            }
        }
    }
    unlock_x();
    ReleaseSRWLockExclusive(&g_drop_lock);
    for (uint32_t i = 0; i < count; ++i) g_demotion_batch[i].image->Release();
}

// Runs only between copy batches. It never waits with either texture lock
// held and all picks are checked again after the fence.
bool reclaim_textures(uint64_t need, HANDLE event) {
    if (g_upload_stopped.load()) return true;
    if (!g_candidates) return false;
    const uint64_t from = ticks();
    if (vram::trim_texture_spares()) return true;
    lock_x();
    const bool enough_pending = g_deferred_bytes >= need;
    unlock_x();
    if (enough_pending) return true;
    const uint64_t moves = g_compact_moves.load();
    compact_step(event);
    if (g_upload_stopped.load() || g_compact_moves.load() != moves) return true;

    // A dry scan is limited to once per frame or 100 ms. The upload loop
    // retries parked slots as capacity returns, so repeated asks do not
    // count as fresh refusals.
    const uint32_t frame = (uint32_t)counters.frames.load();
    if (frame == g_evict_dry_frame && ns_since(g_evict_dry_ticks) < 100000000ull) return false;
    g_target_candidates = g_target_next = 0;   // the hard-budget valve reuses the candidate storage
    lock_x();
    uint32_t candidates = 0;
    bool busy = false;
    for_each_live([&](uint32_t i) {
        const Texture& t = g_tex[i];
        if (!t.live || !t.h || t.cls == kClsCpu || shown_now(t)) return;
        if (t.moving || t.state == kQueued || t.state == kSyncing || !t.shown) {
            busy = true;
        } else if (t.state == kCurrent || t.state == kStale) {
            g_candidates[candidates++] = {t.view_seq, i, t.last_view_ticks};
        }
    });
    unlock_x();
    std::sort(g_candidates, g_candidates + candidates, [](const Candidate& a, const Candidate& b) {
        return a.seq == b.seq ? a.viewed_at < b.viewed_at : a.seq < b.seq;
    });
    uint32_t count = 0;
    uint64_t bytes = 0;
    const uint64_t want = (std::max)(need, 16ull << 20);
    lock_x();
    for (uint32_t i = 0; i < candidates && count < ARRAYSIZE(g_demotion_batch) && bytes < want; ++i) {
        const Candidate& candidate = g_candidates[i];
        const uint32_t index = candidate.index;
        if (!tex_live(index)) continue;
        Texture& t = g_tex[index];
        if (!t.live || !t.h || !t.shown || t.moving || t.cls == kClsCpu || shown_now(t) ||
            t.view_seq != candidate.seq || t.last_view_ticks != candidate.viewed_at ||
            (t.state != kCurrent && t.state != kStale)) continue;
        t.moving = true;
        t.demoting = true;
        t.h->AddRef();
        g_demotion_batch[count++] = {index, t.key, t.h, false};
        bytes += t.host_bytes;
    }
    const bool retiring = g_deferred_bytes != 0;
    unlock_x();
    g_evict_passes++;
    g_evict_pass_ns += ns_since(from);
    if (!count) {
        if (!busy && !retiring) {
            g_evict_dry_frame = frame;
            g_evict_dry_ticks = ticks();
        }
        return busy || retiring;
    }

    uint64_t used = 0, sample_offset = 0;
    uint32_t copies = 0;
    if (demotion_buffer()) {
        for (uint32_t i = 0; i < count; ++i) {
            Demotion& move = g_demotion_batch[i];
            host::D3D12_RESOURCE_DESC desc = move.image->GetDesc();
            const UINT subresources = desc.MipLevels *
                (desc.Dimension == host::D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize);
            host::D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[512];
            if (!subresources || subresources > ARRAYSIZE(layouts)) continue;
            const uint64_t base = (used + 511) & ~511ull;
            uint64_t total = 0;
            g_host.device->GetCopyableFootprints(&desc, 0, subresources, base, layouts, nullptr, nullptr, &total);
            if (total > kStaging - base) break;
            for (UINT s = 0; s < subresources; ++s) {
                host::D3D12_TEXTURE_COPY_LOCATION source{}, target{};
                source.pResource = move.image;
                source.Type = host::D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                source.SubresourceIndex = s;
                target.pResource = g_demotion_buffer;
                target.Type = host::D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                target.PlacedFootprint = layouts[s];
                g_copy_list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
            }
            sample_offset = layouts[0].Offset;
            move.copied = true;
            copies++;
            used = base + total;
        }
    }
    const bool complete = !copies || compact_flush(g_submitted.load() + 1, event);
    g_demotion_at = ticks();
    if (!complete) {
        g_demotion_failures++;
        g_demotion_inflight = count;
        return true;
    }
    if (copies) {
        g_demotion_reads += copies;
        g_demotion_read_bytes += used;
        g_demotion_samples += g_demotion_cpu[sample_offset];
    }
    const uint64_t before = g_demoted.load();
    demotion_done(count, true);
    return g_demoted.load() != before || retiring || busy;
}

void update_reservation() {
    if (!g_budget_event || !g_host.adapter) return;
    static uint64_t last, last_attempt;
    if (last_attempt && ns_since(last_attempt) < 250000000ull) return;
    last_attempt = ticks();
    static uint64_t last_owner, last_epoch;
    const uint64_t owner = vram::heap_bytes() & ~((32ull << 20) - 1);
    const uint64_t epoch = g_budget_epoch.load(std::memory_order_relaxed);
    if (owner == last_owner && epoch == last_epoch) return;
    const vram::Budget budget = vram::budget();
    const uint64_t reserve = (std::min)(owner, budget.available_for_reservation);
    constexpr uint64_t step = 32ull << 20;
    const uint64_t target = reserve & ~(step - 1);
    if (target == last) {
        last_owner = owner;
        last_epoch = epoch;
        return;
    }
    const HRESULT hr = g_host.adapter->SetVideoMemoryReservation(0, host::DXGI_MEMORY_SEGMENT_GROUP_LOCAL, target);
    if (SUCCEEDED(hr)) {
        last = target;
        last_owner = owner;
        last_epoch = epoch;
        g_reservations++;
    } else if (g_reservation_failures++ == 0) {
        xl::log("d3d12_xs textures: DXGI SetVideoMemoryReservation returned %#lx", hr);
    }
}

// XL_TEXTURE_PROBE (b), on the worker every 300 presents: up to 32 shown, current raw records (at most 32 MiB in all),
// picked round-robin under g_lock shared, re-hashed outside it (a video-memory pool through bar_read, else a guarded
// read at the title address), then classified under g_lock shared again: unchanged; changed while the record is still
// current with the same journal state (no entry since its upload: what the layer never saw); changed with an entry or
// an upload meanwhile (seen; counted apart); unreadable (a fault, or bar_read refused).
void probe_stale() {
    const uint32_t kPicks = 32;
    const uint64_t kBytes = 32ull << 20;
    struct Pick { uint32_t i, uploads, generation; uint64_t key, address, bytes, hash, dirty_seq; };
    Pick picks[kPicks];
    uint32_t n = 0;
    uint64_t budget = kBytes;
    static uint8_t* scratch;   // for reads of video-memory pools (32 MiB, made at the first probe that needs it)
    g_probe_runs.fetch_add(1, std::memory_order_relaxed);
    AcquireSRWLockShared(&g_lock);
    uint32_t i = g_probe_cursor;
    for (uint32_t step = 1; step < g_records_max && n < kPicks; step++) {
        i = i + 1 < g_records_max ? i + 1 : 1;
        if (!tex_live(i)) {
            continue;
        }
        const Texture& t = g_tex[i];
        if (!t.live || t.cls != kClsRaw || t.state != kCurrent || !t.h || !shown_now(t)) {
            continue;
        }
        AcquireSRWLockShared(&g_probe_lock);
        const ProbeHash e = g_probe_hash[i];
        ReleaseSRWLockShared(&g_probe_lock);
        if (e.key != t.key || !e.bytes || e.bytes > budget) {
            continue;
        }
        budget -= e.bytes;
        picks[n++] = {i, t.uploads, t.unmap_generation, t.key, t.address, e.bytes, e.hash, t.dirty_seq};
    }
    g_probe_cursor = i;
    ReleaseSRWLockShared(&g_lock);
    uint64_t now[kPicks];
    bool readable[kPicks];
    for (uint32_t k = 0; k < n; k++) {
        const Pick& p = picks[k];
        const void* at = (const void*)(uintptr_t)p.address;
        readable[k] = false;
        if (home::in_bar(at)) {
            if (!scratch) {
                scratch = (uint8_t*)VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            }
            // Guarded as fill's read: the pool may be released meanwhile (the probe holds no busy range), and a read
            // of < 128 KiB copies from the title address (an access violation then ends only this read).
            bool ok = false;
            auto h = [&] { ok = scratch && home::bar_read(at, (size_t)p.bytes, scratch); };
            if (guarded(h) && ok) {
                now[k] = probe_hash_bytes(scratch, p.bytes);
                readable[k] = true;
            }
        } else {
            auto h = [&] { now[k] = probe_hash_bytes((const uint8_t*)at, p.bytes); };
            readable[k] = guarded(h);
        }
        g_probe_read_bytes.fetch_add(readable[k] ? p.bytes : 0, std::memory_order_relaxed);
    }
    AcquireSRWLockShared(&g_lock);
    for (uint32_t k = 0; k < n; k++) {
        const Pick& p = picks[k];
        g_probe_checked.fetch_add(1, std::memory_order_relaxed);
        if (!readable[k]) {
            g_probe_unreadable.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (now[k] == p.hash) {
            g_probe_same.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const Texture& t = g_tex[p.i];
        const bool unseen = tex_live(p.i) && t.live && t.key == p.key && t.state == kCurrent && t.uploads == p.uploads &&
                            t.dirty_seq == p.dirty_seq && t.unmap_generation == p.generation;
        (unseen ? g_probe_changed_unjournaled : g_probe_changed_journaled).fetch_add(1, std::memory_order_relaxed);
        static std::atomic<long> said;
        if (unseen && said.fetch_add(1) < 16) {
            xl::log("d3d12_xs textures probe: a raw record changed without a journal entry: %#llx %llu x %u, format %u, %llu "
                    "bytes, %u uploads", p.address, (uint64_t)t.desc.Width, t.desc.Height, (unsigned)t.desc.Format, p.bytes,
                    p.uploads);
        }
    }
    ReleaseSRWLockShared(&g_lock);
}

DWORD WINAPI worker(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    t_worker = true;
    uint64_t cursor = xl_mem_epoch();
    static xl_mem_change changes[512];
    static uint32_t batch[1024];
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_copy_allocator->Reset();
    g_copy_list->Reset(g_copy_allocator, nullptr);
    auto journal = [&] {
        // The journal: what changed under textures (finding 6: failed and waiting records are tried again, pages
        // written by number are matched through the pages each record read, and a journal that lapped the worker
        // sends every live record back to the queue: nothing that changed is missed for good).
        // (`lost` is reset by every call: it is gathered over the calls; the loop's last call, which returns 0, used to
        // clear it, so a lapped journal was never acted on.)
        bool lost = false, lost_now = false;
        size_t n;
        while ((n = xl_mem_changes(&cursor, changes, 512, &lost_now)) > 0 || lost_now) {
            lost |= lost_now;
            lost_now = false;
            g_journal_entries += n;
            for (size_t i = 0; i < n; i += 64) {   // 64 entries per hold: title threads wait at most that long
                AcquireSRWLockExclusive(&g_drop_lock);   // an unmap entry may drop host textures
                lock_x();
                for (size_t j = i; j < n && j < i + 64; j++) {
                    journal_entry(changes[j]);
                }
                unlock_x();
                ReleaseSRWLockExclusive(&g_drop_lock);
            }
        }
        if (lost) {
            // Every record may be older than its bytes: stale, read again when it is used (D24.3).
            g_journal_lost++;
            lock_x();
            for_each_live([&](uint32_t k) {
                Texture& t = g_tex[k];
                if (!retry_on_change(t)) {
                    return;
                }
                if (t.h && t.state != kStale) {
                    t.state = kStale;
                    t.stale_ticks = ticks();
                    t.stale_seq = t.read_epoch;
                }
                if (t.pinned || shown_now(t) || t.state == kWaiting || t.state == kFailed) {
                    g_lost_requeued++;
                    g_reuploads += t.h != nullptr;
                    enqueue(k);
                }
            });
            unlock_x();
        }
    };
    uint64_t swept_at = 0, vram_sample_at = 0;
    bool budget_changed = false, budget_trim = false;
    uint64_t budget_trim_at = 0;
    for (;;) {
        if (g_budget_event && WaitForSingleObject(g_budget_event, 0) == WAIT_OBJECT_0) budget_changed = true;
        if (budget_changed) {
            g_budget_events++;
            g_budget_epoch++;
            budget_changed = false;
            budget_trim = g_evict && !g_valve_legacy && !g_limit_old;
        }
        if (budget_trim && (!budget_trim_at || ns_since(budget_trim_at) > 100000000ull)) {
            budget_trim_at = ticks();
            const uint64_t limit = budget_limit(), own = vram::heap_bytes();
            budget_trim = own > limit && reclaim_textures(own - limit, event);
        }
        update_reservation();
        if (g_demotion_buffer && !g_demotion_inflight && ns_since(g_demotion_at) > 2000000000ull) {
            vram::release(g_demotion_readback);
            g_demotion_buffer = nullptr;
            g_demotion_cpu = nullptr;
        }
        journal();
        if (g_sweep_on && ns_since(swept_at) > 100000000ull) {
            swept_at = ticks();
            AcquireSRWLockExclusive(&g_drop_lock);   // the sweep drops host textures (the order of every such path)
            lock_x();
            gc_slice();
            unlock_x();
            ReleaseSRWLockExclusive(&g_drop_lock);
        }
        trim_records_pressure();
        if (!vram_sample_at || ns_since(vram_sample_at) >= 250000000ull) {
            sample_texture_vram();
            vram_sample_at = ticks();
        }
        trim_to_target();
        ends_flush();         // X4: counts of nodes that went (drops, evictions, releases, the sweep) end in xmem
        point_releases_run();   // pools / page homes behind a point after a timed-out drain (one load when none)
        if (g_probe && g_probe_due.exchange(false)) {
            probe_stale();   // XL_TEXTURE_PROBE (b), every 300 presents
        }
        // (D21's bound is the ticket watchdog's now: a thread of its own, audit X4C #5)
        if (g_sync_fence && !g_watchdog_on) {
            sync_force_on_worker();
        }
        if (g_test_busy_ms && g_sync_fence && g_sync_fence->GetCompletedValue() < g_sync_asked.load()) {
            const DWORD ms = g_test_busy_ms;
            g_test_busy_ms = 0;
            Sleep(ms);   // tests: a long batch while a ticket is outstanding
        }
        // Uploads.
        uint32_t recovered_demotions = 0;
        lock_x();
        deferred_run();
        cstale_check();   // the valve of #6
        if (!g_queue_n) {
            after_batch_patch(g_submitted.load());   // nothing recorded, every list executed (#10)
            unlock_x();
            HANDLE wakes[] = {g_upload_wake, g_budget_event};
            budget_changed = WaitForMultipleObjects(g_budget_event ? 2 : 1, wakes, FALSE, 4) == WAIT_OBJECT_0 + 1;
            lock_x();
        }
        if (g_upload_stopped.load()) {
            // A batch that did not complete within the flush's bound: its staging and allocator are the GPU's until its
            // fence value is reached; then it is published and uploads go on (audit of af2b0a6, finding 2: after one
            // timed-out wait every later wait was satisfied by the previous completion and staging was overwritten).
            if (g_fence->GetCompletedValue() >= g_stuck_value) {
                g_copy_allocator->Reset();
                g_copy_list->Reset(g_copy_allocator, nullptr);
                after_batch_patch(g_stuck_value);
                for (uint32_t k = 0; k < g_stuck_n; k++) {
                    if (!tex_live(g_done[k])) continue;
                    Texture& t = g_tex[g_done[k]];
                    if (t.live && t.key == g_done_key[k] && t.h &&
                        (t.state == kCurrent || t.state == kDirty || t.state == kSyncing || t.state == kStale)) {
                        publish(g_done[k]);
                        if (t.state == kDirty && t.in_dirty) {
                            g_sync_wanted++;
                        }
                    }
                }
                g_stuck_n = 0;
                recovered_demotions = g_demotion_inflight;
                g_demotion_inflight = 0;
                g_upload_stopped.store(false);
                g_stalls_recovered++;
                xl::log("d3d12_xs textures: the copy queue finished the late batch (fence %llu): uploads go on", g_stuck_value);
            } else {
                host_device_check("texture uploads (stalled)");
            }
        }
        // Section 16 D24.3: records parked while DirectStorage requests were pending on their pages go back to the queue
        // when none is (or after 2 s: counted).
        for (uint32_t k = 0; k < g_park_n;) {
            const uint32_t i = g_park[k];
            if (!tex_live(i)) {
                g_park[k] = g_park[--g_park_n];
                continue;
            }
            Texture& t = g_tex[i];
            if (!t.live || t.state != kQueued) {
                t.parked = false;
                g_park[k] = g_park[--g_park_n];
                continue;
            }
            const bool late = ns_since(t.park_ticks) > 2000000000ull;
            if (late || !pages_pending(t)) {
                g_park_timeouts += late;
                t.parked = false;
                if (!t.in_queue && g_queue_n < g_records_max) {
                    t.in_queue = true;
                    g_queue[g_queue_n++] = i;
                }
                g_park[k] = g_park[--g_park_n];
                continue;
            }
            k++;
        }
        // Strip records ended while queued from the front window before touching g_tex[g_queue[q]].
        for (uint32_t q = 0; q < g_queue_n && q < 4096;) {
            const uint32_t idx = g_queue[q];
            if (!tex_live(idx) || !g_tex[idx].live || g_tex[idx].state != kQueued) {
                if (tex_live(idx)) {
                    g_tex[idx].in_queue = false;
                }
                g_queue[q] = g_queue[--g_queue_n];
                continue;
            }
            q++;
        }
        // D25.4: at most g_pace_limit of copies per present (per 33 ms without presents).
        if (ns_since(g_pace_at) > 33000000ull) {
            budgets_refill();
        }
        const bool paced = g_pace_limit && g_pace_used.load() >= g_pace_limit;
        g_paced += paced && g_queue_n;
        uint32_t take = g_upload_stopped.load() ? 0 : g_queue_n < 1024 ? g_queue_n : 1024;
        if (take && (take < g_queue_n || paced)) {
            // Placed CPU-filled textures first (audit X4C #16: the video planes, never behind a backlog, never paced),
            // then shown records (a live slot or an untracked copy), looked for among the first 4,096 queued.
            uint32_t front = 0;
            const uint32_t look = g_queue_n < 4096 ? g_queue_n : 4096;
            for (uint32_t q = 0; q < look && front < take; q++) {
                if (g_tex[g_queue[q]].cls == kClsCpu) {
                    std::swap(g_queue[q], g_queue[front++]);
                }
            }
            if (paced) {
                take = front;   // only those while the per-present budget is spent
            }
            for (uint32_t q = front; q < look && front < take && !paced; q++) {
                if (shown_now(g_tex[g_queue[q]])) {
                    std::swap(g_queue[q], g_queue[front++]);
                }
            }
        } else if (paced) {
            take = 0;
        }
        memcpy(batch, g_queue, take * sizeof(uint32_t));
        memmove(g_queue, g_queue + take, (g_queue_n - take) * sizeof(uint32_t));
        g_queue_n -= take;
        for (uint32_t b = 0; b < take; b++) {
            if (tex_live(batch[b])) {
                g_tex[batch[b]].in_queue = false;
            }
        }
        unlock_x();
        if (recovered_demotions) demotion_done(recovered_demotions, false);
        if (!take) {
            if (!g_upload_stopped.load()) {
                compact_step(event);   // D25.3, between batches (the copy list is open and empty)
            }
            if (paced) {
                Sleep(2);
            }
            continue;
        }
        uint64_t used = 0;   // the list is open: reset after every flush (and once when the worker starts)
        uint32_t in_list = 0, recorded = 0;
        uint32_t* done = g_done;
        uint64_t* done_key = g_done_key;
        auto flush = [&] {
            own_close(g_copy_list, "the texture copy list (uploads)");
            const uint64_t from = ticks();
            host::ID3D12CommandList* lists[1] = {g_copy_list};
            if (g_test_stall) {
                g_copy_queue->Wait(g_test_stall, 1);   // tests only (XL_TEXTURE_TEST_STALL_MS); signalled by the CPU
                CreateThread(nullptr, 0, [](void* f) -> DWORD {
                    Sleep(g_test_stall_ms);
                    ((host::ID3D12Fence*)f)->Signal(1);
                    return 0;
                }, g_test_stall, 0, nullptr);
                g_test_stall = nullptr;
            }
            AcquireSRWLockExclusive(&g_copy_lock);
            g_copy_queue->ExecuteCommandLists(1, lists);
            const uint64_t value = g_submitted.load() + 1;
            g_copy_queue->Signal(g_fence, value);
            XS_PROBE("texture: copy queue ExecuteCommandLists (uploads)", value, 0);
            g_submitted.store(value);
            ReleaseSRWLockExclusive(&g_copy_lock);
            recorded = 0;
            for (int tries = 0; tries < 5 && g_fence->GetCompletedValue() < value; tries++) {
                g_fence->SetEventOnCompletion(value, event);
                if (WaitForSingleObject(event, 2000) != WAIT_OBJECT_0) {
                    g_flush_timeouts++;
                    host_device_check("texture uploads");
                }
            }
            g_copy_ns += ns_since(from);
            if (g_fence->GetCompletedValue() < value) {
                xl::log("d3d12_xs textures: our copy queue did not finish an upload batch in 10 s (fence %llu of %llu): "
                        "uploads pause until it has (staging and allocator may still be read by the GPU)",
                        g_fence->GetCompletedValue(), value);
                g_stuck_value = value;
                g_stuck_n = in_list;
                g_upload_stopped.store(true);
                in_list = 0;
                used = 0;
                return;
            }
            g_copy_allocator->Reset();
            g_copy_list->Reset(g_copy_allocator, nullptr);
            AcquireSRWLockExclusive(&g_drop_lock);   // supersede ends host textures (the order of every such path)
            lock_x();
            after_batch_patch(value);   // records dropped while queued: this batch held their last copies (#10)
            for (uint32_t k = 0; k < in_list; k++) {
                if (!tex_live(done[k])) continue;
                Texture& t = g_tex[done[k]];
                if (t.live && t.key == done_key[k] && t.h &&
                    (t.state == kCurrent || t.state == kDirty || t.state == kSyncing || t.state == kStale)) {
                    publish(done[k]);
                    if (t.state == kDirty && t.in_dirty) {
                        g_sync_wanted++;
                    }
                    if (t.stale_ticks) {
                        g_w2c_ring[g_w2c_n.fetch_add(1) % kW2c] = ns_since(t.stale_ticks);
                        t.stale_ticks = 0;
                    }
                    if (t.state == kDirty && !g_sync_on) {
                        g_cpu_reuploads++;
                        enqueue(done[k]);
                    }
                }
            }
            for (uint32_t k = 0; k < in_list; k++) {
                if (!tex_live(done[k])) continue;
                Texture& t = g_tex[done[k]];
                if (t.live && t.key == done_key[k] && t.h && t.state == kCurrent) {
                    supersede(done[k]);
                }
            }
            unlock_x();
            ReleaseSRWLockExclusive(&g_drop_lock);
            used = 0;
            in_list = 0;
        };
        for (uint32_t b = 0; b < take; b++) {
            if (xl_mem_epoch() - cursor > 8192) {
                journal();
                g_journal_midbatch++;
            }
            lock_x();
            if (g_upload_stopped.load()) {
                for (uint32_t r = b; r < take; r++) {
                    if (tex_live(batch[r]) && g_tex[batch[r]].live && g_tex[batch[r]].state == kQueued &&
                        !g_tex[batch[r]].in_queue && g_queue_n < g_records_max) {
                        g_tex[batch[r]].in_queue = true;
                        g_queue[g_queue_n++] = batch[r];
                    }
                }
                unlock_x();
                break;
            }
            if (!tex_live(batch[b])) {
                unlock_x();
                continue;
            }
            Texture& t = g_tex[batch[b]];
            bool go = t.live && t.state == kQueued;
            if (go && !g_records_old && !t.h && !t.pinned && !t.lent && t.cls != kClsCpu) {
                prune_record_slots(t, g_slots_swept);
                if (!t.slots_n) {
                    record_free(batch[b]);
                    g_orphan_records++;
                    unlock_x();
                    continue;
                }
            }
            if (go && g_pending_on && (!t.park_ticks || ns_since(t.park_ticks) < 2000000000ull) && pages_pending(t)) {
                if (!t.park_ticks) {
                    t.park_ticks = ticks();
                    g_parked++;
                }
                if (!t.parked && g_park_n < g_records_max) {
                    t.parked = true;
                    g_park[g_park_n++] = batch[b];
                }
                go = false;
            }
            if (go && t.cls != kClsCpu && g_pace_limit && g_pace_used.load() >= g_pace_limit) {
                for (uint32_t r = b; r < take; r++) {
                    if (tex_live(batch[r]) && g_tex[batch[r]].live && g_tex[batch[r]].state == kQueued &&
                        !g_tex[batch[r]].in_queue && g_queue_n < g_records_max) {
                        g_tex[batch[r]].in_queue = true;
                        g_queue[g_queue_n++] = batch[r];
                    }
                }
                unlock_x();
                break;
            }
            Texture copy = t;
            if (go && t.h) {
                g_busy_from = t.address;
                g_busy_to = t.address + t.title_bytes;
            }
            unlock_x();
            if (!go) {
                continue;
            }
            const bool first_placement = !copy.h;
            if (first_placement) {
                host::ID3D12Resource* h = nullptr;
                vram::Place place;
                uint64_t bytes = 0;
                const uint64_t from = ticks();
                bool refused = false;
                uint64_t pressure = 0;
                const bool made = make_host(copy, &h, &place, &bytes, &refused, &pressure);
                g_worker_make_ns += ns_since(from);
                g_worker_makes++;
                bool pending = false;
                if (pressure) {
                    if (in_list) flush();
                    pending = reclaim_textures(pressure, event);
                }
                lock_x();
                const bool same = tex_live(batch[b]) && g_tex[batch[b]].live && g_tex[batch[b]].key == copy.key &&
                                  g_tex[batch[b]].state == kQueued && !g_tex[batch[b]].h;
                if (made && same) {
                    Texture& cur = g_tex[batch[b]];
                    adopt(cur, h, place, bytes);
                    cur.budget_counted = false;
                    cur.budget_need = 0;
                    copy = cur;
                    g_busy_from = cur.address;
                    g_busy_to = cur.address + cur.title_bytes;
                } else {
                    if (made) {
                        h->Release();
                        vram::release(place);
                    }
                    if (same) {
                        Texture& cur = g_tex[batch[b]];
                        if (pressure && !pending && !cur.budget_counted) {
                            cur.budget_counted = true;
                            g_budget_refused++;
                            g_over_budget++;
                        }
                        g_budget_waited += pressure && pending;
                        g_make_failed += !refused && !pressure;
                        cur.state = kFailed;
                        cur.budget_wait = refused || pressure;
                        cur.budget_need = pressure;
                        if (!g_records_old && !cur.budget_wait && !cur.pinned && !cur.lent) {
                            prune_record_slots(cur, g_slots_swept);
                            if (!cur.slots_n) {
                                record_free(batch[b]);
                                g_orphan_records++;
                            }
                        }
                    }
                }
                unlock_x();
                if (!(made && same)) {
                    not_busy();
                    continue;
                }
            }
            uint64_t epoch = xl_mem_epoch();
            Fill f = fill(g_wctx, copy, batch[b], &used);
            if (f == kNoRoom && in_list) {
                flush();
                epoch = xl_mem_epoch();
                f = g_upload_stopped.load() ? kNoRoom : fill(g_wctx, copy, batch[b], &used);
            }
            recorded += f == kFilled;
            vram::Place empty_place;
            lock_x();
            const bool alive = tex_live(batch[b]);
            const bool same = alive && g_tex[batch[b]].live && g_tex[batch[b]].h == copy.h && g_tex[batch[b]].state == kQueued;
            if (alive) {
                watch_finish(g_wctx, g_tex[batch[b]], same, f == kFilled);
            } else {
                nodes_drop(g_wctx.nodes);
                g_wctx.nodes = 0;
                g_wctx.watched = false;
            }
            if (same) {
                Texture& cur = g_tex[batch[b]];
                cur.page_lo = g_wctx.page_lo;
                cur.page_hi = g_wctx.page_hi;
                cur.read_epoch = f == kFilled || f == kMissingFill ? epoch : 0;
                if (f == kNoRoom && g_upload_stopped.load()) {
                    if (!cur.in_queue && g_queue_n < g_records_max) {
                        cur.in_queue = true;
                        g_queue[g_queue_n++] = batch[b];
                    }
                } else if (f == kMissingFill) {
                    if (first_placement) {
                        empty_place = cur.place;
                        blk_unlink(batch[b]);
                        cur.h = nullptr;
                        cur.place = {};
                        mem::rows[mem::R_TEXTURES].drop((int64_t)cur.host_bytes);
                        g_unpublished_returns++;
                        g_unpublished_bytes += cur.host_bytes;
                    }
                    cur.state = kWaiting;
                    g_views_waiting++;
                    if (!g_records_old && !cur.h && !cur.pinned && !cur.lent) {
                        prune_record_slots(cur, g_slots_swept);
                        if (!cur.slots_n) {
                            record_free(batch[b]);
                            g_orphan_records++;
                        }
                    }
                } else if (f == kFilled) {
                    cur.cpu_stale = false;
                    cur.up_frame = (uint32_t)counters.frames.load();
                    cur.state = kCurrent;
                    if ((cur.watched && cur.dirty_seq >= epoch) || cur.unmap_generation != copy.unmap_generation) {
                        g_dirty_during_read++;
                        if (g_sync_on) {
                            cpu_written(batch[b], cur.dirty_seq, false);
                        } else {
                            cur.state = kDirty;
                        }
                    }
                    cur.uploads++;
                    cur.park_ticks = 0;
                    cur.ready = g_submitted.load() + 1;
                    g_pace_used += cur.host_bytes;
                    g_uploads++;
                    g_upload_bytes += cur.host_bytes;
                    g_frame_uploads[0]++;
                    g_frame_upload_bytes[0] += cur.host_bytes;
                    done[in_list] = batch[b];
                    done_key[in_list] = cur.key;
                    in_list++;
                } else {
                    if (!g_records_old && first_placement) {
                        empty_place = cur.place;
                        blk_unlink(batch[b]);
                        cur.h = nullptr;
                        cur.place = {};
                        mem::rows[mem::R_TEXTURES].drop((int64_t)cur.host_bytes);
                    }
                    cur.state = kFailed;
                    g_upload_failed++;
                    if (!g_records_old && !cur.h && !cur.pinned && !cur.lent) {
                        prune_record_slots(cur, g_slots_swept);
                        if (!cur.slots_n) {
                            record_free(batch[b]);
                            g_orphan_records++;
                        }
                    }
                }
            }
            unlock_x();
            not_busy();
            if (empty_place.valid()) {
                copy.h->Release();
                vram::release(empty_place);
            }
        }
        if (recorded) {
            flush();
        }
        if (!g_upload_stopped.load()) {
            compact_step(event);   // D25.3 (the list is open and empty after a flush)
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// X4 C2: the sync thread (design 15.4). A round, for the newest ticket T (read first):
//   (a) the journal's XL_MEM_CPU_DIRTY entries to its end (the upload worker ignores them): each names a page, its chain
//       the records that read it: kCurrent -> kDirty; the round is every kDirty record that is shown (a live slot or
//       pinned); the others wait until they are viewed (texture_view pushes them and bumps g_sync_wanted);
//   (b) per record: kSyncing (owned here; a range release waits for the read as for the worker's; eviction and the
//       sweep leave it alone), epoch, holds, nodes + xl_mem_watch_add, de-tiled into one half of the staging ring, its
//       copy recorded into the record's own host texture (in place: no VRAM churn, descriptors untouched);
//   (c) the copies AFTER the frame point of each ticket's queue (see below), then the ticket fence: max(T, forced);
//   (d) each record kCurrent, or kDirty again if a write it must see came in (counted dirty_during_read);
//   (e) done = T; again at once if a newer ticket was asked meanwhile.
// Deviations from 15.4 (for the audit): (1) the copy queue does NOT wait on the GPU for a point of the submitting queue.
// Every title queue waits for the ticket, and in this title a queue's work waits for values another queue writes in a
// LATER submission (branch gates: compute Wait(fef8) / direct Write(fef8) in list 25 of its batch): copies that wait for
// the compute queue's point would make the direct queue's submission wait for its own later write (a cycle the design's
// "Q waits for T, T's copies wait for v" misses for the other queues). Instead the point is the queue's last FRAME point
// (everything given before its last present: no wait there depends on a later submission) and the sync thread waits
// for it on the CPU, bounded (XL_SYNC_WAIT_MS / 2; usually it has passed long ago); late: counted, copied anyway.
// For a race-free title that is the order that matters: it writes a texture only after the GPU work that read it was
// done (on the console the GPU reads the same memory). (2) The rounds have a copy fence of their own
// (g_sync_copy_fence), not the worker's g_fence: two producers of one counter could not predict their values, and a
// record's "upload done" value must be exact for its deferred release. (3) A round that fills its half of the staging
// ring executes those copies and goes on in the other half (both plane sets of the video can be dirty at once); only a
// record larger than a half goes to the worker's queue (sync_fallback). (4) Before (d) the journal is drained once
// more, so a write that began during the round's read is seen at once (I12, dirty_during_read).
// ---------------------------------------------------------------------------------------------------------------
host::ID3D12Resource* g_sync_staging;
uint8_t* g_sync_staging_cpu;
uint64_t g_sync_half_bytes;
host::ID3D12CommandAllocator* g_sync_alloc[2];
host::ID3D12GraphicsCommandList* g_sync_list;
uint64_t g_sync_half_value[2];          // the copy fence value of the round that last used each half
uint64_t g_sync_copied;                 // the last value of g_sync_copy_fence asked for (sync thread only)
uint32_t g_sync_half;

// Under g_lock: the record is shown somewhere now (a slot the title has not written over, or an untracked copy).
bool shown_now(const Texture& t) {
    if (t.pinned) {
        return true;
    }
    for (uint32_t k = t.slot_list; k; k = g_slots[k].next) {
        if (slot_live(k)) {
            return true;
        }
    }
    return false;
}

bool sync_fence_wait(host::ID3D12Fence* fence, uint64_t value, DWORD ms, HANDLE event) {
    if (fence->GetCompletedValue() >= value) {
        return true;
    }
    fence->SetEventOnCompletion(value, event);
    WaitForSingleObject(event, ms);
    return fence->GetCompletedValue() >= value;
}

// The journal's XL_MEM_CPU_DIRTY entries to its end (the sync thread's cursor; the upload worker ignores them).
// True when the journal lapped the cursor.
// `*shown`: shown CPU-filled records it marked kDirty (audit X4C #7: a drain outside a round's choice asks the next
// submission for a ticket for them).
bool sync_drain(uint64_t& cursor, uint32_t* shown = nullptr) {
    static xl_mem_change changes[512];
    bool lost = false, lost_now = false;
    size_t n;
    while ((n = xl_mem_changes(&cursor, changes, 512, &lost_now)) > 0 || lost_now) {
        lost |= lost_now;
        lost_now = false;
        lock_x();
        for (size_t i = 0; i < n; i++) {
            if (changes[i].what == XL_MEM_CPU_DIRTY) {
                const uint32_t m = cpu_dirty(changes[i].sequence, changes[i].page, true);
                if (shown) {
                    *shown += m;
                }
            }
        }
        unlock_x();
    }
    return lost;
}
// Under g_lock: the journal lapped the sync thread's cursor: every watched current record it takes may be stale (the
// other classes are the worker's: its own cursor laps too and sends them back, #14).
void sync_lapped_mark() {
    g_sync_lapped++;
    for_each_live([&](uint32_t k) {
        Texture& t = g_tex[k];
        if (t.live && t.head && t.h && t.state == kCurrent && sync_takes(t)) {
            t.state = kDirty;
            t.dirty_ticks = ticks();
            dirty_push(k);
        }
    });
}

void sync_round(uint64_t& cursor, HANDLE event) {
    static uint32_t round[4096], round_unmap[4096];
    static uint64_t round_key[4096], round_epoch[4096];
    static bool stalled, held;
    if (g_sync_test_hold_ms && !held) {
        held = true;   // tests: the tickets asked meanwhile are handled by this one round
        Sleep(g_sync_test_hold_ms);
    }
    const uint64_t from = ticks();
    const uint64_t T = g_sync_asked.load(std::memory_order_acquire);
    // (a)
    const bool lost = sync_drain(cursor);
    uint32_t m = 0;
    lock_x();
    if (lost) {
        sync_lapped_mark();   // the journal lapped this cursor
    }
    uint32_t kept = 0;
    uint64_t bytes = 0;
    const uint64_t unpublished0 = g_sync_unpublished.load();
    for (uint32_t i = 0; i < g_dirty_n; i++) {
        const uint32_t k = g_dirty[i];
        if (!tex_live(k)) {
            continue;
        }
        Texture& t = g_tex[k];
        if (!t.live || t.state != kDirty || !t.h) {
            t.in_dirty = false;
            continue;
        }
        if (t.moving) {
            g_dirty[kept++] = k;   // compaction is copying its host texture: the next round (section 16 D25.3)
            continue;
        }
        if (!shown_now(t) && !t.lent) {
            t.in_dirty = false;   // shown again later: texture_view / a tracked copy push it back
            continue;
        }
        // Audit X4C #1 and #2, one rule: a round never takes a record whose upload by the worker is not executed and
        // published yet. Taken earlier, (1) the worker's flush found it kSyncing and did not publish it, and the round
        // never published: a null view for good; (2) the round's copy (newer bytes) ran before the worker's list (older
        // bytes): stale for good. `ready` is set under g_lock at the fill's end and g_submitted under g_copy_lock right
        // after the worker's execute, so ready <= submitted means the worker's list is ahead of anything this round
        // executes. Such a record stays in the list; the worker's publish asks the next submission for a ticket.
        if (!t.shown || t.ready > g_submitted.load()) {
            g_dirty[kept++] = k;
            g_sync_unpublished++;
            continue;
        }
        if (m < 4096 && (!m || bytes + t.host_bytes <= 2 * g_sync_half_bytes)) {
            round[m] = k;
            round_key[m++] = t.key;
            bytes += t.host_bytes;
            t.in_dirty = false;
            t.lent = false;
        } else {
            g_dirty[kept++] = k;   // the next round
        }
    }
    const uint32_t left = kept - (uint32_t)(g_sync_unpublished.load() - unpublished0);
    g_dirty_n = kept;
    if (left) {
        g_sync_deferred += left;
        g_sync_wanted++;   // the next submission takes a ticket for them (those waiting for a publish: the worker asks)
    }
    unlock_x();
    // (c), first half: the tickets of this round and their points (each queue's last frame point), waited for on the
    // CPU before the first copy is executed (bounded; see the head of this part).
    Ticket handled[kTickets];
    uint32_t th = 0;
    const uint64_t done_before = g_sync_done.load();
    AcquireSRWLockExclusive(&g_ticket_lock);
    for (uint64_t k = (T > done_before + kTickets ? T - kTickets : done_before) + 1; k <= T; k++) {
        Ticket& tk = g_tickets[k % kTickets];
        if (tk.progress) {
            handled[th++] = tk;
            tk.progress = nullptr;
        }
    }
    ReleaseSRWLockExclusive(&g_ticket_lock);
    bool points_done = false;
    auto points = [&] {
        if (points_done) {
            return;
        }
        points_done = true;
        const uint64_t budget_ms = g_sync_wait_ms / 2 ? g_sync_wait_ms / 2 : 1;
        const uint64_t wait_from = ticks();
        for (uint32_t i = 0; i < th; i++) {
            // Audit X4C #4: a point taken after the round's oldest ticket was asked may be signalled only after a
            // submission that waits (on the GPU) for a ticket this round signals: waiting for it is a cycle that only
            // the bound ends (50 ms a round in every game log). Such a point is not waited for (counted).
            if (handled[i].point && handled[i].point_ticket > done_before && !g_sync_point_all) {
                g_sync_point_skipped++;
                continue;
            }
            if (handled[i].point && handled[i].progress->GetCompletedValue() < handled[i].point) {
                g_sync_point_waits++;
                const uint64_t spent = ns_since(wait_from) / 1000000ull;
                if (!sync_fence_wait(handled[i].progress, handled[i].point,
                                     (DWORD)(spent < budget_ms ? budget_ms - spent : 0), event)) {
                    g_sync_point_late++;
                }
            }
        }
    };
    // (b) The ring's halves: a round fills the current half; when a record does not fit what is left, the half's
    // copies are executed and the round goes on in the other half (after the copies that last used it): every record
    // of the round is copied before the round's ticket is signalled.
    uint64_t value = 0;            // the last copy fence value of this round (0: nothing executed)
    uint32_t in_half = 0;          // copies recorded in the current half, not executed yet
    bool list_open = false, others_counted = false;
    auto open_half = [&]() -> bool {
        const uint32_t half = g_sync_half;
        if (!sync_fence_wait(g_sync_copy_fence, g_sync_half_value[half], 2000, event)) {
            host_device_check("texture sync staging");
            return false;   // still the GPU's (a lost device): nothing more is read this round
        }
        g_sync_alloc[half]->Reset();
        g_sync_list->Reset(g_sync_alloc[half], nullptr);
        list_open = true;
        g_sctx.list = g_sync_list;
        g_sctx.staging_lo = half * g_sync_half_bytes;
        g_sctx.staging_hi = g_sctx.staging_lo + g_sync_half_bytes;
        return true;
    };
    auto run_half = [&] {
        if (!list_open) {
            return;
        }
        own_close(g_sync_list, "the texture sync list");
        list_open = false;
        if (!in_half) {
            return;   // nothing recorded: the list is not executed (its allocator is reset at the next open)
        }
        points();
        if (!others_counted) {
            // #15: title queues with work in flight that no ticket of this round names: their lists are not ordered
            // with these copies (a race-free title does not sample what it writes; the console orders nothing either).
            others_counted = true;
            for (uint32_t q = 0; q < queue_count(); q++) {
                Queue* tq = queue_at(q);
                bool named = false;
                for (uint32_t i = 0; tq && i < th && !named; i++) {
                    named = handled[i].progress == tq->progress;
                }
                if (tq && tq->progress && !named && tq->progress->GetCompletedValue() < tq->progress_value) {
                    g_sync_other_queues++;
                }
            }
        }
        AcquireSRWLockExclusive(&g_copy_lock);
        host::ID3D12CommandList* lists[1] = {g_sync_list};
        g_copy_queue->ExecuteCommandLists(1, lists);
        value = ++g_sync_copied;
        g_copy_queue->Signal(g_sync_copy_fence, value);
        XS_PROBE("texture: copy queue ExecuteCommandLists (X4 sync)", value, 0);
        ReleaseSRWLockExclusive(&g_copy_lock);
        g_sync_half_value[g_sync_half] = value;
        g_sync_half ^= 1;
        in_half = 0;
    };
    uint64_t used = 0;
    uint32_t copied = 0;
    bool usable = m && open_half();
    used = g_sctx.staging_lo;
    for (uint32_t i = 0; i < m && usable; i++) {
        const uint32_t k = round[i];
        lock_x();
        if (!tex_live(k)) {
            unlock_x();
            continue;
        }
        Texture& t = g_tex[k];
        if (!(t.live && t.key == round_key[i] && t.state == kDirty && t.h)) {
            unlock_x();
            continue;
        }
        if (t.moving) {
            dirty_push(k);   // being moved (section 16 D25.3): the next round
            g_sync_wanted++;
            unlock_x();
            continue;
        }
        const uint64_t sync_ready_before = t.sync_ready;
        t.state = kSyncing;
        t.sync_ready = kAfterSync;   // its host texture gets a copy of this round: a drop waits for the round's value
        Texture copy = t;
        g_sbusy_from = t.address;
        g_sbusy_to = t.address + t.title_bytes;
        unlock_x();
        uint64_t epoch = xl_mem_epoch();   // I10: the epoch, then the arm, then the read
        Fill f = fill(g_sctx, copy, k, &used);
        if (f == kNoRoom && in_half) {
            run_half();   // (kNoRoom is answered before any page is held or armed)
            usable = open_half();
            used = g_sctx.staging_lo;
            epoch = xl_mem_epoch();
            f = usable ? fill(g_sctx, copy, k, &used) : kNoRoom;
        }
        lock_x();
        const bool alive = tex_live(k);
        const bool same = alive && g_tex[k].live && g_tex[k].key == copy.key && g_tex[k].h == copy.h && g_tex[k].state == kSyncing;
        g_sbusy_from = g_sbusy_to = 0;
        if (alive) {
            watch_finish(g_sctx, g_tex[k], same, f == kFilled);
        } else {
            nodes_drop(g_sctx.nodes);
            g_sctx.nodes = 0;
            g_sctx.watched = false;
        }
        if (f == kFilled) {
            in_half++;   // (also for a record that went meanwhile: its copy is in the list)
        }
        if (same) {
            Texture& cur = g_tex[k];
            if (f == kFilled) {
                cur.page_lo = g_sctx.page_lo;
                cur.page_hi = g_sctx.page_hi;
                cur.read_epoch = epoch;
                cur.uploads++;
                round[copied] = k;
                round_key[copied] = cur.key;
                round_unmap[copied] = copy.unmap_generation;
                round_epoch[copied++] = epoch;
                g_sync_records++;
                g_sync_bytes += cur.host_bytes;
            } else {
                cur.sync_ready = sync_ready_before;
                if (f == kTooLarge) {
                    cur.state = kDirty;
                    enqueue(k);   // larger than a half of the ring: the worker's queue (correct, unordered; counted)
                    g_sync_fallback++;
                } else if (f == kNoRoom) {
                    cur.state = kDirty;   // (a lost device only) the next round
                    dirty_push(k);
                } else if (f == kMissingFill) {
                    cur.state = kWaiting;
                    cur.read_epoch = epoch;
                    g_views_waiting++;
                } else {
                    cur.state = kFailed;
                    g_upload_failed++;
                }
            }
        }
        unlock_x();
        WakeAllConditionVariable(&g_busy_done);
    }
    if (!usable && m) {
        lock_x();   // records the round never reached stay dirty for the next one
        for (uint32_t i = 0; i < m; i++) {
            if (tex_live(round[i]) && g_tex[round[i]].live && g_tex[round[i]].state == kDirty) {
                dirty_push(round[i]);
            }
        }
        unlock_x();
    }
    run_half();
    if (g_sync_test_stall_ms && !stalled) {
        stalled = true;
        xl::log("d3d12_xs textures: TEST: the sync thread's first round sleeps %lu ms before its signal (XL_SYNC_TEST_STALL_MS)",
                g_sync_test_stall_ms);
        Sleep(g_sync_test_stall_ms);
    }
    // (c), second half: the ticket, after every copy of the round (the same queue, in order).
    // Audit X4C #5 (a): every GPU signal of the ticket fence is followed by one of g_sync_sig_fence with its count, so
    // the watchdog forces a value from the CPU only when every GPU signal asked so far has landed (comparing VALUES was
    // not enough: after a force of T a queued GPU signal of T counted as done, and landed after a force of T + 1).
    AcquireSRWLockExclusive(&g_copy_lock);
    const uint64_t s = T > g_sync_forced ? T : g_sync_forced;
    g_copy_queue->Signal(g_sync_fence, s);
    g_copy_queue->Signal(g_sync_sig_fence, ++g_sync_gpu_sigs);
    XS_PROBE("texture: ticket fence Signal on the copy queue", s, g_sync_forced);
    g_sync_queued = s > g_sync_queued ? s : g_sync_queued;
    ReleaseSRWLockExclusive(&g_copy_lock);
    for (uint32_t i = 0; i < th; i++) {
        g_lat_ring[g_lat_n.fetch_add(1) % kLat] = ns_since(handled[i].ticks);   // ticket asked -> its signal asked
        handled[i].progress->Release();
    }
    // (d) Writes that began while the round read (entries numbered after a record's epoch) are drained first, so that
    // such a record ends kDirty (I12) and the next submission repairs it (the title's race: it wrote during it).
    uint32_t late_shown = 0;
    const bool lost_late = sync_drain(cursor, &late_shown);
    lock_x();
    if (lost_late) {
        sync_lapped_mark();
    }
    if (late_shown) {
        g_sync_wanted++;   // #7: marked after this round's choice: the next submission takes a ticket for them
    }
    // Records of this round dropped meanwhile: their host textures wait for this round's copies (0: nothing was
    // executed, nothing writes them).
    for (uint32_t i = 0; i < g_deferred_n; i++) {
        if (g_deferred[i].sync_value == kAfterSync) {
            g_deferred[i].sync_value = value;
        }
    }
    for (uint32_t i = 0; i < g_kept_n; i++) {
        if (g_kept[i].sync_ready == kAfterSync) {
            g_kept[i].sync_ready = value;
        }
    }
    for (uint32_t i = 0; i < copied; i++) {
        if (!tex_live(round[i])) {
            continue;
        }
        Texture& t = g_tex[round[i]];
        if (!(t.live && t.key == round_key[i])) {
            continue;
        }
        if (t.sync_ready == kAfterSync) {
            t.sync_ready = value;
        }
        if (t.state != kSyncing) {
            continue;
        }
        g_cpu_reuploads++;
        t.up_frame = (uint32_t)counters.frames.load();
        if (lost_late || (t.watched && t.dirty_seq >= round_epoch[i]) || t.unmap_generation != round_unmap[i]) {
            t.state = kDirty;   // the title wrote during the submission (its race): the next submission repairs it
            t.dirty_ticks = ticks();
            dirty_push(round[i]);
            g_sync_wanted++;
            g_dirty_during_read++;
        } else {
            t.state = kCurrent;
        }
        if (!t.shown) {
            publish(round[i]);   // belt for #1 (the choice takes only published records): complete now, shown
        }
    }
    unlock_x();
    // (e)
    g_sync_rounds++;
    g_sync_empty_rounds += copied == 0;
    g_sync_round_ns += ns_since(from);
    g_sync_done.store(T, std::memory_order_release);
    ends_flush();
}

DWORD WINAPI sync_main(void*) {
    uint64_t cursor = xl_mem_epoch();
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (;;) {
        if (WaitForSingleObject(g_sync_event, 100) == WAIT_TIMEOUT &&
            g_sync_done.load(std::memory_order_acquire) >= g_sync_asked.load(std::memory_order_acquire)) {
            // Audit X4C #7: a round's drain stops at an entry not yet written to its end; without a new hit nobody would
            // read it. On its 100 ms tick the thread reads what is left; a shown CPU-filled record it marks asks the
            // next submission for a ticket.
            uint32_t shown = 0;
            g_sync_tick_drains++;
            const bool lost = sync_drain(cursor, &shown);
            if (lost || shown) {
                lock_x();
                if (lost) {
                    sync_lapped_mark();
                }
                unlock_x();
                g_sync_tick_marked += shown;
                g_sync_wanted++;
            }
            ends_flush();
        }
        while (g_sync_done.load(std::memory_order_acquire) < g_sync_asked.load(std::memory_order_acquire)) {
            sync_round(cursor, event);
        }
    }
}

void start() {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            {
                wchar_t rec[16];
                if (GetEnvironmentVariableW(L"XL_TEXTURE_RECORDS_OLD", rec, 16) && rec[0] == L'1') {
                    g_records_old = true;
                }
                if (GetEnvironmentVariableW(L"XL_TEXTURE_RECORDS_MAX", rec, 16)) {
                    const uint32_t want = (uint32_t)_wtoi(rec);
                    uint32_t p2 = 256;
                    while (p2 < want && p2 < kMax) {
                        p2 <<= 1;
                    }
                    g_records_max = p2;
                    g_hash_cap = 2 * g_records_max;
                }
            }
            {
                wchar_t probe[4];
                if (GetEnvironmentVariableW(L"XL_TEXTURE_PROBE", probe, 4) == 1 && probe[0] == L'1') {   // (see g_probe)
                    g_probe_targets = new std::multimap<uint64_t, ProbeTarget>();
                    g_probe_hash = (ProbeHash*)VirtualAlloc(nullptr, sizeof(ProbeHash) * (size_t)g_records_max,
                                                            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                    g_probe = g_probe_hash != nullptr;
                    xl::log("d3d12_xs textures: XL_TEXTURE_PROBE=1: raw views over targets placed elsewhere and raw records "
                            "that changed without a journal entry are counted (development; %s)",
                            g_probe ? "on" : "no memory for the hashes: off");
                }
            }
            g_tex = (Texture*)VirtualAlloc(nullptr, sizeof(Texture) * (size_t)g_records_max, MEM_RESERVE, PAGE_READWRITE);
            g_hash = (uint32_t*)VirtualAlloc(nullptr, sizeof(uint32_t) * (size_t)g_hash_cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            g_queue = (uint32_t*)VirtualAlloc(nullptr, sizeof(uint32_t) * (size_t)g_records_max, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            g_park = (uint32_t*)VirtualAlloc(nullptr, sizeof(uint32_t) * (size_t)g_records_max, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            g_anodes = (AddrNode*)VirtualAlloc(nullptr, sizeof(AddrNode) * (size_t)kAddrMax, MEM_RESERVE, PAGE_READWRITE);
            g_abucket = (uint32_t*)VirtualAlloc(nullptr, sizeof(uint32_t) * kAddrBuckets, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            g_targets = (Target*)VirtualAlloc(nullptr, sizeof(Target) * kTargets, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            g_deferred = (Deferred*)VirtualAlloc(nullptr, sizeof(Deferred) * (size_t)kDeferredMax, MEM_RESERVE, PAGE_READWRITE);
            {
                wchar_t slots[16];
                if (GetEnvironmentVariableW(L"XL_TEXTURE_SLOTS", slots, 16)) {
                    const uint32_t want = (uint32_t)_wtoi(slots);
                    g_slots_cap = want < 1024 ? 1024 : want > kSlotsMax ? kSlotsMax : want;
                }
            }
            g_slots = (Slot*)VirtualAlloc(nullptr, sizeof(Slot) * (size_t)g_slots_cap, MEM_RESERVE, PAGE_READWRITE);
            // Eviction's candidate list: reserved and committed for g_records_max entries.
            g_candidates = (Candidate*)VirtualAlloc(nullptr, sizeof(Candidate) * (size_t)g_records_max, MEM_RESERVE | MEM_COMMIT,
                                                    PAGE_READWRITE);
            mem::rows[mem::R_TABLES].grow((int64_t)(sizeof(uint32_t) * ((size_t)g_hash_cap + 2 * (size_t)g_records_max) +
                                                    sizeof(Target) * kTargets + sizeof(Candidate) * (size_t)g_records_max +
                                                    sizeof(uint32_t) * kAddrBuckets));
            wchar_t value[16];
            if (GetEnvironmentVariableW(L"XL_TEXTURE_BUDGET_MB", value, 16)) {
                g_budget_override = (uint64_t)_wtoi64(value) << 20;
            }
            if (GetEnvironmentVariableW(L"XL_VRAM_TARGET_MB", value, 16)) {
                const int64_t mb = _wtoi64(value);
                g_vram_target_on = mb > 0 && mb <= (UINT64_MAX >> 20);
                if (g_vram_target_on) g_vram_target_override = uint64_t(mb) << 20;
            } else {
                // The explicit hard-cap probes isolate the pressure valve.
                g_vram_target_on = !g_budget_override && !vram::explicit_limit();
            }
            g_evict = true;   // the user's rule: never above the budget (XL_TEXTURE_EVICT=0: off, for an A/B)
            if (GetEnvironmentVariableW(L"XL_TEXTURE_TEST_STALL_MS", value, 16)) {
                g_test_stall_ms = (DWORD)_wtoi(value);
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_SWEEP", value, 16)) {
                g_sweep_on = value[0] != L'0';
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_ORPHAN_FRAMES", value, 16)) {
                kOrphanFrames = (uint32_t)_wtoi(value);
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_ORPHAN_MS", value, 16)) {
                g_orphan_ns = (uint64_t)_wtoi64(value) * 1000000ull;
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_EVICT", value, 16)) {
                g_evict = value[0] != L'0';
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_VALVE", value, 16)) {
                g_valve_legacy = wcscmp(value, L"legacy") == 0;
            }
            // Section 16: switches of S1 / S2 (each mechanism has one; read once).
            if (GetEnvironmentVariableW(L"XL_TEXTURE_SUPERSEDE", value, 16)) {
                g_supersede_on = value[0] != L'0';
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_DEFER_DRAIN", value, 16) && value[0] == L'1') {
                g_defer_drain = true;   // the control of xstest --defer: the old table (drain and free all at 4,096)
                xl::log("d3d12_xs textures: XL_TEXTURE_DEFER_DRAIN=1: deferred releases are freed after a drain when 4,096 "
                        "wait (the old behaviour: frees what recordings may still name)");
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_PENDING", value, 16)) {
                g_pending_on = value[0] != L'0';
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_PACE_MB", value, 16)) {
                g_pace_limit = (uint64_t)_wtoi64(value) << 20;
            }
            if (GetEnvironmentVariableW(L"XL_VRAM_COMPACT", value, 16)) {
                g_compact_on = value[0] != L'0';
            }
            if (GetEnvironmentVariableW(L"XL_VRAM_COMPACT_MB", value, 16) && _wtoi(value) > 0) {
                g_compact_limit = (uint64_t)_wtoi64(value) << 20;
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_LIMIT_OLD", value, 16)) {
                g_limit_old = value[0] == L'1';
            }
            g_vram_target_on = g_vram_target_on && g_evict && !g_valve_legacy && !g_limit_old;
            // Every object of the upload side is checked (finding 14): without one of them nothing is uploaded and
            // texture views stay null views (said once, counted as "upload side missing").
            host::D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = host::D3D12_COMMAND_LIST_TYPE_COPY;
            HRESULT hr = g_host.device->CreateCommandQueue(&qd, __uuidof(host::ID3D12CommandQueue), (void**)&g_copy_queue);
            if (SUCCEEDED(hr)) {
                hr = g_host.device->CreateCommandAllocator(host::D3D12_COMMAND_LIST_TYPE_COPY,
                                                           __uuidof(host::ID3D12CommandAllocator), (void**)&g_copy_allocator);
            }
            if (SUCCEEDED(hr)) {
                hr = g_host.device->CreateCommandList(0, host::D3D12_COMMAND_LIST_TYPE_COPY, g_copy_allocator, nullptr,
                                                      __uuidof(host::ID3D12GraphicsCommandList), (void**)&g_copy_list);
            }
            if (SUCCEEDED(hr)) {
                g_copy_list->Close();
                hr = g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&g_fence);
            }
            host::D3D12_HEAP_PROPERTIES heap{};
            heap.Type = host::D3D12_HEAP_TYPE_UPLOAD;
            host::D3D12_RESOURCE_DESC d{};
            d.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Width = kStaging;
            d.Height = d.DepthOrArraySize = d.MipLevels = 1;
            d.SampleDesc.Count = 1;
            d.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(hr)) {
                hr = g_host.device->CreateCommittedResource(&heap, host::D3D12_HEAP_FLAG_NONE, &d,
                                                            host::D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                            __uuidof(host::ID3D12Resource), (void**)&g_staging);
            }
            if (SUCCEEDED(hr)) {
                hr = g_staging->Map(0, nullptr, (void**)&g_staging_cpu);
                if (SUCCEEDED(hr)) {
                    mem::rows[mem::R_STAGING].make((int64_t)kStaging);
                    xl_mem_report_commit(XL_COMMIT_STAGING, (int64_t)kStaging);
                }
            }
            if (SUCCEEDED(hr) && g_test_stall_ms) {
                g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&g_test_stall);
                xl::log("d3d12_xs textures: TEST: the first upload batch waits %lu ms on the GPU (XL_TEXTURE_TEST_STALL_MS)",
                        g_test_stall_ms);
            }
            if (SUCCEEDED(hr) && (!g_tex || !g_hash || !g_queue || !g_targets || !g_slots || !g_park || !g_deferred)) {
                hr = E_OUTOFMEMORY;
            }
            g_wctx.list = g_copy_list;
            g_wctx.staging = g_staging;
            g_wctx.staging_cpu = g_staging_cpu;
            g_wctx.staging_lo = 0;
            g_wctx.staging_hi = kStaging;
            // X4 (docs\unified-memory-design.md 15): the page chains (reserved, committed as they grow), and the sync
            // thread with its ticket fence, its copy fence, its staging ring and command list.
            if (GetEnvironmentVariableW(L"XL_TEXTURE_WATCH", value, 16)) {
                g_watch_on = value[0] != L'0';
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_SYNC", value, 16)) {
                g_sync_on = value[0] != L'0';
            }
            if (GetEnvironmentVariableW(L"XL_SYNC_WAIT_MS", value, 16)) {
                const int ms = _wtoi(value);
                g_sync_wait_ms = ms < 2 ? 2 : (uint64_t)ms;
            }
            if (GetEnvironmentVariableW(L"XL_SYNC_TEST_STALL_MS", value, 16)) {
                g_sync_test_stall_ms = (DWORD)_wtoi(value);
            }
            if (GetEnvironmentVariableW(L"XL_SYNC_TEST_HOLD_MS", value, 16)) {
                g_sync_test_hold_ms = (DWORD)_wtoi(value);
            }
            if (GetEnvironmentVariableW(L"XL_SYNC_WATCHDOG", value, 16)) {
                g_watchdog_on = value[0] != L'0';
            }
            if (GetEnvironmentVariableW(L"XL_TEXTURE_TEST_BUSY_MS", value, 16)) {
                g_test_busy_ms = (DWORD)_wtoi(value);
            }
            if (GetEnvironmentVariableW(L"XL_SYNC_POINT_ALL", value, 16)) {
                g_sync_point_all = value[0] == L'1';
            }
            if (GetEnvironmentVariableW(L"XL_SYNC_SELECT", value, 16)) {
                g_select_shown = value[0] == L's';   // "shown": the choice before audit X4C (every class through rounds)
            }
            uint64_t sync_mb = 32;
            if (GetEnvironmentVariableW(L"XL_SYNC_STAGING_MB", value, 16)) {
                const int mb = _wtoi(value);
                sync_mb = mb < 2 ? 2 : mb > 1024 ? 1024 : (uint64_t)mb;
            }
            g_nodes = (PageNode*)VirtualAlloc(nullptr, sizeof(PageNode) * (size_t)kNodesMax, MEM_RESERVE, PAGE_READWRITE);
            g_page_head = (uint32_t*)VirtualAlloc(nullptr, sizeof(uint32_t) * (size_t)kChainPages, MEM_RESERVE, PAGE_READWRITE);
            g_end_pages = (uint32_t*)VirtualAlloc(nullptr, sizeof(uint32_t) * (size_t)kNodesMax, MEM_RESERVE, PAGE_READWRITE);
            g_dirty = (uint32_t*)VirtualAlloc(nullptr, sizeof(uint32_t) * (size_t)g_records_max, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (g_dirty) {
                mem::rows[mem::R_TABLES].grow((int64_t)(sizeof(uint32_t) * (size_t)g_records_max));
            }
            if (!g_nodes || !g_page_head || !g_end_pages || !g_dirty) {
                g_watch_on = false;
            }
            g_sync_on = g_sync_on && g_watch_on;
            if (SUCCEEDED(hr) && g_sync_on) {
                HRESULT sh = g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&g_sync_fence);
                if (SUCCEEDED(sh)) {
                    sh = g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&g_sync_copy_fence);
                }
                if (SUCCEEDED(sh)) {
                    sh = g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&g_sync_sig_fence);
                }
                for (int a = 0; a < 2 && SUCCEEDED(sh); a++) {
                    sh = g_host.device->CreateCommandAllocator(host::D3D12_COMMAND_LIST_TYPE_COPY,
                                                               __uuidof(host::ID3D12CommandAllocator), (void**)&g_sync_alloc[a]);
                }
                if (SUCCEEDED(sh)) {
                    sh = g_host.device->CreateCommandList(0, host::D3D12_COMMAND_LIST_TYPE_COPY, g_sync_alloc[0], nullptr,
                                                          __uuidof(host::ID3D12GraphicsCommandList), (void**)&g_sync_list);
                }
                if (SUCCEEDED(sh)) {
                    own_close(g_sync_list, "the texture sync list");
                    d.Width = sync_mb << 20;
                    sh = g_host.device->CreateCommittedResource(&heap, host::D3D12_HEAP_FLAG_NONE, &d,
                                                                host::D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                                __uuidof(host::ID3D12Resource), (void**)&g_sync_staging);
                }
                if (SUCCEEDED(sh)) {
                    sh = g_sync_staging->Map(0, nullptr, (void**)&g_sync_staging_cpu);
                }
                if (SUCCEEDED(sh)) {
                    mem::rows[mem::R_SYNC_STAGING].make((int64_t)(sync_mb << 20));
                    xl_mem_report_commit(XL_COMMIT_STAGING, (int64_t)(sync_mb << 20));
                    g_sync_half_bytes = (sync_mb << 20) / 2;
                    g_sctx.staging = g_sync_staging;
                    g_sctx.staging_cpu = g_sync_staging_cpu;
                    g_sctx.list = g_sync_list;
                    g_sync_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    g_watchdog_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    g_sync_thread = g_sync_event ? CreateThread(nullptr, 0, sync_main, nullptr, 0, nullptr) : nullptr;
                    HANDLE watchdog = g_watchdog_event ? CreateThread(nullptr, 0, watchdog_main, nullptr, 0, nullptr) : nullptr;
                    if (watchdog) {
                        SetThreadDescription(watchdog, L"xs ticket watchdog");   // (normal priority: audit X4C #5)
                        CloseHandle(watchdog);
                    }
                    sh = g_sync_thread && watchdog ? S_OK : E_FAIL;
                }
                if (FAILED(sh)) {
                    xl::log("d3d12_xs textures: the sync thread's objects could not be made (%#lx): CPU-written textures go to "
                            "the upload worker (step C1 alone)", sh);
                    g_sync_on = false;
                } else {
                    SetThreadDescription(g_sync_thread, L"xs texture sync");
                    g_sync_ready.store(true, std::memory_order_release);
                }
            }
            if (SUCCEEDED(hr)) {
                g_upload_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                hr = g_upload_wake ? S_OK : HRESULT_FROM_WIN32(GetLastError());
            }
            if (SUCCEEDED(hr) && g_host.adapter && g_evict && !g_valve_legacy) {
                g_budget_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (g_budget_event) {
                    const HRESULT notified = g_host.adapter->RegisterVideoMemoryBudgetChangeNotificationEvent(
                        g_budget_event, &g_budget_cookie);
                    if (FAILED(notified)) {
                        CloseHandle(g_budget_event);
                        g_budget_event = nullptr;
                        xl::log("d3d12_xs textures: DXGI budget notifications unavailable (%#lx)", notified);
                    }
                }
            }
            if (SUCCEEDED(hr)) {
                g_worker = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
                hr = g_worker ? S_OK : HRESULT_FROM_WIN32(GetLastError());
            }
            if (FAILED(hr)) {
                if (g_budget_event) {
                    g_host.adapter->UnregisterVideoMemoryBudgetChangeNotification(g_budget_cookie);
                    CloseHandle(g_budget_event);
                    g_budget_event = nullptr;
                }
                if (g_upload_wake) {
                    CloseHandle(g_upload_wake);
                    g_upload_wake = nullptr;
                }
                xl::log("d3d12_xs textures: the upload side could not be made (%#lx): texture views stay null views", hr);
                return TRUE;
            }
            SetThreadDescription(g_worker, L"xs texture uploads");
            g_ready.store(true, std::memory_order_release);
            xl::log("d3d12_xs textures: upload worker, copy queue and %llu MiB of staging ready (eviction %s, budget %s; "
                    "sweep of textures no descriptor shows %s, after %u frames); X4 write watch of CPU-filled textures %s, "
                    "sync thread %s (%llu MiB staging ring, tickets bounded by %llu ms)",
                    kStaging >> 20, g_evict ? "on" : "off",
                    g_budget_override ? "XL_TEXTURE_BUDGET_MB" : "vram limit", g_sweep_on ? "on" : "OFF (XL_TEXTURE_SWEEP=0)",
                    kOrphanFrames, g_watch_on ? "on" : "OFF (XL_TEXTURE_WATCH=0)",
                    g_sync_on ? "on" : g_watch_on ? "OFF (XL_TEXTURE_SYNC=0: written textures go to the upload worker)" : "off",
                    g_sync_on ? (unsigned long long)(g_sync_half_bytes * 2 >> 20) : 0ull, g_sync_wait_ms);
            return TRUE;
        },
        nullptr, nullptr);
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// The module's side.
// ---------------------------------------------------------------------------------------------------------------
TextureVram texture_vram_sample() {
    const uint64_t at = g_vram_sampled_at.load(std::memory_order_acquire);
    return {g_vram_live.load(std::memory_order_relaxed), g_vram_cache.load(std::memory_order_relaxed),
            g_vram_holds.load(std::memory_order_relaxed), at};
}
uint64_t texture_vram_target() { return g_vram_target.load(std::memory_order_relaxed); }

void texture_target_placed(Resource* r) {
    start();
    if (!g_targets) {
        return;
    }
    if (g_probe) {
        probe_target_add(r, probe_size_of(r));   // XL_TEXTURE_PROBE (a)
    }
    AcquireSRWLockExclusive(&g_lock);
    target_insert(r);
    ReleaseSRWLockExclusive(&g_lock);
}
std::atomic<uint64_t> g_objects_deferred, g_objects_at_once;
bool g_release_now;   // XL_RESOURCE_RELEASE_NOW=1
void host_object_gone(host::ID3D12Resource* h, vram::Place place) {
    static const bool now = [] {
        wchar_t value[8];
        const bool on = GetEnvironmentVariableW(L"XL_RESOURCE_RELEASE_NOW", value, 8) && value[0] == L'1';
        if (on) {
            xl::log("d3d12_xs: XL_RESOURCE_RELEASE_NOW=1: host objects of released title resources go at the call (the old "
                    "behaviour: under lists that still name them)");
        }
        return g_release_now = on;
    }();
    start();   // the list's worker (made once)
    if (now || !g_worker) {
        g_objects_at_once.fetch_add(1, std::memory_order_relaxed);
        h->Release();
        vram::release(place);
        return;
    }
    g_objects_deferred.fetch_add(1, std::memory_order_relaxed);
    lock_x();
    defer_release(h, place, (uint64_t)place.size4k * 4096, 0, 0);
    unlock_x();
    SetEvent(g_upload_wake);
}
void texture_target_gone(Resource* r) {
    if (!g_targets) {
        return;
    }
    if (g_probe) {
        probe_target_remove(r);   // XL_TEXTURE_PROBE (a)
    }
    AcquireSRWLockExclusive(&g_lock);
    for (uint32_t h = (uint32_t)(r->address >> 12) & (kTargets - 1), n = 0; n < kTargets && g_targets[h].address;
         h = (h + 1) & (kTargets - 1), n++) {
        if (g_targets[h].r == r) {
            g_targets[h].r = nullptr;   // a tombstone: the address stays so that probing continues past it
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// ---------------------------------------------------------------------------------------------------------------
// Placed textures the GPU does not write (xs.h, placed_cpu_texture; unified-memory design 15.2 "Step 1 of the green
// finding", 15.6 step A). Their views come to texture_view with the resource's description and address (xs_device.cpp,
// placed_cpu_srv), so they are records like raw views. Here: the copy-destination conversion and the copy source.
// The archived layer kept a host texture per resource and re-copied title memory into it every frame; here the
// resource has none until the GPU writes it, and then it takes the one its record already has (no second copy).
// ---------------------------------------------------------------------------------------------------------------
// XL_PLACED_CPU_TEXTURES=0: such textures get an empty host texture of their own again (the state before step A: the
// green video frames). Read once. The A/B control of `xstest --cpu-texture` (build.cmd runs it and expects a failure).
bool texture_same_family(host::DXGI_FORMAT view, host::DXGI_FORMAT resource) { return same_family(view, resource); }

// srvfix (2026-12-05): a raw texture SRV (CreatePlacedRawShaderResourceViewX, xs_device.cpp create_raw_srv) at the
// address of a GPU-written target that has no host object yet. Before, texture_view gave such a view a null stand-in
// ("raw views of GPU-written targets not realised yet (null)") in R32_UINT (null_srv_desc), and it stayed null until the
// title wrote the descriptor again: the title writes the R9G9B9E5_SHAREDEXP views of its R32_UINT light targets once,
// BEFORE the target's first UAV realises it, and copies them into its tables every frame, so ~130 dispatches per frame
// (the lighting ExecuteIndirects of root 0 entry 80, the light filters of root 0 entry 56) were refused as "float typed
// SRV bound to an unsigned integer view" against that stand-in. Now the target is realised first, outside every entry
// stripe and outside the texture lock (realisation may evict, place, map tiles: the same rule as uav_twins_first), and
// the view then shows the target as any later view does (castable R9G9B9E5 views of R32 targets, xs_cast.h). Exact:
// the SRV reads the same host texture the title's UAVs write. Bounded: only targets a raw SRV names (25 in a 300 s world
// run), over the tile arena where the target's pages are shared (xs_home.cpp), as when its own UAV realises it.
// srvfix2 (audit srvfix S1-S3, N2, N4):
//  - S1 lifetime: the target is found under g_lock and a reference taken there when it still has one (increment if
//    nonzero), dropped after the realisation. Why not the realise stripe in resource_destroy: the record would still be
//    freed between this lookup and the stripe (destroy may run whole in that window); closing that window would need
//    the stripe taken under g_lock here (g_lock, then stripe) while destroy holds it across texture_target_gone's
//    g_lock (stripe, then g_lock): a lock-order inversion. The record's lifetime is its reference count
//    (unknown_release -> resource_destroy), and the table is a weak pointer whose entry goes under g_lock exclusive
//    before the record is freed: so a count read under g_lock shared is of a live record, and a count of 0 means its
//    destroy has begun (left alone).
//  - S2: only the target whose description serves this view (target_for_view); none: nothing realised, the view stays
//    null and is counted in texture_view ("raw views with no matching target at their address").
//  - S3: bytes realised for views, over the tile arena and in memory of their own (the latter bounded by
//    XL_VIEW_TARGET_OWN_MB, xs_resource.cpp), logged with the texture counters and in the home census.
//  - N2: a failed or refused realisation is remembered on the record (kResourceViewFailed): not tried again.
//  - N4: counted only when this call made the host object.
// XL_RAW_TARGET_REALIZE=0 (control only): the null stand-in as before.
static std::atomic<uint64_t> g_views_target_realized, g_views_target_realize_failed, g_views_target_failed_before,
    g_views_target_realized_arena_bytes, g_views_target_realized_own_bytes, g_views_target_gone_meanwhile;
static const bool g_raw_target_realize = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_RAW_TARGET_REALIZE", v, 4) == 1 && v[0] == L'0');
}();
static host::DXGI_FORMAT view_host_format(const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* view) {
    // (as texture_view: D16_UNORM_S8_UINT reads its depth plane as R16_UNORM)
    return (unsigned)view->Format == kD16S8 ? host::DXGI_FORMAT_R16_UNORM : host_format(view->Format);
}
// Under g_lock: a reference on r unless its last one is gone (increment if nonzero; see S1 above).
static bool target_ref_if_alive(Resource* r) {
    volatile long* count = (volatile long*)&r->m_RefCount;
    for (long c = *count; c > 0;) {
        const long seen = _InterlockedCompareExchange(count, c + 1, c);
        if (seen == c) return true;
        c = seen;
    }
    return false;
}
void texture_target_realize(const D3D12_RESOURCE_DESC* resource, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* view) {
    if (!g_targets || !g_raw_target_realize) {
        return;
    }
    const host::DXGI_FORMAT format = view_host_format(view);
    uint32_t aliases = 0, fitting = 0;
    AcquireSRWLockShared(&g_lock);
    Resource* target = target_for_view(view->ResourceLocation, resource, view, format, &aliases, &fitting);
    bool held = false;
    if (target && !target->h) {
        if (target->flags & kResourceViewFailed) {
            g_views_target_failed_before.fetch_add(1, std::memory_order_relaxed);
        } else {
            held = target_ref_if_alive(target);
            if (!held) g_views_target_gone_meanwhile.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockShared(&g_lock);
    if (!held) {
        return;
    }
    bool made = false;
    uint64_t own = 0;
    if (SUCCEEDED(resource_realize_for_view(target, &made, &own)) && target->h) {
        if (made) {
            g_views_target_realized.fetch_add(1, std::memory_order_relaxed);
            if (own) {
                g_views_target_realized_own_bytes.fetch_add(own, std::memory_order_relaxed);
            } else {
                g_views_target_realized_arena_bytes.fetch_add(home::target_host_bytes(target), std::memory_order_relaxed);
            }
        }
    } else {
        g_views_target_realize_failed.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> said;
        if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
            const ViewOwnStats s = resource_view_own_stats();
            xl::log("d3d12_xs: the target at %#llx (%llu x %u x %u, %u mips, format %u) got no host object for a raw view "
                    "(%s); its views stay null (not tried again)", (unsigned long long)target->address,
                    (unsigned long long)target->width, (unsigned)target->height, (unsigned)target->depth_or_array,
                    (unsigned)target->mips, (unsigned)target->format,
                    s.live >= s.cap ? "memory of its own beyond XL_VIEW_TARGET_OWN_MB" : "the host refused it, or its bound");
        }
    }
    target->m_pFunction->Release(target);   // (the last reference if the title let go meanwhile: its destroy runs here)
}

host::ID3D12Resource* texture_target_ref(uint64_t address) {
    if (!g_targets) {
        return nullptr;
    }
    AcquireSRWLockShared(&g_lock);
    Resource* target = target_at(address);
    host::ID3D12Resource* h = target ? target->h : nullptr;
    if (h) {
        h->AddRef();   // under the lock: the target cannot end between the lookup and the reference
    }
    ReleaseSRWLockShared(&g_lock);
    return h;
}

void texture_dump_refs(uint64_t address, void* context,
                       void (*collect)(void*, host::ID3D12Resource*, uint64_t, host::DXGI_FORMAT)) {
    if (address == UINT64_MAX) return;
    AcquireSRWLockExclusive(&g_lock);   // records_over stamps the records it visits
    auto use = [&](uint32_t i) {
        const Texture& t = g_tex[i];
        if (!t.live || !t.h || !t.title_bytes || !shown_now(t) || address < t.address ||
            address - t.address >= t.title_bytes) return;
        t.h->AddRef();
        collect(context, t.h, t.address, host_format(t.desc.Format));
    };
    if (g_abucket) records_over(address, address + 1, use);
    else if (g_tex)
        for (uint32_t i = 1; i < g_records_max; ++i)
            if (tex_live(i)) use(i);
    ReleaseSRWLockExclusive(&g_lock);
}

bool placed_cpu_textures() {
    static const bool on = [] {
        char v[4] = {};
        return !(GetEnvironmentVariableA("XL_PLACED_CPU_TEXTURES", v, sizeof v) && v[0] == '0');
    }();
    return on;
}
// The next texture_view on this thread is a placed CPU texture's (xs_device.cpp placed_cpu_srv): its record keeps the
// TYPED format (section 16 D24.1 applies to raw views only): its host texture may move to the resource when the GPU
// writes it (texture_placed_take), and the resource's own views may name no format.
thread_local bool t_placed_view;
void texture_placed_viewed() {
    g_placed_views.fetch_add(1, std::memory_order_relaxed);
    t_placed_view = true;
}

namespace {
// The title's description of a record names the same texture as `d` (a raw view may name another description at
// the same address: a different texture over the same bytes, which is left alone).
bool same_texture(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels &&
           (a.Format == b.Format || (!g_records_old && typeless_of(host_format(a.Format)) == typeless_of(host_format(b.Format))));
}
uint64_t placed_key(uint64_t address, const D3D12_RESOURCE_DESC* d, host::DXGI_FORMAT format) {
    return canonical_key(address, d, format);
}
}  // namespace

// The title updates its glyph atlas through Map/Unmap in a committed write-combined pool. The pool has no
// physical page watch. Reuse the ordered texture copy at the next submission and keep the existing SRV slots.
void texture_placed_wrote(const Resource* r) {
    if (!g_ready.load(std::memory_order_acquire)) {
        return;
    }
    D3D12_RESOURCE_DESC desc;
    resource_desc_of(r, &desc);
    const host::DXGI_FORMAT format = host_format(desc.Format);
    const D3D12_RESOURCE_DESC clean = clean_desc(&desc);
    const uint64_t key = placed_key(r->address, &desc, format);
    lock_x();
    if (const uint32_t i = find_record(key, r->address, clean, format)) {
        Texture& t = g_tex[i];
        if (!t.watched && t.cls == kClsCpu) {
            t.unmap_generation++;
            g_placed_cpu_unmaps.fetch_add(1, std::memory_order_relaxed);
            if (t.state == kCurrent && t.h) {
                cpu_written(i, xl_mem_epoch(), false);
                if (g_sync_on) {
                    g_sync_wanted.fetch_add(1, std::memory_order_release);
                }
            }
        }
    }
    unlock_x();
}

bool texture_placed_take(Resource* r, const D3D12_RESOURCE_DESC* d) {
    start();
    if (!g_ready.load(std::memory_order_acquire)) {
        return false;
    }
    const host::DXGI_FORMAT format = host_format(d->Format);
    const D3D12_RESOURCE_DESC clean = clean_desc(d);
    const uint64_t key = placed_key(r->address, d, format);
    bool moved = false;
    AcquireSRWLockExclusive(&g_drop_lock);   // (the order of every path that ends host textures)
    AcquireSRWLockExclusive(&g_lock);
    if (const uint32_t i = find_record(key, r->address, clean, format)) {
        Texture& t = g_tex[i];
        if (t.live && t.h && t.shown && t.state == kCurrent && !t.pinned && !t.moving && t.format == format &&
            copy_done(t.ready) && sync_copy_done(t.sync_ready)) {
            r->h = t.h;
            r->place = t.place;
            mem::rows[mem::R_TEXTURES].drop((int64_t)t.host_bytes);   // a resource's now (vram's block rows keep it)
            blk_unlink(i);
            t.h = nullptr;
            t.place = {};
            t.shown = false;
            slots_free(t);   // the slots show this very object: left as they are
            record_free(i);
            g_placed_moved++;
            moved = true;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    ReleaseSRWLockExclusive(&g_drop_lock);
    return moved;
}

void texture_placed_gpu_written(Resource* r, const D3D12_RESOURCE_DESC* d) {
    start();
    g_placed_then_gpu++;
    if (!g_targets || !g_tex) {
        return;
    }
    const host::DXGI_FORMAT own = r->h ? r->h->GetDesc().Format : host::DXGI_FORMAT_UNKNOWN;
    if (g_probe) {
        probe_target_add(r, probe_size_of(r));   // XL_TEXTURE_PROBE (a)
    }
    AcquireSRWLockExclusive(&g_drop_lock);
    AcquireSRWLockExclusive(&g_lock);
    target_insert(r);
    for_each_live([&](uint32_t k) {
        Texture& t = g_tex[k];
        if (!t.live || t.address != r->address || !same_texture(t.desc, *d)) {
            return;
        }
        for (uint32_t s = t.slot_list; s; s = g_slots[s].next) {
            const host::DXGI_FORMAT f = g_slots[s].desc.Format;
            const bool fits = r->h && (f == own || same_family(f, own));
            g_placed_retired_null += !fits;
            slot_write(s, fits ? r->h : nullptr, nullptr, false);
        }
        slots_free(t);
        if (t.h && t.pinned) {
            keep_pinned(k);   // finding 2: an untracked copy may still show it
        } else if (t.h) {
            if (t.state == kQueued) {
                t.ready = g_submitted.load() + 1;   // the worker may have recorded a copy into it: its next batch
            }
            drop_host(k);
        }
        record_free(k);
        g_placed_retired++;
    });
    ReleaseSRWLockExclusive(&g_lock);
    ReleaseSRWLockExclusive(&g_drop_lock);
}

host::ID3D12Resource* texture_placed_source(Resource* r, const D3D12_RESOURCE_DESC* d) {
    start();
    const host::DXGI_FORMAT format = host_format(d->Format);
    if (!g_ready.load(std::memory_order_acquire) || format == host::DXGI_FORMAT_UNKNOWN) {
        g_placed_lend_missed++;
        return nullptr;
    }
    const D3D12_RESOURCE_DESC clean = clean_desc(d);
    const uint64_t key = placed_key(r->address, d, format);
    host::ID3D12Resource* h = nullptr;
    bool make = false;
    AcquireSRWLockExclusive(&g_lock);
    if (Resource* target = target_at(r->address)) {
        // A GPU-written twin at the same address holds the bytes on the GPU side (as for a view: texture_view).
        h = target->h && target->h->GetDesc().Format == format ? target->h : nullptr;
    } else if (const uint32_t i = find_record(key, r->address, clean, format)) {
        Texture& t = g_tex[i];
        t.last_view = (uint32_t)counters.frames.load();   // a use: not evicted under this list
        t.last_view_ticks = ticks();
        t.view_seq = xl_mem_epoch();
        if (t.h && t.shown) {
            h = t.h;
            t.lent = true;   // audit X4C #12: read by a copy since its last sync: counts as shown for the round
            if (t.state == kStale) {
                enqueue(i);   // section 16 D24.3: read by a copy (lent as it is, read again for the next)
            } else if (t.state == kDirty && !t.in_dirty) {
                // written by the title's CPU: this list is submitted next, its ticket's round copies it before the list
                dirty_push(i);
                g_sync_wanted++;
            }
        } else if (!t.h && t.state == kNone && t.title_bytes) {
            enqueue(i);   // a record no slot asked an upload for yet
        }
    } else {
        make = true;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (make) {
        // Read by a copy before any view: the record is made and queued now, the copy is left out (counted). The
        // layout library is asked before the lock, as in texture_view.
        uint64_t size = 0, alignment = 0;
        const bool layout_ok = xg_layout(&clean, &size, &alignment);
        AcquireSRWLockExclusive(&g_lock);
        if (const uint32_t i = record_take(r->address, key, d, format, layout_ok, size)) {
            Texture& t = g_tex[i];
            t.last_view = (uint32_t)counters.frames.load();
            t.last_view_ticks = ticks();
            t.cls = kClsCpu;   // a placed texture the GPU does not write (audit X4C #6)
            if (!t.title_bytes) {
                t.state = kFailed;
            } else if (!t.h && t.state == kNone) {
                enqueue(i);
            }
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    (h ? g_placed_lent : g_placed_lend_missed)++;
    return h;
}

uint64_t texture_test_counter(const char* name) {
    struct Row { const char* name; const std::atomic<uint64_t>* value; };
    static const Row rows[] = {
        {"texture_uploads", &g_uploads},         {"textures_made", &g_textures_made},
        {"texture_views", &g_views},             {"texture_views_target", &g_views_target},
        {"texture_views_target_no_match", &g_views_target_no_match},   // srvfix2
        {"views_target_realized", &g_views_target_realized},
        {"views_target_realized_arena_bytes", &g_views_target_realized_arena_bytes},
        {"views_target_realized_own_bytes", &g_views_target_realized_own_bytes},
        {"views_target_realize_failed", &g_views_target_realize_failed},
        {"texture_views_target_unrealized", &g_views_target_unrealized},
        {"placed_cpu_unmaps", &g_placed_cpu_unmaps}, {"placed_cpu_views", &g_placed_views},
        {"placed_cpu_then_gpu", &g_placed_then_gpu},
        {"placed_cpu_moved", &g_placed_moved},   {"placed_cpu_retired", &g_placed_retired},
        {"placed_cpu_lent", &g_placed_lent},     {"placed_cpu_lend_missed", &g_placed_lend_missed},
        {"texture_orphans_dropped", &g_orphans_dropped}, {"texture_orphan_records", &g_orphan_records},
        {"texture_budget_refused", &g_budget_refused}, {"texture_slots_full", &g_slots_full},
        {"texture_budget_waited", &g_budget_waited}, {"texture_demoted", &g_demoted},
        {"texture_restored", &g_restored}, {"texture_demotion_reads", &g_demotion_reads},
        {"texture_demotion_samples", &g_demotion_samples},
        {"texture_demotion_failures", &g_demotion_failures}, {"vram_budget_events", &g_budget_events},
        {"vram_reservations", &g_reservations},
        {"vram_target", &g_vram_target}, {"vram_live_bytes", &g_vram_live}, {"vram_cache_bytes", &g_vram_cache},
        {"vram_target_demotions", &g_vram_target_demotions}, {"vram_target_bytes", &g_vram_target_bytes},
        {"texture_unpublished_returns", &g_unpublished_returns},
        // X4
        {"tail_zero_reads", &g_tail_zero_reads},  {"watch_reads", &g_watch_reads},
        {"textures_unwatchable", &g_watch_unwatchable}, {"cpu_dirty_entries", &g_cpu_dirty_entries},
        {"cpu_dirty_marked", &g_cpu_dirty_marked}, {"cpu_reuploads", &g_cpu_reuploads},
        {"dirty_during_read", &g_dirty_during_read}, {"sync_rounds", &g_sync_rounds},
        {"sync_tickets", &g_sync_tickets},       {"sync_gpu_waits", &g_sync_gpu_waits},
        {"sync_records", &g_sync_records},       {"sync_bytes", &g_sync_bytes},
        {"sync_fallback", &g_sync_fallback},     {"sync_forced", &g_sync_forced_n},
        {"sync_point_late", &g_sync_point_late}, {"watch_ends", &g_ends},
        // section 16
        {"texture_superseded", &g_superseded},   {"texture_superseded_shown", &g_superseded_shown},
        {"texture_overlap_live", &g_overlap_live}, {"texture_twins", &g_twins},
        {"texture_parked", &g_parked},           {"texture_park_timeouts", &g_park_timeouts},
        {"texture_marked_stale", &g_marked_stale}, {"texture_orphans_at_write", &g_orphans_at_write},
        {"compact_moves", &g_compact_moves},     {"compact_bytes", &g_compact_bytes}, {"compact_empty_retire", &g_compact_empty_retire}, {"compact_empty_restore", &g_compact_empty_restore},
        {"texture_evictions", &g_evictions},     {"pagelist_bytes", &g_pagelist_bytes},
        {"texture_upload_bytes", &g_upload_bytes},
        // audit X4C
        {"sync_point_skipped", &g_sync_point_skipped}, {"sync_unpublished", &g_sync_unpublished},
        {"sync_point_waits", &g_sync_point_waits}, {"sync_tick_marked", &g_sync_tick_marked},
        {"sync_force_refused", &g_sync_force_refused}, {"deferred_drains", &g_deferred_drains},
        {"drains_skipped", &g_drains_skipped}, {"cls_hits_raw", &g_cls_hits[kClsRaw]},
        {"cls_hits_streamed", &g_cls_hits[kClsStreamed]}, {"cls_hits_cpu", &g_cls_hits[kClsCpu]},
        {"streamed_stale", &g_streamed_stale}, {"raw_reuploads", &g_raw_reuploads}, {"stale_valve", &g_stale_valve},
        {"census_update", &g_census_update}, {"census_reuse", &g_census_reuse},
        {"placed_over_limit", &g_placed_over_limit}, {"sync_other_queues", &g_sync_other_queues},
        {"orphans_at_write", &g_orphans_at_write},
        {"texture_records_evicted", &g_records_evicted}, {"texture_records_trimmed", &g_records_trimmed},
        {"texture_hash_exhausted", &g_hash_exhausted}, {"texture_records_uncommitted", &g_records_uncommitted},
    };
    if (name && !strcmp(name, "texture_slots_live")) {
        return g_slots_live;
    }
    if (name && !strcmp(name, "compact_no_fit_skips")) return vram::compaction_no_fit_skips();
    if (name && (!strcmp(name, "vram_texture_block_bytes") || !strcmp(name, "vram_texture_placed_bytes"))) {
        const vram::TextureBlocks tb = vram::texture_blocks();
        return name[13] == 'b' ? tb.bytes : tb.used;
    }
    if (name && !strcmp(name, "vram_heap_bytes")) {
        return vram::heap_bytes();
    }
    if (name && !strcmp(name, "texture_limit")) {
        return budget_limit();
    }
    if (name && (!strcmp(name, "textures_live") || !strcmp(name, "textures_live_bytes") || !strcmp(name, "textures_queued"))) {
        uint64_t live = 0, bytes = 0, queued = 0;
        AcquireSRWLockShared(&g_lock);
        for_each_live([&](uint32_t i) {
            live += g_tex[i].live && g_tex[i].h;
            bytes += g_tex[i].live && g_tex[i].h ? g_tex[i].host_bytes : 0;
            queued += g_tex[i].live && g_tex[i].state == kQueued;
        });
        ReleaseSRWLockShared(&g_lock);
        return name[9] == 'q' ? queued : name[13] == '_' ? bytes : live;
    }
    if (name && !strcmp(name, "texture_records")) {
        AcquireSRWLockShared(&g_lock);
        const uint64_t n = g_records_live;
        ReleaseSRWLockShared(&g_lock);
        return n;
    }
    if (name && !strcmp(name, "texture_records_peak")) {
        AcquireSRWLockShared(&g_lock);
        const uint64_t n = g_records_peak;
        ReleaseSRWLockShared(&g_lock);
        return n;
    }
    if (name && !strcmp(name, "texture_records_committed")) {
        AcquireSRWLockShared(&g_lock);
        const uint64_t n = g_committed;
        ReleaseSRWLockShared(&g_lock);
        return n;
    }
    if (name && !strcmp(name, "texture_records_committed_bytes")) {
        AcquireSRWLockShared(&g_lock);
        const uint64_t n = g_tex_committed_bytes;
        ReleaseSRWLockShared(&g_lock);
        return n;
    }
    if (name && !strcmp(name, "texture_records_max")) {
        return g_records_max;
    }
    if (name && !strcmp(name, "texture_deferred")) {
        return g_deferred_n;
    }
    if (name && !strcmp(name, "sync_fence")) {
        return g_sync_fence ? g_sync_fence->GetCompletedValue() : 0;
    }
    if (name && !strcmp(name, "sync_asked")) {
        return g_sync_asked.load();
    }
    if (name && !strcmp(name, "objects_deferred")) {
        return g_objects_deferred.load();
    }
    if (name && !strcmp(name, "texture_deferred_freed")) {
        return g_deferred_by_frame.load() + g_deferred_by_point.load();
    }
    if (name && !strcmp(name, "texture_deferred_drains")) {
        return g_deferred_drains.load();
    }
    if (name && !strcmp(name, "recordings_pending")) {
        return (uint64_t)g_recordings_pending.load();
    }
    if (name && !strcmp(name, "page_nodes_live")) {
        AcquireSRWLockShared(&g_lock);
        const uint64_t v = g_nodes_live + g_end_n;   // (pages on the end list still hold their count)
        ReleaseSRWLockShared(&g_lock);
        return v;
    }
    if (name && !strcmp(name, "vram_limit_mb")) {
        return vram::limit() >> 20;   // xmem_vram_test: step B only when this process may hold the video memory
    }
    if (name && !strcmp(name, "sync_on")) {
        return g_sync_ready.load() ? 1 : 0;
    }
    if (name && (!strcmp(name, "sync_latency_p50_us") || !strcmp(name, "sync_latency_p99_us"))) {
        static uint64_t lat[kLat];   // (tests: one caller at a time)
        const uint32_t n = (uint32_t)(g_lat_n.load() < kLat ? g_lat_n.load() : kLat);
        memcpy(lat, g_lat_ring, n * sizeof(uint64_t));
        std::sort(lat, lat + n);
        const uint32_t p = name[14] == '5' ? 50 : 99;
        return n ? lat[(uint64_t)(n - 1) * p / 100] / 1000 : 0;
    }
    if (name && !strcmp(name, "texture_slots_capacity")) {
        return g_slots_cap;
    }
    for (const Row& row : rows) {
        if (name && !strcmp(name, row.name)) {
            return row.value->load();
        }
    }
    return ~0ull;
}

// srvfix diagnostic: why the last texture_view of this thread returned no texture (read by xs_device.cpp raw_srv_write)
thread_local const char* t_view_null_why;
const char* texture_view_null_why() { return t_view_null_why; }
host::ID3D12Resource* texture_view(const D3D12_RESOURCE_DESC* resource, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* view,
                                   host::D3D12_SHADER_RESOURCE_VIEW_DESC* out, DescriptorHeap* heap, uint32_t index,
                                   bool* written) {
    start();
    *written = false;
    t_view_null_why = nullptr;
    const bool placed_view = t_placed_view;   // (taken first: every return below forgets it)
    t_placed_view = false;
    if (!g_ready.load(std::memory_order_acquire)) {
        g_views_no_upload_side++;
        t_view_null_why = "no upload side yet";
        return nullptr;
    }
    struct Timer {
        uint64_t from = ticks();
        ~Timer() {
            const uint64_t ns = ns_since(from);
            g_view_ns += ns;
            uint32_t b = 0;
            for (uint64_t edge = 250; b < 8 && ns >= edge; edge <<= 1) {
                b++;
            }
            g_view_spread[b].fetch_add(1, std::memory_order_relaxed);
            uint64_t max = g_view_max_ns.load();
            while (ns > max && !g_view_max_ns.compare_exchange_weak(max, ns)) {
            }
        }
    } timer;
    g_views++;
    memcpy(out, view, sizeof *out);   // the console's description begins with the PC's
    out->Format = host_format(view->Format);
    if ((unsigned)view->Format == kD16S8) {
        out->Format = host::DXGI_FORMAT_R16_UNORM;   // its depth plane read as data (xs_resource.cpp host_format)
    }
    if (!out->Shader4ComponentMapping) {
        out->Shader4ComponentMapping = 0x1688;
    }
    const uint64_t address = view->ResourceLocation;
    // A texture the GPU writes, placed at this address: its host texture, of the target whose description serves the
    // view (srvfix2 S2, target_for_view: several targets alias one address; the first one found was taken before).
    uint32_t aliases = 0, fitting = 0;
    AcquireSRWLockShared(&g_lock);
    Resource* target = target_for_view(address, resource, view, out->Format, &aliases, &fitting);
    ReleaseSRWLockShared(&g_lock);
    if (!target && aliases) {
        // Targets live at this address, none of the view's description: the console would read one of them (the GPU's
        // bytes), never the title's memory below. A null view, counted by why (srvfix2 S2).
        if (fitting) {
            g_views_target_cast++;
            t_view_null_why = "a GPU-written target in another format family";
        } else {
            g_views_target_no_match++;
            t_view_null_why = "no GPU-written target at its address has the view's description";
            static std::atomic<int> said;
            if (said.fetch_add(1, std::memory_order_relaxed) < 16)
                xl::log("d3d12_xs: raw view at %#llx (dimension %d, %llu x %u x %u, %u mips, samples %u; view dimension %d, "
                        "format %u): none of the %u GPU-written targets there has its description: null view",
                        (unsigned long long)address, (int)resource->Dimension, (unsigned long long)resource->Width,
                        (unsigned)resource->Height, (unsigned)resource->DepthOrArraySize, (unsigned)resource->MipLevels,
                        (unsigned)resource->SampleDesc.Count, (int)view->ViewDimension, (unsigned)view->Format, aliases);
        }
        return nullptr;
    }
    if (target) {
        // Realised for a raw view before the view's begin (texture_target_realize, srvfix): the matching target only,
        // over the tile arena or in memory of its own within XL_VIEW_TARGET_OWN_MB (counted; before the tile arena,
        // realising every target a raw view named made 4.2 GiB of host render targets, 2026-11-29). Here only looked
        // at: a target still without a host object (realisation failed, refused by the bound, or a view other than
        // a raw SRV) gives a null view, counted.
        if (!target->h) {
            g_views_target_unrealized++;
            t_view_null_why = "a GPU-written target not realised";
            return nullptr;
        }
        // Viewed in another format than the target's own (the console reinterprets freely; the host does not across
        // families, and removes the device for it): a null view, counted, unless the host texture was made castable
        // to that format (xs_cast.h: R9G9B9E5_SHAREDEXP views of R32 targets, translator 66 / hdrprod).
        const host::DXGI_FORMAT own = target->h->GetDesc().Format;
        if (out->Format == host::DXGI_FORMAT_UNKNOWN || (out->Format != own && !same_family(out->Format, own))) {
            if (out->Format != host::DXGI_FORMAT_UNKNOWN && (target->flags & kResourceCastable) &&
                xs_cast::castable_view((unsigned)out->Format, (unsigned)own)) {
                g_views_target_castable++;
                g_views_target++;
                return target->h;
            }
            g_views_target_cast++;
            static std::atomic<int> said;
            if (said.fetch_add(1, std::memory_order_relaxed) < 8)
                xl::log("d3d12_xs: view of format %u over a GPU-written texture of format %u at %#llx (%s): null view",
                        (unsigned)out->Format, (unsigned)own, (unsigned long long)address,
                        (target->flags & kResourceCastable) ? "castable, not to this format" : "not castable");
            t_view_null_why = "a GPU-written target in another format family";
            return nullptr;
        }
        g_views_target++;
        return target->h;
    }
    // (D16_UNORM_S8_UINT from memory: its stencil plane would have no home; it is a GPU-written target in the title)
    if (out->Format == host::DXGI_FORMAT_UNKNOWN || host_format(resource->Format) == host::DXGI_FORMAT_UNKNOWN ||
        (unsigned)resource->Format == kD16S8 || resource->SampleDesc.Count > 1 ||
        resource->Dimension < D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        g_views_null_format++;
        t_view_null_why = "a format or description the texture path takes not";
        return nullptr;
    }
    xl_mem_info info;
    if (!xl_mem_query((const void*)(uintptr_t)address, &info)) {
        g_views_not_title++;
        t_view_null_why = "not title memory";
        return nullptr;
    }
    // Nothing mapped there yet (a page-mapped or aliased range the title fills later): the texture waits; the journal's
    // MAPPED / ALIASED / WRITTEN entries over it start its upload (its host texture is unwritten until then: counted).
    const bool waiting = info.state == XL_MEM_AT_NOTHING;
    // The console views texels in any format of the same size per element; the host only within a family of a
    // typeless resource. Section 16 D24.1: the host texture is made in the TYPELESS format of the view's family and the
    // record key drops the view format inside a family: sRGB and linear (UNORM, UINT...) views of the same bytes share
    // one host texture (were two before; counted as twins). Views across families stay apart.
    if (out->Format != host_format(resource->Format) && !same_bits(out->Format, host_format(resource->Format), resource)) {
        g_views_null_format++;
        t_view_null_why = "another format family than the resource";
        return nullptr;
    }
    const host::DXGI_FORMAT format = placed_view ? out->Format : typeless_of(out->Format);
    const D3D12_RESOURCE_DESC clean_for_layout = clean_desc(resource);
    const uint64_t key = canonical_key(address, resource, format);
    // The layout library's answer is asked BEFORE the lock (cached by description, lock-free on a hit; a miss asks
    // the library, which must not happen while the texture lock is held: the game showed views waiting tens of ms).
    uint64_t layout_size = 0, layout_alignment = 0;
    const uint64_t layout_from = ticks();
    const bool layout_ok = xg_layout(&clean_for_layout, &layout_size, &layout_alignment);
    g_view_layout_ns += ns_since(layout_from);
    if (g_probe && !placed_view) {
        probe_view(address, layout_ok ? layout_size : 0);   // XL_TEXTURE_PROBE (a)
    }
    AcquireSRWLockExclusive(&g_lock);
    const uint32_t i = record_take(address, key, resource, format, layout_ok, layout_size);
    host::ID3D12Resource* h = nullptr;
    if (i) {
        Texture& t = g_tex[i];
        t.last_view = (uint32_t)counters.frames.load();
        t.last_view_ticks = ticks();
        if (placed_view) {
            t.cls = kClsCpu;   // audit X4C #6: a placed texture the GPU does not write
        } else if (t.cpu_stale && t.state == kStale) {
            // Declared again after a CPU write made it stale (census, #6): within 60 frames the same description again
            // is an update the class rule did not expect (it is read again now: D24.3).
            g_census_update += counters.frames.load() - t.cstale_frame < 60;
        }
        t.view_seq = xl_mem_epoch();   // D24.4: declared at this point of the journal
        if (!t.view_format) {
            t.view_format = (uint16_t)out->Format;
        } else if (t.view_format != (uint16_t)out->Format && !t.twin) {
            t.twin = true;
            g_twins++;
        }
        if (!t.title_bytes) {
            t.state = kFailed;
        } else if (heap) {
            // The record shows its texture in this slot; until the texture is complete (made, de-tiled and copied by
            // the worker) the slot holds a null view, written here, under the lock, so that the worker's later write
            // of the real view comes after it. Also beyond the visible heap (the CPU-only mirror): the worker writes
            // there under the heap's window lock (slot_write), so these are tracked like any slot and no longer made
            // on the calling thread and pinned (finding 2).
            if (!t.h && t.state != kQueued && t.state != kWaiting) {
                if (t.uploads) {
                    g_reupload_after_eviction++;
                }
                if (waiting) {
                    t.state = kWaiting;
                    t.asked_frame = (uint32_t)counters.frames.load();
                    t.asked_ticks = ticks();
                    if (t.demoted && !t.restore_ticks) t.restore_ticks = t.asked_ticks;
                    g_views_waiting++;
                } else {
                    enqueue(i);
                }
            } else if (t.state == kDirty && !t.in_dirty) {
                dirty_push(i);   // X4: written by the title's CPU while nobody showed it: synced at the next submission
                g_sync_wanted++;
            } else if (t.state == kStale) {
                enqueue(i);   // D24.3: written while nobody showed it; viewed now: read once (it shows the old bytes until then)
            }
            uint32_t k = t.state != kFailed ? slot_add(t, i, heap, index, *out) : 0;
            if (k) {
                const bool ready = t.h && t.shown;
                g_views_pending += !ready;
                slot_write(k, ready ? t.h : nullptr, nullptr, true);
                *written = true;
            }   // else no slot left in the pool (counted by slot_take): this view stays null until it is written again
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!h && !*written) {
        g_views_null_format++;
        t_view_null_why = "no texture record (failed, or the slot pool full)";
    }
    return h;
}

// The title writes descriptors into `count` slots from `first` of `heap` (a view, a copy): an entry that is being
// written by us is waited out, then the slot no longer shows a texture of ours (texture_of = 0), so no late write of
// ours can land after the title's.
void texture_slots_claim(DescriptorHeap* heap, uint32_t first, uint32_t count) {
    if (!heap->texture_of) {
        return;
    }
    for (uint32_t k = first; k < first + count && k < tracked(heap); k++) {
        std::atomic<uint32_t>& e = owner_of(heap, k);
        uint32_t v = e.load(std::memory_order_acquire);
        uint32_t spins = 0;
        while (v) {
            if (v & kSlotBusy) {
                // The writer is the worker inside one descriptor write under g_lock (at normal priority then): a few
                // pause instructions, then the CPU is handed over (audit of af2b0a6, finding 4: it only spun).
                if (++spins & 63) {
                    YieldProcessor();
                } else {
                    SwitchToThread();
                    g_claim_yields++;
                }
                v = e.load(std::memory_order_acquire);
                continue;
            }
            if (e.compare_exchange_weak(v, 0, std::memory_order_acq_rel)) {
                if (!g_records_old) {
                    const uint32_t pos = g_claimed_write.fetch_add(1, std::memory_order_relaxed) & (kClaimedRing - 1);
                    g_claimed_slots[pos].store(v, std::memory_order_release);
                }
                break;
            }
        }
    }
}

// A descriptor copy has carried slots [from_first, +count) of `from` into [to_first, +count) of `to` (after the
// destination was claimed). Textures shown there are now shown in the destination too: tracked like any slot (the
// worker writes a pending one there when it is ready; eviction points it at a null view). If the texture became ready
// between the copy and now, the copy may have carried the null view: the real one is written here.
thread_local bool t_copy_locked;   // this thread holds g_drop_lock shared for a descriptor copy (no recursion)
void TextureCopyLock::take(const DescriptorHeap* from) {
    if (!held && from && from->texture_of && g_tex && !t_copy_locked) {
        AcquireSRWLockShared(&g_drop_lock);
        t_copy_locked = held = true;
    }
}
TextureCopyLock::~TextureCopyLock() {
    if (held) {
        t_copy_locked = false;
        ReleaseSRWLockShared(&g_drop_lock);
    }
}

void texture_slots_copied(DescriptorHeap* from, uint32_t from_first, DescriptorHeap* to, uint32_t to_first, uint32_t count) {
    if (!from->texture_of || !g_tex) {
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    for (uint32_t k = 0; k < count && from_first + k < tracked(from); k++) {
        const uint32_t sk = owner_of(from, from_first + k).load(std::memory_order_acquire) & ~kSlotBusy;
        if (!sk) {
            continue;
        }
        const Slot& source = g_slots[sk];
        const uint32_t i = source.record;
        if (source.heap != from || source.index != from_first + k || !tex_live(i) || !g_tex[i].live || !to ||
            to_first + k >= tracked(to)) {
            continue;   // an ended record (its slots got null views) or a destination the host has no entry for
        }
        Texture& t = g_tex[i];
        const host::D3D12_SHADER_RESOURCE_VIEW_DESC desc = source.desc;
        if (t.state == kDirty && !t.in_dirty) {
            dirty_push(i);   // X4: as for a view
            g_sync_wanted++;
        } else if (t.state == kStale) {
            enqueue(i);   // section 16 D24.3: a copy is a use
        }
        t.last_view = (uint32_t)counters.frames.load(std::memory_order_relaxed);
        t.last_view_ticks = ticks();
        t.view_seq = xl_mem_epoch();
        if (const uint32_t ck = slot_add(t, i, to, to_first + k, desc)) {
            g_copies_tracked++;
            if (t.h && t.shown) {
                slot_write(ck, t.h, nullptr, true);
            } else {
                g_copies_pending++;
            }
        } else if (t.h && t.shown) {
            pin(t, to);   // the slot pool is full: the copy shows the host texture where we cannot follow it
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// A descriptor heap goes: no slot of ours may name it afterwards.
void texture_heap_gone(DescriptorHeap* heap) {
    if (!g_tex) {
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    // Host objects kept for untracked copies in this heap go now (by retirement), and records pinned by it alone are
    // no longer pinned (finding 2).
    for (uint32_t k = 0; k < g_kept_n;) {
        if (g_kept[k].heap == heap) {
            defer_release(g_kept[k].h, g_kept[k].place, g_kept[k].bytes, g_kept[k].ready, g_kept[k].sync_ready);
            mem::rows[mem::R_TEXTURES].drop((int64_t)g_kept[k].bytes);
            g_kept_bytes -= g_kept[k].bytes;
            g_kept_released++;
            g_kept[k] = g_kept[--g_kept_n];
        } else {
            k++;
        }
    }
    for_each_live([&](uint32_t i) {
        Texture& t = g_tex[i];
        if (t.pinned && t.pin_heap == heap) {
            t.pinned = false;
            t.pin_heap = nullptr;
        }
        for (uint32_t* link = &t.slot_list; *link;) {
            if (g_slots[*link].heap == heap) {
                const uint32_t dead = *link;
                remember_slot_bind(t, g_slots[dead]);
                *link = g_slots[dead].next;
                slot_put(dead);
                t.slots_n--;
                t.slots_clean = t.slots_clean < t.slots_n ? t.slots_clean : t.slots_n;
            } else {
                link = &g_slots[*link].next;
            }
        }
        if (!g_records_old && !t.slots_n && idle_without_host(t)) {
            record_free(i);
            g_orphan_records++;
        }
    });
    ReleaseSRWLockExclusive(&g_lock);
}

// XsTestCounter's rows of XL_TEXTURE_PROBE (xmem_vram_test --texture-probe); ~0: not one of them.
uint64_t texture_probe_counter(const char* name) {
    if (!name || strncmp(name, "probe_", 6)) return ~0ull;
    if (!strcmp(name, "probe_views")) return g_probe_views.load();
    if (!strcmp(name, "probe_overlap")) return g_probe_overlap.load();
    if (!strcmp(name, "probe_inside")) return g_probe_inside.load();
    if (!strcmp(name, "probe_hashed")) return g_probe_hashed.load();
    if (!strcmp(name, "probe_runs")) return g_probe_runs.load();
    if (!strcmp(name, "probe_checked")) return g_probe_checked.load();
    if (!strcmp(name, "probe_same")) return g_probe_same.load();
    if (!strcmp(name, "probe_unjournaled")) return g_probe_changed_unjournaled.load();
    if (!strcmp(name, "probe_journaled")) return g_probe_changed_journaled.load();
    if (!strcmp(name, "probe_unreadable")) return g_probe_unreadable.load();
    return ~0ull;
}

// The newest ticket asked (frame_point stores it with the queue's point: audit X4C #4).
uint64_t texture_sync_asked() { return g_sync_asked.load(std::memory_order_acquire); }

// For stall_report (xs_queue.cpp): the two fences of ours a title queue waits for on the GPU before its lists. A value
// asked and not completed names the wait a parked queue sits in; a refused force is a ticket the watchdog could not
// signal from the CPU because a GPU signal of the ticket fence was still queued (sync_force).
void texture_stall_text(char* text, size_t size) {
    _snprintf_s(text, size, _TRUNCATE,
                "uploads submitted %llu completed %llu; tickets asked %llu completed %llu (forced from the CPU %llu, "
                "force refused %llu, ticket-fence GPU signals asked %llu done %llu)",
                g_submitted.load(), g_fence ? g_fence->GetCompletedValue() : 0, g_sync_asked.load(),
                g_sync_fence ? g_sync_fence->GetCompletedValue() : 0, g_sync_forced_n.load(), g_sync_force_refused.load(),
                *(volatile uint64_t*)&g_sync_gpu_sigs, g_sync_sig_fence ? g_sync_sig_fence->GetCompletedValue() : 0);
}

// D10: before a submission of the title, its host queue waits (on the GPU) for the uploads submitted so far. A Wait
// the host refused is not taken as done: the next submission asks again (drainfix 2026-12-02).
void texture_before_execute(host::ID3D12CommandQueue* queue, uint64_t* waited) {
    const uint64_t submitted = g_submitted.load(std::memory_order_acquire);
    if (submitted > *waited && g_fence) {
        if (g_fence->GetCompletedValue() < submitted) {
            const HRESULT hr = queue->Wait(g_fence, submitted);
            XS_PROBE("texture: title queue Wait(upload fence)", queue, submitted);
            if (FAILED(hr)) {
                return;
            }
            host_wait_note(nullptr, HW_UPLOAD, g_fence, submitted);
            g_waits++;
        }
        *waited = submitted;
    }
}

// X4 C2 (design 15.4 step 2, D19, D21): the title's submission on `q`. When the title's CPU wrote a watched page since
// the last ticket (xmem's hit counter), or a dirty texture was shown again (g_sync_wanted): a ticket T, with the point
// the copies must follow (the queue's last frame point; see the head of the sync thread), and the sync thread is woken.
// Then every queue's submission waits on the GPU for the newest ticket it has not waited for yet: the textures the
// title wrote before this submission are copied before its lists (the console's order: memory written before the
// submission is what the lists see). The common case (nothing written) costs two loads and a compare. A wait for a
// value nobody has asked to signal yet is new here (D21): the sync thread owes it and never waits for the title; the
// upload worker signals it from the CPU after XL_SYNC_WAIT_MS (sync_force_check).
void texture_sync_before_execute(Queue* q) {
    if (!g_sync_ready.load(std::memory_order_acquire) || !q->progress) {
        return;
    }
    // Audit X4C #6: only urgent hits (pages of CPU-filled textures) take tickets; the other classes are the upload
    // worker's (unordered). XL_SYNC_SELECT=shown: every hit, as before.
    auto hits = [] {
        return (g_select_shown ? xl_mem_watch_hits() : xl_mem_watch_urgent_hits()) + g_sync_wanted.load(std::memory_order_acquire);
    };
    if (hits() != g_sync_seen.load(std::memory_order_acquire)) {
        const uint64_t from = ticks();
        // #4: the queue's last frame point and the newest ticket asked when it was taken (under its submit lock: a pair)
        AcquireSRWLockExclusive(&q->submit_lock);
        const uint64_t point = q->pointed_value, point_ticket = q->point_ticket;
        ReleaseSRWLockExclusive(&q->submit_lock);
        // #9: decided and stored under the ticket lock (asked, then seen): a second submitter that finds the count
        // changed waits here, sees it seen, and then waits for this ticket below (before, the loser of a CAS on seen
        // could submit before the winner had stored the ticket).
        bool took = false;
        AcquireSRWLockExclusive(&g_ticket_lock);
        const uint64_t h = hits();
        if (h != g_sync_seen.load(std::memory_order_relaxed)) {
            const uint64_t T = g_sync_asked.load(std::memory_order_relaxed) + 1;
            Ticket& tk = g_tickets[T % kTickets];
            if (tk.progress) {
                tk.progress->Release();   // a ticket no round handled within 64 tickets: its point is not waited for
                g_sync_tickets_lost++;
            }
            tk.progress = q->progress;
            tk.progress->AddRef();
            tk.point = point;
            tk.point_ticket = point_ticket;
            tk.ticks = from;
            g_ask_ticks[T % 64] = from;
            g_sync_asked.store(T, std::memory_order_release);
            g_sync_seen.store(h, std::memory_order_release);
            g_cost_ring[g_cost_n.fetch_add(1) % kLat] = ns_since(from);
            took = true;
        }
        ReleaseSRWLockExclusive(&g_ticket_lock);
        if (took) {
            SetEvent(g_sync_event);
            SetEvent(g_watchdog_event);
            g_sync_tickets++;
        }
    }
    const uint64_t asked = g_sync_asked.load(std::memory_order_acquire);
    if (asked > q->sync_waited) {
        if (g_sync_fence->GetCompletedValue() < asked) {
            q->h->Wait(g_sync_fence, asked);
            host_wait_note(q, HW_TICKET, g_sync_fence, asked);
            XS_PROBE("texture: title queue Wait(ticket fence)", q, asked);
            g_sync_gpu_waits++;
        }
        q->sync_waited = asked;
    }
}

// The title releases a range (xmem's RELEASING, on the releasing thread, before the memory goes): every record over it
// ends (its host texture deferred, its slots null), so that nothing keyed by those addresses outlives the range.
void texture_range_released(uint64_t base, uint64_t size) {
    if (!g_tex) {
        return;
    }
    typedef BOOLEAN(NTAPI * ShutdownFn)();
    static ShutdownFn shutting_down = (ShutdownFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress");
    AcquireSRWLockExclusive(&g_drop_lock);   // it drops host textures (order: g_drop_lock, then g_lock)
    AcquireSRWLockExclusive(&g_lock);
    // The worker may be reading texels in this range right now (the memory is valid until this returns): wait until
    // it has (our own worker, bounded; never during process shutdown: xmem's contract 5).
    const uint64_t from = ticks();
    bool boosted = false;
    while (((g_busy_to > base && g_busy_from < base + size) || (g_sbusy_to > base && g_sbusy_from < base + size)) &&
           !(shutting_down && shutting_down()) && ns_since(from) < 2000000000ull) {
        g_release_waits++;
        if (!boosted && g_worker) {
            SetThreadPriority(g_worker, THREAD_PRIORITY_NORMAL);   // it drops back at its next lock (unlock_x)
            g_worker_boosts++;
            boosted = true;
        }
        SleepConditionVariableSRW(&g_busy_done, &g_lock, 50, 0);
    }
    for_each_live([&](uint32_t k) {
        Texture& t = g_tex[k];
        if (t.live && t.address >= base && t.address < base + size) {
            if (t.h && t.pinned) {
                keep_pinned(k);   // finding 2: an untracked copy may still show it
            } else if (t.h) {
                drop_host(k);   // its memory is freed by the worker, after its copies (deferred)
            } else {
                for (uint32_t s = t.slot_list; s; s = g_slots[s].next) {
                    slot_write(s, nullptr, nullptr, false);
                }
                slots_free(t);
            }
            record_free(k);   // the record itself
            g_dropped_released++;
        }
    });
    ReleaseSRWLockExclusive(&g_lock);
    ReleaseSRWLockExclusive(&g_drop_lock);
}

void texture_frame() {
    if (g_probe && counters.frames.load() % 300 == 0) {
        g_probe_due.store(true);   // XL_TEXTURE_PROBE (b): the worker re-hashes at its next round
    }
    budgets_refill();   // section 16 D25.3 / D25.4: the per-present budgets of uploads and compaction
    g_frame_uploads[1].store(g_frame_uploads[0].exchange(0));
    const uint64_t bytes = g_frame_upload_bytes[0].exchange(0);
    g_frame_upload_bytes[1].store(bytes);
    if (bytes > g_frame_bytes_max.load()) {
        g_frame_bytes_max.store(bytes);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Section 16 S0: the counters that replace 16.9's estimates. Computed at every counter report (and the 30-second
// line), under g_lock shared: a walk of the page chains (pages under records) and of the record table.
//   I14: host texture bytes / (physical bytes under live records with a host texture, each byte once, + 4 KiB a
//        record), records without page nodes (private memory, not read yet) counted by their console size;
//   (b) share: pages under records whose every byte but at most four 4 KiB blocks lies under CURRENT records (what
//        S5 could give back), over the pages under records;
//   holes of the texture blocks; uploads per byte streamed (page lists + writes by address); write -> current.
// ---------------------------------------------------------------------------------------------------------------
struct OneHome {
    uint64_t host_bytes, phys_bytes, unnoded_bytes, records, pages, pages_b, crumb_blocks;
    double i14;
};
OneHome onehome_stats() {
    OneHome o{};
    AcquireSRWLockShared(&g_lock);
    for_each_live([&](uint32_t i) {
        const Texture& t = g_tex[i];
        if (t.live && t.h) {
            o.host_bytes += t.host_bytes;
            o.records++;
            if (!t.head) {
                o.unnoded_bytes += t.title_bytes;
            }
        }
    });
    struct Iv { uint32_t lo, hi; bool cur; };
    static Iv iv[1024];
    for (uint32_t chunk = 0; g_page_head && chunk < kChainPages / kHeadsPerChunk; chunk++) {
        if (!g_head_committed[chunk]) {
            continue;
        }
        for (uint32_t p = chunk * kHeadsPerChunk; p < (chunk + 1) * kHeadsPerChunk; p++) {
            uint32_t n = 0;
            for (uint32_t k = g_page_head[p]; k && n < 1024; k = g_nodes[k].next_page) {
                if (!tex_live(g_nodes[k].record)) continue;
                const Texture& t = g_tex[g_nodes[k].record];
                if (t.live && t.h) {
                    iv[n++] = {g_nodes[k].lo, (uint32_t)g_nodes[k].hi1 + 1, t.state == kCurrent};
                }
            }
            if (!n) {
                continue;
            }
            std::sort(iv, iv + n, [](const Iv& a, const Iv& b) { return a.lo < b.lo; });
            uint64_t covered = 0;
            uint32_t at = 0;
            for (uint32_t k = 0; k < n; k++) {   // the union of all ranges: physical bytes under records
                const uint32_t lo = iv[k].lo > at ? iv[k].lo : at;
                if (iv[k].hi > lo) {
                    covered += iv[k].hi - lo;
                    at = iv[k].hi;
                }
            }
            o.phys_bytes += covered;
            o.pages++;
            // (b): 4 KiB blocks of the page not wholly under current records
            uint16_t cov[16] = {};
            for (uint32_t k = 0; k < n; k++) {
                if (!iv[k].cur) {
                    continue;
                }
                for (uint32_t blk = iv[k].lo >> 12; blk < 16 && (blk << 12) < iv[k].hi; blk++) {
                    const uint32_t lo = iv[k].lo > (blk << 12) ? iv[k].lo : (blk << 12);
                    const uint32_t hi = iv[k].hi < ((blk + 1) << 12) ? iv[k].hi : ((blk + 1) << 12);
                    cov[blk] = (uint16_t)(cov[blk] + (hi > lo ? hi - lo : 0));   // (overlaps may count twice: an
                }                                                                  //  upper bound of the cover)
            }
            uint32_t crumbs = 0;
            for (uint32_t blk = 0; blk < 16; blk++) {
                crumbs += cov[blk] < 4096;
            }
            if (crumbs <= 4) {
                o.pages_b++;
                o.crumb_blocks += crumbs;
            }
        }
    }
    ReleaseSRWLockShared(&g_lock);
    const uint64_t denom = o.phys_bytes + o.unnoded_bytes + o.records * 4096;
    o.i14 = denom ? (double)o.host_bytes / denom : 0.0;
    return o;
}
double pct_of(const uint64_t* ring, uint64_t count, uint32_t cap, uint32_t p) {
    uint64_t v[4096];
    const uint32_t n = (uint32_t)(count < cap ? count : cap);
    memcpy(v, ring, n * sizeof(uint64_t));
    std::sort(v, v + n);
    return n ? v[(uint64_t)(n - 1) * p / 100] / 1e6 : 0.0;
}
// One line with the numbers of 16.8 (the counter report and the 30-second line).
void texture_onehome_line(char* out, size_t size) {
    const OneHome o = onehome_stats();
    const vram::TextureBlocks tb = vram::texture_blocks();
    const vram::Budget b = vram::budget();
    const uint64_t streamed = g_pagelist_bytes.load() + g_written_bytes.load();
    _snprintf_s(out, size, _TRUNCATE,
                "d3d12_xs onehome: process video memory %.0f of %.0f MiB (limit for textures %.0f MiB; owner's heaps %.0f MiB); "
                "texture blocks %u = %.0f MiB, placed %.0f MiB, holes %.1f %% (+ %u dedicated = %.0f MiB); host textures %llu = "
                "%.0f MiB over %.0f MiB of physical bytes (+ %.0f MiB not by page): I14 ratio %.2f; refused %llu, valve "
                "%llu = %.0f MiB; uploads %.0f MiB per %.0f MiB streamed (page lists %.0f, by address %.0f) = %.2f; write -> "
                "current p50 %.1f ms, p99 %.1f ms; stale marks %llu (exact %llu, shown %llu), ended at a write %llu (%.0f MiB), "
                "superseded %llu (%.0f MiB; with a live slot %llu), overlap live %llu, twins %llu; parked for pending "
                "requests %llu (timeouts %llu), paced %llu; compaction %llu moves = %.0f MiB in %.1f ms, blocks %llu, no room "
                "%llu, pinned skipped %llu, empty retirement %llu, reservations restored %llu, unchanged no-fit skips %llu; pages under records %llu, of them (b)-covered %llu (%.1f %%, crumbs %.1f blocks "
                "each); address index %u nodes (full %llu)",
                b.usage / 1048576.0, b.budget / 1048576.0, g_last_limit.load() / 1048576.0, vram::heap_bytes() / 1048576.0,
                tb.blocks, tb.bytes / 1048576.0, tb.used / 1048576.0, tb.bytes ? 100.0 * (tb.bytes - tb.used) / tb.bytes : 0.0,
                tb.dedicated, tb.dedicated_bytes / 1048576.0, o.records, o.host_bytes / 1048576.0, o.phys_bytes / 1048576.0,
                o.unnoded_bytes / 1048576.0, o.i14, g_budget_refused.load(), g_evictions.load(), g_eviction_bytes.load() / 1048576.0,
                g_upload_bytes.load() / 1048576.0, streamed / 1048576.0, g_pagelist_bytes.load() / 1048576.0,
                g_written_bytes.load() / 1048576.0, streamed ? (double)g_upload_bytes.load() / streamed : 0.0,
                pct_of(g_w2c_ring, g_w2c_n.load(), kW2c, 50), pct_of(g_w2c_ring, g_w2c_n.load(), kW2c, 99),
                g_marked_stale.load(), g_marked_exact.load(), g_stale_shown.load(), g_orphans_at_write.load(),
                g_orphan_write_bytes.load() / 1048576.0, g_superseded.load(), g_superseded_bytes.load() / 1048576.0,
                g_superseded_shown.load(), g_overlap_live.load(), g_twins.load(), g_parked.load(), g_park_timeouts.load(),
                g_paced.load(), g_compact_moves.load(), g_compact_bytes.load() / 1048576.0, g_compact_ns.load() / 1e6,
                g_compact_blocks.load(), g_compact_no_room.load(), g_compact_pinned.load(), g_compact_empty_retire.load(), g_compact_empty_restore.load(), vram::compaction_no_fit_skips(), o.pages, o.pages_b,
                o.pages ? 100.0 * o.pages_b / o.pages : 0.0, o.pages_b ? (double)o.crumb_blocks / o.pages_b : 0.0,
                g_anodes_live, g_addr_full.load());
}

void texture_log() {
    if (g_probe) {
        AcquireSRWLockShared(&g_probe_lock);
        const size_t tracked = g_probe_targets->size();
        ReleaseSRWLockShared(&g_probe_lock);
        xl::log("d3d12_xs textures probe (XL_TEXTURE_PROBE): (a) raw views %llu, over a target placed elsewhere %llu (wholly "
                "inside one %llu), targets tracked %zu; (b) uploads hashed %llu, probes %llu, records checked %llu: same %llu, "
                "changed without a journal entry %llu, changed with an entry or upload meanwhile %llu, unreadable %llu "
                "(%.1f MiB read)",
                g_probe_views.load(), g_probe_overlap.load(), g_probe_inside.load(), tracked,
                g_probe_hashed.load(), g_probe_runs.load(), g_probe_checked.load(), g_probe_same.load(),
                g_probe_changed_unjournaled.load(), g_probe_changed_journaled.load(), g_probe_unreadable.load(),
                g_probe_read_bytes.load() / 1048576.0);
    }
    vram::residency_log();
    const auto split = texture_vram_sample();
    const auto budget = vram::budget();
    const uint64_t textures = split.live + split.cache;
    const uint64_t other = budget.usage > textures ? budget.usage - textures : 0;
    uint64_t restore_n = 0, restore_ms[ARRAYSIZE(g_restore_ms)]{};
    for (unsigned i = 0; i < ARRAYSIZE(g_restore_ms); ++i) {
        restore_n += restore_ms[i] = g_restore_ms[i].load(std::memory_order_relaxed);
    }
    uint64_t restore_p99_ms = 0;
    uint64_t sum = 0;
    for (unsigned i = 0; i < ARRAYSIZE(restore_ms) && restore_n; ++i) {
        sum += restore_ms[i];
        if (sum >= restore_n - restore_n / 100) {
            restore_p99_ms = 1ull << i;
            break;
        }
    }
    const uint64_t passes = g_vram_target_passes.load();
    xl::log("d3d12_xs VRAM live %.1f / cache %.1f / other %.1f MiB; process %.1f / target %.1f / budget %.1f MiB; "
            "target demotions %llu (%.1f MiB, %llu passes, avg %.2f ms, max %.2f ms); "
            "restore request to publish %llu samples, p99 bucket %llu ms, max %.2f ms; "
            "unpublished placements returned %llu (%.1f MiB)",
            split.live / 1048576.0, split.cache / 1048576.0, other / 1048576.0, budget.usage / 1048576.0,
            texture_vram_target() / 1048576.0, budget.budget / 1048576.0, g_vram_target_demotions.load(),
            g_vram_target_bytes.load() / 1048576.0, passes, passes ? g_vram_target_ns.load() / (1e6 * passes) : 0.0,
            g_vram_target_max_ns.load() / 1e6, restore_n, restore_p99_ms, g_restore_max_ns.load() / 1e6,
            g_unpublished_returns.load(), g_unpublished_bytes.load() / 1048576.0);
    xl::log("d3d12_xs residency: demoted %llu (%.1f MiB, stale %llu, %llu retained), restored %llu (%.1f MiB), read back %llu "
            "(%.1f MiB, failed %llu), deferred budget attempts %llu; budget events %llu, reservations %llu (failed %llu)",
            g_demoted.load(), g_demoted_bytes.load() / 1048576.0, g_demotion_stale.load(), g_demoted_retained.load(), g_restored.load(),
            g_restored_bytes.load() / 1048576.0, g_demotion_reads.load(), g_demotion_read_bytes.load() / 1048576.0,
            g_demotion_failures.load(), g_budget_waited.load(), g_budget_events.load(), g_reservations.load(),
            g_reservation_failures.load());
    {
        char line[2048];
        texture_onehome_line(line, sizeof line);
        xl::log("%s", line);
    }
    uint64_t live = 0, bytes = 0, queued = 0, failed = 0, unshown = 0, unshown_bytes = 0;
    uint32_t rec_live = 0, rec_peak = 0, rec_high = 0, rec_committed = 0;
    size_t rec_committed_bytes = 0;
    AcquireSRWLockShared(&g_lock);
    rec_live = g_records_live;
    rec_peak = g_records_peak;
    rec_high = g_count - 1;
    rec_committed = g_committed;
    rec_committed_bytes = g_tex_committed_bytes;
    if (g_tex) {
        for_each_live([&](uint32_t i) {
            if (g_tex[i].live && g_tex[i].h) {
                live++;
                bytes += g_tex[i].host_bytes;
                bool shown = g_tex[i].pinned;
                for (uint32_t k = g_tex[i].slot_list; k && !shown; k = g_slots[k].next) {
                    shown = slot_live(k);
                }
                if (!shown) {
                    unshown++;
                    unshown_bytes += g_tex[i].host_bytes;
                }
            }
            queued += g_tex[i].state == kQueued;
            failed += g_tex[i].state == kFailed;
        });
    }
    ReleaseSRWLockShared(&g_lock);
    const uint64_t frames = counters.frames.load();
    xl::log("d3d12_xs texture records: %u live (peak %u, high-water index %u of %u), %u committed = %.2f MiB; "
            "evicted %llu, pressure-trimmed %llu, hash exhausted %llu, growth refused %llu%s",
            rec_live, rec_peak, rec_high, g_records_max, rec_committed, rec_committed_bytes / 1048576.0,
            g_records_evicted.load(), g_records_trimmed.load(), g_hash_exhausted.load(), g_records_uncommitted.load(),
            g_records_old ? " (XL_TEXTURE_RECORDS_OLD=1)" : "");
    xl::log("d3d12_xs textures: raw texture views %llu (of GPU-written targets %llu, of them through castable formats %llu, targets in another format %llu, not title memory %llu, before their pages were mapped %llu, null %llu); host "
            "textures live %llu = %.1f MiB (made %llu, failed %llu, queued %llu, upload failed %llu, too large %llu); uploads %llu "
            "= %.1f MiB (%.2f per frame, last frame %llu / %.2f MiB), re-uploads after journal writes %llu (journal entries %llu, "
            "lost %llu), de-tiling %.1f ms (%.0f MiB/s), copy and wait %.1f ms, gathered from scattered pages %llu; GPU waits "
            "of title queues %llu; evictions %llu (%.1f MiB; %s), re-uploads after eviction %llu, not evictable %llu, over budget %llu "
            "(of it with heap-indexing root signatures %llu)",
            g_views.load(), g_views_target.load(), g_views_target_castable.load(), g_views_target_cast.load(), g_views_not_title.load(), g_views_waiting.load(), g_views_null_format.load(), live, bytes / 1048576.0,
            g_textures_made.load(), g_make_failed.load(), queued, g_upload_failed.load(), g_too_large.load(), g_uploads.load(),
            g_upload_bytes.load() / 1048576.0, frames ? (double)g_uploads.load() / frames : 0.0, g_frame_uploads[1].load(),
            g_frame_upload_bytes[1].load() / 1048576.0, g_reuploads.load(), g_journal_entries.load(), g_journal_lost.load(),
            g_detile_ns.load() / 1e6,
            g_detile_ns.load() ? g_upload_bytes.load() / 1048576.0 / (g_detile_ns.load() / 1e9) : 0.0,
            g_copy_ns.load() / 1e6, g_gathered.load(), g_waits.load(), g_evictions.load(), g_eviction_bytes.load() / 1048576.0,
            g_evict ? "on, by table-bind use" : "off: XL_TEXTURE_EVICT / XL_TEXTURE_BUDGET_MB",
            g_reupload_after_eviction.load(), g_not_evictable.load(), g_over_budget.load(), g_evict_refused_indexed.load());
    {   // srvfix2 S2/S3: targets realised for raw views and what they took (also in the home census row)
        const ViewOwnStats own = resource_view_own_stats();
        xl::log("d3d12_xs textures: targets realised for raw views %llu: over the tile arena %.1f MiB (tiles mapped), memory "
                "of their own %.1f MiB (live %.1f MiB, peak %.1f MiB, bound XL_VIEW_TARGET_OWN_MB %.0f MiB, refused by it %llu); "
                "failed %llu, not tried again after a failure %llu, ended meanwhile %llu; raw views with no target of their "
                "description at their address (null) %llu%s",
                g_views_target_realized.load(), g_views_target_realized_arena_bytes.load() / 1048576.0,
                g_views_target_realized_own_bytes.load() / 1048576.0, own.live / 1048576.0, own.peak / 1048576.0,
                own.cap / 1048576.0, own.refused, g_views_target_realize_failed.load(), g_views_target_failed_before.load(),
                g_views_target_gone_meanwhile.load(), g_views_target_no_match.load(),
                g_alias_match ? "" : " (XL_TARGET_ALIAS_MATCH=0: the first target at an address, whatever its description)");
    }
    xl::log("d3d12_xs textures: dropped because their pages were unmapped %llu, records ended with their range %llu, "
            "deferred releases waiting %u (queue drains for them %llu, table full %llu times, CPU waits for our copy "
            "fence %llu); raw views of GPU-written targets not realised yet (null) %llu (targets realised for a raw view %llu, "
            "failed %llu%s); upload batches that timed out "
            "%llu (upload path %s), views without an upload side %llu; worker buffers %.1f MiB (gather) + %.1f MiB "
            "(layout library output)",
            g_dropped_unmapped.load(), g_dropped_released.load(), g_deferred_n, g_deferred_drains.load(),
            g_deferred_full.load(), g_deferred_copy_waits.load(), g_views_target_unrealized.load(), g_views_target_realized.load(),
            g_views_target_realize_failed.load(), g_raw_target_realize ? "" : ", off: XL_RAW_TARGET_REALIZE=0", g_flush_timeouts.load(),
            g_upload_stopped.load() ? "PAUSED" : "running", g_views_no_upload_side.load(), (g_wctx.scratch_bytes + g_sctx.scratch_bytes) / 1048576.0,
            (g_wctx.fallback_bytes + g_sctx.fallback_bytes) / 1048576.0);
    xl::log("d3d12_xs textures: deferred releases: waiting %u (most %u = %.1f MiB; list committed %.2f MiB), freed by a "
            "retired frame %llu, by a point of the queues with no recording pending %llu (points asked %llu, held back by "
            "pending recordings %llu times); nothing waits for the GPU for them%s",
            g_deferred_n, g_deferred_peak, g_deferred_bytes_peak / 1048576.0,
            g_deferred_committed * sizeof(Deferred) / 1048576.0, g_deferred_by_frame.load(), g_deferred_by_point.load(),
            g_deferred_points.load(), g_deferred_held_by_recordings.load(),
            g_defer_drain ? " (XL_TEXTURE_DEFER_DRAIN=1: except the old drain at 4,096)" : "");
    xl::log("d3d12_xs resources: host objects of resources the title released: %llu deferred by that list, %llu released "
            "at the call%s", g_objects_deferred.load(), g_objects_at_once.load(),
            g_release_now ? " (XL_RESOURCE_RELEASE_NOW=1)" : "");
    xl::log("d3d12_xs textures: late batches recovered %llu; deferred: copy-fence timeouts %llu, abandoned %llu; reads that "
            "faulted %llu; worker raised for a waiting release %llu; slot claims that yielded the CPU %llu; journal read inside a "
            "batch %llu",
            g_stalls_recovered.load(), g_deferred_copy_timeouts.load(), g_deferred_abandoned.load(), g_read_faults.load(),
            g_worker_boosts.load(), g_claim_yields.load(), g_journal_midbatch.load());
    xl::log("d3d12_xs textures: pinned (shown by a descriptor copy we could not track) %llu; their host objects kept after "
            "their range went %llu (now %u = %.1f MiB, released with their heap %llu, table full %llu), kept over an "
            "unmap %llu; slot writes beyond the host part (mirror only, under the mirror lock) %llu; stale slots swept %llu",
            g_not_evictable.load(), g_kept_total.load(), g_kept_n, g_kept_bytes / 1048576.0, g_kept_released.load(),
            g_kept_full.load(), g_pinned_unmapped_kept.load(), g_slot_writes_beyond.load(), g_slots_swept.load());
    (void)failed;
    xl::log("d3d12_xs textures: host textures no descriptor shows now %llu = %.1f MiB (of %llu live); the sweep: %llu "
            "slices (%.1f ms in all), stale slots back to the pool %llu, records ended unshown %llu, their host textures "
            "dropped %llu = %.1f MiB; eviction passes %llu (%.1f ms in all); bytes waiting for the GPU before they are "
            "freed %.1f MiB; host textures refused for the VRAM budget %llu (asked again when there was room %llu)",
            unshown, unshown_bytes / 1048576.0, live, g_sweeps.load(), g_sweep_ns.load() / 1e6, g_sweep_slots.load(),
            g_orphan_records.load(), g_orphans_dropped.load(), g_orphan_bytes.load() / 1048576.0, g_evict_passes.load(),
            g_evict_pass_ns.load() / 1e6, g_deferred_bytes / 1048576.0, g_budget_refused.load(), g_budget_retried.load());
    const uint64_t views = g_views.load();
    xl::log("d3d12_xs textures: the title's thread in raw texture views: %.1f us each on average (%llu views, max %.1f us); "
            "of it the layout library %.1f ms in all, host textures made %llu in %.1f ms (%.1f us each)",
            views ? g_view_ns.load() / 1e3 / views : 0.0, views, g_view_max_ns.load() / 1e3, g_view_layout_ns.load() / 1e6,
            g_view_makes.load(), g_view_make_ns.load() / 1e6,
            g_view_makes.load() ? g_view_make_ns.load() / 1e3 / g_view_makes.load() : 0.0);
    xl::log("d3d12_xs textures: raw views on the title's thread by time: <0.25 us %llu, <0.5 %llu, <1 %llu, <2 %llu, <4 %llu, "
            "<8 %llu, <16 %llu, <32 %llu, more %llu",
            g_view_spread[0].load(), g_view_spread[1].load(), g_view_spread[2].load(), g_view_spread[3].load(),
            g_view_spread[4].load(), g_view_spread[5].load(), g_view_spread[6].load(), g_view_spread[7].load(),
            g_view_spread[8].load());
    xg_layout_log();
    xl::log("d3d12_xs textures: placed textures the GPU does not write (%s): views %llu, writes reported by Unmap %llu; "
            "turned GPU-written by a copy or "
            "resolve %llu (their record's host texture moved %llu), records ended by it %llu (slots shown null across "
            "format families %llu); copies that read a record's texture %llu, copies left out (no complete texture yet) %llu",
            placed_cpu_textures() ? "through the texture path" : "XL_PLACED_CPU_TEXTURES=0: empty host textures",
            g_placed_views.load(), g_placed_cpu_unmaps.load(), g_placed_then_gpu.load(), g_placed_moved.load(), g_placed_retired.load(),
            g_placed_retired_null.load(), g_placed_lent.load(), g_placed_lend_missed.load());
    const uint64_t pub = g_published.load(), lat = g_latencies.load();
    xl::log("d3d12_xs textures: host textures made on the upload worker %llu (%.1f ms, %.1f us each), on the calling thread "
            "%llu (beyond the visible heap); views shown null until their texture was ready %llu, frames they waited %.2f "
            "on average (most %llu); latency from the ask to usable %.2f ms on average (most %.2f ms, %llu uploads); slots "
            "tracked %u (peak %u, high-water %u of %u = %.1f MiB committed; pool full %llu, writes %llu, lost to the title's "
            "own writes %llu), copies tracked %llu (of not yet "
            "ready textures %llu); most upload bytes in one frame %.2f MiB; releases that waited for the worker %llu",
            g_worker_makes.load(), g_worker_make_ns.load() / 1e6,
            g_worker_makes.load() ? g_worker_make_ns.load() / 1e3 / g_worker_makes.load() : 0.0, g_made_on_caller.load(),
            g_views_pending.load(), pub ? (double)g_null_frames.load() / pub : 0.0, g_null_frames_max.load(),
            lat ? g_latency_ns.load() / 1e6 / lat : 0.0, g_latency_max_ns.load() / 1e6, lat, g_slots_live, g_slots_peak,
            g_slots_top - 1, g_slots_cap, g_slots_committed * (double)sizeof(Slot) / 1048576.0, g_slots_full.load(),
            g_slot_writes.load(), g_slot_lost.load(), g_copies_tracked.load(), g_copies_pending.load(),
            g_frame_bytes_max.load() / 1048576.0, g_release_waits.load());
    {
        // X4 (design 15.7): the write watch and the sync thread.
        uint64_t lat[kLat], cost[kLat];
        const uint32_t ln = (uint32_t)(g_lat_n.load() < kLat ? g_lat_n.load() : kLat);
        const uint32_t cn = (uint32_t)(g_cost_n.load() < kLat ? g_cost_n.load() : kLat);
        memcpy(lat, g_lat_ring, ln * sizeof(uint64_t));
        memcpy(cost, g_cost_ring, cn * sizeof(uint64_t));
        std::sort(lat, lat + ln);
        std::sort(cost, cost + cn);
        auto pct = [](const uint64_t* v, uint32_t n, uint32_t p) { return n ? v[(uint64_t)(n - 1) * p / 100] / 1e6 : 0.0; };
        xl_mem_watch_stats ws{};
        xl_mem_get_watch_stats(&ws);
        AcquireSRWLockShared(&g_lock);
        const uint32_t nodes = g_nodes_live, nodes_peak = g_nodes_peak, ends_waiting = g_end_n;
        ReleaseSRWLockShared(&g_lock);
        xl::log("d3d12_xs textures X4: watch %s, sync %s; reads armed %llu (%.1f ms in xl_mem_watch_add, %.1f ms in ends: %llu "
                "pages), unwatchable %llu (%.1f MiB), node pool full %llu; page nodes %u (peak %u, waiting to end %u); CPU_DIRTY "
                "entries %llu, records marked dirty %llu, re-uploads for CPU writes %llu, written during their read %llu; "
                "never-mapped last pages read as zeros %llu; dirty list full %llu",
                g_watch_on ? "on" : "OFF", g_sync_ready.load() ? "on" : "off", g_watch_reads.load(), g_watch_add_ns.load() / 1e6,
                g_watch_end_ns.load() / 1e6, g_ends.load(), g_watch_unwatchable.load(),
                g_watch_unwatchable_bytes.load() / 1048576.0, g_watch_nodes_full.load(), nodes, nodes_peak, ends_waiting,
                g_cpu_dirty_entries.load(), g_cpu_dirty_marked.load(), g_cpu_reuploads.load(), g_dirty_during_read.load(),
                g_tail_zero_reads.load(), g_dirty_list_full.load());
        const uint64_t rounds = g_sync_rounds.load(), frames = counters.frames.load();
        xl::log("d3d12_xs textures X4 sync: tickets %llu (%.2f per frame; on the submitting thread p50 %.4f ms, p99 %.4f ms, "
                "max %.4f ms), GPU waits of title queues for a ticket %llu; rounds %llu (empty %llu, %.2f ms each on average), "
                "records re-uploaded %llu = %.1f MiB (%.2f MiB per frame over %llu frames), to the worker (no room) %llu; "
                "latency from ticket to its signal p50 %.3f ms, p99 %.3f ms (%u samples); frame points waited for %llu, "
                "late %llu, skipped (taken after the round's oldest ticket) %llu; forced from the CPU %llu (refused while a "
                "GPU signal was queued %llu; XL_SYNC_WAIT_MS %llu); journal lapped %llu; tickets lost %llu; records left for "
                "the next round (a round copies at most the ring) %llu, left until the worker published them %llu; other "
                "title queues busy at a round %llu; tick drains %llu (records marked %llu); queue drains for releases %llu "
                "(skipped while a ticket was outstanding %llu)",
                g_sync_tickets.load(), frames ? (double)g_sync_tickets.load() / frames : 0.0, pct(cost, cn, 50),
                pct(cost, cn, 99), cn ? cost[cn - 1] / 1e6 : 0.0, g_sync_gpu_waits.load(), rounds, g_sync_empty_rounds.load(),
                rounds ? g_sync_round_ns.load() / 1e6 / rounds : 0.0, g_sync_records.load(), g_sync_bytes.load() / 1048576.0,
                frames ? g_sync_bytes.load() / 1048576.0 / frames : 0.0, frames, g_sync_fallback.load(), pct(lat, ln, 50),
                pct(lat, ln, 99), ln, g_sync_point_waits.load(), g_sync_point_late.load(), g_sync_point_skipped.load(),
                g_sync_forced_n.load(), g_sync_force_refused.load(), g_sync_wait_ms, g_sync_lapped.load(),
                g_sync_tickets_lost.load(), g_sync_deferred.load(), g_sync_unpublished.load(), g_sync_other_queues.load(),
                g_sync_tick_drains.load(), g_sync_tick_marked.load(), g_deferred_drains.load(), g_drains_skipped.load());
        xl::log("d3d12_xs textures X4 xmem: pages counted %llu, adds %llu, ends %llu, arms %llu, hits %llu (urgent %llu), "
                "secondary faults %llu, handler faults %llu (%.2f ms in all, most %.1f us), unwatchable pages %llu, "
                "title-protect hits %llu, kernel-write hits %llu, kernel reads pending %llu, unbalanced ends %llu, protect "
                "refused %llu; priority ceiling raised %llu, ends left for later (stripe taken) %llu, arms backed off %llu",
                ws.pages_counted, ws.adds, ws.ends, ws.arms, ws.hits, ws.urgent_hits, ws.secondary_faults, ws.handler_faults,
                ws.handler_ns_sum / 1e6, ws.handler_ns_max / 1e3, ws.unwatchable_pages, ws.title_protect_hits,
                ws.kernel_write_hits, ws.kernel_pending, ws.unbalanced_ends, ws.protect_failed, ws.ceiling_raises,
                ws.end_busy, ws.arm_backoffs);
        // Audit X4C #8 (e): t1 = the handler's wait for its stripe, t2 = its lift, hold = an armer's exclusive hold.
        auto hist = [](const uint64_t* h, char* out, size_t size) {
            size_t at = 0;
            out[0] = 0;
            for (int b = 0; b < XL_MEM_WATCH_HIST && at < size; b++) {
                if (h[b]) {
                    at += _snprintf_s(out + at, size - at, _TRUNCATE, " %s%llu us:%llu", b == XL_MEM_WATCH_HIST - 1 ? ">=" : "<",
                                      b == XL_MEM_WATCH_HIST - 1 ? 1ull << (b - 1) : 1ull << b, h[b]);
                }
            }
        };
        char h1[400], h2[400], h3[400];
        hist(ws.hist_stripe, h1, sizeof h1);
        hist(ws.hist_lift, h2, sizeof h2);
        hist(ws.hist_hold, h3, sizeof h3);
        xl::log("d3d12_xs textures X4 faults: t1 (entry -> stripe)%s; worst %.1f us at priority %d | t2 (lift)%s; worst %.1f "
                "us at priority %d | armer's stripe hold%s; worst %.1f us at priority %d | faults over 1 ms %llu, during a "
                "page group's open %llu",
                h1, ws.stripe_worst_ns / 1e3, ws.stripe_worst_prio, h2, ws.lift_worst_ns / 1e3, ws.lift_worst_prio, h3,
                ws.hold_worst_ns / 1e3, ws.hold_worst_prio, ws.slow_faults, ws.slow_faults_busy);
        // Audit X4C #6: classes, and #16: placed CPU-filled records now.
        uint64_t cls_n[3] = {}, placed_shown = 0, placed_first = 0, placed_refused = 0, placed_dirty = 0;
        double first_ms = 0, dirty_ms = 0;
        AcquireSRWLockShared(&g_lock);
        if (g_tex) {
            for_each_live([&](uint32_t i) {
                const Texture& t = g_tex[i];
                if (!t.live) {
                    return;
                }
                cls_n[t.cls < 3 ? t.cls : 0]++;
                if (t.cls != kClsCpu) {
                    return;
                }
                if (t.h && t.shown) {
                    placed_shown++;
                } else if (t.budget_wait || t.state == kFailed) {
                    placed_refused++;
                } else if (t.slot_list || t.state == kQueued) {
                    placed_first++;
                    const double ms = ns_since(t.asked_ticks) / 1e6;
                    first_ms = ms > first_ms ? ms : first_ms;
                }
                if (t.state == kDirty) {
                    placed_dirty++;
                    const double ms = ns_since(t.dirty_ticks) / 1e6;
                    dirty_ms = ms > dirty_ms ? ms : dirty_ms;
                }
            });
        }
        ReleaseSRWLockShared(&g_lock);
        xl::log("d3d12_xs textures X4 classes: records raw %llu, streamed %llu, CPU-filled %llu; CPU hits that marked a "
                "record: raw %llu, streamed %llu, CPU-filled %llu (on records uploaded over 120 frames ago: %llu, %llu, %llu); "
                "streamed made stale %llu, raw read again %llu (%.1f MiB); valve %llu (list full %llu); census: declared "
                "again within 60 frames %llu, memory reused within 60 frames %llu",
                cls_n[0], cls_n[1], cls_n[2], g_cls_hits[0].load(), g_cls_hits[1].load(), g_cls_hits[2].load(),
                g_cls_old_hits[0].load(), g_cls_old_hits[1].load(), g_cls_old_hits[2].load(), g_streamed_stale.load(),
                g_raw_reuploads.load(), g_raw_reupload_bytes.load() / 1048576.0, g_stale_valve.load(), g_cstale_full.load(),
                g_census_update.load(), g_census_reuse.load());
        xl::log("d3d12_xs textures placed CPU-filled: shown %llu, waiting for the first upload %llu (oldest %.0f ms), refused "
                "%llu, dirty %llu (oldest %.0f ms); placed past the limit %llu",
                placed_shown, placed_first, first_ms, placed_refused, placed_dirty, dirty_ms, g_placed_over_limit.load());
    }
    xl::log("d3d12_xs textures: pages held for reads %llu, aliases of private memory read without a hold %llu, reads that "
            "found a page missing (record waits) %llu; journal: lost %llu times (records sent back to the queue %llu), "
            "pages written by number that hit a texture %llu, failed records tried again %llu",
            g_holds.load(), g_alias_unheld.load(), g_missing_pages.load(), g_journal_lost.load(), g_lost_requeued.load(),
            g_pages_written_hits.load(), g_failed_retried.load());
    xl::log("d3d12_xs textures: de-tiling plans made %llu (%.1f ms, %.1f us each), refused %llu, cache emptied %llu times; "
            "textures through the layout library (no plan) %llu",
            g_plans_made.load(), g_plan_ns.load() / 1e6,
            g_plans_made.load() ? g_plan_ns.load() / 1e3 / (g_plans_made.load() + g_plans_refused.load()) : 0.0,
            g_plans_refused.load(), g_plan_cache_cleared.load(), g_fallbacks.load());
    for (int who = 0; who < 2; who++) {
        for (uint32_t m = 0; m < 32; m++) {
            if (const uint64_t b = g_mode_bytes[who][m].load()) {
                const uint64_t ns = g_mode_ns[who][m].load();
                xl::log("d3d12_xs textures: de-tiled by %s, swizzle mode %u: %.1f MiB of texels in %.2f ms = %.0f MiB/s",
                        who ? "the layout library" : "our tables", m, b / 1048576.0, ns / 1e6,
                        ns ? b / 1048576.0 / (ns / 1e9) : 0.0);
            }
        }
    }
    AcquireSRWLockShared(&g_census_lock);
    for (uint32_t i = 0; i < g_census_n; i++) {
        const CensusRow& r = g_census[i];
        xl::log("d3d12_xs textures census: dimension %u mode %2u format %3u (%2u bytes/element): %4u textures, %7.1f MiB; "
                "modes of all mips %#010x, with mips %u (most %u), arrays %u, not powers of two %u, %u x %u .. %u x %u, "
                "in pinned pools %u, gathered from pages %u",
                r.key & 15, (r.key >> 4) & 31, r.key >> 12, r.bpe, r.count, r.bytes / 1048576.0, r.modes, r.mips_many,
                r.max_mips, r.arrays, r.odd, r.min_w, r.min_h, r.max_w, r.max_h, r.in_pinned, r.gathered);
    }
    ReleaseSRWLockShared(&g_census_lock);
}

namespace mem {
// The texture table against the ledger (D16 (a)): live host textures and their bytes.
size_t audit_textures() {
    if (!g_tex) {
        return 0;
    }
    int64_t live = 0, bytes = 0;
    AcquireSRWLockShared(&g_lock);
    for_each_live([&](uint32_t i) {
        if (g_tex[i].live && g_tex[i].h) {
            live++;
            bytes += (int64_t)g_tex[i].host_bytes;
        }
    });
    live += g_kept_n;   // kept for untracked copies (finding 2): still ours, still in the row
    bytes += (int64_t)g_kept_bytes;
    ReleaseSRWLockShared(&g_lock);
    if (live != rows[R_TEXTURES].objects.load() || bytes != rows[R_TEXTURES].bytes.load()) {
        xl::log("d3d12_xs AUDIT: textures: the table has %lld / %lld bytes, the ledger %lld / %lld", (long long)live,
                (long long)bytes, (long long)rows[R_TEXTURES].objects.load(), (long long)rows[R_TEXTURES].bytes.load());
        return 1;
    }
    return 0;
}
}  // namespace mem

}  // namespace xs
