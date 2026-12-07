// d3d12_xs: the console's Direct3D 12 on the host's. Shared declarations of the module.
//
// Object model (see README.md): every object the title gets is the console header's own struct (so the header's
// inline methods, compiled into the title, find the function table and the members where they expect them) with our
// fields behind it. The function tables are the header's table structs, filled with our functions.
#pragma once
#include "xs_headers.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <utility>

#include "xl.h"
#include "xl_ledger.h"

namespace xsb {
struct Program;
struct TypedViewWord;
}

struct xl_mem_range;   // xl_mem.h (xmem)
namespace xs {

// ---------------------------------------------------------------------------------------------------------------
// Counters: everything alive, every byte of host memory, every call of a frame. Printed by log_counters().
// ---------------------------------------------------------------------------------------------------------------
enum Kind : unsigned {
    K_Device, K_Queue, K_Allocator, K_List, K_Fence, K_DescriptorHeap, K_Resource, K_Heap, K_RootSignature,
    K_Pipeline, K_Blob, K_QueryHeap, K_CommandSignature, K_Dxgi, K_Other, K_Count
};
extern const char* const kind_names[K_Count];

// Calls of one command list between Reset and Close. Plain integers: a list is recorded by one thread.
struct ListCalls {
    uint32_t draws, dispatches, pipelines, root_binds, table_binds, vertex_buffers, index_buffers, barriers,
        render_targets, clears, copies, other, unresolved_addresses, standin_draws,
        pending_draws,      // the pipeline is still being built on the pool: left out
        unindexed_draws,    // indexed draws whose index buffer is title memory no host buffer covers yet: left out
        rect_draws,         // rectangles completed by the geometry stage
        zero_root_views,    // root views at title addresses not backed yet: bound to the zero buffer
        zero_tables,        // tables in no heap of ours, or beyond the host part with the bind ring full: bound to null entries
        draws_zero_vertices,     // draws that ran with a vertex buffer of unbacked title memory (zeros)
        draws_zero_root,         // draws that ran with a root view bound to the zero buffer
        dispatches_zero_root,    // dispatches that ran with a root view bound to the zero buffer
        resolved_addresses,      // binds by address (root views, vertex, index buffers) that found a host buffer
        ring_tables,             // table binds beyond the host part of the heap, copied into the bind ring (xs_list.cpp)
        mesh_draws,              // of the draws: mesh dispatches (DispatchMesh, DispatchMeshX; xs_gfxpipe.cpp)
        draws_null_read,         // draws that ran reading a null root CBV/SRV placeholder (XL_ROOT_VIEW_NULL_READONLY)
        dispatches_null_read,    // dispatches likewise
        typed_unchecked,         // draws / dispatches issued with a typed view outside a fixed root table, no class
                                 // proof (XL_TYPED_INDEXED unset: the open gap; xs_list.cpp typed_indexed_served)
        channel_class_draws,     // draws that set the class dword of graphics twins (translator 106, xs_list.cpp typed_views_ok)
        channel_class_draws_float;   // of them: with a float bit set
    uint32_t conversion_calls[8];   // candidate commands per conversion kind, accumulated at Close
    // (translator 132) root SRV binds that set a root-far parameter (xs_list.cpp root_far_bind), by the region the bind
    // resolved to (kRegionOwned, Pinned, Paged, Bar; 4: unresolved, every read through the directory), and of them the
    // binds whose room is below 64 KiB
    uint32_t root_far_binds[5], root_far_small;
    uint32_t root_far_same;   // (rootfar2) binds whose far constants were already bound (not given again)
};

struct Counters {
    std::atomic<long> alive[K_Count], created[K_Count];
    std::atomic<uint64_t> host_heap_bytes[4];    // by vram::Class
    std::atomic<uint64_t> host_heap_used[4];     // bytes handed out of those heaps
    std::atomic<uint32_t> host_heaps[4];
    std::atomic<uint64_t> descriptor_shadow_bytes, descriptors, mirror_descriptors, shader_visible_descriptor_bytes;
    std::atomic<uint64_t> placed_target_bytes;   // RT/DS/UAV textures in our general GPU blocks
    std::atomic<uint64_t> title_heap_bytes, title_resource_bytes;   // memory taken from the title's allocator (XMemAlloc)
    std::atomic<uint64_t> pool_bytes;                               // slabs of our own records
    std::atomic<uint64_t> window_buffers;                           // swap chain buffers alive
    std::atomic<uint64_t> resource_record_bytes;
    std::atomic<uint64_t> frames, lists_executed, submissions, signals, presents;
    std::atomic<uint64_t> standin_pipelines, real_pipelines;
    std::atomic<uint64_t> todo_calls;
    // Sums of ListCalls, added when a list is closed; `frame` is reset at each present.
    std::atomic<uint64_t> total[sizeof(ListCalls) / 4], frame[sizeof(ListCalls) / 4];
};
extern Counters counters;
void log_counters(const char* why, bool host_alive = true);  // also exported as XsLogCounters
// Why the run ends, when the layer itself asks for the exit reports (the window was closed, xs_queue.cpp); null when the
// launcher asks (its --seconds limit). The exit report thread (xs_home.cpp) names it in its counters line.
extern std::atomic<const char*> g_run_end_why;
// When the title lets go of the device: everything that is only kept for reuse goes back to the host, so that what
// the counters still show afterwards is a leak.
void device_idle();
void screen_stop();

// ---------------------------------------------------------------------------------------------------------------
// The layer's own allocations: fixed-size records out of 64 KiB slabs, never returned to the OS, reused through a
// free list. An object costs its record and nothing else (no heap header, no fragmentation of the title's heap).
// ---------------------------------------------------------------------------------------------------------------
struct Pool {
    SRWLOCK lock = SRWLOCK_INIT;
    void* free_list = nullptr;
    uint32_t record = 0;       // bytes per record
    uint32_t slabs = 0;
    void* take();              // zeroed
    void give(void* p);
};
template <class T> inline Pool pool_of{};
template <class T> T* pool_new() {
    Pool& p = pool_of<T>;
    p.record = (uint32_t)((sizeof(T) + 15) & ~size_t(15));
    return (T*)p.take();
}
template <class T> void pool_delete(T* object) { pool_of<T>.give(object); }

// ---------------------------------------------------------------------------------------------------------------
// The host: one device, its adapter, the DXGI factory. Created with the first device the title asks for.
// ---------------------------------------------------------------------------------------------------------------
struct Host {
    host::ID3D12Device10* device = nullptr;
    host::IDXGIFactory6* factory = nullptr;
    host::IDXGIAdapter3* adapter = nullptr;
    host::D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    bool agility = false, debug_layer = false, tight_alignment = false;
    bool unrestricted_copy_pitch = false;   // OPTIONS13: copy footprints at the console's 256-byte placement
    int shading_rate_tier = 0;              // OPTIONS6
    UINT increment[4]{};        // host descriptor sizes by heap type
    HMODULE d3d12 = nullptr;
    HRESULT (WINAPI* serialize_versioned)(const host::D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, host::ID3DBlob**,
                                          host::ID3DBlob**) = nullptr;
    HRESULT (WINAPI* create_deserializer)(LPCVOID, SIZE_T, REFIID, void**) = nullptr;
    HRESULT (WINAPI* create_versioned_deserializer)(LPCVOID, SIZE_T, REFIID, void**) = nullptr;
};
extern Host g_host;
HRESULT host_start();  // idempotent
bool host_load_library();
// xs_xg.cpp: a texture's size and alignment in the console's memory, from the console SDK's layout library.
bool xg_layout(const void* d3d12_resource_desc, uint64_t* size, uint64_t* alignment);
void xg_layout_log();   // the cache's counters

// ---------------------------------------------------------------------------------------------------------------
// VRAM (xs_vram.cpp): one allocator of ours over large host heaps. Nothing is committed per object.
// ---------------------------------------------------------------------------------------------------------------
namespace vram {
enum Class : uint8_t { GPU, UPLOAD, READBACK, GPU_MSAA, ClassCount };
// What a resource keeps of its place: 8 bytes. A block that is shared is at most 256 MiB (offsets in 4 KiB units fit
// in 16 bits); a larger resource has a block of its own and offset 0.
struct Place {
    uint16_t block = 0xFFFF;   // index of the host heap ("block"); 0xFFFF: none
    uint16_t offset4k = 0;
    uint32_t size4k = 0;
    bool valid() const { return block != 0xFFFF; }
};
struct Budget { uint64_t budget, usage, reservation, available_for_reservation; };
uint64_t explicit_limit();       // XL_VRAM_LIMIT_MB, zero when the OS budget applies
uint64_t trim_texture_spares();  // the pressure valve may give back the last block of a class
void residency_priority(host::ID3D12Pageable* object, host::D3D12_RESIDENCY_PRIORITY priority);
void residency_log();
void start();
HRESULT place(Class cls, uint64_t size, uint64_t alignment, Place* out, host::ID3D12Heap** heap, uint64_t* offset);
void release(Place place);
void block_buffer(Place place, host::ID3D12Resource** buffer, void** mapped, uint32_t* region);
Budget budget(bool local = true);
uint64_t limit();          // bytes of host heaps we allow ourselves (budget minus a reserve)
// What the VRAM owner holds in video memory now: bytes placed in GPU blocks (and upload blocks: video memory on this
// driver, F3c), the pools whose home is video memory, the tiles of aliased targets. Eviction and the provider's
// budget check are against limit() with this.
uint64_t in_use();
// Section 16 D25 (blocks without holes): what the VRAM owner holds as HEAP bytes (GPU, MSAA and upload blocks, the
// pools whose home is video memory, the tiles of aliased targets): the budget charges these, not the placed bytes, so
// that holes in our own blocks are never taken for foreign memory.
uint64_t heap_bytes();
// Host textures by size class (<= 64 KiB, <= 1 MiB, larger) in blocks of their own class (8, 16, 32 MiB), best fit,
// never in the block being evacuated. A new block only while heap_bytes() + its size <= `limit` (a smaller one when
// less room is left but the texture fits); `force`: past the limit too (eviction off). E_OUTOFMEMORY: no room.
// `compaction`: only in blocks FULLER than the one being evacuated, never a new block (records only ever move from
// emptier to fuller blocks: no cycles).
HRESULT place_texture(uint64_t size, uint64_t alignment, uint64_t limit, bool force, Place* out, host::ID3D12Heap** heap,
                      uint64_t* offset, bool compaction = false);
struct TextureBlocks { uint64_t bytes, used; uint32_t blocks, dedicated; uint64_t dedicated_bytes; };
TextureBlocks texture_blocks();   // the texture blocks' bytes and placed bytes (holes = bytes - used); dedicated apart
// Compaction (D25.3): the emptiest texture block while holes pass `percent` of the texture blocks' bytes (blocks in
// `skip` are left alone); ~0u: none. Placements avoid it until evacuate_end().
uint32_t evacuate_pick(uint32_t percent, const uint8_t* skip);
void evacuate_end(bool no_fit = false);
uint32_t evacuating();
uint64_t compaction_no_fit_skips();
const uint32_t kMaxBlocksPublic = 4096;
void log_state();
void trim();               // gives back every block nothing is placed in
size_t audit_blocks();     // the block table against the counters and the ledger: mismatches (logged)
}  // namespace vram

// ---------------------------------------------------------------------------------------------------------------
// The address map: "which host buffer is at this title address". Console GPU addresses ARE CPU addresses; the host's
// are not, so every address the title binds (vertex, index, constant buffers) goes through here: two table reads.
// ---------------------------------------------------------------------------------------------------------------
// kRegionBar: one host buffer over a GPU upload heap that IS the title's pool (step B, xs_home.cpp); for binds, views
// and placed buffers it is a pool region like a pinned one.
enum : uint8_t { kRegionOwned = 0, kRegionPinned = 1, kRegionPaged = 2, kRegionBar = 3 };
struct Region {
    uint64_t base = 0, size = 0;       // title (CPU) addresses; size is written last and read first (region_size)
    uint64_t host_gpu = 0;             // host GPU virtual address of `base` (host = title + host_gpu - base: the delta)
    host::ID3D12Resource* buffer = nullptr;
    struct Resource* owner = nullptr;  // the resource the region belongs to; null for blocks and pinned pools
    uint64_t buffer_offset = 0;        // where `base` lies in `buffer` (0 for blocks, owned buffers and pools)
    uint32_t range_id = 0;             // xmem's range (pinned pools, paged regions)
    uint32_t home = 0;                 // kRegionPaged: xmem's home
    uint32_t link = 0;                 // the map's own: the next slot in its retired and free lists
    uint32_t holds = 0;                // kRegionPaged: placed buffers that are ranges of it (xs_paged.cpp's lock)
    uint32_t run = 0;                  // kRegionPaged: an independently pinned run (0 uses the home buffer)
    uint8_t kind = kRegionOwned;       // kRegionPinned: one host buffer over a heap opened over the title's section;
                                       // kRegionPaged: a run of page-mapped title addresses whose pages are consecutive
                                       // bytes of one xmem home (xs_paged.cpp)
};
// Lock-free readers (binds, a list's one-entry cache) validate a region by its contents: `address - base < size`.
// So a slot is written size-last (region_add) and its size read first; a removed region's slot is reused only after
// the GPU and every list recorded since have passed the frame it was removed in (frame_retired, xs_sync.cpp), and its
// base is never overwritten meanwhile (audit gpumem #13). the release/acquire pair publishes its slots and extent.
inline uint64_t region_size(const Region* r) { return std::atomic_ref(r->size).load(std::memory_order_acquire); }
uint32_t region_add(const Region& region, bool map = true);   // returns the region's index; map: write its pages into
                                                               // the map (paged regions write their slots themselves)
void region_remove(uint32_t index);            // out of the map now; the slot is reused after retirement
const Region* region_find(uint64_t address);   // lock-free
const Region* region_at(uint32_t index);
uint32_t region_index(const Region* region);
// For xs_paged.cpp: one 64 KiB slot of the map (0: none), a region that grows at its end, a region taken out of the
// map whose record stays (placed buffers still name it), retired slots freed at each present.
uint32_t region_slot(uint64_t address);
bool region_slots_set(uint64_t from, uint64_t to, uint32_t index);
void region_grow(uint32_t index, uint64_t size);
void region_unmap(uint32_t index);
void region_reap();
struct RegionStats { uint64_t live, retired, reused, reaped, peak; };
RegionStats region_stats();
// Where a resource that is a range of a larger host buffer starts in it (0 for a buffer of its own).
inline uint64_t resource_buffer_offset(const struct Resource* r);

// ---------------------------------------------------------------------------------------------------------------
// Unified memory (xs_mem.cpp, docs\unified-memory-design.md steps 0 and 2): the title's committed graphics pools
// (classes SHARED_CACHED / SHARED_WC, one section each) are opened as host heaps with ONE host buffer over each:
// a region, host GPU address = title address + delta, no copy. The ledger of this module and its audit.
// ---------------------------------------------------------------------------------------------------------------
namespace mem {
void start();                                   // host device made: adapter, range events, existing pools, pressure
// The region of title memory (a pinned pool, or a paged region: xs_paged.cpp) that holds [address, address + bytes);
// `wait`: a creation call waits (bounded) while the pool's or the home's heap is still being opened.
const Region* pinned_region(uint64_t address, uint64_t bytes, bool wait, bool hold = false);   // hold: paged::wait
// A use of a title address found no region: counted by use, by the class of the address and by xmem range.
enum Use : unsigned { U_BIND, U_CBV, U_RAW_SRV, U_PLACED, U_COUNT };
void unresolved(uint64_t address, unsigned use = U_BIND);
// A bind found no region: page-mapped memory gets the region of its run now when its home is open (returned); else
// counted as unresolved (U_BIND) and its home's opening asked for. Null: nothing there for this bind.
const Region* bind_miss(uint64_t address);
// A root view at an address in a pool whose heap is still being opened waits for it (bounded, 5 s; counted), as
// creation calls do: its region, or null (no pool is being opened there, or it did not open in time).
const Region* bind_wait(uint64_t address);
void first_present();                           // the title's set-up is done: ledger baselines
void log();
enum Row : unsigned {
    R_POOL_CACHED, R_POOL_WC, R_BUFFER_RANGES, R_HOST_BUFFERS, R_HOST_TEXTURES, R_TEXTURES, R_TEXTURE_UPLOADS,
    R_STAGING, R_VRAM_GPU, R_VRAM_UPLOAD, R_VRAM_READBACK, R_VRAM_MSAA, R_RECORDS, R_TABLES, R_VRAM_SPARE,
    // page-mapped title memory (branch pagemap, xs_paged.cpp): xmem homes opened as host heaps, paged regions
    R_HOMES_PINNED, R_PAGED_REGIONS,
    R_POOL_BAR,        // xs_home.cpp: SHARED_WC pools whose home is video memory (step B)
    R_TARGET_TILES,    // xs_home.cpp: 64 KiB tiles of video memory under aliased placed targets (keyed by title page)
    R_TARGET_HEAPS,    // xs_home.cpp: the tile heaps those tiles come from (the layer's blocks of that class)
    R_SPILL,           // xs_home.cpp: video memory of this process beyond the OS budget now (1 object while over it)
    R_ZERO_BUFFERS,   // the layer's two zero buffers for root views at unbacked title addresses (audit pagemap #5)
    R_PAGE_NODES,     // xs_texture.cpp, X4 C1: (record, physical page) nodes of the page chains, 16 bytes each
    R_SYNC_STAGING,   // xs_texture.cpp, X4 C2: the sync thread's staging ring (an upload heap)
    R_RUN_HEAPS,      // xs_paged.cpp: section subviews retained for buffers, including frame retirement
    R_COUNT
};
extern xl::LedgerKind rows[R_COUNT];
size_t audit();
uint64_t test_counter(const char* name);   // XsTestCounter's rows of pinned pools (~0: not one of them)
}  // namespace mem

// ---------------------------------------------------------------------------------------------------------------
// Page-mapped title memory on the GPU (xs_paged.cpp, docs\unified-memory-design.md 14.5): xmem stores pages in homes
// (page groups, range homes), one section and one view each; a home the GPU needs is opened as a host heap with one
// buffer, and every run of title addresses (PAGED_SHARED, PAGED_MIRRORED, ALIAS) whose pages are consecutive bytes of
// one opened home is a region of the address map (kRegionPaged). Zero copies; kept current by xmem's mapping events.
// ---------------------------------------------------------------------------------------------------------------
namespace paged {
void start();                                              // mem::start: home and mapping events, existing homes
void on_range(uint32_t what, const ::xl_mem_range* range);   // from mem's range callback (and its start-up list)
// A use found nothing: open the home of the page there, or (open) make the region of its run now; that region or null.
const Region* want(uint64_t address);
host::ID3D12Resource* raw_home(uint32_t id); // protected until raw_window::forget at release
// Creation calls: the paged region that holds [address, address + bytes), made now if its home is open, waited for
// (bounded) while its home is being opened; null if there is none.
const Region* wait(uint64_t address, uint64_t bytes, bool hold = false);   // hold: a placed buffer (a hold
                                                                              // and a reference on the home's buffer)
void region_hold(uint32_t index);                          // a placed buffer is a range of a paged region
void region_unhold(uint32_t index);
void frame();                                              // at each present: retired regions go
void log();
size_t audit();
uint64_t test_counter(const char* name);                   // XsTestCounter's rows of homes (~0: not one of them)
}  // namespace paged

// ---------------------------------------------------------------------------------------------------------------
// Homes in video memory (xs_home.cpp, docs\unified-memory-design.md D5, step B and section 14.5): the backing provider
// that gives the title's write-combined pools a GPU upload heap as their one home, the tile arena that lets placed
// render and depth targets at the same title addresses share video memory as on the console, and the VRAM owner's
// budget and spill counters.
// ---------------------------------------------------------------------------------------------------------------
namespace home {
void configure();                      // D3D12ConfigureVirtualMemoryX: host device, provider (before the pools)
uint64_t pool_bytes();                 // video memory held as pool homes
uint64_t target_bytes();               // video memory held as target tiles (heaps of the arena)
// A placed GPU-written texture at a title address in a range without CPU access or in a provided pool: the host
// texture is made over the arena's tiles of the title pages it covers (aliasing as on the console). S_FALSE: not a
// case for the arena (the caller places it on its own); a failure is logged and counted.
HRESULT target_realize(struct Resource* r, const host::D3D12_RESOURCE_DESC* d, const host::D3D12_CLEAR_VALUE* clear,
                       bool enhanced, host::D3D12_BARRIER_LAYOUT layout, host::D3D12_RESOURCE_STATES state);
void target_gone(struct Resource* r);  // the record ends: its tiles' references go (deferred behind a drain)
bool target_is_aliased(const struct Resource* r);
uint64_t target_host_bytes(const struct Resource* r);   // its host tiles over the arena (0: not an arena target)
// A resource got video memory of its own in a GPU block (census by kind and by the class of its title address).
void placed_own(const struct Resource* r, const host::D3D12_RESOURCE_DESC* d, uint64_t bytes);
// The layer reads title memory whose home is video memory (a write-combined pool in a GPU upload heap): in_bar says
// whether `address` lies in such a pool (lock-free, a look at <= 64 pairs); bar_read copies `bytes` from there into
// cached memory at `to` through the GPU (a copy into a readback buffer, waited for, bounded) or, for small reads, with
// streaming loads. Plain CPU reads there run at 0.045 GiB/s: every reader of title memory that may meet such a pool
// (the texture worker's de-tiling) asks in_bar first. False: not in a pool (nothing copied).
bool in_bar(const void* address);
bool bar_read(const void* address, size_t bytes, void* to);
void discard_added();                  // a title barrier from UNDEFINED on an aliased target got the DISCARD flag
void targets_idle();                   // the device goes: every ended target's tiles back, the tile queue closed
void settle();                         // the title's queues drained, every ended target's tiles back now (harness, exit)
void frame();                          // every present: budget, spill counters, deferred tile releases
void log();
size_t audit();
uint64_t test_counter(const char* name);   // XsTestCounter's rows of pools, targets, tiles (~0: not one of them)
// Before a title submission: after a CPU wait for the tile-mapping queue timed out, every title queue waits once on
// the GPU for that queue's value (one atomic load and a compare per submission otherwise).
void arena_before_execute(host::ID3D12CommandQueue* queue, uint64_t* waited);
}  // namespace home

// ---------------------------------------------------------------------------------------------------------------
// Addresses for resources no CPU may touch (host DEFAULT-heap buffers and textures): reserved, never committed.
uint64_t gpu_only_address_take(uint64_t size);
void gpu_only_address_give(uint64_t address, uint64_t size);

// ---------------------------------------------------------------------------------------------------------------
// Objects. The first base is always the console header's struct.
// ---------------------------------------------------------------------------------------------------------------
inline void object_init(IGraphicsUnknown* object, void* table, Kind kind) {
    object->m_pFunction = (GraphicsUnknown_Function_Table*)table;
    object->m_PrivateDataPresent = 0;
    object->m_DisableCollectiveRefCount = 0;
    object->m_Internal = kind;
    object->m_RefCount = 1;
    counters.alive[kind].fetch_add(1, std::memory_order_relaxed);
    counters.created[kind].fetch_add(1, std::memory_order_relaxed);
}
inline Kind kind_of(const IGraphicsUnknown* object) { return (Kind)object->m_Internal; }

struct Device : ID3D12Device11 {};  // one per process; the host's is in g_host

// Work of our own on a title's queue (the present copy): a small ring of host allocators and lists, each reused when
// the queue's fence has passed the value of its last submission (fence-driven, no CPU wait while the ring has room).
struct OwnList {
    host::ID3D12CommandAllocator* allocator;
    host::ID3D12GraphicsCommandList* list;
    uint64_t value;                // the queue fence value that says this list has completed on the GPU
};
const unsigned kOwnLists = 4;

struct Queue : ID3D12CommandQueue {
    host::ID3D12CommandQueue* h;
    D3D12XBOX_COMMAND_QUEUE_DESC desc;
    OwnList own[kOwnLists];        // the present copy's lists (xs_queue.cpp)
    unsigned own_next;
    // xs_sync.cpp: THE queue's fence ("everything submitted to this queue up to value v has completed"), one per queue,
    // values monotonic: signalled after submissions that write title memory, at each present (frame points for
    // retirement), after our own work and when the queue is drained. And the gate the queue waits on when a list waits
    // for a value in title memory (signalled by the completion thread).
    host::ID3D12Fence* progress;
    uint64_t progress_value;       // the last value signalled (under submit_lock)
    // First matching DRED mesh dispatch on this queue. Fields are protected by submit_lock.
    uint64_t mesh_key, mesh_pixel, mesh_record, mesh_value;
    struct QueueTaint* taint;      // eitaint R1b (xs_list.cpp ei_queue_submit): residual taints of executed lists
    unsigned mesh_groups;
    uint64_t pointed_value;        // progress_value at the last frame point
    uint32_t serial;               // which queue this is (frame points tell queues of the same slot apart)
    std::atomic<uint32_t> executes_since_point;   // title submissions since the last frame point (0/1)
    host::ID3D12Fence* gate;
    uint64_t gate_value;
    SRWLOCK submit_lock;           // one submission of this queue at a time (the values above are the queue's order)
    uint64_t texture_waited;       // the upload fence value this queue already waits for (xs_texture.cpp)
    uint64_t sync_waited;          // the X4 ticket this queue already waits for (xs_texture.cpp, D21)
    uint64_t point_ticket;         // the newest X4 ticket asked when pointed_value was taken (under submit_lock; audit
                                   // X4C #4: a round waits only for points taken before its oldest ticket)
    uint64_t target_waited;        // the target-init fence value this queue already waits for (xs_resource.cpp)
    uint64_t arena_waited;         // the tile-mapping queue's value this queue already waits for (xs_home.cpp)
    // The raw-window directory's readers on this queue (xs_raw_window.cpp): a fence of its own, signalled after every
    // batch with a list that reads the directory, values in the order of those batches (both under raw_window's lock,
    // which every such batch holds from before the host's call until after the signal). Not the progress fence: a
    // batch without recorded values does not hold submit_lock, and its signal must not race the queue's points.
    host::ID3D12Fence* raw_fence;
    uint64_t raw_value;
    // The host Waits put on this queue, the latest 16 (xs_queue.cpp host_wait_note): what a stalled CPU wait
    // of ours names as the blocker (stall_report). Under wait_lock (a leaf); each entry holds a reference on its fence.
    SRWLOCK wait_lock;
    uint32_t wait_n;
    struct HostWait {
        host::ID3D12Fence* fence;
        uint64_t value, progress, ticks;   // awaited value; progress_value and GetTickCount64 at issue
        uint32_t kind;
    } waits[16];
    uint64_t timestamp_frequency;  // asked of the host once
    uint32_t index;                // in the queue table (xs_queue.cpp): frame points, the GPU timeline
    // What the title does with this queue (counted, printed by sync_log).
    std::atomic<uint64_t> title_executes, title_lists, host_executes, title_signals, title_waits, max_batch;
    // Time (QueryPerformanceCounter ticks) this queue stood at a gate it had reached (its progress at the gate's reach,
    // xs_sync.cpp), added when the gate opens; gates opened; printed per frame by sync_log ("parked ms per frame").
    std::atomic<uint64_t> gate_parked_ticks, gate_parked_gates;
};

// Memory a command allocator hands to the title (AllocateFromCommandAllocatorX, xs_list.cpp): pages of the CPU-visible
// upload blocks (xs::vram UPLOAD; each block is a region of the address map, so the CPU pointer the title gets IS the
// GPU address it binds, as on the console). The pages stay with the allocator across resets (its high-water mark,
// like the host's own command memory) and go back to the blocks when the allocator ends.
struct AllocatorPage {
    AllocatorPage* next;
    uint8_t* cpu;          // the block's mapped bytes at this page = the title's address
    uint64_t bytes;
    vram::Place place;
};
struct Allocator : ID3D12CommandAllocator {
    host::ID3D12CommandAllocator* h;
    struct WindowBindings* global_bindings;
    AllocatorPage* pages;      // in the order they were made
    AllocatorPage* current;    // the page allocations come from now (null: none yet / after a reset: the first)
    uint64_t used;             // bytes of `current` handed out
    uint64_t held;             // bytes of all pages
    // The title's list recording into this allocator now (set at the list's creation and Reset, cleared at its Close).
    // The host allows one recording list per allocator and no Reset of an allocator under a recording list.
    struct List* ring_lists;  // replayable recordings using this allocator
    struct List* recording;
    // The generation of the HOST allocator's memory: a number no other allocator state has (allocator_stamp), new at
    // creation, at every host Reset that succeeded and at the allocator's end. A list remembers the one its recording
    // was made in (List::host_stamp): another one at execution means the recording's commands are gone on the host.
    uint64_t reset_stamp;
};
uint64_t allocator_stamp();   // xs_list.cpp: the next generation number
void allocator_memory_free(Allocator* allocator);   // xs_list.cpp: the allocator ends, its pages go back
void allocator_memory_log();

struct DescriptorHeap;
struct RootSignature;
struct Pipeline;
struct SyncChunk;

// What the host list a title list records into has set NOW, as the host was told (xs_cut.cpp, README "Lists cut at a
// wait"): when a write after work and a later wait of the same title list make the layer cut it into two host lists,
// the second one is given this state before its first command. Kept by the hs:: calls below (every state call of the
// layer on a title's host list goes through them: one store and a bit per call). Lives in the List (zeroed by the pool).
struct HostShadow {
    host::ID3D12PipelineState* pso;           // the host's single pipeline slot (Reset, ClearState, SetPipelineState)
    host::ID3D12DescriptorHeap* heaps[2];
    uint8_t heaps_n;
    uint8_t queries_open;                     // BeginQuery without its EndQuery (occlusion, statistics): no cut
    uint16_t fixed;                           // which fixed-function states below were set (kFixed*)
    struct Side {                             // [0] graphics, [1] compute
        host::ID3D12RootSignature* root;
        uint64_t tables, views;               // parameters holding a table / a root view (bit = parameter < 64)
        uint64_t value[64];                   // table: host GPU handle; view: GPU address
        uint8_t view_kind[64];                // kParamCbv / kParamSrv / kParamUav
        uint16_t constants_n;                 // dwords used in `constants`
        bool constants_lost;                  // more distinct values than a root signature holds: no cut (never seen)
        // The root constants as the host was given them, in order: (parameter | offset << 8 | count << 16), values...
        // Compacted in place when full (shadow_constants_full in xs_cut.cpp).
        uint32_t constants[160];
    } side[2];
    host::D3D12_PRIMITIVE_TOPOLOGY topology;
    uint8_t viewports_n, scissors_n, targets_n;
    bool single_range, has_depth;
    host::D3D12_VIEWPORT viewports[16];
    RECT scissors[16];
    float blend[4];
    uint32_t stencil_ref;
    float depth_low, depth_high;
    host::D3D12_INDEX_BUFFER_VIEW index;      // BufferLocation 0 with the bit set: no index buffer
    uint32_t vertex_set;                      // vertex buffer slots set (a null view: SizeInBytes 0)
    host::D3D12_VERTEX_BUFFER_VIEW vertex[32];
    host::D3D12_CPU_DESCRIPTOR_HANDLE targets[8], depth;
    uint64_t target_views;                    // g_target_views_written when the targets were set
    host::D3D12_SHADING_RATE rate;
    host::D3D12_SHADING_RATE_COMBINER combiners[2];
    bool combiners_set;
};
enum : uint16_t { kFixedTopology = 1, kFixedViewports = 2, kFixedScissors = 4, kFixedBlend = 8, kFixedStencil = 16,
                  kFixedIndex = 32, kFixedTargets = 64, kFixedDepthBounds = 128, kFixedRate = 256 };
// RTV and DSV descriptors written by the title (xs_device.cpp, bumped before the host write): OMSetRenderTargets reads
// the descriptors at the call, so a cut gives the second host list the same targets only while none was written since
// (else the cut is refused); the cut copies them first and checks again (xs_cut.cpp).
extern std::atomic<uint64_t> g_target_views_written;
// XL_SYNC_SPLIT (read once when the module loads, xs_cut.cpp): lists are cut at a wait after a write after work, and
// the hs:: calls below keep the shadow those cuts need; off: no cuts and no shadow stores.
extern const bool g_cut_split;
// A title list cut into host lists (xs_cut.cpp): hosts[0] is the list's own host list (List::h at creation), the
// others are made on the first cut that needs them and kept for the list's life; this recording has `n` cuts, the
// host list hosts[k] holds the commands from host work work[k - 1] (0 for k = 0) to work[k] (List::host_work for k = n).
const uint32_t kCutHosts = 8;
// views[0] / views[1]: an RTV heap of 8 and a DSV heap of 1 that hold copies of the bound target descriptors, taken at
// a cut before the first host list closes; the next host list's OMSetRenderTargets reads these copies, not the title's
// slots, so a descriptor written meanwhile on another thread cannot reach it (made on the first cut with targets bound).
struct ListCut {
    host::ID3D12GraphicsCommandList7* hosts[kCutHosts];
    uint32_t work[kCutHosts];
    host::ID3D12DescriptorHeap* views[2];
    uint8_t n, made;
};

// eitaint (xs_list.cpp, README "ExecuteIndirect records of left-out producers"): the buffer UAVs a pipeline's programs
// write, from their reflection (xs_gfxpipe.cpp taint_writes_note): root type 3 (a view table: param, entry) or 1 (a root
// UAV: param). known 0: no reflection seen (still pending, or a stand-in never translated); heap 1: a write the layer
// cannot place (through the resource heap, or more than kMax). A pipeline's is built in a local and published once
// with taint_publish (audit S3 of eitaint: recording threads read it while the build job runs): `known` last, with a
// release store; readers load it first with taint_known (acquire), and read the rest only when it is set.
struct TaintWrites {
    static constexpr uint8_t kMax = 6;
    uint8_t n, known, heap;
    struct { uint8_t root_type, param; uint16_t index; } w[kMax];
};
inline void taint_publish(TaintWrites* to, const TaintWrites& from) {
    to->n = from.n;
    to->heap = from.heap;
    memcpy(to->w, from.w, sizeof to->w);
    std::atomic_ref<uint8_t>(to->known).store(from.known, std::memory_order_release);
}
inline bool taint_known(const TaintWrites& t) {
    return std::atomic_ref<uint8_t>(const_cast<uint8_t&>(t.known)).load(std::memory_order_acquire) != 0;
}
// A recording's taint (xs_list.cpp, README "ExecuteIndirect records of left-out producers"); zeroed at Reset (counts):
// - narrow taints: title ranges [lo, hi) that left-out producers (key) would have written, through a view of <= 64 KiB
//   or an exact copy range; an ExecuteIndirect reading one is a hit. narrow_lost: one did not fit (a later
//   ExecuteIndirect of the recording is left out, the queue's set is marked lost).
// - broad taints (pool-wide views): counted only, never in the narrow slots (audit M1); `broads`: how many were seen.
// - `unknown`: kTaint* bits of writes that could not be told.
// - ran: the narrow ranges writers that reached the host wrote (key), in order (audit S1): clears of the queue's taints
//   of the same key for the reads after them, and taints of their own when the list is left out whole (audit M3).
// - reads: the ranges its ExecuteIndirects that reached the host read (sorted by lo; when full the two nearest merge
//   into a superset, never dropped: audit M2), each with the ran entries recorded before it (the least when merged).
struct EiTaint {
    static constexpr uint32_t kRanges = 16, kBroad = 8, kRan = 32, kReads = 16;
    uint64_t lo[kRanges], hi[kRanges], key[kRanges];
    uint64_t broad_lo[kBroad], broad_hi[kBroad], broad_key[kBroad];
    uint64_t ran_lo[kRan], ran_hi[kRan], ran_key[kRan];
    uint64_t read_lo[kReads + 1], read_hi[kReads + 1];   // (+1: the insertion before a merge)
    uint8_t read_ran[kReads + 1];
    uint64_t unknown_key;
    uint32_t n, broad, broads, ran, reads;
    uint8_t unknown;
    bool narrow_lost, ran_lost;
};
struct List : ID3D12GraphicsCommandList8 {
    host::ID3D12GraphicsCommandList7* h;
    Allocator* allocator;
    const Region* last_region;     // one-entry cache of the address map
    bool open;
    // What the graphics and the compute pipeline set last are (graphics and compute state are separate on a list):
    // kRun: a host pipeline is set, draws / dispatches go to the host; kStandin / kPending: left out (counted).
    uint8_t graphics, compute;
    bool index_unbacked;           // the index buffer set last is title memory without a host buffer
    bool rect;                     // topology RECTLIST is set
    bool vertex_unbacked;          // a vertex buffer set last is title memory without a host buffer (reads zeros)
    bool root_zero_graphics, root_zero_compute;   // a root view of the bound signature is the zero buffer
    // Root views bound to the zero buffer as a placeholder (graphics, compute; bit = root parameter) and why (RootCause,
    // xs_list.cpp): a draw or dispatch whose program reads one of them is left out by name (root_views_ok).
    uint64_t root_placeholders[2];
    uint8_t root_cause[2][64];     // RootCause | kind (0 CBV, 1 SRV, 2 UAV) << 4
    // What root_views_check found for the pipeline set last and these placeholders (0: not checked; kRootMemoRuns: it
    // reads none of them; kRootMemoNullRead: it reads only null CBV/SRV ones and XL_ROOT_VIEW_NULL_READONLY lets it run).
    // Cleared where either can change: the pipeline (list_pipeline_state), a root view bind, the signature, Reset,
    // ClearState. A refusal is not kept (each refused draw is counted on the slow path).
    uint8_t root_memo[2];
    // (rootfar2) Root views past their run: the title parameters the pipeline set last routes (Pipeline::root_far_routed;
    // 0 when it is not run), and those whose far constants were set by a bind under the current host signature
    // (root_far_bind sets, root_far_zero, Reset and ClearState clear). A routed parameter outside far_bound has room 0 and
    // title address 0: root_views_ok leaves such a draw out by name (root_far_unbound, xs_list.cpp).
    uint64_t far_need[2], far_bound[2];
    uint64_t far_ever[2];   // bound at all since Reset (diagnosis: the log of root_far_unbound)
    struct FarCheck* far_check = nullptr;   // (rootfar2, XL_ROOT_FAR_CHECK=1) routed binds of this recording
    uint32_t far_check_n = 0;
    uint32_t far_last[2][64][3];   // the far constants given last per title parameter (valid where far_bound is set)
    uint16_t graphics_verdict, compute_verdict;   // why the pipeline set last is a stand-in
    Pipeline* graphics_pipeline;                  // the graphics pipeline set last (for the log of the first draws)
    Pipeline* compute_pipeline;                   // the compute pipeline set last (DispatchX: its group size)
    ListCalls calls;
    // xs_sync.cpp: values the list writes to memory or waits for (Write*BitValue*X, Wait*BitValueX), in order.
    SyncChunk* sync_first;
    SyncChunk* sync_last;
    uint32_t sync_writes, sync_waits;
    // xs_list.cpp: barriers wait here until the next call that does work on the host (then one host call for all of
    // them, inverse pairs cancelled, no-ops dropped). Made on the list's first barrier, kept for the list's life.
    struct BarrierBatch* batch;
    uint32_t host_work;            // host calls that do work so far (draws, dispatches, copies, clears...): see flush
    uint32_t work_at_sync;         // host_work at the last barrier or pipeline sync
    // XL_D3D_GPU_TIMING (xs_timing.cpp): the pair of timestamps this recording writes, ~0u: none
    uint32_t timing_slot, timing_ops;
    uint32_t record_thread;        // the thread that reset the list last (parallel recording, counted)
    // The root signatures set last (graphics, compute): the declared lengths of their tables (bind ring copies).
    const RootSignature* root_graphics;
    const RootSignature* root_compute;
    struct RingRecording* ring_recordings;
    struct VolatileAliasProof* volatile_alias_proofs;
    List* ring_next;
    List** ring_link;
    struct BoundTable {
        uint64_t gpu, revision, float_inputs, float_outputs;
        uint32_t entry, span;
        uint64_t aliases;           // with the bit in alias_params: the aliases of the copy bound now (ring_table)
        VolatileAliasProof* alias_proof;
    } compute_tables[64];
    struct GraphicsTable { uint64_t gpu; uint32_t entry, span; } graphics_tables[64];
    uint32_t bound_span;
    uint64_t alias_params;          // compute tables bound as a ring copy with raw UAV aliases (raw_uav_tables)
    uint64_t bound_revision, bound_float_inputs, bound_float_outputs;
    uint64_t failed_tables[2];  // graphics, compute: a table bind was explicitly refused
    uint64_t compute_view_tables_bound; // title view tables served directly or by the bind ring
    uint64_t graphics_view_tables_bound;
    struct TypedChecks* typed_checks;
    bool typed_refused_at_submit, alias_refused_at_submit;
    // Scalar UINT views proven for d16 stores at dispatch: checked again at every execution of the recording
    // (xs_queue.cpp -> d16_execute_check). Each direct view needs one of these bounded entries.
    bool d16_refused_at_submit;
    // need: the bits the entry's view must prove (d16_need_bits: 0 -> 16, 1 -> 8 (R8_UINT fits), 2 -> 32 (translator 123:
    // exactly R32_UINT, typed buffer atomics))
    struct D16Check { struct DescriptorHeap* heap; uint32_t entry : 30, need : 2; uint32_t gen; uint64_t program; };
    uint32_t d16_checks;
    D16Check d16_check[16];
    struct D16Checks* d16_overflow;
    bool needs_global[2];  // copied when a ready pipeline is selected
    bool recorded_global;
    uint64_t global_version[2];  // 0 when the side's private arguments have not been set
    uint64_t raw_epoch;          // this recording's name for its raw-window table headers (xs_raw_window.cpp), 0: none
    // Immediate samplers (xs_device.cpp): the sampler heap and each side's last bound block.
    DescriptorHeap* sampler_heap;
    DescriptorHeap* view_heap;     // the CBV/SRV/UAV heap bound (its null block serves tables that cannot be served)
    // XL_D3D_DRED markers (xs_list.cpp dred_marker): how the latest table bind was served (0 direct, 1 bind ring,
    // 2 null) and at which title entry; per root parameter 0..7 of the graphics [0] and compute [1] side, (how << 30) |
    // 1 << 29 | entry. Written only with markers on.
    uint8_t table_how;
    uint32_t table_entry;
    uint32_t dred_tables[2][8];
    struct DredRoots* dred_roots;
    uint64_t dred_record;
    void* dred_journal;            // the device-loss journal's records of this recording (xs_list.cpp; XL_D3D_DRED only)
    uint16_t block_graphics, block_compute, need_block_graphics, need_block_compute;
    // Heap windows (xs_windows.cpp, README "Heap windows"): set while the bound view heap has more than one host window.
    // `window` is the one the host list has bound now; `win` the per-side shadow of the tables (made on first use, kept
    // for the list's life); `heap_indexing` bit 0 graphics, bit 1 compute: the pipeline set last indexes the heap.
    bool windowed;
    uint8_t window, heap_indexing;
    struct ListWindows* win;
    // Executions of this recording (since its last Reset) and the queue of the latest: a title may execute a closed list
    // again (the console allows it); the host's driver may assume a list is not executed again before its previous
    // execution has completed (xs_queue.cpp execute counts and says each such case).
    uint32_t executions;
    Queue* exec_queue;
    // Where the latest execution of the host list `h` completes: the queue's fence reaching `exec_value`, on the queue
    // whose serial is `exec_serial` (xs_queue.cpp execute).
    uint32_t exec_serial;
    uint64_t exec_value;
    ListCalls recorded;            // the calls of the latest closed recording (what a re-executed list holds)
    bool barriers_out;             // this recording gave the host a barrier
    bool host_empty;               // closed with nothing for the host's GPU: no work, no barrier, no memory value, no
                                   // timestamp (xs_queue.cpp execute leaves its executions out)
    bool close_failed;             // the host's Close of this recording failed (executing it would remove the device)
    bool closed_by_us;             // closed on the host because the title reset its allocator under it (xs_list.cpp)
    // The HOST list's own state, as the host's calls answered (not what the title believes): open (its Reset succeeded,
    // its Close has not), and the allocator and allocator generation its recording lives in. The host removes the
    // device (DXGI_ERROR_INVALID_CALL, measured: xl-scratch\fable-audit\hostprobe) for a list executed while open and for
    // one executed after its allocator was reset; xs_queue.cpp execute leaves such an execution out (host_refused).
    bool host_open, host_refused;
    // This execution's GPU work is left out at submission (host_refused, d16 or typed check failed: xs_queue.cpp
    // execute), but the list stays in the batch: its recorded memory values, fence signals, waits and timestamps are
    // applied in order like those of a host_empty list (xs_sync.cpp), so a queue or title waiting on them is not hung
    // (audit N2 of colorchain2). Set for every execution. XL_LEFT_OUT_VALUES=0: the list is removed from the batch and
    // its values are lost (the control of xstest --left-out-values).
    bool gpu_left_out;
    Allocator* host_allocator;
    uint64_t host_stamp;
    uint32_t forced_calls;         // the recording's call count when that happened
    // A recording no queue has been given yet (counted in g_recordings_pending from its Reset to its first execution,
    // or to the list's end), and the frame it was begun in (how late a title submits what it records: recording_given).
    bool pending;
    uint64_t reset_frame;
    // Cuts (xs_cut.cpp): the host state now, the extra host lists, and where this recording's current host list began
    // (host work at the last cut) and whether a value was written after work in it (a later wait then cuts there).
    ListCut* cut;
    uint32_t seg_work;
    bool seg_wrote;
    // A wait after such a write was recorded: the cut is made at the next host work (list_cut_now), so a wait with no
    // work after it stays a wait after the list (sync ops recorded meanwhile carry the next part; list_cut_settle).
    bool cut_pending;
    HostShadow shadow;
    // eitaint (xs_list.cpp): the title entry + 1 of the latest table bind per side (graphics, compute) and parameter 0..15,
    // also when the bind failed (0: none), the title address of the latest root UAV, and this recording's taint.
    uint32_t taint_entry[2][16];
    uint64_t taint_root_uav[2][16];
    EiTaint ei;
    bool ei_refused_at_submit;    // R1b: left out whole at submission (xs_queue.cpp)
};
// Recordings of the title that exist and that no queue has been given yet. What such a recording bound (a table copied
// into the bind ring, a view handle) it still names, whatever the layer has done to the descriptors since: host
// objects those may name are not freed while this is not 0, except by the frames' rule (frame_retired), which is the
// life the bind ring gives a recording too.
extern std::atomic<long> g_recordings_pending;
void recording_begun(List* list);                 // Reset, or the list's creation
void recording_given(List* list, bool to_host);   // after the host queue got it (or it was left out for good)
void recording_gone(List* list);                  // the list ends
void recordings_log();

struct Fence : ID3D12Fence1 {
    host::ID3D12Fence* h;
    D3D12_FENCE_FLAGS flags;
    // The fence's value in memory, as the console has it: the title reads it at GetGpuAddressX's address and writes
    // and waits on it with the list's memory-value calls. Made on the first GetGpuAddressX (xs_sync.cpp).
    volatile uint64_t* slot;
    std::atomic<uint64_t> signalled;   // the highest value any signal asked for so far
};

// A descriptor heap is two things: memory the title sees (its CPU handles are plain pointers into it and its GPU
// handles the same numbers; the header fixes the size of an entry per type), and the host heap with the same
// number of entries. Entry i of one is entry i of the other.
struct CbvCacheSlot;
struct DescriptorHeap : ID3D12DescriptorHeap {
    host::ID3D12DescriptorHeap* h;
    uint8_t* shadow;               // below 4 GiB: GPU handles are 32 bits wide in the title's packets
    uint64_t memory_attributes;    // not 0: the memory came from XMemAlloc with these attributes (give it back so)
    uint32_t count, shadow_bytes;
    uint32_t host_count;           // entries the host heap has (fewer than `count` where the host has a limit)
    uint32_t pre_shift, multiplier; // index = ((offset >> pre_shift) * multiplier) >> 32
    uint32_t host_increment;
    D3D12_DESCRIPTOR_HEAP_DESC desc;
    SIZE_T host_cpu;
    UINT64 host_gpu;
    // Shader-visible heaps only: a CPU-only host heap with the same entries. On the PC a shader-visible heap may not
    // be read by the CPU (copies from it are invalid; the debug layer says so and the result is the driver's
    // business), while the console's title copies descriptors out of its visible heap. Every write into a visible
    // heap goes into the mirror too, and copies read from the mirror.
    host::ID3D12DescriptorHeap* mirror;
    SIZE_T mirror_cpu;
    uint32_t* texture_of;          // per entry (also the mirror's): the texture slot shown there (xs_texture.cpp), 0: none
    // Per 4,096 entries (behind texture_of, same allocation): the frame in which a table was last bound with its base
    // there (xs_list.cpp host_table). A table bound at base b may read any entry from b on (the derived host tables are
    // unbounded), so a texture at entry e may have been used in the latest of these frames over pages 0..e >> 12: the
    // use signal of eviction (xs_texture.cpp). Null until the heap shows a texture.
    std::atomic<std::atomic<uint32_t>*> bound_frame;
    // Heaps larger than the host allows (the title's 1,245,184 entries against 1,000,000; xs_list.cpp, "bind ring"):
    // the CPU-only mirror has all `count` entries; the host heap is [0, host_count) for the title's entries at their own
    // index, then the bind ring (ring_first.., ring_size entries), then kNullEntries null descriptors (null_first..;
    // all shader-visible view heaps have this block). A table that reaches beyond host_count is copied from the mirror into
    // the ring at its bind.
    uint32_t mirror_count, null_first, host_total, ring_first, ring_size;
    struct BindRing* ring;         // the bind ring of the window `h` (it also keeps the revision groups)
    // Heap windows (xs_windows.cpp, README "Heap windows"): the host heaps that show the title's entries. Every heap has
    // window 0 = `h` showing [0, host_count) at its own index (gap [host_count, mirror_count)). The title's heap larger
    // than the host allows has three (XL_DESCRIPTOR_WINDOWS=2: two): window w shows each entry outside [gap_begin,
    // gap_end), entry i at host entry i below the gap and at i - (gap_end - gap_begin) above it. Every window has its own
    // bind ring (host entries ring_first.., ring_size), the null block (null_first..) and the raw-window slots at the
    // same host entries. `window_identity` is the window that is `h` (entries 0..host_count - 1 at their index).
    struct Window {
        host::ID3D12DescriptorHeap* h;
        SIZE_T cpu;
        UINT64 gpu;
        uint32_t gap_begin, gap_end;
        struct BindRing* ring;
    } win[3];
    uint8_t window_count, window_identity;
    std::atomic<uint32_t> slot_high;   // windowed heaps: 1 + the highest entry below kTitleSlots the title wrote
    std::atomic<struct AliasDirectory*> alias_directory;
    std::atomic<struct AliasPage*> alias_inline;
    bool has_alias_pages() const { return alias_inline.load(std::memory_order_acquire) || alias_directory.load(std::memory_order_acquire); }
    std::atomic<bool> alias_failed;
    SRWLOCK alias_lock;
    SRWLOCK mirror_lock;
    // Descriptor identity (xs_device.cpp, "descriptors the title copies itself"): CBV/SRV/UAV heaps only. `slot` is the
    // heap's registry slot and incarnation, with one publication word per entry.
    uint16_t slot;
    uint32_t tag_incarnation;
    uint32_t* tag_gen;
    std::atomic<struct BufferMemoDir*> buffer_memo;   // xs_device.cpp: per entry, the guest copy it was resolved from
    std::atomic<struct UavRangeDir*> uav_ranges;      // xs_device.cpp (eitaint): per buffer UAV entry, its title range
    std::atomic<uint64_t>* float_views; // one bit per descriptor, allocated with tag_gen
    std::atomic<uint64_t>* volume_formats; // one DXGI byte per descriptor, allocated with tag_gen
    CbvCacheSlot* cbv_cache;
    SRWLOCK cbv_lock;
    uint32_t immediate_first;      // visible sampler heaps: first private immediate-sampler slot, 0: none
    std::atomic<uint64_t>* stencilless;   // DSV heaps only: one bit per entry, a D16_UNORM_S8_UINT depth view (xs_resource.cpp)
};
// Immediate sampler windows share immutable slots in the private heap tail.
struct ImmediateSampler { uint32_t words[4]; uint8_t reg, compare, samples_3d; };
uint16_t immediate_block(const ImmediateSampler* samplers, uint32_t count);   // 1 + table base, 0: exhausted
uint32_t immediate_heap_entries();
void immediate_heap(DescriptorHeap* heap, bool add);   // a visible sampler heap made / gone
DescriptorHeap* immediate_default_heap();          // process-owned, for lists with no title sampler heap
void immediate_log();
DescriptorHeap* heap_by_slot(uint16_t slot);
DescriptorHeap* lock_descriptor_source(uint16_t slot);
void unlock_descriptor_source();
// The entries [index, index + span) of a table about to be bound: entries whose words the title copied from another
// entry itself (or a constant buffer view it made itself) get the host descriptor they name first (xs_device.cpp).
void descriptor_sync(DescriptorHeap* heap, uint32_t index, uint32_t span);
void note_float_view(DescriptorHeap* heap, uint32_t index, const host::D3D12_SHADER_RESOURCE_VIEW_DESC& desc, bool backed);
// Bit width of a backed scalar UINT buffer UAV with a current descriptor tag, or zero.
uint32_t descriptor_d16_uint_bits(const DescriptorHeap* heap, uint32_t index);
bool descriptor_exact_texture_view(const DescriptorHeap* heap, uint32_t entry, uint8_t format);
bool descriptor_buffer_uav_invalid(const DescriptorHeap* heap, uint32_t index);
uint32_t descriptor_publication(const DescriptorHeap* heap, uint32_t index);   // an entry's publication word (0: none)
void descriptor_tags_log();
uint64_t descriptor_test_counter(const char* name);   // XsTestCounter's rows of the guest copies (~0: not one of them)
void buffer_memo_forget(DescriptorHeap* heap);       // the heap's memos of resolved guest copies go (its destruction)
// eitaint (xs_device.cpp): the title range [*at, *at + *bytes) of the buffer UAV entry `index` holds now; false: not known.
bool uav_range_at(const DescriptorHeap* heap, uint32_t index, uint64_t* at, uint32_t* bytes);
void uav_ranges_forget(DescriptorHeap* heap);        // with the heap
void uav_ranges_log();
// XL_EI_TAINT (xs_list.cpp): 0 off, 1 count, 2 enforce (default).
uint8_t ei_taint_mode();
// eitaint R1b at submission (xs_queue.cpp execute): true when `l` is to be left out whole (an ExecuteIndirect of it reads
// a range an earlier list on this queue left tainted). Applies the list's clears when it runs (`left_out` false), and
// takes its residual taints into the queue's set always, with the ranges its writers wrote when it is left out whole.
bool ei_queue_submit(Queue* queue, List* l, bool left_out);
void ei_queue_forget(Queue* queue);
// eitaint (xs_list.cpp): after a dispatch or draw, `ran` (it reached the host) or not (its program's writes are tainted).
void taint_after(List* l, bool compute, bool ran);
// eitaint (audit S5): a copy into title memory [at, at + bytes) that reached the host (`ran`) or was left out.
void taint_copy(List* l, uint64_t at, uint64_t bytes, bool ran);
uint64_t ei_taint_test_counter(const char* name);   // XsTestCounter's "taint_*", "ei_*", "queue_*" rows
void descriptor_frame();     // at each present: the guest copies' most in one frame (descriptor_tags_log)
bool raw_alias_before_u2();  // XL_RAW_ALIAS_U2=0 (control only): raw alias refusals as before U2 (xs_device.cpp)
// Null descriptors after a shader-visible CBV/SRV/UAV heap's entries (and after the bind ring): longer than the widest
// table the title binds (261 entries seen), so that a table bound there reads null views only.
const uint32_t kNullEntries = 1024;
constexpr uint32_t kRingMaxTable = 4096;
bool ring_create(DescriptorHeap* heap, uint32_t capacity);
void ring_destroy(DescriptorHeap* heap);
// `who`: the writer the revisions are counted for (diagnostics of the volatile raw UAV alias proof, xs_ring.cpp: the
// last writer of each watched entry is named when a proof fails at submission).
enum RingWriter : uint8_t {
    kRingTitle,          // a device call of the title's (views it makes, API copies)
    kRingBindCbv,        // a constant buffer view a bind made from the title's words (xs_device.cpp bind_cbv)
    kRingBindGuest,      // a bind's guest copy of a 16-byte buffer view
    kRingBindIdentity,   // a bind's copy of a 32-byte identity
    kRingRefusal,        // a bind tagged the entry invalid (its view kept)
    kRingTexture,        // the texture worker published a record's view (xs_texture.cpp slot_write)
    kRingWriters
};
void ring_changed(DescriptorHeap* heap, uint32_t index, uint32_t count, RingWriter who = kRingTitle);
// Raw UAV aliases of one table copy (xs_list.cpp raw_uav_tables): up to five table slots whose entries are replaced by
// their raw alias (xs_alias.cpp). The key (finalpic, 2026-12-06; before: four slots of 16 bits as slot + 1): the count in
// bits 60..63, slot i (a table slot, below kRingMaxTable) in bits 12 i .. 12 i + 11, ascending. 0: the plain copy (no
// alias, count 0). The key is canonical (raw_uavs ascend), so equal keys are equal alias sets (ring cache key, restore).
// Five: the title's compute 3974114b949091ad binds five typed R32_UINT views to raw outputs of one table (the half-size
// HDR pyramid's tile lists, L164); the most the title needs. XL_RAW_ALIAS_LIMIT=4 (control only): the old capacity.
constexpr unsigned kRawAliasesPerTable = 5;
constexpr unsigned kRawAliasSlotBits = 12;
static_assert(kRingMaxTable <= (1u << kRawAliasSlotBits), "a ring table slot fits an alias key field");
static_assert(kRawAliasesPerTable * kRawAliasSlotBits <= 60, "the slots stay below the count bits");
constexpr unsigned raw_alias_count(uint64_t key) { return unsigned(key >> 60); }
constexpr uint32_t raw_alias_slot(uint64_t key, unsigned i) {
    return uint32_t(key >> (kRawAliasSlotBits * i)) & ((1u << kRawAliasSlotBits) - 1);
}
// `key` with `slot` appended (the caller checks the count against the capacity and the slot against kRingMaxTable)
constexpr uint64_t raw_alias_add(uint64_t key, uint32_t slot) {
    const unsigned n = raw_alias_count(key);
    return (key & ((1ull << 60) - 1)) | (uint64_t(slot) << (kRawAliasSlotBits * n)) | (uint64_t(n + 1) << 60);
}
static_assert(raw_alias_count(raw_alias_add(raw_alias_add(0, 7), 4095)) == 2 && raw_alias_slot(raw_alias_add(raw_alias_add(0, 7), 4095), 1) == 4095 &&
              raw_alias_slot(raw_alias_add(raw_alias_add(0, 7), 4095), 0) == 7 && raw_alias_add(0, 0) != 0);
unsigned raw_alias_limit();   // kRawAliasesPerTable, or 4 under XL_RAW_ALIAS_LIMIT=4 (control; xs_list.cpp)
bool ring_table(List* list, DescriptorHeap* heap, uint32_t index, uint32_t span, uint64_t* gpu,
                uint64_t* revision = nullptr, uint64_t aliases = 0, uint64_t expected = 0, unsigned window = 0,
                VolatileAliasProof** proof = nullptr);
void ring_use_aliases(List* list);
bool ring_check_aliases(const List* list);
bool ring_create_window(DescriptorHeap* heap, unsigned window, uint32_t capacity);   // another window's ring (no revisions)
// ---- heap windows (xs_windows.cpp, README "Heap windows") ----
// The title's heap: 327,680 single slots, then 32,768 long-lived tables (the prefix), then 216 transient blocks.
constexpr uint32_t kTitleSlots = 327680, kWindowPrefix = 360448;
// Windows that show all of [index, index + span) (bit w: window w). One compare pair per window.
inline uint8_t window_mask(const DescriptorHeap* heap, uint32_t index, uint32_t span) {
    uint8_t mask = 0;
    const uint32_t end = index + span;
    for (unsigned w = 0; w < heap->window_count; ++w)
        mask |= uint8_t(end <= heap->win[w].gap_begin || index >= heap->win[w].gap_end) << w;
    return mask;
}
inline uint32_t window_entry(const DescriptorHeap::Window& w, uint32_t index) {
    return index < w.gap_begin ? index : index - (w.gap_end - w.gap_begin);
}
// After a write of [index, index + count) into the mirror: the same descriptors into every window that shows them
// (one host copy per window and side of its gap). Shader-visible heaps only (the mirror is the source).
void heap_fan_out(DescriptorHeap* heap, uint32_t index, uint32_t count, host::D3D12_DESCRIPTOR_HEAP_TYPE type);
// Opens the windows of a view heap the host cannot hold whole (after `h`, host_cpu/gpu and the mirror exist; sets
// host_count, ring_first, ring_size and the rings). False: XL_DESCRIPTOR_WINDOWS=1 or the host refused; the caller
// keeps today's single heap with its bind ring.
bool windows_create(DescriptorHeap* heap, const host::D3D12_DESCRIPTOR_HEAP_DESC& desc);
void windows_destroy(DescriptorHeap* heap);   // the windows other than `h`
void windows_log();
uint64_t windows_count(const char* name);
// The list side: one shadow per side of what the title bound (the tables of the windowed heap by entry, span and mask;
// tables that do not depend on the window by host handle; for heap-indexing root signatures also root constants and
// root views, which a root signature set again needs).
struct WindowSide {
    uint64_t views, fixed, nulls;   // parameters holding: a table of the windowed heap; a fixed host handle; the null block
    uint64_t dirty;                 // bound since the side's last draw and not yet given to the host
    uint64_t masked;                // views whose mask[] is known (made lazily by windows_draw: binds compare one window)
    uint64_t root_views;            // root views shadowed (heap-indexing signatures)
    uint64_t constants_seen;        // dwords of constants[] the title set since the shadow began (only those are given again)
    bool stale;                     // the host heaps changed since the side's last draw: every argument again
    bool check;                     // a heap-indexing pipeline was set outside the identity window: look again
    bool indexing;                  // the side's root signature has CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
    uint8_t last;                   // parameter of the latest table bind of the windowed heap
    uint8_t mask[64];
    uint8_t constant_base[64];      // flat dword of each constants parameter (heap-indexing signatures)
    uint32_t entry[64], span[64];
    uint64_t gpu[64];               // fixed tables: host handle; root views: host address
    uint32_t constants[64];
    uint32_t far_values[64][3];           // (translator 132) root views: their far constants (title parameter), with root_views
};
struct ListWindows {
    WindowSide side[2];
    uint32_t direct[3], deferred, cuts;   // counted per recording, added to the totals at Close (no atomics per bind)
};
void windows_close(List* list);   // list_close: the recording's counts into the totals
void windows_heaps(List* list, DescriptorHeap* old_view_heap);   // set_descriptor_heaps: the window, the shadow
host::ID3D12DescriptorHeap* windows_host_heap(const List* list);  // the host heap the list has bound for its view heap
void windows_root(List* list, bool compute, const RootSignature* root, bool changed);
void windows_constants(List* list, bool compute, UINT param, UINT offset, UINT count, const void* data);
void windows_root_view(List* list, bool compute, UINT param, uint64_t address);
// (translator 132) a root view's far constants (xs_list.cpp root_far_bind), given again with its view after a re-set
void windows_root_far(List* list, bool compute, UINT param, const uint32_t values[3]);
// After host_table: records the bind; true when the caller gives `*gpu` to the host now (false: at the next draw).
// Inline: it is on every table bind of the title's heap.
inline bool windows_table(List* l, bool compute, UINT param, DescriptorHeap* heap, uint64_t* gpu) {
    if (param >= 64) return true;
    WindowSide& s = l->win->side[compute];
    const uint64_t bit = 1ull << param;
    s.views &= ~bit, s.fixed &= ~bit, s.nulls &= ~bit;
    const DescriptorHeap* view = l->view_heap;
    if (l->table_how == 3) {   // a table of the windowed heap (host_table): entry, span and the windows that show it
        const uint32_t entry = l->table_entry, span = l->bound_span, end = entry + span;
        s.views |= bit;
        s.masked &= ~bit;   // (the mask of every window: windows_draw, when a draw needs it)
        s.entry[param] = entry;
        s.span[param] = span;
        s.last = (uint8_t)param;
        const auto& win = heap->win[l->window];
        if (!s.stale && (end <= win.gap_begin || entry >= win.gap_end)) {   // the bound window shows it
            *gpu = win.gpu + uint64_t(window_entry(win, entry)) * heap->host_increment;
            s.dirty &= ~bit;
            ++l->win->direct[l->window];
            return true;
        }
        *gpu = 0;
        s.dirty |= bit;
        ++l->win->deferred;
        return false;
    }
    if (l->table_how == 2 && view && *gpu == view->host_gpu + uint64_t(view->null_first) * view->host_increment) {
        s.nulls |= bit;   // the null block: the same host entries in every window
        *gpu = view->win[l->window].gpu + uint64_t(view->null_first) * view->host_increment;
    } else {
        s.fixed |= bit;   // a sampler table, or a table of another heap: its handle does not depend on the window
        s.gpu[param] = *gpu;
    }
    if (s.stale) {
        s.dirty |= bit;
        return false;
    }
    s.dirty &= ~bit;
    return true;
}
void windows_draw(List* list, bool compute);   // the slow path of windows_ready
inline void windows_ready(List* list, bool compute) {   // before every draw and dispatch: one compare when nothing changed
    if (list->windowed) {
        const WindowSide& s = list->win->side[compute];
        if (s.dirty || s.stale || s.check) windows_draw(list, compute);
    }
}
void windows_written(DescriptorHeap* heap, uint32_t index);   // the slot high-water (windowed heaps)
bool windows_direct(const DescriptorHeap* heap, uint64_t gpu);   // a host handle in a window's direct part (no ring copy)
SIZE_T windows_cpu_of(const DescriptorHeap* heap, uint64_t gpu); // the CPU handle of a host GPU handle of any window
unsigned windows_alias_window(const List* list);   // the window whose ring takes a raw-alias copy: the bound one
void list_block_bind(List* list, bool compute);                  // xs_list.cpp block_bind
uint64_t ring_revision(DescriptorHeap* heap, uint32_t index, uint32_t span);
void alias_forget(DescriptorHeap* heap);
void alias_clear(DescriptorHeap* heap, uint32_t index, uint32_t count);
enum class RawUav : uint8_t;
// title_null: the title's own null buffer UAV (no resource, no layer refusal): a raw reader gets a null dword alias.
void alias_write(DescriptorHeap* heap, uint32_t index, host::ID3D12Resource* buffer,
                 const host::D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, RawUav failure, bool title_null = false);
void alias_copy(DescriptorHeap* dst, uint32_t di, DescriptorHeap* src, uint32_t si, uint32_t count);
RawUav alias_lookup(DescriptorHeap* heap, uint32_t index, host::D3D12_CPU_DESCRIPTOR_HANDLE* cpu);
void ring_submitted(List* list, Queue* queue, uint64_t fence);
void ring_release(List* list);
void ring_allocator_reset(Allocator* allocator);
void ring_log();
uint64_t ring_count(const char* name);
bool failed_table_verdict(List* list, bool compute);
// Root views bound to a placeholder (xs_list.cpp): a draw or dispatch whose pipeline reads one is left out by name.
// The check runs once per (pipeline, placeholders) on a list (root_memo); after that an allowed draw costs one load (no
// call, no shared atomic: audit rootview SHOULD-FIX 4). What ran is counted where the draw or dispatch is recorded, on
// the list (draws_zero_root, draws_null_read; added to the totals at Close).
enum : uint8_t { kRootMemoRuns = 1, kRootMemoNullRead = 2 };
bool root_views_check(List* list, bool compute);
bool root_far_unbound(List* list, bool compute);
void root_far_check_submit(List* list);   // (rootfar2, XL_ROOT_FAR_CHECK=1) the routed binds' runs again at submission   // (rootfar2) a routed root view not bound under this signature
inline bool root_views_ok(List* list, bool compute) {
    return (!list->root_placeholders[compute] || list->root_memo[compute] || root_views_check(list, compute)) &&
           (!(list->far_need[compute] & ~list->far_bound[compute]) || root_far_unbound(list, compute));
}
bool d16_execute_check(const List* list);   // xs_list.cpp: proven d16 store views, again at each execution
bool typed_views_ok(List* list, bool compute);
uint64_t title_null_volumes();   // null Texture3D UAVs written: the title's own / the layer's (xs_device.cpp, vol32)
uint64_t layer_null_volumes();
bool typed_execute_check(const List* list);
uint64_t ring_view_plane(const List* list, uint64_t gpu, uint32_t first, unsigned plane);
unsigned ring_volume_format(const List* list, uint64_t gpu, uint32_t slot);
uint64_t ring_test_counter(const char* name);   // XsTestCounter's rows of the ring (~0: not one of them)
DescriptorHeap* heap_of(uint64_t handle);  // by the title's handle (CPU or GPU); null when not one of ours
extern std::atomic<uint64_t> g_descriptors_beyond_host;   // uses of entries the host heap does not have
extern std::atomic<uint64_t> g_cbv_empty;                 // xs_device.cpp: constant buffer views of 0 bytes made null views
extern std::atomic<uint64_t> g_host_samplers;             // host CreateSampler calls so far (README "#887": before priming?)
inline uint32_t heap_index(const DescriptorHeap* heap, uint64_t handle) {
    return (uint32_t)((uint64_t((uint32_t)(handle - (uint64_t)(uintptr_t)heap->shadow) >> heap->pre_shift) *
                       heap->multiplier) >> 32);
}

// What is kept per resource: 64 bytes. 100,000 placed textures are 6.4 MiB of records.
struct Resource : ID3D12Resource2 {      // 16 bytes: table, flags, references
    host::ID3D12Resource* h;             // null until first use for placed resources (and again after eviction)
    uint64_t address;                    // title address (placed), or the address we gave it
    uint64_t width : 40;                 // buffers: bytes; textures: texels
    uint64_t height : 16;
    uint64_t mips : 5;
    uint64_t dimension : 3;              // D3D12_RESOURCE_DIMENSION
    uint16_t depth_or_array;
    uint8_t format;                      // DXGI_FORMAT (console numbering, at most 191)
    uint8_t samples : 4;
    uint8_t heap_type : 4;               // D3D12_HEAP_TYPE; 0: placed at a title address; kHeapTitle*: see below
    uint32_t flags;                      // D3D12_RESOURCE_FLAGS
    vram::Place place;                   // 8 bytes
    uint32_t last_use : 24;              // frame number (wraps after 16 million frames), for eviction
    uint32_t initial : 8;                // how it starts on the host: see initial_from_layout / initial_from_state
    uint32_t region : 20;                // index in the address map (< 2^20, xs_vram.cpp kMaxRegions), 0: none
    uint32_t layout : 12;                // the title's D3D12_TEXTURE_LAYOUT of a texture (layout_code): its swizzle mode
};
// A texture's layout as the title gave it, in 12 bits: the four PC values as they are, the console's swizzle-mode layouts
// (0x100 + mode, bank rotation in bits 12-15) as bit 9 + rotation << 5 + mode. Before 2026-11-30 the record kept no
// layout and gave UNKNOWN back, so a placed texture the title made with an explicit mode (the intro video's planes)
// was de-tiled in the layout library's default mode: a scrambled picture.
inline uint32_t layout_code(uint32_t layout) {
    return layout < 0x100 ? (layout & 0x1F) : 0x200 | ((layout >> 12) & 0xF) << 5 | (layout & 0x1F);
}
inline uint32_t layout_of_code(uint32_t code) {
    return code & 0x200 ? 0x100 | (code & 0x1F) | ((code >> 5) & 0xF) << 12 : code & 0x1F;
}
// Committed GPU resources whose address is memory the title's own allocator gave (XMemAlloc, as the console's driver
// asks for it): with 64 KiB pages, or with 2 MiB pages (textures that are presented).
const uint8_t kHeapTitle64K = 5, kHeapTitle2M = 6;
// Buffers that ARE the title's memory on the GPU: a range of the host buffer over a pinned pool (xs_mem.cpp). Placed
// at a title address (kHeapPool), or committed with memory the title's allocator gave inside a pool (kHeapTitlePool).
// Their host object is the pool's buffer (one reference each); their offset in it is address - region base.
const uint8_t kHeapPool = 7, kHeapTitlePool = 8;
static_assert(sizeof(Resource) == 64, "the resource record is meant to stay at 64 bytes");
inline void touch(Resource* r) { r->last_use = (uint32_t)counters.frames.load(std::memory_order_relaxed) & 0xFFFFFF; }
// The console's D16_UNORM_S8_UINT family (xs_resource.cpp, host_format): the texture is the host's R16_TYPELESS (its
// depth plane, exact); the stencil plane has no host home and every use of it is refused.
constexpr unsigned kD16S8 = 118, kR16X8 = 119, kX16G8 = 120;
inline bool is_d16s8(const Resource* r) { return r && r->format == kD16S8; }
// R32G8X24_TYPELESS (19) / D32_FLOAT_S8X24_UINT (20): the host's depth has two planes (a depth twin copies plane 0).
inline bool is_d32s8(const Resource* r) { return r && (r->format == 19 || r->format == 20); }
// Subresources of plane 0 (the depth plane) of a texture: on the console a D16_UNORM_S8_UINT texture has a second
// plane, which the host's has not.
inline uint32_t plane0_subresources(const Resource* r) {
    return (uint32_t)r->mips * (r->dimension == 4 /* TEXTURE3D */ ? 1u : (uint32_t)r->depth_or_array);
}
// Counters of what the stencil plane of a D16_UNORM_S8_UINT texture would have needed (xs_resource.cpp; logged).
struct D16S8Counters {
    std::atomic<uint64_t> textures, stencil_clears, clears_dropped, barriers_dropped, barriers_narrowed, copies_refused,
        discards_dropped, stencil_views, dsv_flags;
};
extern D16S8Counters d16s8_counters;
void d16s8_log();
// The census of placed buffers that got no host buffer (xs_resource.cpp): a view or bind that found no host buffer at
// `address` (failure paths only) notes its kind for the census entry there; the log reports the 64 entries.
enum : uint32_t { kCensusSrv = 1, kCensusUav = 2, kCensusCbv = 4, kCensusRaw = 8, kCensusBind = 16, kCensusAnyView = 31 };
void placed_census_view(uint64_t address, uint32_t kind);
void placed_census_log();
// DSV entries whose host view is the D16_UNORM depth plane of a D16_UNORM_S8_UINT texture: the stencil part of a clear
// of them has nowhere to go. One bit per entry of a DSV heap (DescriptorHeap::stencilless): create_dsv marks or unmarks,
// descriptor copies carry the source's bit (and clear a stale one), the heap's end drops its bits; xs_list.cpp asks.
struct DescriptorHeap;
void d16s8_dsv_mark(DescriptorHeap* heap, uint32_t index, bool stencilless);
void d16s8_dsv_copy(DescriptorHeap* to, uint32_t to_index, DescriptorHeap* from, uint32_t from_index, uint32_t count);
void d16s8_dsv_heap_gone(DescriptorHeap* heap);
bool d16s8_dsv_stencilless(uint64_t title_handle);

// Twins of depth resources (xs_twin.cpp; src\d3d12_xs\README.md "Depth twins and the stencil home"). A host depth
// resource takes no unordered access, the console's does (this title writes material classes into the depth plane of
// its D16S8 G-buffer depth and gathers shadow maps into D16 arrays through R16 UAVs, and writes class bits into the
// stencil plane through an R8_UINT UAV). Such a resource gets, at its first UAV view or first transition into a UAV
// layout:
//  - a depth twin: a colour texture of the depth plane's typeless family (R16_TYPELESS / R32_TYPELESS), the same mips
//    and slices, ALLOW_UNORDERED_ACCESS, always in DIRECT_QUEUE_COMMON. Every UAV view of the depth plane is a view of
//    it. Authority: the twin holds the depth plane while the title has it in a UAV layout, the host depth otherwise;
//    the title's barriers into a UAV layout copy depth -> twin, out of it twin -> depth (the subresources the barrier
//    names, on the list that records it, in the title's order); a discarding or UNDEFINED side copies nothing;
//  - for D16_UNORM_S8_UINT, a stencil home: an R8_TYPELESS texture (DIRECT_QUEUE_COMMON) that IS the stencil plane
//    (the host has no D16 with stencil): R8 UAVs of plane 1 and stencil views (120) are views of it, barriers naming
//    plane 1 order it, the stencil part of a depth-stencil clear clears it. Stencil writes of depth-stencil draws
//    cannot reach it: those pipelines stay refused (xs_gfxpipe.cpp, "the stencil test on D16_UNORM_S8_UINT").
//  - D32_FLOAT_S8X24_UINT (19/20), opt-in XL_DEPTH_TWIN_D32S8=1 (xs_twin.cpp d32s8_twins(); off: no twin, the UAVs
//    are null views as before depthfix): the depth twin is R32_TYPELESS, the host depth's plane 0 (its copies go one
//    plane-0 subresource at a time: no CopyResource between two planes and one). Its stencil plane gets no twin: UAVs
//    of plane 1 stay null views, by name (TODO; the host depth has a real stencil plane, a twin of it would need copies).
// Memory (audit S6.2, opt-in XL_DEPTH_TWIN_LAZY=1, xs_twin.cpp lazy()): a depth twin is a RESERVED texture made at its
// first UAV view or barrier, its memory bound at the title's first barrier into a UAV layout (or at once when the record
// starts in a layout with unordered access); by default a placed texture with memory at the make. `entered`: twins the
// title has had in a UAV layout through a barrier (ever).
struct TwinCounters {
    std::atomic<uint64_t> depth_twins, stencil_homes, bytes, uav_views, stencil_uav_views, stencil_srvs,
        copies_to_twin, copies_to_depth, copy_bytes, discards, uav_syncs, stencil_syncs, not_direct, legacy,
        make_failed, stencil_clears, entered, uav_unseen, out_unbound, whole_copies, aliased_unshared, placed,
        under_stripe,   // asks for a twin while an entry stripe was held (made nowhere there: a bug when not 0)
        // D32_FLOAT_S8X24 twins apart (also in the totals above): made (ever) and their memory at the make, copies
        // depth -> twin and twin -> depth (subresources) and their bytes
        d32s8_twins, d32s8_bytes, d32s8_copies_to_twin, d32s8_copies_to_depth, d32s8_copy_bytes,
        // XL_D3D_DRED only: descriptor writes that put a twin (depth twin or stencil home) into a view
        dred_twin_views;
};
extern TwinCounters twin_counters;
struct TwinPair {
    host::ID3D12Resource* depth = nullptr;     // the depth twin (null: none)
    host::ID3D12Resource* stencil = nullptr;   // the stencil home (null: none)
    bool bound = false;                        // the depth twin has memory
    uint8_t texel = 0;                         // bytes per texel of the depth twin (2 or 4)
};
// A depth resource that may have twins: a 2D texture with ALLOW_DEPTH_STENCIL and ALLOW_UNORDERED_ACCESS, or the
// console's D16_UNORM_S8_UINT (its stencil plane). One flag test for every other resource.
inline bool twin_kind(const Resource* r) {
    return r && (r->flags & 0x2) && ((r->flags & 0x4) || r->format == kD16S8) && r->dimension == 3 /* TEXTURE2D */;
}
TwinPair twin_find(const Resource* r);              // what it has now (shared lock); {} when nothing
host::ID3D12Resource* twin_depth(Resource* r);     // the depth twin, made at the first ask; null when it cannot be
host::ID3D12Resource* twin_stencil(Resource* r);   // the stencil home (D16S8 only), made at the first ask
// Both makers: never under an entry stripe (views make them before their begin). An ask under one is counted
// (under_stripe) and answered from the registry only.
bool entry_stripe_held();                          // xs_device.cpp: this thread holds an entry stripe now
TwinPair twin_enter(Resource* r);                  // a barrier into a UAV layout: the depth twin made and given memory
bool initial_allows_uav(const Resource* r);        // xs_resource.cpp: the record starts with unordered access allowed
void twin_gone(Resource* r);                       // the record ends: its twins go behind the GPU (deferred release)
void twin_log();                                   // totals, and per frame over the window since the last call
uint64_t twin_test_counter(const char* name);      // XsTestCounter rows "twin_*"; ~0: not one of them
// DSV entries of D16S8 textures: the resource and the view's mip and slices, so that the stencil part of a clear reaches
// the stencil home (xs_resource.cpp, beside the stencil-less marks; carried by descriptor copies like them).
struct DsvStencilTarget {
    Resource* r = nullptr;
    uint32_t mip = 0, first = 0, count = 0;
};
bool d16s8_dsv_target(uint64_t title_handle, DsvStencilTarget* out);
void d16s8_dsv_target_set(DescriptorHeap* heap, uint32_t index, const DsvStencilTarget* t);   // null: forget
void d16s8_dsv_targets_of_resource_gone(const Resource* r);
// A resource's first state on the host, in 8 bits: the title names it either as a layout (enhanced barriers:
// 0..31, or "undefined") or as a legacy state, of which a title uses a handful (kept in a small table).
const uint8_t kInitialIsLayout = 0x80, kInitialUndefined = 0x7F;
uint8_t initial_from_state(D3D12_RESOURCE_STATES state);
inline uint8_t initial_from_layout(D3D12_BARRIER_LAYOUT layout) {
    return kInitialIsLayout | ((unsigned)layout > 0x7E ? kInitialUndefined : (uint8_t)layout);
}

// The host root signature is DERIVED from the title's (src\shader\xs_rootsig.h): the same parameters in the same
// order with the same types and table layouts, registers and spaces by the translator's binding rule, so that every
// root argument passes through unchanged. Host DXIL handed to the module (the test title's) follows the same rule.
struct RootSignature : ID3D12RootSignature {
    host::ID3D12RootSignature* h;
    uint32_t console_flags;   // D3D12XBOX_ROOT_SIGNATURE_FLAG_*: how root arguments reach the console's shaders
    uint32_t pc_flags;        // the title's D3D12_ROOT_SIGNATURE_FLAGS (heap indexing is checked against them)
    uint64_t key;             // FNV-1a of the title's blob (+ console flags): the intern key
    uint64_t host_key;        // hash of the derived host signature's bytes: part of a host pipeline's name
    uint16_t verdict;         // not 0: no derived signature (pipelines with it stay stand-ins); `h` is the plain one
    uint16_t static_samplers; // the title's static samplers (counted: pipeline library question on NVIDIA)
    // Per root parameter: the entries its table declares (offset + count of its furthest range), 0 for parameters that
    // are no table, ~0u for an unbounded range. A table beyond the host part is copied this long into the bind ring
    // (xs_list.cpp, ring_table). Interned with the signature (lives as long as the process).
    const uint32_t* table_span;
    // Per root parameter: 1 + the furthest table entry the programs built for this signature read (atomic maximum, set
    // by the pipeline builders; interned with table_span). Descriptor identities are looked at that far (xs_list.cpp).
    std::atomic<uint32_t>* read_span;
    uint32_t params;
    uint64_t static_view_tables; // fixed descriptor contents for direct-table channel checks
    uint64_t static_uav_tables; // original signature, contiguous finite tables of static UAV descriptors
    // What each root parameter is (xs_gfxpipe.cpp, root_layout): translated programs' bindings are checked against it
    // before a host pipeline is asked for, so that a binding the signature lacks is a verdict, not a refused pipeline.
    uint8_t layout_params;
    uint8_t param_kind[64];
    uint8_t param_values[64];   // root constants parameters: their 32-bit values (xs_list.cpp, root_constants)
    uint8_t global_param;     // first private raw window parameter, or 0xff
    uint8_t sampler_param;    // the derived signature's table of immediate samplers (xs_device.cpp), 0xFF: none
    uint8_t class_param;      // the derived signature's channel-class constant (xs_list.cpp bind_channel_classes), 0xFF: none
    // (translator 132) per title parameter: the host parameter of its root-far constants (title address low, high, room;
    // xs_rootsig.h append_root_far), 0xFF: none (no root SRV, no root dwords left, or XL_ROOT_FAR=0). Invariant (xs_list.cpp
    // root_far_bind / root_far_zero): such a parameter describes the host view bound at its title parameter, or is zero.
    uint8_t far_param[64];
    uint64_t far_mask;        // title parameters with far_param != 0xFF
};
// RootSignature::param_kind
enum : uint8_t { kParamConstants = 1, kParamCbv = 2, kParamSrv = 3, kParamUav = 4, kParamTable = 0x10,
                 kParamSamplerTable = 0x18 };
// Fills layout_params / param_kind from the title's root signature as the host's serialised blob (xs_gfxpipe.cpp).
void root_layout(const void* blob, size_t size, uint8_t* params, uint8_t kinds[64], uint8_t values[64]);

// ---- State calls on a title's host list (List::h), each also kept in List::shadow (xs_cut.cpp gives it to the next
// host list when the title list is cut). Every such call of the layer goes through these. With XL_SYNC_SPLIT=0 nothing
// is kept (g_cut_split: one predictable branch per call; the shadow is read only by list_cut, which then never runs).
void shadow_constants_full(HostShadow::Side& side, UINT param, UINT count, const uint32_t* data, UINT offset);
void shadow_reset(List* list, host::ID3D12PipelineState* pso);   // Reset and ClearState: nothing set but the pipeline
namespace hs {
inline void heaps(List* l, UINT n, host::ID3D12DescriptorHeap* const* h) {
    l->h->SetDescriptorHeaps(n, h);
    if (!g_cut_split) return;
    // (Tables set before stay in the shadow: whatever the host does with them after a change of heaps, the second
    // host list gets them set after the same heaps, which is the defined form of the same state.)
    l->shadow.heaps_n = (uint8_t)(n < 2 ? n : 2);
    for (UINT i = 0; i < l->shadow.heaps_n; ++i) l->shadow.heaps[i] = h[i];
}
inline void root(List* l, bool compute, host::ID3D12RootSignature* r) {
    if (compute) l->h->SetComputeRootSignature(r);
    else l->h->SetGraphicsRootSignature(r);
    if (!g_cut_split) return;
    HostShadow::Side& s = l->shadow.side[compute];
    if (s.root != r) {   // another signature: its arguments are unset (the same one again keeps them, as on the host)
        s.root = r;
        s.tables = s.views = 0;
        s.constants_n = 0;
        s.constants_lost = false;
    }
}
inline void table(List* l, bool compute, UINT p, uint64_t gpu) {
    if (compute) l->h->SetComputeRootDescriptorTable(p, {gpu});
    else l->h->SetGraphicsRootDescriptorTable(p, {gpu});
    if (p < 64 && g_cut_split) {
        HostShadow::Side& s = l->shadow.side[compute];
        s.value[p] = gpu;
        s.tables |= 1ull << p;
        s.views &= ~(1ull << p);
    }
}
inline void view(List* l, bool compute, uint8_t kind, UINT p, uint64_t address) {
    if (kind == kParamCbv) compute ? l->h->SetComputeRootConstantBufferView(p, address) : l->h->SetGraphicsRootConstantBufferView(p, address);
    else if (kind == kParamSrv) compute ? l->h->SetComputeRootShaderResourceView(p, address) : l->h->SetGraphicsRootShaderResourceView(p, address);
    else compute ? l->h->SetComputeRootUnorderedAccessView(p, address) : l->h->SetGraphicsRootUnorderedAccessView(p, address);
    if (p < 64 && g_cut_split) {
        HostShadow::Side& s = l->shadow.side[compute];
        s.value[p] = address;
        s.view_kind[p] = kind;
        s.views |= 1ull << p;
        s.tables &= ~(1ull << p);
    }
}
inline void constants(List* l, bool compute, UINT p, UINT count, const void* data, UINT offset) {
    if (compute) l->h->SetComputeRoot32BitConstants(p, count, data, offset);
    else l->h->SetGraphicsRoot32BitConstants(p, count, data, offset);
    if (!g_cut_split) return;
    HostShadow::Side& s = l->shadow.side[compute];
    if (p < 64 && offset < 64 && count <= 64 && s.constants_n + 1u + count <= 160u) {
        uint32_t* at = s.constants + s.constants_n;
        at[0] = p | offset << 8 | count << 16;
        memcpy(at + 1, data, count * 4);
        s.constants_n = (uint16_t)(s.constants_n + 1 + count);
    } else {
        shadow_constants_full(s, p, count, static_cast<const uint32_t*>(data), offset);
    }
}
inline void pso(List* l, host::ID3D12PipelineState* p) {
    l->h->SetPipelineState(p);
    if (g_cut_split) l->shadow.pso = p;
}
inline void topology(List* l, host::D3D12_PRIMITIVE_TOPOLOGY t) {
    l->h->IASetPrimitiveTopology(t);
    if (!g_cut_split) return;
    l->shadow.topology = t;
    l->shadow.fixed |= kFixedTopology;
}
inline void viewports(List* l, UINT n, const host::D3D12_VIEWPORT* v) {
    l->h->RSSetViewports(n, v);
    if (!g_cut_split) return;
    l->shadow.viewports_n = (uint8_t)(n < 16 ? n : 16);
    if (v) memcpy(l->shadow.viewports, v, l->shadow.viewports_n * sizeof *v);
    else l->shadow.viewports_n = 0;
    l->shadow.fixed |= kFixedViewports;
}
inline void scissors(List* l, UINT n, const RECT* r) {
    l->h->RSSetScissorRects(n, r);
    if (!g_cut_split) return;
    l->shadow.scissors_n = (uint8_t)(n < 16 ? n : 16);
    if (r) memcpy(l->shadow.scissors, r, l->shadow.scissors_n * sizeof *r);
    else l->shadow.scissors_n = 0;
    l->shadow.fixed |= kFixedScissors;
}
inline void blend(List* l, const FLOAT f[4]) {
    l->h->OMSetBlendFactor(f);
    if (!g_cut_split) return;
    static const float ones[4] = {1, 1, 1, 1};   // (null: the host's default, all ones)
    memcpy(l->shadow.blend, f ? f : ones, sizeof l->shadow.blend);
    l->shadow.fixed |= kFixedBlend;
}
inline void stencil(List* l, UINT ref) {
    l->h->OMSetStencilRef(ref);
    if (!g_cut_split) return;
    l->shadow.stencil_ref = ref;
    l->shadow.fixed |= kFixedStencil;
}
inline void index(List* l, const host::D3D12_INDEX_BUFFER_VIEW* v) {
    l->h->IASetIndexBuffer(v);
    if (!g_cut_split) return;
    l->shadow.index = v ? *v : host::D3D12_INDEX_BUFFER_VIEW{};
    l->shadow.fixed |= kFixedIndex;
}
inline void vertex(List* l, UINT start, UINT n, const host::D3D12_VERTEX_BUFFER_VIEW* v) {
    l->h->IASetVertexBuffers(start, n, v);
    if (!g_cut_split) return;
    for (UINT i = 0; i < n && start + i < 32; ++i) {
        l->shadow.vertex[start + i] = v ? v[i] : host::D3D12_VERTEX_BUFFER_VIEW{};
        l->shadow.vertex_set |= 1u << (start + i);
    }
}
inline void targets(List* l, UINT n, const host::D3D12_CPU_DESCRIPTOR_HANDLE* t, BOOL single_range,
                    const host::D3D12_CPU_DESCRIPTOR_HANDLE* d) {
    // The count of descriptor writes is taken BEFORE the host reads the descriptors: a write landing between the two is
    // then seen as a change (a cut refuses) instead of being missed (audit B2, 2026-12-03).
    const uint64_t views = g_cut_split ? g_target_views_written.load(std::memory_order_acquire) : 0;
    l->h->OMSetRenderTargets(n, t, single_range, d);
    if (!g_cut_split) return;
    HostShadow& s = l->shadow;
    s.targets_n = (uint8_t)(n < 8 ? n : 8);
    s.single_range = single_range != FALSE;
    for (UINT i = 0; t && i < (s.single_range ? (s.targets_n ? 1u : 0u) : s.targets_n); ++i) s.targets[i] = t[i];
    if (!t) s.targets_n = 0;
    s.has_depth = d != nullptr;
    if (d) s.depth = *d;
    s.target_views = views;
    s.fixed |= kFixedTargets;
}
inline void depth_bounds(List* l, FLOAT low, FLOAT high) {
    l->h->OMSetDepthBounds(low, high);
    if (!g_cut_split) return;
    l->shadow.depth_low = low;
    l->shadow.depth_high = high;
    l->shadow.fixed |= kFixedDepthBounds;
}
inline void rate(List* l, host::D3D12_SHADING_RATE r, const host::D3D12_SHADING_RATE_COMBINER* c) {
    l->h->RSSetShadingRate(r, c);
    if (!g_cut_split) return;
    l->shadow.rate = r;
    l->shadow.combiners_set = c != nullptr;
    if (c) l->shadow.combiners[0] = c[0], l->shadow.combiners[1] = c[1];
    l->shadow.fixed |= kFixedRate;
}
}  // namespace hs
// Cuts (xs_cut.cpp): `list_cut` closes the list's host list at this point and continues the recording in another one
// that has the same state (false: refused, said and counted by reason; the recording goes on in the same host list);
// `list_cut_reset` at the list's Reset (back to its own host list); `list_cut_free` when the list ends.
bool list_cut(List* list);
void list_cut_now(List* list);
void list_cut_settle(List* list);
void list_cut_reset(List* list);
void list_cut_free(List* list);
void list_flush_barriers(List* list);   // xs_list.cpp: the barriers waiting in the list's batch go out now
void cut_log();
uint64_t cut_test_counter(const char* name);   // XsTestCounter rows of the cuts; ~0: not one of them
namespace home { void release_global(Allocator* a); }
bool set_global_window(List* list, bool compute);
namespace raw_window {
// The tail of every shader-visible view heap: kHeaders table headers of three descriptors each (fast pool, directory,
// fast bounds), one per recording, then the home slots (raw views of physical buffers) that all headers share. A
// header's table starts at its three descriptors and runs on over the later headers into the home slots, so header i
// reads home slot s as its entry s + 3 * (kHeaders - 1 - i): the directory copy a header shows carries that shift.
constexpr UINT slots = 4099;
constexpr UINT kHeaders = 128;
void changed(uint64_t address, uint64_t bytes);
void forget(host::ID3D12Resource* buffer);
// A batch for the host with lists that read the directory. `parts`, per list: bit 0 a later part of a list cut at a wait
// (xs_cut.cpp: it keeps the directory of the execution's first part), bit 1 more parts of it follow.
// `queue_locked`: the caller holds the queue's submit lock (a wait that must still happen there is counted).
void begin(Queue* queue, List* const* first, List* const* end, const uint8_t* parts, bool queue_locked);
void submitted(Queue* queue, uint64_t value);
// Before a submission takes the queue's submit lock (xs_sync.cpp sync_execute): the waits for earlier readers its lists'
// table headers need are done here, with no lock held (site4 fix S1).
void prepare(List* const* lists, UINT count);
// With the queue's submit lock held, before the batch's first host list: false when begin would wait (re-audit S2).
bool ready(List* const* lists, UINT count);
void watch();   // the census thread, about once a second: a submission stuck inside the directory (S3)
void recording_reset(List* list);   // the list's recording ends (Reset, release): its headers go behind their readers
// Per present, and `final` when everything is asked to go (the end, the harness' settle): what the readers have passed
// goes; never waits. Not final: tables and buffers stay for kIdlePolls presents after the last header was given back.
void poll(bool final);
uint64_t test_counter(const char* name);   // XsTestCounter rows "raw_..."; ~0: not one of them
void log();
}
inline bool bind_global_window(List* list, bool compute) {
    return !list->needs_global[compute] || set_global_window(list, compute);
}
void root_signature_log();
// Root views past their run (translator 132, xs_list.cpp): signatures with far parameters counted at derivation; the
// pipeline verdict when a stage routes a root view (Binding::root_far, mask by title parameter) that the signature has
// no far parameter for (0: none); the log line.
void root_far_signature(const uint8_t far_param[64]);
uint16_t root_far_check(uint64_t routed, const RootSignature* root, bool compute);
void root_far_log();
void root_signatures_prime();   // the journal's root signatures first, in its order (xs_resource.cpp)
HRESULT root_signature_create(const void* blob, SIZE_T size, REFIID iid, void** out);
// The warm-up (xs_pipeline.cpp, export XsWarmPipelines; tool xswarm.exe).
struct XsWarmReport {
    uint64_t records, pipelines, ready, standin, missing, milliseconds;
    uint32_t saved, reused;
};
HRESULT warm_pipelines(const wchar_t* title_exe, XsWarmReport* report, bool changed_only);
// Whether the title made a root signature that indexes the resource heap directly (no table says what it reads).
bool root_signatures_index_heap();

// Root signature flags of the console's own (above the PC's bits) say how the native shaders receive their root
// arguments; the host's serialiser refuses them. A blob of ours is the host's blob followed by this tail, so that
// the flags survive the round trip through the title (serialise -> blob -> CreateRootSignature).
struct RootBlobTail {
    char magic[8];            // "XLRSTAIL"
    uint32_t console_flags;
    uint32_t host_bytes;      // size of the host's blob in front
};
const uint32_t kHostRootFlags = 0xFFF;
// The host's part of a root signature blob: `*size` is cut to it and the console's flags are given, when the blob
// ends in a tail of ours.
inline uint32_t root_blob_strip(const void* blob, SIZE_T* size) {
    if (*size > sizeof(RootBlobTail)) {
        const RootBlobTail* tail = (const RootBlobTail*)((const char*)blob + *size - sizeof(RootBlobTail));
        if (!memcmp(tail->magic, "XLRSTAIL", 8) && tail->host_bytes == *size - sizeof(RootBlobTail)) {
            *size = tail->host_bytes;
            return tail->console_flags;
        }
    }
    return 0;
}

// A pipeline is made on the pool (xs_pipeline.cpp): the title's call records what it asked for and returns; a
// builder translates the stages (or reads them from the cache), derives nothing more, loads the host pipeline from
// the library or creates it, and publishes it. Until then the pipeline is "pending" and draws with it are left out.
enum : uint8_t { kPipelinePending = 0, kPipelineReady = 1, kPipelineStandin = 2 };
enum : uint8_t { kRun = 0, kSkipStandin = 1, kSkipPending = 2, kSkipSamplerHeap = 3 };
namespace pcache { struct Pso; }   // xs_pcache.h: an interned host pipeline
// A job group (xs_pipeline.cpp, "Jobs of middleware modules"): the pipelines one module of the title's package other
// than its executable made (its ray tracing structure builder: 52 compute passes that hand memory to each other by raw
// address). Such a job runs whole or not at all: while one of its pipelines is a stand-in or still being built, binds
// of its real ones answer "stand-in" too (pipeline_use), so no pass runs on memory an earlier pass never wrote.
struct JobGroup {
    std::atomic<uint32_t> members;   // pipelines of the group alive (counted when the title's call hands one out)
    std::atomic<uint32_t> ready;     // of them real
    std::atomic<uint64_t> withheld;  // binds of a real pipeline answered "stand-in" because the job is not whole
    void* module;                    // the module's base address: the group's key
    char name[48];                   // its file name, for the log
};
extern uint16_t g_v_job_incomplete;  // the verdict of a real pipeline whose job is not whole
uint64_t job_group_test_counter(const char* name);   // "job_groups", "job_binds_withheld" (xstest --jobs)
uint64_t root_constants_test_counter(const char* name);   // "constant_spills", "constant_spilled_values"
struct Pipeline : ID3D12PipelineState {
    host::ID3D12PipelineState* h;   // written by the builder before `state` becomes Ready; null for stand-ins
    pcache::Pso* pso;               // what `h` belongs to (shared by every pipeline of the same host description)
    Pipeline* base;                 // derived pipelines: the one whose host pipeline they use (a reference is held)
    void* build;                    // what the builder needs, while pending
    std::atomic<uint8_t> state;
    bool global_window;
    bool heap_index;                // a program indexes the resource heap (ResourceDescriptorHeap[]; heap windows)
    uint8_t compute;
    uint8_t rect;                   // the host pipeline completes rectangles (geometry stage)
    uint8_t mesh;                   // the host pipeline has a mesh stage (draws are DispatchMesh)
    uint16_t verdict;               // why a stand-in (xs_translate.h)
    uint16_t sampler_block;         // immediate samplers: 1 + the private table base, 0: none
    // Compute: the raw UAVs the reflection reads from view tables, (parameter << 16) | table slot, ascending; checked at
    // every dispatch against the raw alias directory (xs_list.cpp raw_uav_tables). 0 for most programs.
    uint8_t raw_uav_count;
    uint8_t float_input_param;
    uint32_t raw_uavs[8];
    uint64_t float_input_slots, float_output_slots;
    const xsb::TypedViewWord* typed_views;
    uint32_t typed_view_words;
    bool typed_views_owned, channel_classes, typed_unresolved;
    uint8_t conversion_gaps;
    std::atomic<uint8_t> conversion_named;
    uint64_t required_view_tables;  // reflected compute view tables, checked before direct and indirect dispatch
    // The root parameters the pipeline's programs read (bit = parameter; translated programs: their reflection, host
    // DXIL: its PSV0 resources by the binding rule, space 100 + parameter). ~0: not known. A root view bound to a
    // placeholder (xs_list.cpp) is harmless only for a pipeline whose bit of it is 0.
    uint64_t root_params_read;
    // (rootfar2) the title root parameters its stages route past their run (Binding::root_far == RootFarRouted; set
    // before the pipeline is published, 0 otherwise): each must have its far constants bound (List::far_bound)
    uint64_t root_far_routed;
    // Said once (xs_list.cpp root_views_check): 1 a draw or dispatch of it was left out for a placeholder, 2 it ran
    // reading a null CBV/SRV placeholder (XL_ROOT_VIEW_NULL_READONLY). Distinct pipelines are counted by these bits.
    std::atomic<uint8_t> root_view_said;
    // Said once (xs_list.cpp typed_indexed_served): a draw or dispatch of it was issued with a typed view outside a fixed
    // root table and no class proof (XL_TYPED_INDEXED, default).
    std::atomic<uint8_t> typed_indexed_said;
    uint64_t graphics_key;   // graphics: a name for the logs (the record's name, or the first stage's program key)
    // Compute (translator 66 / hdrprod): how many entries of each view table the program reads (highest entry + 1). A
    // table bound with a shorter span (bound before this program was built and widened the root signature's read span:
    // xs_gfxpipe.cpp include_table_read) had only its first entries made current (descriptor identities, the bind
    // ring's copy, channel and d16 evidence): such a dispatch is left out (xs_list.cpp allow_compute_views).
    // eitaint (audit S3 of eifix): compact, by rank: view_extent[k] belongs to the k-th set bit of required_view_tables,
    // so any root parameter below 64 has its own extent (before: parameters 0..7 only, the others the signature's read
    // span). A program with more than kExtentTables view tables takes the signature's read span for the rest (named).
    static constexpr uint8_t kExtentTables = 8;
    uint16_t view_extent[kExtentTables];
    // Table entries that require a scalar UINT UAV for d16 stores (xs_list.cpp d16_views_proven).
    static constexpr uint8_t kD16Max = 8;
    uint8_t d16_count;
    uint8_t d16_fits_uint8;   // bit per required table entry
    uint8_t d16_r32;          // bit per required table entry: exactly R32_UINT (translator 123, typed buffer atomics)
    uint8_t d16_param[kD16Max];
    uint16_t d16_slot[kD16Max];
    uint64_t d16_root_key;
    void* source;                   // offline graphics pipelines: what they are made of, kept for derived ones
                                    // (xs_gfxpipe.cpp; released with the pipeline)
    // First-bind promotion (xs_gfxpipe.cpp): a pipeline whose builder has not started when a list binds it is built
    // next (at the head of the pool's queue); `lazy` ones are built only then. `claimed`: a builder has started.
    uint8_t lazy;
    std::atomic<uint8_t> promoted, claimed;
    bool reuse_cached_replay;       // journal-only job may finish without creating a host pipeline
    // Compute: the title's thread-group size (the translator's reflection, written by the builder before `state`
    // becomes Ready); DispatchX with D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS divides by it.
    uint16_t threads[3];
    JobGroup* group;                // the job it is a pass of (null: the title's own pipeline, on its own)
    const void* dred_reflection;    // translator-owned for the process lifetime
    TaintWrites taint;              // eitaint: the buffer UAVs its programs write (filled before it is published)
    uint64_t key;                   // compute: first 8 bytes of its program's hash, set before hand-out
};
void pipeline_promote(Pipeline* p);   // xs_gfxpipe.cpp
void compile_promote(Pipeline* p);    // xs_pipeline.cpp: a queued compile to the head of the queue
// XL_D3D_PROBE_SKIP=<16 hex digits>[,...] (diagnosis, with XL_D3D_PROBE=1): compute programs with these keys (as the
// device-loss journal names them) are answered as stand-ins, to tell whether a lost device follows one program.
namespace probe {
extern uint32_t skip_count;
extern uint64_t skip_keys[8];
extern std::atomic<uint64_t> skipped;
}  // namespace probe
// What a list does with draws of a pipeline: kRun or why not.
inline uint8_t pipeline_use(Pipeline* p, host::ID3D12PipelineState** h, uint16_t* verdict = nullptr) {
    if (p->base) {
        p = p->base;
    }
    uint8_t s = p->state.load(std::memory_order_acquire);
    if (probe::skip_count && p->compute && s == kPipelineReady) {
        for (uint32_t i = 0; i < probe::skip_count; i++) {
            if (probe::skip_keys[i] == p->key) {
                probe::skipped.fetch_add(1, std::memory_order_relaxed);
                *h = nullptr;
                if (verdict) {
                    *verdict = 0;
                }
                return kSkipStandin;
            }
        }
    }
    if (s == kPipelinePending && !p->promoted.load(std::memory_order_relaxed)) {
        pipeline_promote(p);   // once per pipeline
    }
    if (s == kPipelineReady && p->group &&
        p->group->ready.load(std::memory_order_relaxed) != p->group->members.load(std::memory_order_relaxed)) {
        // A pass of a job that is not whole (one load and one compare for every other pipeline).
        p->group->withheld.fetch_add(1, std::memory_order_relaxed);
        *h = nullptr;
        if (verdict) {
            *verdict = g_v_job_incomplete;
        }
        return kSkipStandin;
    }
    *h = s == kPipelineReady ? p->h : nullptr;
    if (verdict) {
        *verdict = s == kPipelineStandin ? p->verdict : 0;
    }
    return s == kPipelineReady ? kRun : s == kPipelineStandin ? kSkipStandin : kSkipPending;
}
// Draws and dispatches left out, by the verdict of their pipeline (logged with pipeline_log).
extern std::atomic<uint64_t> g_skipped_by_verdict[512];
void pipeline_destroy(Pipeline* p);
namespace census {
void start();   // xs_census.cpp: the process's commit by owner (README "Process commit, measured")
}
// xs_pipeline.cpp: host pipeline compiles (the driver's shader compiler) are bounded in number and by memory
// (xs_compile.cpp); xs_pcache.cpp brackets each CreatePipelineState it makes with these. compile_note: what the builder on this
// thread is about to build (stage DXIL and native code sizes), for the report of the slowest compiles.
struct CompileNote {
    uint64_t key;                        // the program's (or record's) first 8 bytes of hash
    uint32_t dxil[3], native[3];         // vertex or mesh / compute, pixel, geometry stage
    uint8_t kind;                        // 0 container graphics, 1 compute, 2 offline vertex, 3 offline mesh
};
void compile_note(const CompileNote& note);
void compile_gate_enter();
void compile_gate_leave(uint64_t ticks, bool ok);
namespace pcache { struct Name; }
void compile_gate_name(const pcache::Name& name);   // the host pipeline the next compile on this thread makes
// Called on a compile thread whose compile was parked (it never returns): the pool starts another thread.
void compile_gate_on_park(void (*replace_thread)());
// The gate's rule (xs_compile.cpp, README "Process commit, measured"), a pure function so that tests can drive it.
// A compile may start when none runs; else only while the shader compiler's memory (metered, xs_meter.h) plus what the
// compiles in flight are expected to take plus the new one's expectation stays under the compiler budget, the
// system's free commit stays above the reserve after the new compile's expectation, the process's commit that no
// ledger explains has not grown past its limit since the first compile, and xmem reports no commit pressure.
enum GateVerdict : uint8_t { kGateAdmit, kGateCount, kGateCompiler, kGateCommit, kGateGrowth, kGatePressure, kGateVerdicts };
struct GateInputs {
    uint32_t in, limit;            // compiles running now, at most
    bool metered;                  // the compiler's memory is measured (else the compiler rule is not applied)
    uint64_t compiler_now;         // bytes the compiler holds now
    uint64_t expected_in_flight;   // sum of the expectations of the compiles running
    uint64_t expected_new;         // the new compile's expectation (largest working memory seen for its kind)
    uint64_t compiler_budget;
    uint64_t system_free, reserve; // the system's free commit; what must stay free
    int64_t growth, growth_limit;  // unexplained process commit now minus at the first compile
    uint32_t pressure;             // xmem's commit pressure level (0 fine)
};
GateVerdict compile_gate_decide(const GateInputs& g);
// What the ledgers explain of the process's commit (graphics module heaps + xmem's title memory and tables) and
// xmem's pressure level; set by the module (census::start), absent in the stand-alone tests.
void compile_gate_sources(uint64_t (*known_commit)(), uint32_t (*pressure)(), const std::atomic<uint64_t>* frames);
struct GateCounters {
    uint64_t compiles, waits[kGateVerdicts], expected[4], peak_seen[4], compacts, compact_returned, heavy_compiles,
        lane_waits;
    uint32_t max_in;
    bool metered;
};
void compile_gate_counters(GateCounters* out);
void pipeline_log();
// At every present, before the frame's counters are reset: frame-time histograms (pool busy / idle) and the frames
// whose draws were left out because a pipeline was still being built.
void pipeline_frame();
// Root views at title addresses no host buffer covers yet are bound to these (zeros to read; a sink for writes),
// so that a translated shader never reads through an unset root descriptor. TODO (unified memory): title memory.
uint64_t zero_buffer_address(bool writable);

struct Blob : ID3D10Blob {};  // the header's own members hold pointer and size; the bytes follow the record

struct Heap : ID3D12Heap {
    D3D12_HEAP_DESC desc;
};

struct QueryHeap : ID3D12QueryHeap {
    host::ID3D12QueryHeap* h;
    uint32_t type, count;      // the console's type
};

struct CommandSignature : ID3D12CommandSignature {
    host::ID3D12CommandSignature* h;
    uint32_t stride;
    bool carries_addresses;    // arguments with buffer addresses in them: title addresses the host GPU cannot use
    bool dispatch;             // its records dispatch (the compute pipeline decides), else they draw
};

// ---------------------------------------------------------------------------------------------------------------
// Tables.
// ---------------------------------------------------------------------------------------------------------------
void tables_init();
extern D3D12Device11_Function_Table device_table;
extern D3D12CommandQueue_Function_Table queue_table;
extern D3D12CommandAllocator_Function_Table allocator_table;
extern D3D12GraphicsCommandList8_Function_Table list_table;
extern D3D12Fence1_Function_Table fence_table;
extern D3D12DescriptorHeap_Function_Table descriptor_heap_table;
extern D3D12Resource2_Function_Table resource_table;
extern D3D12RootSignature_Function_Table root_signature_table;
extern D3D12PipelineState_Function_Table pipeline_table;
extern D3D10Blob_Function_Table blob_table;
extern D3D12Heap_Function_Table heap_table;
extern D3D12QueryHeap_Function_Table query_heap_table;
extern D3D12CommandSignature_Function_Table command_signature_table;

void device_table_init();
void queue_table_init();
void list_table_init();
void gfxpipe_list_table_init();   // xs_gfxpipe.cpp: the mesh draws of the list table
// xs_list.cpp: the step every host call that does work takes first (pending barriers go out before it)
void list_work(List* list);
uint16_t sampler_heap_missing_verdict();
void resource_tables_init();

// The first slots of every table (xs_todo.h fills the rest with "not written yet"): IGraphicsUnknown (3 slots),
// ID3D12Object (7), ID3D12DeviceChild (8).
void common_fill(void* table, size_t slots, bool device_child);

extern Device g_device;
IGraphicsUnknown* dxgi_for(REFIID iid);   // xs_dxgi.cpp: the device's DXGI side for a DXGI interface id, else null
Blob* blob_new(const void* data, size_t size);
void destroy(IGraphicsUnknown* object);   // by kind, when the last reference goes

// Shaders (xs_shader.cpp): the seam where translated shaders come from.
enum class Stage : uint8_t { Vertex, Pixel, Geometry, Hull, Domain, Compute, Mesh, Amplification };
// What a pipeline's stage is made from: host DXIL passed through (copied: the title's bytes are valid during the
// call only), or the translator's record of a console program (xs_translate.h; translated on the pool).
struct ShaderRef {
    uint8_t* host_code;       // new[]-allocated copy, the builder frees it
    size_t host_size;
    xsb::Program* program;
};
ShaderRef shader_ref(Stage stage, const void* code, size_t size);
// Writes bytes the title handed to pipeline creation into XL_SHADER_DUMP once, as <name>.<what>.
void shader_dump_raw(const char* what, const void* bytes, size_t size, char name_out[40]);

// Values in memory (xs_sync.cpp): the console GPU writes and waits on 32/64-bit values at title addresses and in
// fences' memory. See the comment at the top of xs_sync.cpp for the design.
struct SyncCounters {
    std::atomic<uint64_t> writes, timestamps, fence_writes, waits, waits_on_fences, waits_hoisted, waits_dropped,
        gates, gates_open_at_submit, gate_polls, completions, cpu_writes, mirrors, events, fence_slots, items_alive,
        late_gates, faults,   // (waits_hoisted: waits recorded after work of their list, tail waits included)
        writes_early,       // writes done before a later wait of their own list (xs_sync.cpp, apply_in_order)
        writes_need_split,  // writes after host work and before a wait of the same list: done at the list's end
        waits_after_list,   // waits after the last host work of their list, done after it (xs_sync.cpp apply_around)
        cut_lists_submitted,   // executions of lists cut at a wait (xs_cut.cpp), given to the host part by part
        // Gates (xs_sync.cpp, README "Gates that do not open"): gates seen parked (their queue reached them), stalls
        // classified (a parked gate whose producers did not move for XL_GATE_STALL_MS) by class, processes ended for one
        // (CYCLE, or STARVED past XL_GATE_STARVED_MS), stall diagnostics left unsaid past the first 64.
        gates_parked, gate_stalls_slow, gate_stalls_starved, gate_stalls_cycle, gate_ends, gate_stalls_unsaid,
        gates_abandoned;
};
extern SyncCounters sync_counters;

// Submission, waits and barriers (xs_queue.cpp, xs_sync.cpp, xs_list.cpp): what the title asks for and what reaches
// the host, so that every wait and every extra host call has a number. Printed per frame by sync_log.
enum CpuWaitSite : unsigned {
    W_PRESENT_RING,      // the present copy's ring is full: its oldest list is still on the GPU
    W_TITLE_EVENT,       // SetEventOnCompletion(null event) of the title: the title asked to block
    W_DRAIN,             // queues_drain (a pinned pool or deferred textures go)
    W_ITEMS_FULL,        // the completion thread's items are full
    W_OWN,               // other work of ours that waits (creation-time only)
    W_RAW,               // the raw-window directory (xs_raw_window.cpp): a recording submitted again across a directory
                         // change while its earlier execution is in flight, or no free home slot (both counted, named)
    W_COUNT
};
struct SubmitCounters {
    std::atomic<uint64_t> title_executes, title_lists, host_executes, host_lists, splits, splits_avoided;
    std::atomic<uint64_t> gpu_waits_fence, gpu_waits_gate, gpu_waits_texture, gpu_waits_capture;
    std::atomic<uint64_t> cpu_waits[W_COUNT], cpu_wait_ticks[W_COUNT];   // QueryPerformanceCounter ticks
    std::atomic<uint64_t> frame_points, frame_point_signals, retired_frame;
    std::atomic<uint64_t> retire_pushed, retire_done, retire_backlog, retire_backlog_max;
    std::atomic<uint64_t> own_lists_made, own_allocator_resets, title_allocator_resets, list_resets;
    std::atomic<uint64_t> barriers_in, barriers_out, barrier_calls_in, barrier_calls_out, barriers_cancelled,
        barriers_merged, barriers_noop, barriers_unbacked, barriers_read_read, barriers_enhanced_from_legacy;
    std::atomic<uint64_t> sync_pipes, sync_pipe_barriers, sync_pipe_cache_only, sync_pipe_no_work;
    std::atomic<uint64_t> recording_threads_seen;
    std::atomic<uint64_t> event_direct, event_routed;
    // Waits that ran out of time; own lists still on the GPU after one (parked, later reclaimed, or left to the process
    // when they never completed); title waits answered with a failure; barriers adapted or left out for the list type;
    // host Close failures; retirement items not run because the GPU never got there.
    std::atomic<uint64_t> cpu_wait_timeouts, own_parked, own_reclaimed, own_leaked, title_waits_failed;
    std::atomic<uint64_t> barriers_list_type, barriers_dropped_list_type, close_failed, retire_dropped;
    // Title lists executed again without a Reset between (any queue), executed while still open (the console's
    // asynchronous execution), executed after their host Close failed.
    std::atomic<uint64_t> lists_reexecuted, lists_open_at_execute, lists_failed_at_execute;
    // Allocator resets while a list still recorded into the allocator (the list was closed on the host first), and calls
    // the title made afterwards on such a list before its next Reset (they cannot reach the closed host list).
    std::atomic<uint64_t> allocator_reset_under_list, calls_after_forced_close, lists_dropped_reset_under;
    // Executions left out because the host would remove the device for them (List::host_open, host_stamp): the host list
    // still open, its allocator reset (or ended) since the recording; host Resets of a list that failed.
    std::atomic<uint64_t> lists_host_open_left_out, lists_allocator_reset_left_out, list_reset_failed;
    // Executions of a recording again while its previous execution was still in flight (forbidden on the host).
    std::atomic<uint64_t> lists_reexecuted_in_flight;
    // Executions of recordings with nothing for the host's GPU, left out (the game: one empty list every frame, executed
    // again without a Reset while its previous execution was still queued: #553 on the host).
    std::atomic<uint64_t> lists_empty_left_out;
    // Executions whose GPU work was left out at submission (host refusal, d16 or typed check) and that stayed in the
    // batch so that their recorded memory values and fence signals were applied (List::gpu_left_out); of those, the
    // ones that carried any recorded value.
    std::atomic<uint64_t> lists_left_out_kept, lists_left_out_values;
};
extern SubmitCounters submit_counters;
// The module's tests (xs_test.h): a debug-layer message of the host (xs_core.cpp), kept for XsTestMessage.
void test_message(int id, const char* description);
// A CPU wait of ours on a host fence, bounded and counted by site; false when it timed out (logged).
bool cpu_wait_fence(host::ID3D12Fence* fence, uint64_t value, DWORD ms, CpuWaitSite site);
// The host Waits a title queue was given (xs_queue.cpp): noted per queue, so that a CPU wait of ours that runs out can
// name what parks the queue it waits for. `queue` null: the queue this thread is submitting to (t_submitting).
enum HostWaitKind : uint32_t { HW_GATE, HW_FENCE, HW_UPLOAD, HW_TICKET, HW_TITLE, HW_ARENA, HW_TARGET, HW_COUNT };
void host_wait_note(Queue* queue, HostWaitKind kind, host::ID3D12Fence* fence, uint64_t value);
extern thread_local Queue* t_submitting;
// A CPU wait of ours on `fence` for `value` ran out (or `fence` null: a failure of the raw directory): every title
// queue with work outstanding, by serial, with the first host Wait behind its completed point and that fence's value
// now, and the upload and ticket fences' asked/completed values (xs_texture.cpp texture_stall_text).
void stall_report(host::ID3D12Fence* fence, uint64_t value, const char* where);
// Where the title queue with `serial` stands now (the gate classifier, xs_sync.cpp): false when no such queue (or the
// queue table is being changed: never waits for it). `parked`: at an unsatisfied host Wait we noted (kind, its fence's
// value and where that fence is); else it executes lists or is idle (completed == signalled).
struct QueueWhere {
    bool parked;
    bool wrapped;   // more host Waits since its completed point than noted: it may stand at an older one (audit N5)
    uint32_t kind;
    const void* fence;
    uint64_t value, at, completed, signalled, issued_ms_ago;
};
bool queue_where(uint32_t serial, QueueWhere* out);
// Threads in a CPU wait of ours now, by site (cpu_wait_fence), and threads spinning on full completion items: what a
// gate stall names as a possible submitter blocked behind a parked queue (README invariant I6).
extern std::atomic<uint32_t> g_cpu_waiting[];
extern std::atomic<uint32_t> g_items_full_waiting;
// A DRED journal line for the oldest part of a recording queue `serial` submitted that its progress fence has not
// passed (`completed`): the in-flight part with its first operation keys (XL_D3D_DRED only; else empty).
void dred_part_in_flight(uint32_t serial, uint64_t completed, char* text, size_t size);
void texture_stall_text(char* text, size_t size);
void queues_stall_check();   // the census thread, about once a second: a queue without progress for XL_STALL_REPORT_S
// A list of ours (and its allocator) whose wait ran out of time: kept until `fence` reaches `value`, then released (the
// caller forgets both and makes new ones). own_reclaim: release what is done (final: after a bounded wait).
void own_park(host::ID3D12Fence* fence, uint64_t value, IUnknown* allocator, IUnknown* list);
void own_reclaim(bool final);
// Fence-driven retirement. A frame point is taken at every present: each queue's fence is signalled when it has new
// work. frame_retired(f) says that everything the title submitted before present f+1 (that is, everything recorded
// while counters.frames was f) has completed on the GPU: no guess about how many frames the GPU is behind.
bool frame_retired(uint64_t frame);
// The device-loss journal (xs_list.cpp, with XL_D3D_DRED): what each draw and dispatch of the latest recordings was,
// printed for the host list DRED names as stopped (`markers`: the SETMARKER breadcrumbs of that recording, `done`: of
// them before the command it stopped at).
void dred_journal_print(const void* host_list, uint32_t markers, uint32_t done,
                        const host::D3D12_AUTO_BREADCRUMB_NODE1* node = nullptr);
void dred_journal_print_latest(const void* host_list, uint32_t limit);   // the latest recording of that host list
void dred_mesh(List* l, UINT x, UINT y, UINT z);
void dred_submitting(List* list, Queue* queue, uint32_t seg);
extern bool g_dred_markers;   // XL_D3D_DRED with breadcrumb contexts: a marker before each draw and dispatch (xs_list.cpp)
// Work that must wait until the GPU is done with frame `frame` (a callback; run on the presenting thread, never with a
// wait). Bounded: when the queue is full the oldest items are run after a bounded drain.
void retire_after(uint64_t frame, void (*fn)(void*), void* context);
void frame_point();                                        // at each present (xs_queue.cpp)
uint32_t queue_count();
Queue* queue_at(uint32_t index);
void queues_shared(bool acquire);   // the queue table's lock, shared (frame points)
// XL_D3D_GPU_TIMING=1 (xs_timing.cpp): GPU timestamps at the start and end of every list, written per frame as a
// timeline (queue, list, start, end in microseconds) to a CSV, for profiling queue overlap.
extern bool g_gpu_timing;
extern bool g_world_profile;
uint32_t timing_program_begin(List* list, bool compute, UINT x = 0, UINT y = 0, UINT z = 0);
void timing_program_end(List* list, uint32_t id);
void timing_replay(List* list);
void timing_ring(List* list, Queue* q, uint64_t point, uint32_t reserved, uint32_t copied, uint32_t shared,
                 const uint32_t* bins, uint64_t live);
void profile_compile(uint64_t ticks);
void profile_frame(FILE* file, uint64_t frame);
uint64_t frame_pacing_ticks();
extern double g_gpu_frame_ms;
void timing_start();
void timing_list_begin(List* list);
void timing_list_end(List* list);
void timing_submitted(Queue* queue, List* const* lists, UINT count, uint64_t fence_value);
void timing_own(Queue* queue, host::ID3D12GraphicsCommandList* list, bool begin, uint64_t fence_value);
void timing_frame();                                       // at each present: completed entries to the file
void timing_stop();
void sync_list_reset(List* list);                          // gives the list's recorded values back
void sync_list_forget(List* list);                         // the same, and the list's kept chunk
void sync_queue_start(Queue* queue);                       // the queue's progress and gate fences
void sync_queue_stop(Queue* queue);
// ExecuteCommandLists with the lists' recorded waits before and writes after them.
void sync_execute(Queue* queue, UINT count, ID3D12CommandList* const* lists);
void sync_after_signal(Fence* fence, uint64_t value);      // a queue signalled the fence
uint64_t sync_fence_completed(Fence* fence);
HRESULT sync_fence_event(Fence* fence, uint64_t value, HANDLE event);
HRESULT sync_fence_signal(Fence* fence, uint64_t value);   // by the CPU
uint64_t sync_fence_address(Fence* fence);
void sync_fence_destroy(Fence* fence);
void sync_stop();                                          // device released: the completion thread ends
long trace_sync_left();                                    // XL_D3D_TRACE_SYNC (xs_queue.cpp)
void sync_log();
void list_log();
void target_init_log();
void views_log();
void frame_log();
void target_init_stop();
void target_before_execute(host::ID3D12CommandQueue* queue, uint64_t* waited);   // GPU-side wait for target inits
// The host device is lost (removed, hung, reset): what is known is logged once (reason, DRED with XL_D3D_DRED=1,
// counters) and the process ends with the reason as its exit code. Nothing more is submitted to a lost device: a
// title that goes on would submit into a device the driver has reset, and every further frame costs a driver reset
// on the user's display (seen 2026-11-29). XL_D3D_LOST_CONTINUE=1 keeps the process running for debugging.
void host_device_lost(const char* where, HRESULT reason);
// The process ends with a named reason that is not a lost device (a proven gate cycle, a starved gate): the same exit
// path as host_device_lost (counters, debug messages, probe report), then TerminateProcess(code). Never call with a
// lock of this module held. Once per process (shared with host_device_lost).
void host_fatal(const char* why, HRESULT code);
// A list of ours is closed before it is given to a host queue: a Close that fails leaves the list in an error state, and
// executing it removes the device (DXGI_ERROR_INVALID_CALL). Said (the first 8) and counted; the caller's flow is
// unchanged (TODO: leave the submission out).
void own_close_failed(const char* site, HRESULT hr, void* list);
template <class L> inline HRESULT own_close(L* list, const char* site) {
    const HRESULT hr = list->Close();
    if (FAILED(hr)) own_close_failed(site, hr, list);
    return hr;
}

inline void host_device_check(const char* where) {
    HRESULT reason = g_host.device ? g_host.device->GetDeviceRemovedReason() : S_OK;
    if (FAILED(reason)) {
        host_device_lost(where, reason);
    }
}
// XL_D3D_PROBE=1 (diagnosis of a device loss, off by default: one load and a branch per site): every host call that
// can change what the kernel holds for us (heaps opened, made and released, placed and reserved resources, tile
// mappings, submissions, presents) is noted in a ring with its time, thread and two arguments, and the device's
// removed reason is asked right after it. The first site that finds the device removed names itself, and the report
// of a lost device prints the ring's last entries, so the calls of the last moments before a loss are known.
namespace probe {
extern bool on;
void note(const char* site, uint64_t a, uint64_t b);
void check(const char* site, uint64_t a, uint64_t b);   // frequent sites: only asks whether the device is still there
// A descriptor call of this thread (a view made, descriptors copied): named before it (`last`), and the removed
// reason asked right after it (`done`): the call that makes the host's runtime remove the device is said with its
// resource and view (a view the host does not take removes the device, DXGI_ERROR_INVALID_CALL, and says nothing).
void last(const char* site, void* resource, uint32_t format, uint32_t dimension, uint64_t extra);
void done();
void report();
// A queue of the host stopped (a bounded wait of ours ran out): once per process, the ring and where every thread of
// the process stands (module+offset per frame; the system call a thread waits in names what the kernel is doing).
void stall(const char* what);
void exceptions_watch();
void kernel_calls_watch();    // xs_kmt.cpp
void kernel_calls_report();
// A submission of title lists to the host: begun (a slot comes back), ended. The report of a lost device names the
// submissions in flight (the driver reports a device as removed from inside one), with what their lists recorded.
uint32_t execute_begin(const void* queue, uint32_t queue_type, void* const* host_lists, uint32_t count);
void execute_end(uint32_t slot);
void sampler_start();
// What a recording does to host resources outside draws and dispatches (copies, clears, targets): kept in a ring per
// host list, printed for the lists in flight when the device is lost.
void list_note(const void* host_list, const char* what, host::ID3D12Resource* a, host::ID3D12Resource* b, uint32_t info);
void list_notes_print(const void* host_list);
#define XS_LIST_NOTE(list, what, a, b, info)                                                    \
    do {                                                                                        \
        if (xs::probe::on) {                                                                    \
            xs::probe::list_note(list, what, a, b, (uint32_t)(info));                           \
        }                                                                                       \
    } while (0)
}  // namespace probe
#define XS_PROBE(site, a, b)                                              do {                                                                      if (xs::probe::on) {                                                      xs::probe::note(site, (uint64_t)(a), (uint64_t)(b));              }                                                                 } while (0)
#define XS_PROBE_CALL(site, resource, format, dimension, extra, call)                                          \
    do {                                                                                                       \
        if (xs::probe::on) xs::probe::last(site, (void*)(resource), (uint32_t)(format), (uint32_t)(dimension), (uint64_t)(extra)); \
        call;                                                                                                  \
        if (xs::probe::on) xs::probe::done();                                                                  \
    } while (0)
void sync_list_table_init(void* list_table);
void sync_fence_table_init(void* fence_table);

// Every queue of the title: what was submitted so far has ended on the GPU when this returns (bounded: 2 s, logged).
bool queues_drain(const char* why);   // false: a queue did not get through in time (free nothing it may use)
// A point of every queue without a wait: each queue with work since its last signal signals its fence after
// everything it has been given so far; `values` / `serials` name what to reach (0: nothing to wait for).
// queues_point_done: every queue has reached its value (a queue that went since was waited for when it went).
void queues_point(uint64_t values[64], uint32_t serials[64]);
bool queues_point_done(const uint64_t values[64], const uint32_t serials[64]);
// After a queues_drain that timed out, memory the GPU may still use is not freed: `fn(context)` runs once a point of
// every queue taken now has completed (point_releases_run, polled at each present and by the texture worker; never
// waits). `what` names it in the log. XL_DRAIN_TIMEOUT_FREE=1 (only the control of xmem_vram_test --gated-release):
// drain_timeout_free() is true and the callers free at once after a timed-out drain, as before 2026-12-02.
void release_after_point(void (*fn)(void*), void* context, const char* what);
void point_releases_run(bool at_end = false);   // at_end: the device goes; what still waits is said (and kept)
bool drain_timeout_free();
uint64_t texture_probe_counter(const char* name);   // XsTestCounter's rows of XL_TEXTURE_PROBE (xs_texture.cpp)
uint64_t release_test_counter(const char* name);   // XsTestCounter's rows of the above (~0: not one of them)
void queue_forget(Queue* queue);   // out of the queue table; its own lists go back to the host
void list_forget(List* list);     // a list's last reference: its barrier batch goes back to the pool
// Whether work submitted to `queue` (serial `serial`) before its fence reached `value` may still run on the GPU. A value
// not signalled yet is signalled now (under the queue's submit lock): no CPU wait. A queue that is gone: false.
bool queue_value_pending(Queue* queue, uint32_t serial, uint64_t value);

// Presentation (xs_queue.cpp).
HRESULT present(Queue* queue, UINT plane_count, const D3D12XBOX_PRESENT_PLANE_PARAMETERS* planes,
                const D3D12XBOX_PRESENT_PARAMETERS* parameters);

// Resource states: the PC's bits are the host's. The console's PRESENT is a bit of its own (0x100000; the PC's is
// 0 = COMMON) and its compression-preserving bits (top byte) mean nothing to the host.
inline host::D3D12_RESOURCE_STATES host_state(D3D12_RESOURCE_STATES state) {
    return (host::D3D12_RESOURCE_STATES)((unsigned)state & 0x01403FFFu);
}

// Barrier layouts: the console's enum has VIDEO_QUEUE_COMMON = 30, PRESENT = 31 (a value of its own) and
// DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE = 32; the PC's PRESENT is 0 (= COMMON), it has no 30 and its
// DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE is 31. Passed through unchanged, the title's PRESENT became the
// host's "generic read, compute queue accessible" and the host GPU hung on the next use of the texture (TDR,
// DXGI_ERROR_DEVICE_HUNG after two frames; found 2026-11-29 with DRED and the debug layer). Everything below 30 is
// the same number on both.
inline host::D3D12_BARRIER_LAYOUT host_layout(D3D12_BARRIER_LAYOUT layout) {
    switch ((unsigned)layout) {
    case 30: return host::D3D12_BARRIER_LAYOUT_COMMON;   // the video queue's common layout: no video queue here
    case 31: return host::D3D12_BARRIER_LAYOUT_PRESENT;
    case 32: return host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE;
    default: return (host::D3D12_BARRIER_LAYOUT)layout;
    }
}
// A depth resource on the host has no unordered access (see host_resource_flags): the title's UAV layouts and accesses
// on it become depth writes, so that its barriers and its first layout stay valid on the host.
inline host::D3D12_BARRIER_LAYOUT depth_layout(host::D3D12_BARRIER_LAYOUT layout) {
    switch (layout) {
    case host::D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
    case host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS: return host::D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
    // Compute lists know no depth layouts: the compute queue's UAV layout is its common one there.
    case host::D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS: return host::D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON;
    default: return layout;
    }
}
inline host::D3D12_BARRIER_ACCESS depth_access(host::D3D12_BARRIER_ACCESS access) {
    if (access & host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) {
        access = (host::D3D12_BARRIER_ACCESS)((access & ~host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) |
                                              host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE);
    }
    return access;
}

// Resource flags: the PC's own bits, except that the console's ray tracing acceleration structure flag is 0x80 (the
// PC's 0x80 is VIDEO_ENCODE_REFERENCE_ONLY, its acceleration structure flag 0x100). The console's own flags lie above.
// A depth-stencil resource on the host may not also be a render target, take unordered access or simultaneous
// access; the console allows it (this title asks for depth + UAV): those flags are dropped there, and views that
// need them become null views (counted in views_log).
inline host::D3D12_RESOURCE_FLAGS host_resource_flags(uint32_t flags) {
    uint32_t f = (flags & 0x7F) | (flags & 0x80 ? 0x100 : 0);
    if (f & 0x2) {   // ALLOW_DEPTH_STENCIL
        f &= ~(0x1u | 0x4u | 0x20u);   // RENDER_TARGET, UNORDERED_ACCESS, SIMULTANEOUS_ACCESS
    }
    return (host::D3D12_RESOURCE_FLAGS)f;
}

inline host::ID3D12Resource* host_of(ID3D12Resource* r) { return r ? static_cast<Resource*>(r)->h : nullptr; }
// A buffer that is a range of a larger host buffer (an upload/readback block's, or a pinned pool's): it has no state of
// its own on the host; barriers on it become barriers on the whole host buffer or nothing.
inline bool resource_is_range(const Resource* r) {
    if (r->heap_type == kHeapPool || r->heap_type == kHeapTitlePool || r->heap_type == D3D12_HEAP_TYPE_UPLOAD ||
        r->heap_type == D3D12_HEAP_TYPE_READBACK) {
        return true;
    }
    const Region* g = region_at(r->region);
    return g && g->owner != r;
}
inline bool resource_in_pool(const Resource* r) { return r->heap_type == kHeapPool || r->heap_type == kHeapTitlePool; }
// A buffer that is a range of a pool's or a home's host buffer (kHeapPool, kHeapTitlePool) has no place in a block
// (block 0xFFFF): its Place keeps instead where it starts in that buffer (47 bits) and whether it holds a paged region
// (top bit of offset4k). Both are decided at attach_to_pool and never read back from the address map: a pool's region
// slot is retired when the pool goes and reused by an unrelated region while the buffer may still live (audit
// pagemap #2: its release took the hold of another buffer's paged region, its offset was read from the new region).
inline void range_set(Resource* r, uint64_t offset, bool paged_hold) {
    r->place.block = 0xFFFF;
    r->place.offset4k = (uint16_t)((offset >> 32) & 0x7FFF) | (paged_hold ? 0x8000 : 0);
    r->place.size4k = (uint32_t)offset;
}
inline uint64_t range_offset(const Resource* r) { return ((uint64_t)(r->place.offset4k & 0x7FFF) << 32) | r->place.size4k; }
inline bool range_holds_paged(const Resource* r) { return resource_in_pool(r) && (r->place.offset4k & 0x8000) != 0; }
inline uint64_t resource_buffer_offset(const Resource* r) {
    if (resource_in_pool(r)) {
        return range_offset(r);
    }
    const Region* g = region_at(r->region);   // an upload/readback range: its block's region lives as long as the block
    return g && g->owner != r ? r->address - g->base + g->buffer_offset : 0;
}
HRESULT resource_realize(Resource* r);   // creates the host resource of a record that has none
                                         // (not for placed CPU-filled textures: see below)

// Placed textures the GPU does not write (unified-memory design 15.2 "Step 1 of the green finding", 15.6 step A): a
// texture placed at a title address without render-target / depth / unordered-access flags holds bytes the title puts
// there itself (its CPU, DirectStorage, page mappings). Its views go through the texture path like a raw view of the
// same description and address (xs_texture.cpp: one record, one upload at first view, again on journal events); the
// resource itself gets no host texture. The first time it is the DESTINATION of a GPU copy or resolve it becomes
// GPU-written for good (kResourceGpuWritten): it takes over the host texture of its record (or gets one of its own),
// raw views and views of its address show that from then on, and it is never uploaded again. As a copy SOURCE it lends
// its record's host texture. XL_PLACED_CPU_TEXTURES=0 is the A/B control: the old empty host texture (read in
// xs_texture.cpp, once).
const uint32_t kResourceGpuWritten = 0x20000000;   // in Resource::flags: a bit no D3D12 or console flag uses
// In Resource::flags (another bit no D3D12 or console flag uses): its host texture was made with xs_cast.h's castable
// formats (R32 family + R9G9B9E5_SHAREDEXP), so views in those formats are valid on the host (xs_texture.cpp).
const uint32_t kResourceCastable = 0x10000000;
// In Resource::flags (bits no D3D12 or console flag uses; srvfix2): the record was realised for a raw view in memory of
// its own (counted against XL_VIEW_TARGET_OWN_MB until it ends, xs_resource.cpp), and a realisation for a raw view failed
// or was refused by that cap (remembered: not tried again for every view of its address, audit srvfix N2).
const uint32_t kResourceViewOwn = 0x08000000;
const uint32_t kResourceViewFailed = 0x00008000;
const uint32_t kResourceOurFlags = kResourceGpuWritten | kResourceCastable | kResourceViewOwn | kResourceViewFailed;
// The castable formats a host texture of this description is made with (xs_cast.h), and how many (0: none, or the host
// has no relaxed format casting). Counted; xs_resource.cpp.
void mark_castable(Resource* r);
uint32_t castable_formats(const host::D3D12_RESOURCE_DESC* d, host::DXGI_FORMAT out[4]);
bool placed_cpu_textures();
inline bool placed_cpu_texture(const Resource* r) {
    return r->heap_type == 0 && r->dimension >= D3D12_RESOURCE_DIMENSION_TEXTURE1D && r->samples <= 1 &&
           !(r->flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | kResourceGpuWritten)) &&
           placed_cpu_textures();
}
void resource_desc_of(const Resource* r, D3D12_RESOURCE_DESC* d);   // the title's description of the resource
// The resource is about to be written by a copy or resolve on the GPU: a placed CPU-filled texture turns GPU-written
// (see above; once, under a lock of its own). False: it has no host texture (counted, the copy is left out).
bool resource_gpu_written(Resource* r);

// Textures in title memory (xs_texture.cpp): the host texture a raw view of title texels shows, with `out` filled for
// it; null when there is none (the caller writes a null view). `heap`/`index`: the slot it is written to.
struct DescriptorHeap;
// A raw texture view into slot `index` of `heap`: *written when the view (or, until its texture is ready, a null view)
// has been written into the slot here; otherwise the caller writes the returned resource with `out` (null: a null view).
host::ID3D12Resource* texture_view(const D3D12_RESOURCE_DESC* resource, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* view,
                                   host::D3D12_SHADER_RESOURCE_VIEW_DESC* out, DescriptorHeap* heap, uint32_t index,
                                   bool* written);
const char* texture_view_null_why();   // srvfix diagnostic: why this thread's last texture_view gave no texture
void texture_slots_claim(DescriptorHeap* heap, uint32_t first, uint32_t count);   // the title writes these slots
void texture_heap_gone(DescriptorHeap* heap);
void texture_target_placed(Resource* r);   // a texture the GPU writes at a title address: raw views there show it
// The host texture of the GPU-written texture placed at `address` with a reference of the caller's (null: none, or
// not made yet): CreatePlacedRawUnorderedAccessViewX of a texture views it (xs_device.cpp).
host::ID3D12Resource* texture_target_ref(uint64_t address);
// srvfix: a raw texture SRV is about to be written: the GPU-written target placed at its address whose description
// matches the view's (srvfix2 S2: dimension, extent, mips, array size, samples; a view format it will serve) gets its
// host object first (xs_texture.cpp; called outside every entry stripe and lock, before the view's begin). Counted.
void texture_target_realize(const D3D12_RESOURCE_DESC* resource, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* view);
// srvfix2: realisations for raw views (xs_resource.cpp): `own_bytes` is the memory of its own this call placed (0 over the
// tile arena), `made` whether this call made the host object (false: it had one, or another thread made it). Memory of
// its own is taken only within XL_VIEW_TARGET_OWN_MB (live bytes); refused beyond it (E_OUTOFMEMORY, counted).
HRESULT resource_realize_for_view(Resource* r, bool* made, uint64_t* own_bytes);
// srvfix2 S2: would a view in host format `view` of the GPU-written record r be served (the format family of its host
// texture, or a castable format it is or will be made with)? Without a host object: what realisation will make.
bool target_view_format_ok(const Resource* r, host::DXGI_FORMAT view);
struct ViewOwnStats { uint64_t live, peak, cap, refused; };
ViewOwnStats resource_view_own_stats();
// Frame-dump only. The callback receives one owned reference per published cache home.
void texture_dump_refs(uint64_t address, void* context,
                       void (*collect)(void*, host::ID3D12Resource*, uint64_t, host::DXGI_FORMAT));
bool texture_same_family(host::DXGI_FORMAT view, host::DXGI_FORMAT resource);   // a view format the host takes on it
void texture_target_gone(Resource* r);
// The title released a resource that has a host object and video memory of its own (xs_resource.cpp): both go by the
// rule of host textures that went (xs_texture.cpp deferred_run), not at the call. On the console a resource object
// names memory and nothing else: a title releases it as soon as it has recorded its use, and the lists that use it
// run later. The host's lists name the host OBJECT: released under them, the driver finds it gone when the list is
// given to the queue and reports the device removed (the device removal while the world loads, README).
// XL_RESOURCE_RELEASE_NOW=1: at the call, as it was (the control of xstest --release).
void host_object_gone(host::ID3D12Resource* h, vram::Place place);
// Placed CPU-filled textures (above). take: before r has a host texture, the complete record of its own description
// and format hands its host texture over (true). gpu_written: after r has one: its address shows r from now on, and
// every record of its description there ends (its slots show r's texture, or a null view across format families).
// source: what a copy reading r reads (a GPU-written twin at its address, else its record's complete host texture);
// null until the record's first upload is done (the record is made and queued then; counted).
bool texture_placed_take(Resource* r, const D3D12_RESOURCE_DESC* d);
void texture_placed_gpu_written(Resource* r, const D3D12_RESOURCE_DESC* d);
host::ID3D12Resource* texture_placed_source(Resource* r, const D3D12_RESOURCE_DESC* d);
void texture_placed_wrote(const Resource* r);    // a completed CPU write reported by Unmap
void texture_placed_viewed();                     // a view of a placed CPU-filled texture went to texture_view (counted)
uint64_t texture_test_counter(const char* name);  // XsTestCounter's names of this file; ~0 for others
void texture_slots_copied(DescriptorHeap* from, uint32_t from_first, DescriptorHeap* to, uint32_t to_first, uint32_t count);
// A descriptor copy out of a heap that shows textures holds the texture path's drop lock (shared) from the claim of its
// destination to texture_slots_copied, so no texture it carries can be dropped in between (audit of af2b0a6, finding
// 7: an eviction between the host's copy and the tracking left the copy showing a freed texture).
struct TextureCopyLock {
    bool held = false;
    void take(const DescriptorHeap* from);
    ~TextureCopyLock();
};
void texture_before_execute(host::ID3D12CommandQueue* queue, uint64_t* waited);   // D10: GPU-side wait for uploads
// X4 C2 (docs\unified-memory-design.md 15.4, D19-D21): before a title submission, a ticket when the title's CPU wrote a
// watched page since the last one (two loads otherwise), and a GPU-side wait of the queue for the latest ticket (the
// sync thread re-uploads the written textures and signals it; bounded by XL_SYNC_WAIT_MS).
void texture_sync_before_execute(Queue* queue);
uint64_t texture_sync_asked();   // the newest X4 ticket asked (frame_point keeps it with each queue's point)
void texture_frame();
void texture_range_released(uint64_t base, uint64_t size);   // the title's memory goes: its textures go with it
void texture_log();
void texture_onehome_line(char* out, size_t size);   // section 16.8's numbers in one line (xs_texture.cpp)
struct TextureVram {
    uint64_t live, cache, holds, sampled_at;
};
TextureVram texture_vram_sample();   // copied from the upload worker; no texture-table lock
uint64_t texture_vram_target();       // current process-local target, 0 when disabled

// Address translation for a bind: the host GPU address of a title address, 0 when nothing of ours is there.
// wait_pool: a pool whose heap is still being opened there is waited for (root views: mem::bind_wait).
inline uint64_t host_address(List* list, uint64_t address, uint64_t* room = nullptr, bool wait_pool = false) {
    const Region* r = list->last_region;
    uint64_t size = r ? region_size(r) : 0;
    if (!r || address - r->base >= size) {
        r = region_find(address);
        size = r ? region_size(r) : 0;
        if (!r || address - r->base >= size) {   // (the second: removed between the two reads)
            // Page-mapped memory whose home is open: the region of its run is made now and this bind uses it (audit
            // pagemap #1: the first bind after any mapping call that changed a run resolved to the zero buffer).
            r = wait_pool ? mem::bind_wait(address) : nullptr;
            if (!r) {
                r = mem::bind_miss(address);
            }
            size = r ? region_size(r) : 0;
            if (!r || address - r->base >= size) {
                list->calls.unresolved_addresses++;
                return 0;
            }
        }
        list->last_region = r;
    }
    list->calls.resolved_addresses++;
    if (room) {
        *room = r->base + size - address;   // bytes of the region from here (vertex and index buffers are clamped to it)
    }
    return r->host_gpu + (address - r->base);
}

}  // namespace xs

#define XS_HR(expr)                                                                         \
    do {                                                                                    \
        HRESULT hr_ = (expr);                                                               \
        if (FAILED(hr_)) {                                                                  \
            xl::log("d3d12_xs: %s failed: %#lx (%s:%d)", #expr, hr_, __FILE__, __LINE__);   \
            return hr_;                                                                     \
        }                                                                                   \
    } while (0)
