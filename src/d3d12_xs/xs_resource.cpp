// d3d12_xs: resources, descriptor heaps and views, root signatures, pipelines, fences, and the end of every object.
#include "xs_dred_views.h"
#include "xs_float_views.h"
#include "xs_cbv_words.h"
#include "xs_todo.h"
#include "xs_cost.h"
#include "xs_translate.h"
#include "xs_pcache.h"
#include "xs_cast.h"

#include <mutex>

#include <xmem.h>
#include "xl_mem.h"   // the console SDK header: allocation attributes; XMemAlloc itself is our xmem.dll

#include <intrin.h>
#include <new>
#include <unordered_map>

namespace xs {

D3D12Resource2_Function_Table resource_table;
D3D12DescriptorHeap_Function_Table descriptor_heap_table;
D3D12RootSignature_Function_Table root_signature_table;
D3D12PipelineState_Function_Table pipeline_table;
D3D12Fence1_Function_Table fence_table;
D3D12Heap_Function_Table heap_table;
D3D12QueryHeap_Function_Table query_heap_table;
D3D12CommandSignature_Function_Table command_signature_table;

// ---------------------------------------------------------------------------------------------------------------
// Formats: the console's numbering is the PC's plus a few of its own.
// ---------------------------------------------------------------------------------------------------------------
//
// The console's own depth-stencil format D16_UNORM_S8_UINT (118) has two planes: 16-bit UNORM depth and 8-bit stencil.
// The SDK's xg_xs lays the depth plane out as a plain 2-byte plane, and the view format R16_UNORM_X8_TYPELESS (119)
// reads it as R16_UNORM. The host has no 16-bit depth format with stencil (nor has this GPU in Vulkan). Its depth plane
// IS the host's D16_UNORM bit for bit: 16-bit UNORM values, the depth test on z rounded to 16 bits, the depth-bias unit
// 1/65535, comparison sampling with the reference rounded to 16 bits (D3D11.3 spec 15.10, 17.11, sample_c). A D32 or
// D24 stand-in (other layers' choice) differs in every one of these. So the texture is made R16_TYPELESS (DSV
// D16_UNORM, SRV R16_UNORM: the host's own pattern), and everything that uses its depth is exact. The stencil plane has
// no home on the host: everything that would read it is refused and counted (pipelines with the stencil test on, the
// stencil view X16_TYPELESS_G8_UINT (120), copies and barriers of plane 1), so writes to it (the stencil part of a
// clear) cannot be observed and are left out. Journal census of the title (claude-worldexit, 2026-12-01): 963 offline
// pipelines with DSV format 118, 9 of them with the stencil test on, none with depth bias or depth bounds.
host::DXGI_FORMAT host_format(DXGI_FORMAT format) {
    if ((unsigned)format <= 115 || ((unsigned)format >= 130 && (unsigned)format <= 132) ||
        (unsigned)format == 187 || (unsigned)format == 188) {
        return (host::DXGI_FORMAT)format;
    }
    if ((unsigned)format == kD16S8) {
        return host::DXGI_FORMAT_D16_UNORM;   // the depth plane (DSV, pipeline, clear value)
    }
    if ((unsigned)format == kR16X8) {
        return host::DXGI_FORMAT_R16_UNORM;   // the depth plane read as data (a plain 2-byte plane)
    }
    static std::atomic<long> said;
    if (said.fetch_add(1) < 8) {
        xl::log("TODO d3d12_xs: console-only DXGI_FORMAT %u has no host format yet", (unsigned)format);
    }
    return host::DXGI_FORMAT_UNKNOWN;
}

// ---------------------------------------------------------------------------------------------------------------
// Resources
// ---------------------------------------------------------------------------------------------------------------
static std::atomic<uint32_t> g_initial_states[127];   // host state + 1; 0: free
uint8_t initial_from_state(D3D12_RESOURCE_STATES state) {
    uint32_t want = (uint32_t)host_state(state) + 1;
    for (uint8_t i = 0; i < 127; i++) {
        uint32_t have = g_initial_states[i].load(std::memory_order_relaxed);
        if (have == want) {
            return i;
        }
        if (!have) {
            uint32_t expected = 0;
            if (g_initial_states[i].compare_exchange_strong(expected, want) || expected == want) {
                return i;
            }
        }
    }
    return 0;
}
static void desc_of(const Resource* r, D3D12_RESOURCE_DESC* d) {
    memset(d, 0, sizeof *d);
    d->Dimension = (D3D12_RESOURCE_DIMENSION)r->dimension;
    d->Width = r->width;
    d->Height = (UINT)r->height;
    d->DepthOrArraySize = r->depth_or_array;
    d->MipLevels = (UINT16)r->mips;
    d->Format = (DXGI_FORMAT)r->format;
    d->SampleDesc.Count = r->samples;
    d->Layout = r->dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                                                                : (D3D12_TEXTURE_LAYOUT)layout_of_code(r->layout);
    d->Flags = (D3D12_RESOURCE_FLAGS)(r->flags & ~kResourceOurFlags);
}
void resource_desc_of(const Resource* r, D3D12_RESOURCE_DESC* d) { desc_of(r, d); }

static void host_desc_of(const Resource* r, host::D3D12_RESOURCE_DESC* d) {
    memset(d, 0, sizeof *d);
    d->Dimension = (host::D3D12_RESOURCE_DIMENSION)r->dimension;
    d->Width = r->width;
    d->Height = (UINT)r->height;
    d->DepthOrArraySize = r->depth_or_array;
    d->MipLevels = (UINT16)r->mips;
    // D16_UNORM_S8_UINT: typeless, so that both its depth view (D16_UNORM) and its data view (R16_UNORM) are valid
    d->Format = r->format == kD16S8 ? host::DXGI_FORMAT_R16_TYPELESS : host_format((DXGI_FORMAT)r->format);
    d->SampleDesc.Count = r->samples;
    d->Layout = r->dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                                                                : host::D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d->Flags = host_resource_flags(r->flags);   // the console's own flags are above
}

static Resource* record_new(const D3D12_RESOURCE_DESC* d) {
    Resource* r = pool_new<Resource>();
    if (!r) {
        return nullptr;
    }
    object_init(r, &resource_table, K_Resource);
    counters.resource_record_bytes += sizeof(Resource);
    mem::rows[mem::R_RECORDS].make(sizeof(Resource));
    r->width = d->Width;
    r->height = d->Height;
    r->depth_or_array = d->DepthOrArraySize;
    r->mips = d->MipLevels;
    r->dimension = d->Dimension;
    r->format = (uint8_t)d->Format;
    r->samples = d->SampleDesc.Count ? d->SampleDesc.Count : 1;
    r->flags = d->Flags & ~kResourceOurFlags;   // our bit (xs.h); no flag of the title's header uses it
    r->layout = d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 0 : layout_code((uint32_t)d->Layout);
    if (d->Flags & kResourceGpuWritten) {
        static std::atomic<long> said;
        if (said.fetch_add(1) < 4) {
            xl::log("d3d12_xs: a resource with flag bit %#x, which the layer uses for itself: left out", kResourceGpuWritten);
        }
    }
    r->place = {};   // nothing placed (the pool hands out zeroed records: block 0 would be a valid index)
    touch(r);
    return r;
}

// A placed render target or depth texture must be initialised (clear, copy or discard) before its first use on the
// host: its compression metadata is whatever the heap held. The console title does not do it (on the console the
// memory is its own and the driver's state lives elsewhere), and every GPU texture of ours is placed. Without it the
// host GPU hung (TDR, DXGI_ERROR_DEVICE_HUNG) on the second frame, when the game first used its second presented
// texture and its placed render and depth targets (found 2026-11-29: DRED showed the next lists never starting).
// Done once per host texture, when it is placed: a discard on an internal direct queue. Nothing waits for it on the
// CPU (before: a GPU round trip of ~0.8 ms per target on the creating thread, 494 targets = 0.4 s at the game's
// start-up): the lists come from a ring of 8 reused when the init fence has passed them, and every title queue waits
// on the GPU for the inits submitted before its next submission (target_before_execute), which is before any use.
// Counted.
static const unsigned kTargetLists = 8;
static struct TargetInit {
    SRWLOCK lock = SRWLOCK_INIT;
    host::ID3D12CommandQueue* queue = nullptr;
    host::ID3D12CommandAllocator* allocator[kTargetLists]{};
    host::ID3D12GraphicsCommandList7* list[kTargetLists]{};
    uint64_t used[kTargetLists]{};     // the fence value of each list's last submission
    unsigned next = 0;
    host::ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
    std::atomic<uint64_t> submitted{0};
} g_target_init;
static std::atomic<uint64_t> g_targets_initialized, g_target_init_ticks, g_target_gpu_waits;

// Before a title submission: its host queue waits on the GPU for the target inits submitted so far (none per frame
// once the title has placed its targets). A Wait the host refused is not taken as done: the next submission asks
// again (drainfix 2026-12-02).
void target_before_execute(host::ID3D12CommandQueue* queue, uint64_t* waited) {
    const uint64_t submitted = g_target_init.submitted.load(std::memory_order_acquire);
    if (submitted > *waited) {
        if (g_target_init.fence->GetCompletedValue() < submitted) {
            if (FAILED(queue->Wait(g_target_init.fence, submitted))) {
                return;
            }
            host_wait_note(nullptr, HW_TARGET, g_target_init.fence, submitted);
            g_target_gpu_waits++;
        }
        *waited = submitted;
    }
}

static void target_initialize(host::ID3D12Resource* h, bool enhanced, host::D3D12_BARRIER_LAYOUT layout,
                              host::D3D12_RESOURCE_STATES state, bool depth) {
    TargetInit& t = g_target_init;
    const uint64_t from = __rdtsc();
    AcquireSRWLockExclusive(&t.lock);
    if (!t.queue) {
        host::D3D12_COMMAND_QUEUE_DESC d{};
        d.Type = host::D3D12_COMMAND_LIST_TYPE_DIRECT;
        g_host.device->CreateCommandQueue(&d, __uuidof(host::ID3D12CommandQueue), (void**)&t.queue);
        g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&t.fence);
    }
    const unsigned k = t.next;
    if (t.list[k] && t.fence->GetCompletedValue() < t.used[k] && !cpu_wait_fence(t.fence, t.used[k], 2000, W_OWN)) {
        // all 8 in flight and this one still on the GPU after 2 s: never reset; parked, a new pair here
        own_park(t.fence, t.used[k], t.allocator[k], t.list[k]);
        t.allocator[k] = nullptr;
        t.list[k] = nullptr;
    }
    bool ok = true;
    if (!t.list[k]) {
        ok = SUCCEEDED(g_host.device->CreateCommandAllocator(host::D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                             __uuidof(host::ID3D12CommandAllocator), (void**)&t.allocator[k])) &&
             SUCCEEDED(g_host.device->CreateCommandList(0, host::D3D12_COMMAND_LIST_TYPE_DIRECT, t.allocator[k], nullptr,
                                                        __uuidof(host::ID3D12GraphicsCommandList7), (void**)&t.list[k]));
        if (ok) {
            xl::log("d3d12_xs: target-init list %u is host list %p (queue %p)", k, t.list[k], t.queue);
        }
    } else {
        t.allocator[k]->Reset();
        t.list[k]->Reset(t.allocator[k], nullptr);
    }
    if (ok && t.queue && t.fence) {
        host::ID3D12GraphicsCommandList7* list = t.list[k];
        if (enhanced) {
            host::D3D12_TEXTURE_BARRIER b{};
            b.SyncBefore = host::D3D12_BARRIER_SYNC_NONE;
            b.SyncAfter = host::D3D12_BARRIER_SYNC_NONE;
            b.AccessBefore = host::D3D12_BARRIER_ACCESS_NO_ACCESS;
            b.AccessAfter = host::D3D12_BARRIER_ACCESS_NO_ACCESS;
            b.LayoutBefore = host::D3D12_BARRIER_LAYOUT_UNDEFINED;
            b.LayoutAfter = layout;
            b.pResource = h;
            b.Subresources.IndexOrFirstMipLevel = 0xFFFFFFFF;   // all
            b.Flags = host::D3D12_TEXTURE_BARRIER_FLAG_DISCARD;
            host::D3D12_BARRIER_GROUP g{};
            g.Type = host::D3D12_BARRIER_TYPE_TEXTURE;
            g.NumBarriers = 1;
            g.pTextureBarriers = &b;
            list->Barrier(1, &g);
        } else {
            const host::D3D12_RESOURCE_STATES writable =
                depth ? host::D3D12_RESOURCE_STATE_DEPTH_WRITE : host::D3D12_RESOURCE_STATE_RENDER_TARGET;
            host::D3D12_RESOURCE_BARRIER b{};
            b.Transition.pResource = h;
            b.Transition.Subresource = 0xFFFFFFFF;
            b.Transition.StateBefore = state;
            b.Transition.StateAfter = writable;
            if (state != writable) {
                list->ResourceBarrier(1, &b);
            }
            list->DiscardResource(h, nullptr);
            if (state != writable) {
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                list->ResourceBarrier(1, &b);
            }
        }
        own_close(list, "the target-init list");
        host::ID3D12CommandList* lists[1] = {list};
        t.queue->ExecuteCommandLists(1, lists);
        t.queue->Signal(t.fence, ++t.value);
        XS_PROBE("resource: target-init queue ExecuteCommandLists", t.value, 0);
        t.used[k] = t.value;
        t.next = (k + 1) % kTargetLists;
        t.submitted.store(t.value, std::memory_order_release);
        g_targets_initialized++;
    }
    ReleaseSRWLockExclusive(&t.lock);
    g_target_init_ticks += __rdtsc() - from;
}

// A twin's host texture (xs_twin.cpp), created in the layout it keeps for life (DIRECT_QUEUE_COMMON: unordered access,
// shader reads and copies without layout changes).
//  - `tiles` non-null (depth twins): a RESERVED texture without memory; *tiles is its number of 64 KiB tiles. Its
//    memory comes at the title's first barrier into a UAV layout (twin_texture_bind): a twin whose views exist but
//    whose depth never enters a UAV layout costs no VRAM (audit S6.2). Null when the host refuses (the caller falls
//    back to a placed texture).
//  - else: placed in a GPU block like every GPU texture of ours; a texture that can be a render target (the stencil
//    home: its clears) is initialised once by a discard on the target-init queue, which every title queue waits for
//    before its next submission. A UAV-only texture (a placed depth twin) has no metadata to initialise: no discard.
HRESULT twin_texture_make(const host::D3D12_RESOURCE_DESC* given, host::ID3D12Resource** out, vram::Place* place,
                          uint32_t* tiles) {
    host::D3D12_RESOURCE_DESC d = *given;
    d.Alignment = 0;
    if (tiles) {
        d.Layout = host::D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        host::D3D12_RESOURCE_DESC1 d1{};
        memcpy(&d1, &d, sizeof d);
        HRESULT hr = g_host.device->CreateReservedResource2((const host::D3D12_RESOURCE_DESC*)&d1,
                                                            host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON, nullptr, nullptr, 0,
                                                            nullptr, __uuidof(host::ID3D12Resource), (void**)out);
        XS_PROBE("twin: CreateReservedResource2", *out, hr);
        if (FAILED(hr)) {
            *out = nullptr;
            return hr;
        }
        UINT total = 0;
        g_host.device->GetResourceTiling(*out, &total, nullptr, nullptr, nullptr, 0, nullptr);
        if (!total) {
            (*out)->Release();
            *out = nullptr;
            return E_FAIL;
        }
        *tiles = total;
        *place = {};
        return S_OK;
    }
    const host::D3D12_RESOURCE_ALLOCATION_INFO info = g_host.device->GetResourceAllocationInfo(0, 1, &d);
    if (info.SizeInBytes == UINT64_MAX) {
        return E_INVALIDARG;
    }
    host::ID3D12Heap* heap = nullptr;
    uint64_t offset = 0;
    HRESULT hr = vram::place(vram::GPU, info.SizeInBytes, info.Alignment, place, &heap, &offset);
    if (FAILED(hr)) {
        return hr;
    }
    host::D3D12_RESOURCE_DESC1 d1{};
    memcpy(&d1, &d, sizeof d);
    const host::D3D12_BARRIER_LAYOUT layout = host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON;
    hr = g_host.device->CreatePlacedResource2(heap, offset, &d1, layout, nullptr, 0, nullptr,
                                              __uuidof(host::ID3D12Resource), (void**)out);
    XS_PROBE("twin: CreatePlacedResource2", offset, hr);
    if (FAILED(hr)) {
        vram::release(*place);
        *place = {};
        *out = nullptr;
        return hr;
    }
    if (d.Flags & (host::D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        target_initialize(*out, true, layout, host::D3D12_RESOURCE_STATE_COMMON, false);
    }
    return S_OK;
}

// Memory under a reserved twin (twin_texture_make with `tiles`): `tiles` 64 KiB tiles of a GPU block, all of its tiles
// mapped in the resource's own tile order (one region that runs through its subresources), on the target-init queue,
// which every title queue waits for before its next submission: the list that records the barrier into the UAV layout
// is submitted after this call, so its copies and UAV accesses find the memory. A UAV-only texture needs no metadata
// initialisation. Once per twin, at its first barrier into a UAV layout; never per frame.
HRESULT twin_texture_bind(host::ID3D12Resource* h, uint32_t tiles, vram::Place* place) {
    host::ID3D12Heap* heap = nullptr;
    uint64_t offset = 0;
    HRESULT hr = vram::place(vram::GPU, (uint64_t)tiles * 65536, 65536, place, &heap, &offset);
    if (FAILED(hr)) {
        *place = {};
        return hr;
    }
    TargetInit& t = g_target_init;
    AcquireSRWLockExclusive(&t.lock);
    if (!t.queue) {
        host::D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = host::D3D12_COMMAND_LIST_TYPE_DIRECT;
        g_host.device->CreateCommandQueue(&qd, __uuidof(host::ID3D12CommandQueue), (void**)&t.queue);
        g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&t.fence);
    }
    if (!t.queue || !t.fence) {
        ReleaseSRWLockExclusive(&t.lock);
        vram::release(*place);
        *place = {};
        return E_FAIL;
    }
    host::D3D12_TILED_RESOURCE_COORDINATE start{};   // tile 0 of subresource 0
    host::D3D12_TILE_REGION_SIZE size{};
    size.NumTiles = tiles;                           // UseBox FALSE: the run goes on through the subresources in order
    const host::D3D12_TILE_RANGE_FLAGS flags = host::D3D12_TILE_RANGE_FLAG_NONE;
    const UINT first = (UINT)(offset / 65536), count = tiles;
    t.queue->UpdateTileMappings(h, 1, &start, &size, heap, 1, &flags, &first, &count, host::D3D12_TILE_MAPPING_FLAG_NONE);
    t.queue->Signal(t.fence, ++t.value);
    XS_PROBE("twin: UpdateTileMappings", h, t.value);
    t.submitted.store(t.value, std::memory_order_release);
    ReleaseSRWLockExclusive(&t.lock);
    return S_OK;
}

// A record that starts in a layout (or legacy state) with unordered access: its depth twin gets memory at once (no
// barrier into a UAV layout will come first).
bool initial_allows_uav(const Resource* r) {
    if (r->initial & kInitialIsLayout) {
        const unsigned l = r->initial & 0x7F;
        return l == host::D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS || l == host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS ||
               l == host::D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS || l == host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON ||
               l == host::D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON;
    }
    const uint32_t want = g_initial_states[r->initial & 0x7F].load(std::memory_order_relaxed);
    return want && ((want - 1) & host::D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

void target_init_stop() {
    TargetInit& t = g_target_init;
    AcquireSRWLockExclusive(&t.lock);
    if (t.queue) {
        // The device goes: its lists may not be in flight. Those still on the GPU after 2 s are parked (waited for once
        // more below, bounded, and left to the process if the GPU never got there).
        const bool done = cpu_wait_fence(t.fence, t.value, 2000, W_OWN);
        for (unsigned k = 0; k < kTargetLists; k++) {
            if (t.list[k] && !done && t.fence->GetCompletedValue() < t.used[k]) {
                own_park(t.fence, t.used[k], t.allocator[k], t.list[k]);
            } else if (t.list[k]) {
                t.list[k]->Release();
                t.allocator[k]->Release();
            }
            t.list[k] = nullptr;
            t.allocator[k] = nullptr;
            t.used[k] = 0;
        }
        t.fence->Release();
        t.queue->Release();
        t.fence = nullptr;
        t.queue = nullptr;
        t.value = 0;
        t.next = 0;
        t.submitted.store(0);
    }
    ReleaseSRWLockExclusive(&t.lock);
    own_reclaim(true);   // after sync_stop: what was parked here (bounded)
}
D16S8Counters d16s8_counters;
// The marked DSV entries: one bit per entry of each DSV heap (DescriptorHeap::stencilless, made and freed with the heap,
// so a heap made later at the same host handles starts unmarked). create_dsv sets or clears an entry's bit, descriptor
// copies carry the source's bit to the destination (d16s8_dsv_copy: a copied D16_UNORM_S8_UINT view stays marked, a view
// copied over a marked entry clears it; the fable-audit finding of 2026-12-02), the depth clear reads it. No lock, no
// allocation after the heap's: atomic bit operations; nothing at all while no entry is marked (one relaxed load).
// XL_D16S8_DSV_COPY_MARKS=0: copies leave the bits as they are (the control of xstest --d16s8 check 5).
static std::atomic<uint32_t> g_d16s8_marked;
static const bool g_d16s8_copy_marks = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_D16S8_DSV_COPY_MARKS", v, 4) && v[0] == L'0');
}();
static void d16s8_bit(DescriptorHeap* heap, uint32_t index, bool on) {
    const uint64_t bit = 1ull << (index & 63);
    std::atomic<uint64_t>& word = heap->stencilless[index >> 6];
    if (on) {
        if (!(word.fetch_or(bit, std::memory_order_relaxed) & bit)) {
            g_d16s8_marked.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (word.load(std::memory_order_relaxed) & bit) {
        if (word.fetch_and(~bit, std::memory_order_relaxed) & bit) {
            g_d16s8_marked.fetch_sub(1, std::memory_order_relaxed);
        }
    }
}
void d16s8_dsv_mark(DescriptorHeap* heap, uint32_t index, bool stencilless) {
    if (!heap || !heap->stencilless || index >= heap->count) {
        return;
    }
    if (stencilless || g_d16s8_marked.load(std::memory_order_relaxed)) {
        d16s8_bit(heap, index, stencilless);
    }
}
static void dsv_targets_copy(DescriptorHeap* to, uint32_t to_index, DescriptorHeap* from, uint32_t from_index, uint32_t count);
void d16s8_dsv_copy(DescriptorHeap* to, uint32_t to_index, DescriptorHeap* from, uint32_t from_index, uint32_t count) {
    if (to && g_d16s8_copy_marks) {
        dsv_targets_copy(to, to_index, from, from_index, count);   // the stencil home's targets follow the views
    }
    // (nothing marked anywhere: no source bit to carry, no destination bit to clear)
    if (!g_d16s8_marked.load(std::memory_order_relaxed) || !g_d16s8_copy_marks || !to || !to->stencilless) {
        return;
    }
    if (to_index >= to->count) {
        return;
    }
    count = count < to->count - to_index ? count : to->count - to_index;
    const bool source = from && from->stencilless;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t s = from_index + i;
        const bool on = source && s < from->count &&
                        (from->stencilless[s >> 6].load(std::memory_order_relaxed) >> (s & 63) & 1);
        d16s8_bit(to, to_index + i, on);
    }
}
bool d16s8_dsv_stencilless(uint64_t title_handle) {
    if (!g_d16s8_marked.load(std::memory_order_relaxed)) {
        return false;
    }
    const DescriptorHeap* heap = heap_of(title_handle);
    if (!heap || !heap->stencilless) {
        return false;
    }
    const uint32_t index = heap_index(heap, title_handle);
    return index < heap->count && (heap->stencilless[index >> 6].load(std::memory_order_relaxed) >> (index & 63) & 1);
}
// The DSV entries of D16S8 textures with their resource and view range (xs.h DsvStencilTarget): kept beside the marks for
// the stencil part of clears (the stencil home, xs_twin.cpp). A few entries; a map under a lock, touched by create_dsv,
// descriptor copies while it holds anything, clears with the stencil flag of a marked entry, and the ends of heaps and
// resources.
namespace {
struct DsvKey {
    const DescriptorHeap* heap;
    uint32_t index;
    bool operator==(const DsvKey& o) const { return heap == o.heap && index == o.index; }
};
struct DsvKeyHash {
    size_t operator()(const DsvKey& k) const { return std::hash<const void*>()(k.heap) * 31 + k.index; }
};
SRWLOCK g_dsv_targets_lock = SRWLOCK_INIT;
std::unordered_map<DsvKey, DsvStencilTarget, DsvKeyHash> g_dsv_targets;
std::atomic<size_t> g_dsv_target_count;
}  // namespace
void d16s8_dsv_target_set(DescriptorHeap* heap, uint32_t index, const DsvStencilTarget* t) {
    if (!heap || (!t && !g_dsv_target_count.load(std::memory_order_relaxed))) {
        return;
    }
    AcquireSRWLockExclusive(&g_dsv_targets_lock);
    if (t) {
        g_dsv_targets[{heap, index}] = *t;
    } else {
        g_dsv_targets.erase({heap, index});
    }
    g_dsv_target_count.store(g_dsv_targets.size(), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_dsv_targets_lock);
}
bool d16s8_dsv_target(uint64_t title_handle, DsvStencilTarget* out) {
    if (!g_dsv_target_count.load(std::memory_order_relaxed)) {
        return false;
    }
    const DescriptorHeap* heap = heap_of(title_handle);
    if (!heap) {
        return false;
    }
    AcquireSRWLockShared(&g_dsv_targets_lock);
    auto it = g_dsv_targets.find({heap, heap_index(heap, title_handle)});
    const bool found = it != g_dsv_targets.end();
    if (found) {
        *out = it->second;
    }
    ReleaseSRWLockShared(&g_dsv_targets_lock);
    return found;
}
static void dsv_targets_copy(DescriptorHeap* to, uint32_t to_index, DescriptorHeap* from, uint32_t from_index, uint32_t count) {
    if (!g_dsv_target_count.load(std::memory_order_relaxed)) {
        return;
    }
    AcquireSRWLockExclusive(&g_dsv_targets_lock);
    for (uint32_t i = 0; i < count; i++) {
        auto it = from ? g_dsv_targets.find({from, from_index + i}) : g_dsv_targets.end();
        if (it != g_dsv_targets.end()) {
            const DsvStencilTarget t = it->second;
            g_dsv_targets[{to, to_index + i}] = t;
        } else {
            g_dsv_targets.erase({to, to_index + i});
        }
    }
    g_dsv_target_count.store(g_dsv_targets.size(), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_dsv_targets_lock);
}
static void dsv_targets_erase_if(const DescriptorHeap* heap, const Resource* r) {
    if (!g_dsv_target_count.load(std::memory_order_relaxed)) {
        return;
    }
    AcquireSRWLockExclusive(&g_dsv_targets_lock);
    for (auto it = g_dsv_targets.begin(); it != g_dsv_targets.end();) {
        it = (heap && it->first.heap == heap) || (r && it->second.r == r) ? g_dsv_targets.erase(it) : std::next(it);
    }
    g_dsv_target_count.store(g_dsv_targets.size(), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_dsv_targets_lock);
}
void d16s8_dsv_targets_of_resource_gone(const Resource* r) { dsv_targets_erase_if(nullptr, r); }

void d16s8_dsv_heap_gone(DescriptorHeap* heap) {   // its marks leave the count
    dsv_targets_erase_if(heap, nullptr);
    uint32_t marked = 0;
    for (size_t w = 0; w < (size_t(heap->count) + 63) / 64; w++) {
        marked += (uint32_t)__popcnt64(heap->stencilless[w].load(std::memory_order_relaxed));
    }
    if (marked) {
        g_d16s8_marked.fetch_sub(marked, std::memory_order_relaxed);
    }
}
void d16s8_log() {
    const D16S8Counters& c = d16s8_counters;
    xl::log("d3d12_xs D16_UNORM_S8_UINT: textures made as R16_TYPELESS %llu (depth exact; no stencil plane on the host); "
            "depth views marked now %u; left out because they need the stencil plane: stencil parts of clears %llu (whole "
            "clears %llu), barriers of plane 1 %llu (ranges narrowed to plane 0 %llu), copies %llu, discards %llu, "
            "stencil views made null %llu, read-only-stencil flags dropped %llu",
            c.textures.load(), g_d16s8_marked.load(), c.stencil_clears.load(), c.clears_dropped.load(),
            c.barriers_dropped.load(), c.barriers_narrowed.load(), c.copies_refused.load(), c.discards_dropped.load(),
            c.stencil_views.load(), c.dsv_flags.load());
}

static std::atomic<uint64_t> g_castable_made;
void mark_castable(Resource* r) {
    InterlockedOr((volatile LONG*)&r->flags, (LONG)kResourceCastable);
    g_castable_made.fetch_add(1, std::memory_order_relaxed);
}
void target_init_log() {
    xl::log("d3d12_xs: textures made castable to R9G9B9E5_SHAREDEXP (xs_cast.h): %llu", g_castable_made.load());
    xl::log("d3d12_xs: render and depth targets initialised when placed: %llu (%.2f Mticks on the creating threads), "
            "GPU waits of title queues for them %llu",
            g_targets_initialized.load(), g_target_init_ticks.load() / 1e6, g_target_gpu_waits.load());
}

// Castable formats (xs_cast.h): R32-family textures with unordered access are made castable to R9G9B9E5_SHAREDEXP when
// the host has relaxed format casting (OPTIONS12, asked once). XL_CASTABLE_TARGETS=0: none (the A/B control: those
// views are null again, counted as "targets in another format").
uint32_t castable_formats(const host::D3D12_RESOURCE_DESC* d, host::DXGI_FORMAT out[4]) {
    static const bool on = [] {
        wchar_t v[4];
        if (GetEnvironmentVariableW(L"XL_CASTABLE_TARGETS", v, 4) && v[0] == L'0') {
            xl::log("d3d12_xs: XL_CASTABLE_TARGETS=0: no castable formats (R9G9B9E5 views of R32 targets stay null)");
            return false;
        }
        host::D3D12_FEATURE_DATA_D3D12_OPTIONS12 o{};
        const bool ok = SUCCEEDED(g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_D3D12_OPTIONS12, &o, sizeof o)) &&
                        o.RelaxedFormatCastingSupported && o.EnhancedBarriersSupported;
        if (!ok) xl::log("d3d12_xs: the host has no relaxed format casting: R9G9B9E5 views of R32 targets stay null");
        return ok;
    }();
    unsigned list[xs_cast::kMaxCastable];
    const unsigned n = on ? xs_cast::castable_list((unsigned)d->Format, (unsigned)d->Flags, (unsigned)d->Dimension, list) : 0;
    for (unsigned i = 0; i < n; i++) out[i] = (host::DXGI_FORMAT)list[i];
    return n;
}

// srvfix2 S3: memory of its own taken for raw views (resource_realize_for_view), bounded by live bytes. Default 256 MiB:
// the srvfix world run realised 25 targets for raw views, all over the tile arena; before the tile arena, realising every
// target a raw view named made 4.2 GiB of host targets (2026-11-29), so the bound keeps a regression of the arena path
// (a fallback to memory of its own) from growing VRAM unseen. XL_VIEW_TARGET_OWN_MB=<MiB> (0: none; such views stay
// null, counted as refused). The reservation is taken in place_on_gpu after the arena declined, before vram::place.
struct OwnCap {
    uint64_t taken = 0;
    bool refused = false;
};
static thread_local OwnCap* t_own_cap;
static std::atomic<uint64_t> g_view_own_live, g_view_own_peak, g_view_own_refused;
static uint64_t view_own_cap() {
    static const uint64_t cap = [] {
        wchar_t v[16];
        const DWORD n = GetEnvironmentVariableW(L"XL_VIEW_TARGET_OWN_MB", v, 16);   // MiB of memory of their own for targets realised for raw views (default 256, 0: none)
        const uint64_t mb = n && n < 16 ? _wcstoui64(v, nullptr, 10) : 256;
        if (n) xl::log("d3d12_xs: XL_VIEW_TARGET_OWN_MB=%llu: targets realised for raw views take at most that much memory "
                       "of their own", (unsigned long long)mb);
        return mb << 20;
    }();
    return cap;
}
static bool own_cap_take(uint64_t bytes) {
    const uint64_t cap = view_own_cap();
    uint64_t live = g_view_own_live.load(std::memory_order_relaxed);
    do {
        if (bytes > cap || live > cap - bytes) return false;
    } while (!g_view_own_live.compare_exchange_weak(live, live + bytes, std::memory_order_relaxed));
    uint64_t peak = g_view_own_peak.load(std::memory_order_relaxed);
    while (live + bytes > peak && !g_view_own_peak.compare_exchange_weak(peak, live + bytes, std::memory_order_relaxed)) {
    }
    return true;
}

// Places a GPU-only resource in a block: the size and alignment are the host's, asked with the smallest alignment
// it accepts (4 KiB for small textures instead of 64 KiB: 100,000 small textures are 0.4 GiB instead of 6.4).
static HRESULT place_on_gpu(Resource* r, const host::D3D12_CLEAR_VALUE* clear) {
    host::D3D12_RESOURCE_DESC d;
    host_desc_of(r, &d);
    InterlockedAnd((volatile LONG*)&r->flags, (LONG)~kResourceCastable);   // (made again after an eviction: set below only when this host texture is castable)
    // A clear value in a console-only format: the host's format of its view (D16_UNORM_S8_UINT: D16_UNORM, the depth
    // value is the same; the stencil value belongs to the plane the host texture has not), or none.
    host::D3D12_CLEAR_VALUE mapped;
    if (clear && (unsigned)clear->Format > 115) {
        mapped = *clear;
        mapped.Format = host_format((DXGI_FORMAT)clear->Format);
        clear = mapped.Format != host::DXGI_FORMAT_UNKNOWN ? &mapped : nullptr;
    }
    if (r->format == kD16S8) {
        d16s8_counters.textures.fetch_add(1, std::memory_order_relaxed);
    }
    host::D3D12_RESOURCE_ALLOCATION_INFO info{};
    bool texture = d.Dimension != host::D3D12_RESOURCE_DIMENSION_BUFFER;
    bool target = d.Flags & (host::D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    // A GPU-written texture placed at a title address without bytes of its own (the no-access reservation): its memory
    // is the tile arena's, shared by title page with every other target over the same addresses (xs_home.cpp).
    if (texture && r->heap_type == 0 &&
        (d.Flags & (host::D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                    host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
        const bool enhanced = (r->initial & kInitialIsLayout) != 0;
        host::D3D12_BARRIER_LAYOUT layout = host::D3D12_BARRIER_LAYOUT_UNDEFINED;
        host::D3D12_RESOURCE_STATES state = host::D3D12_RESOURCE_STATE_COMMON;
        if (enhanced) {
            const uint8_t code = r->initial & 0x7F;
            layout = code == kInitialUndefined ? host::D3D12_BARRIER_LAYOUT_UNDEFINED : host_layout((D3D12_BARRIER_LAYOUT)code);
            if (d.Flags & host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
                layout = depth_layout(layout);
            }
        } else {
            state = (host::D3D12_RESOURCE_STATES)(g_initial_states[r->initial].load() - 1);
        }
        HRESULT arena = home::target_realize(r, &d, target ? clear : nullptr, enhanced, layout, state);
        if (arena != S_FALSE) {
            return arena;
        }
    }
    host::DXGI_FORMAT casts[4];
    uint32_t ncasts = texture && (r->initial & kInitialIsLayout) ? castable_formats(&d, casts) : 0;
    host::ID3D12Device12* dev12 = nullptr;
    if (ncasts && FAILED(g_host.device->QueryInterface(__uuidof(host::ID3D12Device12), (void**)&dev12))) ncasts = 0;
    auto allocation_info = [&] {
        if (!ncasts) return g_host.device->GetResourceAllocationInfo(0, 1, &d);
        host::D3D12_RESOURCE_DESC1 d1{};
        memcpy(&d1, &d, sizeof d);
        const host::DXGI_FORMAT* formats = casts;
        return dev12->GetResourceAllocationInfo3(0, 1, &d1, &ncasts, &formats, nullptr);
    };
    info.SizeInBytes = UINT64_MAX;
    if (texture && !target && d.SampleDesc.Count == 1) {
        d.Alignment = 4096;
        info = allocation_info();
    }
    if (info.SizeInBytes == UINT64_MAX) {
        d.Alignment = 0;
        info = allocation_info();
    }
    if (dev12) dev12->Release();
    if (info.SizeInBytes == UINT64_MAX) {
        xl::log("d3d12_xs: the host takes no resource of dimension %d, %llu x %u x %u, %u mips, format %u, flags %#x",
                (int)d.Dimension, d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, (unsigned)d.Format,
                (unsigned)d.Flags);
        return E_INVALIDARG;
    }
    if (OwnCap* cap = t_own_cap) {   // srvfix2 S3: a realisation for a raw view, in memory of its own: within the bound
        const uint64_t bytes = (info.SizeInBytes + 4095) & ~4095ull;
        if (!own_cap_take(bytes)) {
            cap->refused = true;
            return E_OUTOFMEMORY;
        }
        cap->taken = bytes;
    }
    host::ID3D12Heap* heap = nullptr;
    uint64_t offset = 0;
    XS_HR(vram::place(d.SampleDesc.Count > 1 ? vram::GPU_MSAA : vram::GPU, info.SizeInBytes, info.Alignment, &r->place,
                      &heap, &offset));
    home::placed_own(r, &d, info.SizeInBytes);   // who still has video memory of its own (census, xs_home.cpp)
    HRESULT hr;
    const bool depth = d.Flags & host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (r->initial & kInitialIsLayout) {
        // The title named a layout (enhanced barriers): the host resource starts in the same one. Buffers have none.
        uint8_t code = r->initial & 0x7F;
        host::D3D12_BARRIER_LAYOUT layout = !texture || code == kInitialUndefined ? host::D3D12_BARRIER_LAYOUT_UNDEFINED
                                                                                  : host_layout((D3D12_BARRIER_LAYOUT)code);
        if (d.Flags & host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
            layout = depth_layout(layout);
        }
        host::D3D12_RESOURCE_DESC1 d1{};
        memcpy(&d1, &d, sizeof d);
        // Created into a local and published after its castable bit (AUDIT-fable integ79 N1): a view made on another
        // thread (xs_texture.cpp texture_view) that sees r->h must also see kResourceCastable, or it installs a null
        // R9G9B9E5 view that stays until the title rewrites the descriptor. (InterlockedOr is a full barrier.)
        host::ID3D12Resource* h = nullptr;
        hr = g_host.device->CreatePlacedResource2(heap, offset, &d1, layout, target ? clear : nullptr, ncasts,
                                                  ncasts ? casts : nullptr, __uuidof(host::ID3D12Resource), (void**)&h);
        if (SUCCEEDED(hr) && ncasts) mark_castable(r);
        r->h = h;
        XS_PROBE("resource: CreatePlacedResource2", offset, hr);
        if (SUCCEEDED(hr) && texture && target && layout != host::D3D12_BARRIER_LAYOUT_UNDEFINED) {
            target_initialize(r->h, true, layout, host::D3D12_RESOURCE_STATE_COMMON, depth);
        }
    } else {
        host::D3D12_RESOURCE_STATES state = (host::D3D12_RESOURCE_STATES)(g_initial_states[r->initial].load() - 1);
        hr = g_host.device->CreatePlacedResource(heap, offset, &d, state, target ? clear : nullptr,
                                                 __uuidof(host::ID3D12Resource), (void**)&r->h);
        XS_PROBE("resource: CreatePlacedResource", offset, hr);
        if (SUCCEEDED(hr) && texture && target) {
            target_initialize(r->h, false, host::D3D12_BARRIER_LAYOUT_UNDEFINED, state, depth);
        }
    }
    if (FAILED(hr)) {
        xl::log("d3d12_xs: placed host resource not made (%#lx): dimension %d, %llu x %u, format %u, initial %#x", hr,
                (int)d.Dimension, d.Width, d.Height, (unsigned)d.Format, (unsigned)r->initial);
        vram::release(r->place);
        r->place = {};
    } else if (texture && (d.Flags & (host::D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                       host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                       host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
        counters.placed_target_bytes += uint64_t(r->place.size4k) << 12;
    }
    return hr;
}

// A buffer at a title address inside a pinned pool IS that memory on the GPU: a range of the pool's host buffer
// (xs_mem.cpp); in page-mapped memory a range of the buffer over the home its pages are stored in (xs_paged.cpp: the
// region is held, so that its record stays while the buffer names it). `wait`: a creation call waits (bounded) for a
// pool or a home whose heap is still being opened.
static std::atomic<uint64_t> g_buffers_outside_pools, g_buffers_paged;
static bool attach_to_pool(Resource* r, bool wait) {
    const Region* g = mem::pinned_region(r->address, r->width, wait, true);
    if (!g) {
        return false;
    }
    r->h = g->buffer;
    const bool paged = g->kind == kRegionPaged;
    if (paged) {
        g_buffers_paged++;   // paged::wait took the hold and the reference under its lock
    } else {
        r->h->AddRef();
    }
    r->region = region_index(g);
    // Where it starts in the host buffer and whether it holds the region, kept in the record (xs.h range_set): a held
    // paged region's base and offset do not change; a pool's region may be gone and its slot reused while r lives.
    range_set(r, r->address - g->base + g->buffer_offset, paged);
    mem::rows[mem::R_BUFFER_RANGES].make((int64_t)r->width);
    return true;
}
static void buffer_outside_pools(Resource* r, const char* what) {
    g_buffers_outside_pools++;
    mem::unresolved(r->address, mem::U_PLACED);
    static std::atomic<long> said;
    if (said.fetch_add(1) < 12) {
        xl_mem_info info{};
        const bool title = xl_mem_query((const void*)(uintptr_t)r->address, &info);
        xl::log("d3d12_xs mem: %s buffer at %#llx (%llu bytes) lies in no pinned pool (%s): no host buffer yet", what,
                r->address, (uint64_t)r->width, title ? xl_mem_class_name(info.cls) : "not title memory");
    }
}

// A census at failed placement only. Count physically consecutive spans in title address order,
// including chunk-backed pages with no GPU home. A hole separates runs and has its own count.
// Fable audit NITs (2026-12-03): at most 64 lines (all counted: placed_census_log), each with its first 16 runs as
// home:first page index+pages, and the time since process start. The first view of each of the 64 (and the kinds of
// view that found no host buffer there) is noted on the failure paths only (placed_census_view), never on a hot path,
// and reported by placed_census_log with the other counters.
struct PlacedCensus {
    uint64_t address, bytes;
    uint64_t created_ms;                  // since process start
    std::atomic<uint64_t> first_view_ms;  // since process start; 0: no view seen yet
    std::atomic<uint32_t> kinds;          // kCensus* bits of the views/binds that found no host buffer here
    std::atomic<bool> ready;              // written (each entry is published by itself: no thread waits for another)
};
static constexpr uint32_t kCensusLines = 64;
static PlacedCensus g_census[kCensusLines];
static std::atomic<uint64_t> g_census_total;       // every unbacked placed buffer, also past the 64 lines
static std::atomic<uint64_t> g_census_lo{~0ull}, g_census_hi;   // bounds of the 64: a quick no on the failure paths
static uint64_t process_ms() {
    static const uint64_t start = [] {
        FILETIME c, e, k, u;
        GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
        return ((uint64_t)c.dwHighDateTime << 32 | c.dwLowDateTime) / 10000;
    }();
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return ((uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime) / 10000 - start;
}
static const char* const kCensusKindNames[] = {"srv", "uav", "cbv", "raw-view", "root-bind"};

void placed_census_view(uint64_t address, uint32_t kind) {
    if (address < g_census_lo.load(std::memory_order_relaxed) || address >= g_census_hi.load(std::memory_order_relaxed))
        return;
    const uint32_t n = (uint32_t)(std::min)(g_census_total.load(std::memory_order_relaxed), (uint64_t)kCensusLines);
    for (uint32_t i = 0; i < n; ++i) {
        PlacedCensus& c = g_census[i];
        if (!c.ready.load(std::memory_order_acquire) || address - c.address >= c.bytes) continue;
        // (a plain load first: the bit is usually set already, and a locked OR on every view would make the census line
        // a shared write between threads; physgroup audit NIT)
        if (c.kinds.load(std::memory_order_relaxed) & kind) continue;
        if (!(c.kinds.fetch_or(kind, std::memory_order_relaxed) & kCensusAnyView)) {
            c.first_view_ms.store(process_ms(), std::memory_order_relaxed);   // the first view of any kind
        }
    }
}

void placed_census_log() {
    const uint64_t total = g_census_total.load();
    const uint32_t n = (uint32_t)(std::min)(total, (uint64_t)kCensusLines);
    if (!total) return;
    xl::log("d3d12_xs mem: unbacked placed buffers: %llu (lines for the first %u)", total, n);
    for (uint32_t i = 0; i < n; ++i) {
        const PlacedCensus& c = g_census[i];
        if (!c.ready.load(std::memory_order_acquire)) continue;   // (still being written by its thread)
        const uint32_t kinds = c.kinds.load(std::memory_order_relaxed);
        char names[64];
        size_t used = 0;
        names[0] = 0;
        for (uint32_t k = 0; k < ARRAYSIZE(kCensusKindNames); ++k) {
            if (kinds & (1u << k)) {
                const int w = snprintf(names + used, sizeof names - used, "%s%s", used ? "," : "", kCensusKindNames[k]);
                if (w > 0) used = (std::min)(used + (size_t)w, sizeof names - 1);
            }
        }
        const uint64_t first = c.first_view_ms.load(std::memory_order_relaxed);
        if (first) {
            xl::log("d3d12_xs mem: unbacked placed buffer #%u %#llx bytes %llu created at %.3f s, first view %+.3f s later, "
                    "kinds %s", i, c.address, c.bytes, c.created_ms / 1e3,
                    (double)((int64_t)first - (int64_t)c.created_ms) / 1e3, names);
        } else {
            xl::log("d3d12_xs mem: unbacked placed buffer #%u %#llx bytes %llu created at %.3f s, no view or bind seen",
                    i, c.address, c.bytes, c.created_ms / 1e3);
        }
    }
}

static void log_placed_buffer_runs(uint64_t address, uint64_t bytes) {
    const uint64_t number = g_census_total.fetch_add(1, std::memory_order_relaxed);
    if (number >= kCensusLines) return;   // counted; the 64 lines are written
    const uint64_t created = process_ms();
    constexpr uint64_t page = 65536;
    xl_mem_info first{};
    const bool title = xl_mem_query((const void*)(uintptr_t)address, &first);
    const uintptr_t base = (uintptr_t)first.range_base;
    const uint64_t available = title && address >= base && address - base < first.range_size
                                   ? first.range_size - (address - base) : 0;
    const uint64_t span = std::min<uint64_t>(bytes, available);
    uint64_t runs = 0, holes = 0, first_break = 0;
    const char* reason = nullptr;
    xl_mem_info previous{};
    bool mapped_before = false;
    uint64_t offset = 0;
    // The first 16 runs: home, first page index, pages (a page's index: its number >> 4 less 0x1000).
    struct RunNote { uint32_t home, page, pages; };
    RunNote notes[16];
    uint32_t noted = 0;
    while (offset < span) {
        xl_mem_info current{};
        const uint64_t at = address + offset;
        const bool mapped = xl_mem_query((const void*)(uintptr_t)at, &current) &&
                            current.range_id == first.range_id && current.section &&
                            (current.state == XL_MEM_AT_PAGE || current.state == XL_MEM_AT_ALIAS);
        const bool same_home = mapped_before && current.home == previous.home && current.section == previous.section;
        const bool consecutive = same_home && current.section_offset - current.page_offset ==
                                                  previous.section_offset - previous.page_offset + page;
        const char* gap = nullptr;
        if (!mapped) {
            ++holes;
            gap = "unmapped";
        } else if (!consecutive) {
            ++runs;
            if (offset) gap = !mapped_before ? "after-hole" : same_home ? "offset" : "home";
            if (noted < ARRAYSIZE(notes)) notes[noted++] = {current.home, current.page, 1};
        } else if (noted && noted == runs) {
            notes[noted - 1].pages++;   // a further page of the last noted run (one step per 64 KiB page)
        }
        if (gap && !reason) {
            first_break = offset;
            reason = gap;
        }
        previous = current;
        mapped_before = mapped;
        offset += std::min<uint64_t>(span - offset, page - (at & (page - 1)));
    }
    if (span < bytes && !reason) {
        first_break = span;
        reason = "range-end";
    }
    xl_mem_info after{};
    const bool stable = title && xl_mem_query((const void*)(uintptr_t)address, &after) &&
                        after.range_id == first.range_id && after.range_changes == first.range_changes;
    char list[16 * 28 + 16];
    size_t used = 0;
    list[0] = 0;
    for (uint32_t i = 0; i < noted; ++i) {
        const int w = snprintf(list + used, sizeof list - used, "%s%u:%u+%u", i ? " " : "", notes[i].home, notes[i].page,
                               notes[i].pages);
        if (w > 0) used = (std::min)(used + (size_t)w, sizeof list - 1);
    }
    xl::log("d3d12_xs mem: unbacked placed buffer #%llu address %#llx bytes %llu runs %llu holes %llu first break %s at +%#llx "
            "range %u revision %llu stable %d created at %.3f s; runs (home:page+pages) %s%s",
            number, address, bytes, runs, holes, reason ? reason : "none", first_break, first.range_id, first.range_changes,
            stable, created / 1e3, noted ? list : "none", runs > noted ? " ..." : "");
    PlacedCensus& c = g_census[number];
    c.address = address;
    c.bytes = bytes;
    c.created_ms = created;
    c.first_view_ms.store(0, std::memory_order_relaxed);
    c.kinds.store(0, std::memory_order_relaxed);
    uint64_t lo = g_census_lo.load(), hi = g_census_hi.load();
    while (address < lo && !g_census_lo.compare_exchange_weak(lo, address)) {
    }
    while (address + bytes > hi && !g_census_hi.compare_exchange_weak(hi, address + bytes)) {
    }
    c.ready.store(true, std::memory_order_release);   // (no spin for the entries before it: physgroup audit NIT)
}

// The address of a committed GPU resource. On the console it is memory, taken by the driver from XMemAlloc, which is
// the title's own allocator when the title exports one; this title watches those requests (it gives its two
// presented textures a budget of 82 MiB and stops when the driver has not used it up to the last 2 MiB). So with a
// title allocator the request is made as the driver makes it: allocator id D3D, object type 4, the size the
// console's layout gives (xg_xs), 2 MiB pages for presented textures (the title's callback tells them by that), 64
// KiB pages otherwise. The memory is the title's address for the resource and is not touched by us: the texels are
// on the host. Without a title allocator (our test title) the address is a reserved one that faults when touched.
static std::atomic<uint64_t> g_title_resource_bytes;
static bool title_allocates() {
    static bool hooks = GetProcAddress(GetModuleHandleW(nullptr), "__XMemAllocationHooks__") != nullptr;
    return hooks;
}
static uint64_t title_memory_attributes(uint8_t heap_type) {
    return MAKE_XALLOC_ATTRIBUTES(eXALLOCAllocatorId_D3D, 4, XALLOC_MEMTYPE_GRAPHICS_WRITECOMBINE,
                                  heap_type == kHeapTitle2M ? XALLOC_PAGESIZE_2MB : XALLOC_PAGESIZE_64KB,
                                  heap_type == kHeapTitle2M ? 21 : XALLOC_ALIGNMENT_64K, 0);
}
static uint64_t title_memory_for(Resource* r, const D3D12_RESOURCE_DESC* desc, bool display, uint64_t* title_bytes) {
    uint64_t size = 0, alignment = 0;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        size = desc->Width;
    } else if (!xg_layout(desc, &size, &alignment)) {
        size = (uint64_t)r->place.size4k * 4096;   // the host's size: a guess when the layout library is missing
    }
    r->heap_type = display ? kHeapTitle2M : kHeapTitle64K;
    uint64_t attributes = title_memory_attributes(r->heap_type);
    void* memory = XMemAlloc(size, attributes);
    static std::atomic<long> said;
    if (said.fetch_add(1) < 16 || !memory) {
        xl::log("d3d12_xs: resource memory from the title: XMemAlloc(%llu bytes = %.2f MiB as the console lays it out, "
                "alignment %llu, attributes %#llx) -> %p",
                size, size / 1048576.0, alignment, attributes, memory);
    }
    if (memory) {
        g_title_resource_bytes += size;
        counters.title_resource_bytes += size;
        r->region = 0;
        *title_bytes = size;
    }
    return (uint64_t)(uintptr_t)memory;
}

// Offline correlation of a CPU address with the lifetime and console footprint of placed graphics objects.
static void resource_history(const char* action, const Resource* r, const D3D12_RESOURCE_DESC* desc = nullptr) {
    if (!g_dred_markers) return;
    static const bool enabled = GetEnvironmentVariableW(L"XL_D3D_RESOURCE_HISTORY", nullptr, 0) != 0;
    if (!enabled) return;
    uint64_t bytes = 0, alignment = 0;
    if (desc) {
        if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) bytes = desc->Width;
        else if (!xg_layout(desc, &bytes, &alignment)) bytes = 0;
    }
    xl_mem_info m{};
    xl_mem_query(reinterpret_cast<void*>(r->address), &m);
    xl::log("d3d12_xs resource history %s object %p title %#llx bytes %llu dimension %u flags %#x home %u page %u",
            action, r, r->address, bytes, unsigned(r->dimension), r->flags, m.home, m.page);
}

HRESULT resource_create_committed(const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heap_flags,
                                  const D3D12_RESOURCE_DESC* desc,
                                  uint8_t initial, const D3D12_CLEAR_VALUE* clear, REFIID iid, void** out) {
    if (!heap || !desc) {
        return E_INVALIDARG;
    }
    Resource* r = record_new(desc);
    if (!r) {
        return E_OUTOFMEMORY;
    }
    r->heap_type = heap->Type;
    HRESULT hr;
    bool buffer = desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    if (buffer && (heap->Type == D3D12_HEAP_TYPE_UPLOAD || heap->Type == D3D12_HEAP_TYPE_READBACK)) {
        // A range of the buffer that spans a CPU-visible block: no host object of its own, and its address is the
        // CPU address of its bytes, as on the console.
        host::ID3D12Heap* host_heap;
        uint64_t offset;
        hr = vram::place(heap->Type == D3D12_HEAP_TYPE_UPLOAD ? vram::UPLOAD : vram::READBACK, desc->Width, 4096,
                         &r->place, &host_heap, &offset);
        if (SUCCEEDED(hr)) {
            void* mapped;
            uint32_t region = 0;
            vram::block_buffer(r->place, &r->h, &mapped, &region);
            r->region = region;
            r->address = (uint64_t)(uintptr_t)mapped;
        }
    } else if (buffer && title_allocates() && [&] {
                   uint64_t title_bytes = 0;
                   r->address = title_memory_for(r, desc, (heap_flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) != 0, &title_bytes);
                   if (r->address && attach_to_pool(r, true)) {
                       r->heap_type = kHeapTitlePool;   // the title's memory for it is in a pool: that is the buffer
                       return true;
                   }
                   // Not in a pool: the title's memory stays its address (asked once, as the console's driver
                   // asks), the bytes are a host buffer of ours below.
                   return false;
               }()) {
        hr = S_OK;
    } else {
        static_assert(sizeof(D3D12_CLEAR_VALUE) == sizeof(host::D3D12_CLEAR_VALUE));
        r->initial = initial;
        const bool asked = r->address != 0;   // a buffer whose title memory was asked for above
        hr = place_on_gpu(r, (const host::D3D12_CLEAR_VALUE*)clear);
        if (FAILED(hr) && asked) {
            XMemFree((void*)(uintptr_t)r->address, title_memory_attributes(r->heap_type));
            counters.title_resource_bytes -= desc->Width;
        }
        if (SUCCEEDED(hr)) {
            uint64_t bytes = (uint64_t)r->place.size4k * 4096;
            uint64_t title_bytes = 0;
            if (!asked) {
                r->address = title_allocates()
                                 ? title_memory_for(r, desc, (heap_flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) != 0, &title_bytes)
                                 : 0;
            }
            if (!r->address) {
                r->heap_type = heap->Type;
                r->address = gpu_only_address_take(bytes);
            } else if (!buffer) {
                texture_target_placed(r);   // a committed texture in the title's memory: raw views there show it
            }
            if (buffer) {
                mem::rows[mem::R_HOST_BUFFERS].make((int64_t)bytes);
                Region region;
                region.base = r->address;
                region.size = desc->Width;
                region.host_gpu = r->h->GetGPUVirtualAddress();
                region.buffer = r->h;
                region.owner = r;
                r->region = region_add(region);
            }
        }
    }
    if (FAILED(hr)) {
        counters.alive[K_Resource]--;
        counters.resource_record_bytes -= sizeof(Resource);
        mem::rows[mem::R_RECORDS].drop(sizeof(Resource));
        pool_delete(r);
        return hr;
    }
    resource_history("create", r, desc);
    if (!out) {
        r->m_pFunction->Release(r);
        return S_FALSE;
    }
    hr = r->m_pFunction->QueryInterface(r, iid, out);
    r->m_pFunction->Release(r);
    return hr;
}

// A resource at an address of the title's own memory. Only the record is made here: the host object follows at the
// first use (resource_realize), because the title places far more than a frame touches.
HRESULT resource_create_placed(uint64_t address, const D3D12_RESOURCE_DESC* desc, uint8_t initial, REFIID iid,
                               void** out) {
    if (!desc) {
        return E_INVALIDARG;
    }
    Resource* r = record_new(desc);
    if (!r) {
        return E_OUTOFMEMORY;
    }
    r->address = address;
    r->heap_type = 0;
    r->initial = initial;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (attach_to_pool(r, true)) {
            r->heap_type = kHeapPool;
        } else {
            buffer_outside_pools(r, "placed");
            log_placed_buffer_runs(r->address, r->width);
        }
    } else if (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        texture_target_placed(r);   // raw views of this address show its host texture, never an upload
    }
    static std::atomic<long> said;
    if (said.fetch_add(1) < 24) {
        xl::log("d3d12_xs: placed resource at title address %#llx: dimension %d, %llu x %u x %u, %u mips, format %u, "
                "flags %#x, initial %s %#x (a record; the host object follows at first use)",
                address, (int)desc->Dimension, desc->Width, desc->Height, desc->DepthOrArraySize, desc->MipLevels,
                (unsigned)desc->Format, (unsigned)desc->Flags, initial & kInitialIsLayout ? "layout" : "state index",
                initial & 0x7F);
    }
    resource_history("create", r, desc);
    if (!out) {
        r->m_pFunction->Release(r);
        return S_FALSE;
    }
    HRESULT hr = r->m_pFunction->QueryInterface(r, iid, out);
    r->m_pFunction->Release(r);
    return hr;
}

// srvfix: one realisation per record, striped by record (below); held only while a record has no host object.
static SRWLOCK& realize_stripe(const Resource* r) {
    static SRWLOCK stripes[16] = {};
    return stripes[(reinterpret_cast<uintptr_t>(r) >> 6) & 15];
}
HRESULT resource_realize(Resource* r) {
    if (r->h) {
        return S_OK;
    }
    // Buffers are ranges of the host buffer over the pool that holds their address (a pool opened late is found
    // here); buffers elsewhere (page-mapped ranges) have none yet. Placed textures the GPU does not write have none
    // either: their bytes are the title's, shown through the texture path (xs.h, placed_cpu_texture); an empty host
    // texture of their own was what the green video frames sampled (README "Open", 2026-11-30).
    if (placed_cpu_texture(r)) {
        return E_NOTIMPL;
    }
    if (r->dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (r->heap_type == 0 && attach_to_pool(r, true)) {
            r->heap_type = kHeapPool;
            return S_OK;
        }
        return E_NOTIMPL;
    }
    // srvfix: one realisation per record. A raw SRV of a target's address (xs_texture.cpp texture_target_realize) may now
    // realise the target on the thread that writes the view while the title's own first view of it, or a recording thread,
    // realises it on another: the second one finds the first one's host object (else two host textures, one leaked and
    // the views split between them). Striped by record; held only while a record has no host object.
    SRWLOCK& stripe = realize_stripe(r);
    AcquireSRWLockExclusive(&stripe);
    const HRESULT hr = r->h ? S_OK : place_on_gpu(r, nullptr);
    ReleaseSRWLockExclusive(&stripe);
    return hr;
}

// srvfix2 (audit S3, N2, N4): a realisation for a raw view (xs_texture.cpp texture_target_realize; the caller holds a
// reference on r). Over the tile arena as any realisation; in memory of its own only within XL_VIEW_TARGET_OWN_MB (live
// bytes, given back when the record ends). `made`: this call made the host object (another thread's realisation is not
// counted as one for a view). A failure or a refusal is remembered on the record (kResourceViewFailed).
HRESULT resource_realize_for_view(Resource* r, bool* made, uint64_t* own_bytes) {
    *made = false;
    *own_bytes = 0;
    if (r->h) return S_OK;
    if (placed_cpu_texture(r) || r->dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return E_NOTIMPL;
    OwnCap cap;
    SRWLOCK& stripe = realize_stripe(r);
    AcquireSRWLockExclusive(&stripe);
    HRESULT hr = S_OK;
    if (!r->h) {
        t_own_cap = &cap;
        hr = place_on_gpu(r, nullptr);
        t_own_cap = nullptr;
        if (SUCCEEDED(hr) && r->h) {
            *made = true;
            if (cap.taken) {
                const uint64_t placed = uint64_t(r->place.size4k) << 12;   // (what resource_destroy gives back)
                if (placed != cap.taken) g_view_own_live.fetch_add(placed - cap.taken, std::memory_order_relaxed);
                InterlockedOr((volatile LONG*)&r->flags, (LONG)kResourceViewOwn);
                *own_bytes = placed;
            }
        } else {
            if (cap.taken) g_view_own_live.fetch_sub(cap.taken, std::memory_order_relaxed);
            if (cap.refused) g_view_own_refused.fetch_add(1, std::memory_order_relaxed);
            InterlockedOr((volatile LONG*)&r->flags, (LONG)kResourceViewFailed);
            if (SUCCEEDED(hr)) hr = E_FAIL;
        }
    }
    ReleaseSRWLockExclusive(&stripe);
    return hr;
}
ViewOwnStats resource_view_own_stats() {
    return {g_view_own_live.load(std::memory_order_relaxed), g_view_own_peak.load(std::memory_order_relaxed), view_own_cap(),
            g_view_own_refused.load(std::memory_order_relaxed)};
}

// srvfix2 S2: the host format of the texture realisation makes for r (host_desc_of), and whether it is made castable
// (castable_formats, only when the title named a layout: place_on_gpu and home::target_realize alike).
bool target_view_format_ok(const Resource* r, host::DXGI_FORMAT view) {
    if (view == host::DXGI_FORMAT_UNKNOWN) return false;
    if (host::ID3D12Resource* h = r->h) {
        const host::DXGI_FORMAT own = h->GetDesc().Format;
        return view == own || texture_same_family(view, own) ||
               ((r->flags & kResourceCastable) && xs_cast::castable_view((unsigned)view, (unsigned)own));
    }
    host::D3D12_RESOURCE_DESC d;
    host_desc_of(r, &d);
    if (view == d.Format || texture_same_family(view, d.Format)) return true;
    if (!(r->initial & kInitialIsLayout) || !xs_cast::castable_view((unsigned)view, (unsigned)d.Format)) return false;
    host::DXGI_FORMAT casts[4];
    const uint32_t n = castable_formats(&d, casts);
    for (uint32_t i = 0; i < n; i++)
        if (casts[i] == view) return true;
    return false;
}

// A placed CPU-filled texture is about to be written by the GPU (a copy or resolve destination): from now on it is
// GPU-written for good. Its record's complete host texture moves to it (no second VRAM copy, its slots keep showing
// the same object), or it gets one of its own, starting in COMMON (the title's barriers before this point named a
// resource without a host object and were left out; the copy promotes COMMON to COPY_DEST); then its address shows
// it (texture_target_placed) and the records of its description there end. Once per resource, under one lock of its
// own (two lists may record a copy into it at once). Counted in the texture path (placed_cpu_then_gpu).
bool resource_gpu_written(Resource* r) {
    if (!placed_cpu_texture(r)) {
        return r->h || SUCCEEDED(resource_realize(r));
    }
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    if (r->flags & kResourceGpuWritten) {   // another thread converted it meanwhile
        ReleaseSRWLockExclusive(&lock);
        return r->h != nullptr;
    }
    D3D12_RESOURCE_DESC d;
    desc_of(r, &d);
    HRESULT hr = S_OK;
    if (!texture_placed_take(r, &d)) {
        r->initial = initial_from_state(D3D12_RESOURCE_STATE_COMMON);
        hr = place_on_gpu(r, nullptr);
    }
    if (SUCCEEDED(hr)) {
        resource_history("gpu-target", r, &d);
        texture_placed_gpu_written(r, &d);
    } else {
        static std::atomic<long> said;
        if (said.fetch_add(1) < 8) {
            xl::log("d3d12_xs: a placed texture at %#llx turned GPU-written but got no host texture (%#lx): its copies "
                    "are left out", r->address, hr);
        }
    }
    // Published last (a full barrier): a thread that sees the bit sees the host texture and the target entry.
    InterlockedOr((volatile LONG*)&r->flags, (LONG)kResourceGpuWritten);
    ReleaseSRWLockExclusive(&lock);
    return r->h != nullptr;
}

static void resource_destroy(Resource* r) {
    resource_history("destroy", r);
    twin_gone(r);   // a depth resource's twins (xs_twin.cpp): behind the GPU, like its own host object
    if ((r->flags & kResourceViewOwn) && r->place.valid())   // srvfix2 S3: realised for a raw view in memory of its own
        g_view_own_live.fetch_sub(uint64_t(r->place.size4k) << 12, std::memory_order_relaxed);
    home::target_gone(r);   // a target over the tile arena: its host texture and tiles go three presents later
    bool cpu_visible = r->heap_type == D3D12_HEAP_TYPE_UPLOAD || r->heap_type == D3D12_HEAP_TYPE_READBACK;
    if (r->dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        (r->heap_type == 0 || r->heap_type == kHeapTitle64K || r->heap_type == kHeapTitle2M)) {
        texture_target_gone(r);
    }
    mem::rows[mem::R_RECORDS].drop(sizeof(Resource));
    if (resource_in_pool(r)) {
        // A range of a pool's buffer: our reference on it goes; a paged region it holds is let go (only one it holds:
        // the slot r->region names may be another region's by now when it was a pool's, audit pagemap #2).
        if (range_holds_paged(r)) {
            paged::region_unhold(r->region);
        }
        r->place = {};
        r->h->Release();
        mem::rows[mem::R_BUFFER_RANGES].drop((int64_t)r->width);
        if (r->heap_type == kHeapTitlePool) {
            counters.title_resource_bytes -= r->width;
            XMemFree((void*)(uintptr_t)r->address, title_memory_attributes(kHeapTitle64K));
        }
    } else if (!cpu_visible) {
        if (r->place.valid() && r->dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            (r->flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
            counters.placed_target_bytes -= uint64_t(r->place.size4k) << 12;
        }
        if (r->region) {
            const Region* g = region_at(r->region);
            if (g && g->owner == r) {
                region_remove(r->region);
                mem::rows[mem::R_HOST_BUFFERS].drop((int64_t)r->place.size4k * 4096);
            }
        }
        const uint64_t placed_bytes = (uint64_t)r->place.size4k * 4096;
        if (r->heap_type == kHeapTitle64K || r->heap_type == kHeapTitle2M) {
            // What was asked of the title for it: the console's size again (the record does not keep it).
            D3D12_RESOURCE_DESC desc;
            desc_of(r, &desc);
            uint64_t size = desc.Width, alignment = 0;
            if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && !xg_layout(&desc, &size, &alignment)) {
                size = placed_bytes;
            }
            counters.title_resource_bytes -= size;
            XMemFree((void*)(uintptr_t)r->address, title_memory_attributes(r->heap_type));
        } else if (r->heap_type != 0) {
            gpu_only_address_give(r->address, placed_bytes);
        }
        if (r->h) {
            host_object_gone(r->h, r->place);   // with its video memory, when no list can name it any more
            r->place = {};
        }
    }
    vram::release(r->place);
    counters.resource_record_bytes -= sizeof(Resource);
    pool_delete(r);
}

static HRESULT D3DAPI resource_map(ID3D12Resource* resource, UINT, const D3D12_RANGE*, void** data) {
    Resource* r = static_cast<Resource*>(resource);
    if (r->heap_type == D3D12_HEAP_TYPE_UPLOAD || r->heap_type == D3D12_HEAP_TYPE_READBACK || r->heap_type == 0 ||
        resource_in_pool(r)) {
        if (data) {
            *data = (void*)(uintptr_t)r->address;
        }
        return S_OK;
    }
    static std::atomic<long> said;
    if (said.fetch_add(1) < 8) {
        xl::log("TODO d3d12_xs: Map of a GPU-only resource (dimension %d, heap type %d): the console lets the CPU see "
                "every resource; here its texels are on the host only",
                (int)r->dimension, (int)r->heap_type);
    }
    if (r->heap_type == kHeapTitle64K || r->heap_type == kHeapTitle2M) {
        if (data) {
            *data = (void*)(uintptr_t)r->address;   // the title's own memory for it: readable, but not what the GPU has
        }
        return S_OK;
    }
    return E_NOTIMPL;
}
static void D3DAPI resource_unmap(ID3D12Resource* resource, UINT, const D3D12_RANGE* written) {
    const Resource* r = static_cast<const Resource*>(resource);
    if ((!written || written->Begin < written->End) && placed_cpu_texture(r)) {
        texture_placed_wrote(r);
    }
}
static void D3DAPI resource_get_desc(ID3D12Resource* resource, D3D12_RESOURCE_DESC* desc) {
    desc_of(static_cast<Resource*>(resource), desc);
}
static D3D12_GPU_VIRTUAL_ADDRESS D3DAPI resource_address(ID3D12Resource* resource) {
    return static_cast<Resource*>(resource)->address;
}
static HRESULT D3DAPI resource_heap_properties(ID3D12Resource* resource, D3D12_HEAP_PROPERTIES* properties,
                                               D3D12_HEAP_FLAGS* flags) {
    Resource* r = static_cast<Resource*>(resource);
    if (properties) {
        *properties = {};
        properties->Type = r->heap_type == D3D12_HEAP_TYPE_UPLOAD || r->heap_type == D3D12_HEAP_TYPE_READBACK
                               ? (D3D12_HEAP_TYPE)r->heap_type
                               : D3D12_HEAP_TYPE_DEFAULT;
    }
    if (flags) {
        *flags = D3D12_HEAP_FLAG_NONE;
    }
    return S_OK;
}
static D3D12_RESOURCE_DESC D3DAPI resource_placement_desc(ID3D12Resource* resource) {
    D3D12_RESOURCE_DESC desc;
    desc_of(static_cast<Resource*>(resource), &desc);
    return desc;
}

// ---------------------------------------------------------------------------------------------------------------
// Descriptor heaps
// ---------------------------------------------------------------------------------------------------------------
static DescriptorHeap* g_heaps[4096];
static uint16_t g_heap_of_page[65536];   // by handle >> 16: the heaps' memory lies below 4 GiB
static SRWLOCK g_heap_lock = SRWLOCK_INIT;
static uint32_t g_heap_incarnation;

std::atomic<uint64_t> g_descriptors_beyond_host;
DescriptorHeap* heap_of(uint64_t handle) {
    return handle >> 32 ? nullptr : g_heaps[g_heap_of_page[handle >> 16]];
}
DescriptorHeap* heap_by_slot(uint16_t slot) { return slot < 4096 ? g_heaps[slot] : nullptr; }
// Shared, and re-entrant on one thread (a source's own words are resolved under it, which may take it again): an SRW
// lock taken shared twice by one thread deadlocks behind a waiting writer (a heap being made or destroyed).
static thread_local uint32_t t_heap_lock_depth;
DescriptorHeap* lock_descriptor_source(uint16_t slot) {
    if (!t_heap_lock_depth++) AcquireSRWLockShared(&g_heap_lock);
    return heap_by_slot(slot);
}
void unlock_descriptor_source() {
    if (!--t_heap_lock_depth) ReleaseSRWLockShared(&g_heap_lock);
}

static void* low_memory(size_t bytes) {
    typedef PVOID(WINAPI * Alloc2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    static Alloc2 alloc2 = (Alloc2)GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2");
    if (!alloc2) {
        return nullptr;
    }
    MEM_ADDRESS_REQUIREMENTS where{};
    where.LowestStartingAddress = (PVOID)0x10000000;
    where.HighestEndingAddress = (PVOID)0xFFFFFFFFull;
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &where;
    return alloc2(GetCurrentProcess(), nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &parameter, 1);
}

// A heap's memory comes from where the console's driver takes it: XMemAlloc, which is the title's own allocator when
// the title exports one. This title does, and it decides where its descriptor heaps lie: before CreateDescriptorHeap
// it tells its allocator "the request of usage 4 with exactly this size gets this address" and afterwards checks that
// the heap starts there. So the request is made as the driver makes it: allocator id D3D (128), object type 4 (the
// driver's number for graphics memory of heaps and resources), 64 KiB pages and alignment, a 32-bit address, exactly
// count x entry size bytes. Memory that is not below 4 GiB or not on a 64 KiB boundary cannot serve (handles are 32
// bits; one table entry per 64 KiB finds the heap) and goes back; then, and without a title allocator, the memory
// is ours.
static uint8_t* heap_memory(uint32_t bytes, bool visible, uint64_t* attributes) {
    *attributes = 0;
    // Cacheable also for shader-visible heaps (the console makes those write-combined because its GPU reads them): here
    // the host GPU reads the host heap and never this memory, and the layer reads the title's words of the entries a
    // table is bound at (descriptor_sync, xs_device.cpp), which in write-combined memory (possibly the video-memory pool)
    // would be uncached reads. The title only writes and copies here: cacheable costs it nothing.
    (void)visible;
    const uint64_t a = MAKE_XALLOC_ATTRIBUTES(eXALLOCAllocatorId_D3D, 4, XALLOC_MEMTYPE_GRAPHICS_CACHEABLE,
                                              XALLOC_PAGESIZE_64KB, XALLOC_ALIGNMENT_64K, 1);
    uint8_t* memory = (uint8_t*)XMemAlloc(bytes, a);
    bool usable = memory && !((uintptr_t)memory >> 32) && !((uintptr_t)memory & 0xFFFF);
    static std::atomic<long> said;
    if (said.fetch_add(1) < 12) {
        xl::log("d3d12_xs: descriptor heap memory: XMemAlloc(%u bytes, attributes %#llx) -> %p%s", bytes, a, memory,
                usable ? "" : memory ? " (not below 4 GiB on a 64 KiB boundary: given back, our own memory is used)"
                                     : " (nothing: our own memory is used)");
    }
    if (memory && !usable) {
        XMemFree(memory, a);
        memory = nullptr;
    }
    if (memory) {
        *attributes = a;
        counters.title_heap_bytes += bytes;
    }
    return memory;
}

// Shader-visible heaps start with a null descriptor (a default sampler) in every entry: translated shaders now run,
// and a table or heap index the title never wrote must read zeros, not whatever the host heap's memory held (an
// uninitialised descriptor can fault the GPU). Once per heap, at creation: 1,000,000 entries are 245 copies of 4096.
static void heap_fill_null(DescriptorHeap* heap, host::D3D12_DESCRIPTOR_HEAP_TYPE type) {
    static SRWLOCK lock = SRWLOCK_INIT;
    static host::ID3D12DescriptorHeap* nulls[2];
    const UINT chunk = 4096;
    const int which = type == host::D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    AcquireSRWLockExclusive(&lock);
    if (!nulls[which]) {
        host::D3D12_DESCRIPTOR_HEAP_DESC d{};
        d.Type = type;
        d.NumDescriptors = chunk;
        if (SUCCEEDED(g_host.device->CreateDescriptorHeap(&d, __uuidof(host::ID3D12DescriptorHeap), (void**)&nulls[which]))) {
            const SIZE_T start = nulls[which]->GetCPUDescriptorHandleForHeapStart().ptr;
            const UINT step = g_host.increment[type];
            if (g_dred_markers && !which)
                dred::register_range(start, chunk, step);
            for (UINT i = 0; i < chunk; i++) {
                host::D3D12_CPU_DESCRIPTOR_HANDLE slot{start + (SIZE_T)i * step};
                if (which) {
                    host::D3D12_SAMPLER_DESC s{};
                    s.Filter = host::D3D12_FILTER_MIN_MAG_MIP_POINT;
                    s.AddressU = s.AddressV = s.AddressW = host::D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                    s.MaxLOD = 1000.0f;
                    s.ComparisonFunc = host::D3D12_COMPARISON_FUNC_NEVER;
                    g_host_samplers.fetch_add(1, std::memory_order_relaxed);
                    g_host.device->CreateSampler(&s, slot);
                } else {
                    host::D3D12_SHADER_RESOURCE_VIEW_DESC v{};
                    v.Format = host::DXGI_FORMAT_R32_UINT;
                    v.ViewDimension = host::D3D12_SRV_DIMENSION_TEXTURE2D;
                    v.Shader4ComponentMapping = 0x1688;
                    v.Texture2D.MipLevels = 1;
                    g_host.device->CreateShaderResourceView(nullptr, &v, slot);
                    if (g_dred_markers) {
                        dred::write(slot, nullptr, &v);
                    }
                }
            }
        }
    }
    host::ID3D12DescriptorHeap* source = nulls[which];
    ReleaseSRWLockExclusive(&lock);
    if (!source) {
        return;
    }
    const host::D3D12_CPU_DESCRIPTOR_HANDLE from = source->GetCPUDescriptorHandleForHeapStart();
    // Tier 1 requires even the unused positions of a bound sampler window to be initialized.
    const UINT visible = heap->null_first || heap->immediate_first ? heap->host_total : heap->host_count;
    for (unsigned w = 0; w < heap->window_count; ++w) {   // every host window of the heap (xs_windows.cpp)
        const SIZE_T base = heap->win[w].cpu;
        for (UINT at = 0; at < visible; at += chunk) {
            const UINT n = visible - at < chunk ? visible - at : chunk;
            g_host.device->CopyDescriptorsSimple(n, {base + (SIZE_T)at * heap->host_increment}, from, type);
            if (g_dred_markers && type == host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                dred::copy(n, {base + (SIZE_T)at * heap->host_increment}, from, g_host.increment[0]);
            }
        }
    }
    for (UINT at = 0; heap->mirror && at < heap->mirror_count; at += chunk) {
        const UINT n = heap->mirror_count - at < chunk ? heap->mirror_count - at : chunk;
        if (heap->mirror) {
            g_host.device->CopyDescriptorsSimple(n, {heap->mirror_cpu + (SIZE_T)at * heap->host_increment}, from, type);
            if (g_dred_markers && type == host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                dred::copy(n, {heap->mirror_cpu + (SIZE_T)at * heap->host_increment}, from, g_host.increment[0]);
            }
        }
    }
}

DescriptorHeap* immediate_default_heap() {
    // The layer owns this heap for the process lifetime so closed lists can be
    // submitted again. It needs no title shadow, descriptor tags or slot.
    static DescriptorHeap heap{};
    static const bool ready = [] {
        const auto type = host::D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        const host::D3D12_DESCRIPTOR_HEAP_DESC desc{type, 1 + immediate_heap_entries(),
                                                   host::D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        const HRESULT hr = g_host.device->CreateDescriptorHeap(&desc, __uuidof(host::ID3D12DescriptorHeap), (void**)&heap.h);
        if (FAILED(hr)) {
            xl::log("d3d12_xs: immediate sampler fallback heap creation failed (%#lx)", hr);
            return false;
        }
        heap.immediate_first = 1;
        heap.host_total = desc.NumDescriptors;
        heap.host_increment = g_host.increment[type];
        heap.host_cpu = heap.h->GetCPUDescriptorHandleForHeapStart().ptr;
        heap.host_gpu = heap.h->GetGPUDescriptorHandleForHeapStart().ptr;
        heap.win[0] = {heap.h, heap.host_cpu, heap.host_gpu, heap.host_total, UINT32_MAX, nullptr};
        heap.window_count = 1;
        heap_fill_null(&heap, type);
        immediate_heap(&heap, true);
        xl::log("d3d12_xs: process-owned immediate sampler heap, %u descriptor bytes",
                heap.host_total * heap.host_increment);
        return true;
    }();
    return ready ? &heap : nullptr;
}

// Root views at title addresses that no host buffer covers yet (TODO: the unified memory work) point here: a
// host buffer of zeros for reads (constant and shader resource views) and one for writes (unordered access views),
// 8 MiB each, so that a root descriptor of a translated shader is never unset. Made when the device starts (mem::start),
// held for the process's life, counted in the ledger row zero_buffers (layer-owned: before, they were made at the first
// unbacked bind, outside every row, and showed only as 16-18 MiB of process commit in the middle of a run).
uint64_t zero_buffer_address(bool writable) {
    static host::ID3D12Resource* buffers[2];
    static INIT_ONCE once[2] = {INIT_ONCE_STATIC_INIT, INIT_ONCE_STATIC_INIT};
    InitOnceExecuteOnce(
        &once[writable], [](PINIT_ONCE, PVOID which, PVOID*) -> BOOL {
            const int w = (int)(uintptr_t)which;
            host::D3D12_HEAP_PROPERTIES heap{};
            heap.Type = host::D3D12_HEAP_TYPE_DEFAULT;
            host::D3D12_RESOURCE_DESC d{};
            d.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Width = 8 << 20;
            d.Height = d.DepthOrArraySize = d.MipLevels = 1;
            d.SampleDesc.Count = 1;
            d.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            d.Flags = w ? host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : host::D3D12_RESOURCE_FLAG_NONE;
            HRESULT hr = g_host.device->CreateCommittedResource(&heap, host::D3D12_HEAP_FLAG_NONE, &d,
                                                                host::D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                __uuidof(host::ID3D12Resource), (void**)&buffers[w]);
            if (SUCCEEDED(hr)) {
                mem::rows[mem::R_ZERO_BUFFERS].make((int64_t)d.Width);   // the layer's own, for the process's life
            }
            xl::log("d3d12_xs: zero buffer for %s root views at unbacked title addresses: %#lx",
                    w ? "unordered access" : "constant and shader resource", hr);
            return TRUE;
        },
        (PVOID)(uintptr_t)writable, nullptr);
    return buffers[writable] ? buffers[writable]->GetGPUVirtualAddress() : 0;
}

HRESULT descriptor_heap_create(const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out) {
    if (!desc || !out) {
        return E_INVALIDARG;
    }
    // The header fixes what the title's code believes an entry of each type is.
    static const uint32_t stride[5] = {D3D12XBOX_DESCRIPTOR_SHADER_RESOURCE_VIEW_SIZE_IN_BYTES,
                                       D3D12XBOX_DESCRIPTOR_SAMPLER_STATE_SIZE_IN_BYTES,
                                       D3D12XBOX_DESCRIPTOR_RENDER_TARGET_VIEW_SIZE_IN_BYTES,
                                       D3D12XBOX_DESCRIPTOR_DEPTH_STENCIL_VIEW_SIZE_IN_BYTES,
                                       D3D12XBOX_DESCRIPTOR_SAMPLER_STATE_SIZE_IN_BYTES};
    if ((unsigned)desc->Type > 4) {
        return E_INVALIDARG;
    }
    DescriptorHeap* heap = pool_new<DescriptorHeap>();
    object_init(heap, &descriptor_heap_table, K_DescriptorHeap);
    heap->desc = *desc;
    heap->count = desc->NumDescriptors;
    uint32_t bytes = stride[desc->Type];
    heap->shadow_bytes = (uint32_t)(((uint64_t)heap->count * bytes + 65535) & ~65535ull);
    if (bytes == 112) {
        heap->pre_shift = 4;
        heap->multiplier = 0x24924925;   // exact floor(x / 7) for x below 2^30
    } else {
        heap->pre_shift = bytes == 16 ? 3 : bytes == 32 ? 4 : 6;   // then times 2^31 >> 32: one more halving
        heap->multiplier = 0x80000000u;
    }
    bool sampler = desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
                   desc->Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER_UNBOUNDED;
    bool visible = desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    host::D3D12_DESCRIPTOR_HEAP_DESC host_desc{};
    host_desc.Type = sampler ? host::D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : (host::D3D12_DESCRIPTOR_HEAP_TYPE)desc->Type;
    host_desc.NumDescriptors = heap->count;
    host_desc.Flags = visible ? host::D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : host::D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (sampler && visible && heap->count > 2048) {
        xl::log("TODO d3d12_xs: shader-visible sampler heap of %u entries; the host's hold 2048 (deduplicate samplers "
                "into one host heap)",
                heap->count);
        host_desc.NumDescriptors = 2048;
    }
    if (sampler && visible && heap->count + immediate_heap_entries() <= 2048) {
        host_desc.NumDescriptors = heap->count + immediate_heap_entries();   // the private immediate-sampler window on top
    }
    const bool views = visible && !sampler;
    if (views) {
        host_desc.NumDescriptors = heap->count + kNullEntries + raw_window::slots;
    }
    // XL_TEST_CPU_HOST_ENTRIES=<entries> (tests only: xstest --desc outside sets it): a CPU-only view heap of more entries
    // gets a host heap of that many; its entries beyond are counted and never written, the path a visible sampler heap of
    // more than 2048 entries takes, so that an identity copy from them fails without a writer in the way (AUDIT-fable-4 S1).
    if (!visible && desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        static const uint32_t cpu_host_entries = [] {
            wchar_t v[16];
            return GetEnvironmentVariableW(L"XL_TEST_CPU_HOST_ENTRIES", v, 16) ? (uint32_t)_wtoi(v) : 0u;
        }();
        if (cpu_host_entries && host_desc.NumDescriptors > cpu_host_entries) host_desc.NumDescriptors = cpu_host_entries;
    }
    // XL_DESCRIPTOR_HOST_LIMIT=<entries> (tests): the host's limit for a visible view heap as this driver has it
    // (1,000,000), on a device that allows more (WARP), so that the windows and the ring are tested there too.
    static const uint32_t forced_limit = [] {
        wchar_t v[16];
        return GetEnvironmentVariableW(L"XL_DESCRIPTOR_HOST_LIMIT", v, 16) ? (uint32_t)_wtoi(v) : 0u;
    }();
    HRESULT hr = views && forced_limit && host_desc.NumDescriptors > forced_limit
                     ? E_INVALIDARG
                     : g_host.device->CreateDescriptorHeap(&host_desc, __uuidof(host::ID3D12DescriptorHeap), (void**)&heap->h);
    if (FAILED(hr) && views && host_desc.NumDescriptors > 1000000) {
        // The host has a limit for shader-visible heaps (this driver: 1,000,000; 1,048,576 is refused too) and the
        // title's heap is larger (1,245,184 entries here). The host heap gets what the host allows; the entries beyond
        // are served by the bind ring (below; README "The bind ring").
        for (UINT limit : {1048576u, 1000000u}) {
            if (forced_limit && limit > forced_limit) continue;
            host_desc.NumDescriptors = limit;
            hr = g_host.device->CreateDescriptorHeap(&host_desc, __uuidof(host::ID3D12DescriptorHeap), (void**)&heap->h);
            if (SUCCEEDED(hr)) {
                xl::log("d3d12_xs: the title's shader-visible heap has %u entries, the host allows %u", heap->count, limit);
                break;
            }
        }
    }
    heap->host_total = host_desc.NumDescriptors;
    heap->host_count = host_desc.NumDescriptors;
    if (sampler && visible && host_desc.NumDescriptors == heap->count + immediate_heap_entries()) {
        heap->host_count = heap->count;   // the title's entries; the private tail follows (immediate_first)
        heap->immediate_first = heap->count;
    }
    if (views && SUCCEEDED(hr)) {
        heap->null_first = heap->host_total - kNullEntries - raw_window::slots;
        heap->host_count = heap->null_first < heap->count ? heap->null_first : heap->count;
    }
    heap->mirror_count = heap->host_count;
    const bool beyond = SUCCEEDED(hr) && views && heap->host_count < heap->count;   // windows or the ring, below
    if (beyond) {
        heap->mirror_count = heap->count;
        heap->mirror_lock = SRWLOCK_INIT;
    }
    if (SUCCEEDED(hr)) {
        heap->shadow = heap_memory(heap->count * bytes, visible, &heap->memory_attributes);
        if (!heap->shadow) {
            heap->shadow = (uint8_t*)low_memory(heap->shadow_bytes);
        }
        if (!heap->shadow) {
            xl::log("d3d12_xs: no memory below 4 GiB for a descriptor heap of %u bytes", heap->shadow_bytes);
            hr = E_OUTOFMEMORY;
        }
    }
    if (FAILED(hr)) {
        xl::log("d3d12_xs: descriptor heap type %d with %u entries (flags %#x) not made: %#lx", (int)desc->Type,
                desc->NumDescriptors, (unsigned)desc->Flags, hr);
        if (heap->h) {
            heap->h->Release();
        }
        ring_destroy(heap);
        counters.alive[K_DescriptorHeap]--;
        pool_delete(heap);
        return hr;
    }
    heap->host_increment = g_host.increment[host_desc.Type];
    heap->host_cpu = heap->h->GetCPUDescriptorHandleForHeapStart().ptr;
    if (visible) {
        host::D3D12_DESCRIPTOR_HEAP_DESC mirror_desc = host_desc;
        mirror_desc.Flags = host::D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        mirror_desc.NumDescriptors = heap->mirror_count;
        if (SUCCEEDED(g_host.device->CreateDescriptorHeap(&mirror_desc, __uuidof(host::ID3D12DescriptorHeap),
                                                          (void**)&heap->mirror))) {
            heap->mirror_cpu = heap->mirror->GetCPUDescriptorHandleForHeapStart().ptr;
            counters.mirror_descriptors += heap->mirror_count;
        }
    }
    if (g_dred_markers && host_desc.Type == host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        dred::register_range(heap->host_cpu, host_desc.NumDescriptors, heap->host_increment);
        if (heap->mirror)
            dred::register_range(heap->mirror_cpu, heap->mirror_count, heap->host_increment);
    }
    heap->host_gpu = visible ? heap->h->GetGPUDescriptorHandleForHeapStart().ptr : 0;
    if (heap->host_gpu) {
        counters.shader_visible_descriptor_bytes += uint64_t(heap->host_total) * heap->host_increment;
    }
    // Window 0 = `h` with its entries [0, host_count) at their own index; a heap larger than the host's gets its windows
    // (xs_windows.cpp, README "Heap windows") or, with XL_DESCRIPTOR_WINDOWS=1 or when they cannot be made, today's ring.
    heap->win[0] = {heap->h, heap->host_cpu, heap->host_gpu, heap->host_count, UINT32_MAX, nullptr};
    heap->window_count = 1;
    if (beyond && !windows_create(heap, host_desc)) {
        // The bind ring (xs_ring.cpp): the top of the host heap below the null block. The title's long-lived views lie
        // below 400,000 and keep their index (ResourceDescriptorHeap[i] of heap-indexing programs reads them there);
        // its descriptor ring runs from there to the end and is copied at each bind. XL_DESCRIPTOR_RING=<entries>
        // (0 disables ring copies for the exhaustion control in xstest --ring).
        static const uint32_t ring = [] {
            wchar_t v[16];
            // The 200-second prologue held at most 151,296 entries across all queues.
            // Three 64K blocks leave 30% headroom and keep more title entries at their own indices.
            return GetEnvironmentVariableW(L"XL_DESCRIPTOR_RING", v, 16) ? (uint32_t)_wtoi(v) : 196608u;
        }();
        const uint32_t size = ring > heap->null_first / 2 ? heap->null_first / 2 & ~4095u : ring & ~4095u;
        if (size && ring_create(heap, size)) {
            heap->ring_size = size;
            heap->ring_first = heap->null_first - size;
            heap->host_count = heap->ring_first;
        }
        heap->win[0].gap_begin = heap->host_count;
        heap->win[0].ring = heap->ring;
        xl::log("d3d12_xs: descriptor heap of %u entries on a host heap of %u: entries 0..%u at their own index, tables "
                "reaching beyond copied into a bind ring of %u entries at host entries %u.., %u null entries at %u..",
                heap->count, heap->host_total, heap->host_count - 1, heap->ring_size, heap->ring_first, kNullEntries,
                heap->null_first);
    }
    if (visible && (host_desc.Type == host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
                    host_desc.Type == host::D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
        heap_fill_null(heap, host_desc.Type);
    }
    if (heap->immediate_first) {
        immediate_heap(heap, true);   // the occupied slots published so far
    }
    if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        // the stencil-less marks of its entries (d16s8_dsv_mark): one bit each, zero = unmarked
        const size_t words = (size_t(heap->count) + 63) / 64;
        heap->stencilless = new (std::nothrow) std::atomic<uint64_t>[words]();
        if (heap->stencilless) {
            mem::rows[mem::R_TABLES].grow((int64_t)(words * sizeof(uint64_t)));
        }
    }
    AcquireSRWLockExclusive(&g_heap_lock);
    uint16_t slot = 1;
    while (slot < 4096 && g_heaps[slot]) {
        slot++;
    }
    g_heaps[slot] = heap;
    heap->slot = slot;
    heap->tag_incarnation = ++g_heap_incarnation;
    static const bool tags = [] {   // XL_DESCRIPTOR_SYNC=0: no identities, no syncs (the A/B control)
        wchar_t v[4];
        return !(GetEnvironmentVariableW(L"XL_DESCRIPTOR_SYNC", v, 4) && v[0] == L'0');
    }();
    if (tags && desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && slot < 4096) {
        const size_t generations = (size_t(heap->count) * sizeof(uint32_t) + 7) & ~size_t(7);
        const size_t float_bytes = view_plane_bytes(heap->count);
        const size_t formats_at = generations + cbv_cache_bytes(heap->count) + float_bytes;
        const size_t bytes = formats_at + volume_format_bytes(heap->count);
        heap->tag_gen = (uint32_t*)VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (heap->tag_gen) {
            heap->float_views = reinterpret_cast<std::atomic<uint64_t>*>((char*)heap->tag_gen + formats_at - float_bytes);
            heap->volume_formats = reinterpret_cast<std::atomic<uint64_t>*>((char*)heap->tag_gen + formats_at);
            heap->cbv_cache = reinterpret_cast<CbvCacheSlot*>((char*)heap->tag_gen + generations);
            mem::rows[mem::R_TABLES].grow((int64_t)bytes);
        }
    }
    for (uint64_t page = (uint64_t)(uintptr_t)heap->shadow >> 16;
         page < ((uint64_t)(uintptr_t)heap->shadow + heap->shadow_bytes) >> 16; page++) {
        g_heap_of_page[page] = slot;
    }
    ReleaseSRWLockExclusive(&g_heap_lock);
    counters.descriptors += heap->count;
    counters.descriptor_shadow_bytes += heap->shadow_bytes;
    hr = heap->m_pFunction->QueryInterface(heap, iid, out);
    heap->m_pFunction->Release(heap);
    return hr;
}

static void descriptor_heap_destroy(DescriptorHeap* heap) {
    // A target heap going away counts as a write of its views: a list cut afterwards must not copy descriptors out
    // of released host memory (it refuses as R_TARGETS instead). AUDIT2-fable F1.
    if (heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
        g_target_views_written.fetch_add(1);
    AcquireSRWLockExclusive(&g_heap_lock);
    uint16_t slot = g_heap_of_page[(uint64_t)(uintptr_t)heap->shadow >> 16];
    for (uint64_t page = (uint64_t)(uintptr_t)heap->shadow >> 16;
         page < ((uint64_t)(uintptr_t)heap->shadow + heap->shadow_bytes) >> 16; page++) {
        g_heap_of_page[page] = 0;
    }
    g_heaps[slot] = nullptr;
    ReleaseSRWLockExclusive(&g_heap_lock);
    alias_forget(heap);
    buffer_memo_forget(heap);
    uav_ranges_forget(heap);
    if (g_dred_markers)
        dred::forget(heap);
    if (heap->immediate_first) {
        immediate_heap(heap, false);
    }
    counters.descriptors -= heap->count;
    counters.descriptor_shadow_bytes -= heap->shadow_bytes;
    if (heap->host_gpu) {
        counters.shader_visible_descriptor_bytes -= uint64_t(heap->host_total) * heap->host_increment;
    }
    if (heap->memory_attributes) {
        counters.title_heap_bytes -= (uint64_t)heap->count * (heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? 112
                                                               : heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV ? 128
                                                               : heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ? 32 : 16);
        XMemFree(heap->shadow, heap->memory_attributes);
    } else {
        VirtualFree(heap->shadow, 0, MEM_RELEASE);
    }
    if (heap->mirror) {
        heap->mirror->Release();
        counters.mirror_descriptors -= heap->mirror_count;
    }
    ring_destroy(heap);
    if (heap->tag_gen) {
        VirtualFree(heap->tag_gen, 0, MEM_RELEASE);
        const size_t generations = (size_t(heap->count) * sizeof(uint32_t) + 7) & ~size_t(7);
        mem::rows[mem::R_TABLES].grow(-int64_t(generations + cbv_cache_bytes(heap->count) + view_plane_bytes(heap->count) +
                                             volume_format_bytes(heap->count)));
    }
    if (heap->texture_of) {
        texture_heap_gone(heap);   // no slot of the texture path names this heap any more
        VirtualFree(heap->texture_of, 0, MEM_RELEASE);
        // xs_texture.cpp: every entry, and the bind frames of each 4,096 behind them (one allocation)
        mem::rows[mem::R_TABLES].grow(-(int64_t)sizeof(uint32_t) * (heap->mirror_count + (heap->mirror_count >> 12) + 1));
    }
    windows_destroy(heap);   // (after ring_destroy: the rings' copies live in the windows)
    if (heap->stencilless) {
        d16s8_dsv_heap_gone(heap);
        const size_t words = (size_t(heap->count) + 63) / 64;
        delete[] heap->stencilless;
        mem::rows[mem::R_TABLES].grow(-(int64_t)(words * sizeof(uint64_t)));
    }
    heap->h->Release();
    pool_delete(heap);
}

static void D3DAPI descriptor_heap_desc(ID3D12DescriptorHeap* heap, D3D12_DESCRIPTOR_HEAP_DESC* desc) {
    *desc = static_cast<DescriptorHeap*>(heap)->desc;
}
static D3D12_CPU_DESCRIPTOR_HANDLE D3DAPI descriptor_heap_cpu(ID3D12DescriptorHeap* heap) {
    return {(SIZE_T)static_cast<DescriptorHeap*>(heap)->shadow};
}
static D3D12_GPU_DESCRIPTOR_HANDLE D3DAPI descriptor_heap_gpu(ID3D12DescriptorHeap* heap) {
    return {(UINT64)(uintptr_t)static_cast<DescriptorHeap*>(heap)->shadow};
}

// ---------------------------------------------------------------------------------------------------------------
// Fences: the host's.
// ---------------------------------------------------------------------------------------------------------------
HRESULT fence_create(UINT64 initial, D3D12_FENCE_FLAGS flags, REFIID iid, void** out) {
    if (!out) {
        return E_INVALIDARG;
    }
    host::ID3D12Fence* h = nullptr;
    XS_HR(g_host.device->CreateFence(initial, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&h));
    Fence* fence = pool_new<Fence>();
    object_init(fence, &fence_table, K_Fence);
    fence->h = h;
    fence->flags = flags;
    if (trace_sync_left() > 0) {
        xl::log("d3d12_xs sync: CreateFence(%llu, flags %#x) -> %p", initial, (unsigned)flags, fence);
    }
    HRESULT hr = fence->m_pFunction->QueryInterface(fence, iid, out);
    fence->m_pFunction->Release(fence);
    return hr;
}
// A fence whose address the title has (GetGpuAddressX) has its value in memory too; see xs_sync.cpp.
static UINT64 D3DAPI fence_completed(ID3D12Fence* fence) { return sync_fence_completed(static_cast<Fence*>(fence)); }
static HRESULT D3DAPI fence_event(ID3D12Fence* fence, UINT64 value, HANDLE event) {
    return sync_fence_event(static_cast<Fence*>(fence), value, event);
}
static HRESULT D3DAPI fence_signal(ID3D12Fence* fence, UINT64 value) {
    if (trace_sync_left() > 0) {
        xl::log("d3d12_xs sync: CPU Signal(fence %p, %llu) from %p", fence, value, _ReturnAddress());
    }
    return sync_fence_signal(static_cast<Fence*>(fence), value);
}
static D3D12_FENCE_FLAGS D3DAPI fence_flags(ID3D12Fence1* fence) { return static_cast<Fence*>(fence)->flags; }

// ---------------------------------------------------------------------------------------------------------------
// Root signatures and pipelines
// ---------------------------------------------------------------------------------------------------------------
// Identical root signatures share one host signature (deduplication): the title makes the same blob many times (one
// per pipeline group); the host one is derived, serialised and created once per distinct blob. Entries live for the
// process (a hundred or so) and hold one reference on the host signature each; every console object holds another.
namespace {
struct RootIntern {
    host::ID3D12RootSignature* h;
    uint64_t host_key;
    uint64_t static_uav_tables, static_view_tables;
    uint32_t pc_flags;
    uint16_t verdict, static_samplers;
    const uint32_t* table_span;
    std::atomic<uint32_t>* read_span;
    uint32_t params;
    uint8_t layout_params, param_kind[64], param_values[64];
    uint8_t sampler_param, global_param, class_param;
    uint8_t far_param[64];   // (translator 132: RootSignature::far_param)
};
// The entries each table of the title's signature declares (RootSignature::table_span): read from the title's own blob
// with the host's deserializer, once per distinct signature.
static std::atomic<uint64_t> g_root_tables_unbounded, g_root_tables_long;
static void root_table_spans(const void* blob, SIZE_T size, RootIntern* r) {
    if (!g_host.create_versioned_deserializer) {
        return;
    }
    host::ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    const host::D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
    if (FAILED(g_host.create_versioned_deserializer(blob, size, __uuidof(host::ID3D12VersionedRootSignatureDeserializer),
                                                     (void**)&d)) ||
        FAILED(d->GetRootSignatureDescAtVersion(host::D3D_ROOT_SIGNATURE_VERSION_1_1, &desc)) || !desc) {
        if (d) {
            d->Release();
        }
        return;
    }
    const UINT n = desc->Desc_1_1.NumParameters;
    uint32_t* spans = n ? new uint32_t[n]() : nullptr;
    for (UINT i = 0; i < n; i++) {
        const host::D3D12_ROOT_PARAMETER1& p = desc->Desc_1_1.pParameters[i];
        if (p.ParameterType != host::D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            continue;
        }
        uint64_t at = 0, end = 0;
        bool static_uavs = i < 64 && p.DescriptorTable.NumDescriptorRanges != 0;
        bool static_views = static_uavs;
        for (UINT k = 0; k < p.DescriptorTable.NumDescriptorRanges; k++) {
            const host::D3D12_DESCRIPTOR_RANGE1& g = p.DescriptorTable.pDescriptorRanges[k];
            if (g.OffsetInDescriptorsFromTableStart != 0xFFFFFFFFu) {   // D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                at = g.OffsetInDescriptorsFromTableStart;
            }
            static_views &= at == end && !(g.Flags & host::D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE);
            static_uavs &= at == end && g.RangeType == host::D3D12_DESCRIPTOR_RANGE_TYPE_UAV &&
                           !(g.Flags & host::D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE);
            if (g.NumDescriptors == 0xFFFFFFFFu) {
                end = ~0u;
                static_uavs = false;
                break;
            }
            at += g.NumDescriptors;
            end = at > end ? at : end;
        }
        spans[i] = end > 0xFFFFFFFEull ? ~0u : (uint32_t)end;
        if (static_views && end && end < 4097) r->static_view_tables |= 1ull << i;
        if (static_uavs && end && end < 4097) r->static_uav_tables |= 1ull << i;
        g_root_tables_unbounded += spans[i] == ~0u;
        g_root_tables_long += spans[i] != ~0u && spans[i] > 256;
    }
    d->Release();
    r->table_span = spans;
    r->read_span = n ? new std::atomic<uint32_t>[n]() : nullptr;
    r->params = n;
    mem::rows[mem::R_TABLES].grow((int64_t)(sizeof(uint32_t) * 2 * n));   // interned: kept with the signature
}
SRWLOCK g_root_intern_lock = SRWLOCK_INIT;
std::unordered_map<uint64_t, RootIntern>* g_root_intern;
std::atomic<uint64_t> g_roots_made, g_roots_distinct, g_roots_with_samplers, g_roots_primed;
// The order in which host root signatures with static samplers were made (a running hash): the NVIDIA driver hands
// out static sampler slots in that order, and a pipeline loaded from a library or a cached blob keeps the slots of
// the process that compiled it (xs_pcache.cpp, pcache_probe sampler). Folded into the signature's host_key, so that a
// cached pipeline is only ever found under the same slots.
uint64_t g_sampler_sequence;
}  // namespace

void root_signature_log() {
    xl::log("d3d12_xs root signatures: %llu made by the title, %llu distinct (one host signature each; %llu made first "
            "from the journal), %llu of those with static samplers (made in the order %016llx)",
            g_roots_made.load(), g_roots_distinct.load(), (unsigned long long)g_roots_primed.load(),
            g_roots_with_samplers.load(), (unsigned long long)g_sampler_sequence);
}

static std::atomic<bool> g_roots_index_heap;
bool root_signatures_index_heap() { return g_roots_index_heap.load(std::memory_order_relaxed); }

// Interns one title blob: the host signature for it, made the first time (derived, serialised, created), and the
// journal's ROOT record (the title's blob, in the order the title made them). `key` gets the intern key.
static HRESULT root_intern(const void* blob, SIZE_T size, RootIntern* out, uint64_t* key_out, uint32_t* flags_out) {
    const void* whole = blob;
    const SIZE_T whole_size = size;
    const uint32_t console_flags = root_blob_strip(blob, &size);
    uint64_t key = 0xcbf29ce484222325ull;
    for (SIZE_T i = 0; i < size; i++) {
        key = (key ^ ((const uint8_t*)blob)[i]) * 0x100000001b3ull;
    }
    key ^= console_flags;
    *key_out = key;
    *flags_out = console_flags;
    RootIntern r{};
    AcquireSRWLockExclusive(&g_root_intern_lock);   // held while deriving: at start-up only, a hundred times
    if (!g_root_intern) {
        g_root_intern = new std::unordered_map<uint64_t, RootIntern>();
    }
    auto found = g_root_intern->find(key);
    HRESULT hr = S_OK;
    if (found != g_root_intern->end()) {
        r = found->second;
    } else {
        // The host's root signature is the DERIVED one (xs.h, RootSignature): read back from the host's blob our
        // serialiser made for the title, registers and spaces set by the binding rule, serialised again.
        uint32_t samplers = 0;
        memset(r.far_param, 0xFF, sizeof r.far_param);
        r.h = (host::ID3D12RootSignature*)xsb::derive_root_signature(
            g_host.device, (void*)g_host.serialize_versioned, (void*)g_host.create_versioned_deserializer, blob, size,
            key, &r.pc_flags, &r.verdict, &r.host_key, &samplers, &r.sampler_param, &r.global_param, &r.class_param,
            r.far_param);
        if (!r.h) {
            r.global_param = r.sampler_param = r.class_param = 0xFF;
            memset(r.far_param, 0xFF, sizeof r.far_param);
        }
        root_far_signature(r.far_param);   // (counted: signatures with and without far parameters)
        r.static_samplers = (uint16_t)samplers;
        root_table_spans(blob, size, &r);
        root_layout(blob, size, &r.layout_params, r.param_kind, r.param_values);
        if (!r.h) {
            // Without a derived one the plain one (pipelines with it stay stand-ins, lists can still bind it).
            hr = g_host.device->CreateRootSignature(0, blob, size, __uuidof(host::ID3D12RootSignature), (void**)&r.h);
            xl::log("d3d12_xs: no derived root signature (%s); the plain one: %#lx", xsb::verdict_text(r.verdict), hr);
        }
        if (SUCCEEDED(hr) && r.static_samplers) {
            g_sampler_sequence = pcache::hash64(r.host_key ? &r.host_key : &key, 8, g_sampler_sequence ^ 0x5A5A);
            r.host_key = pcache::hash64(&g_sampler_sequence, 8, r.host_key);
        }
        if (SUCCEEDED(hr)) {
            (*g_root_intern)[key] = r;   // the table's reference
            g_roots_distinct++;
            g_roots_with_samplers += r.static_samplers != 0;
            // The journal: in creation order (the host's static-sampler slots follow it); a copy of the blob, once.
            const void* parts[1] = {whole};
            const size_t sizes[1] = {whole_size};
            pcache::journal_add(pcache::kRecordRoot, pcache::root_key(key), parts, sizes, 1);
            static std::atomic<long> said;
            if (said.fetch_add(1) < 4) {
                xl::log("d3d12_xs: root signature (%zu bytes, flags %#x, console flags %#x, %u static samplers): host one "
                        "derived by the binding rule",
                        size, r.pc_flags, console_flags, r.static_samplers);
            }
        }
    }
    if (SUCCEEDED(hr)) {
        r.h->AddRef();   // the caller's reference
    }
    ReleaseSRWLockExclusive(&g_root_intern_lock);
    if (FAILED(hr)) {
        xl::log("d3d12_xs: root signature of %zu bytes (first words %08x %08x) not taken by the host: %#lx", size,
                size >= 4 ? *(const UINT*)blob : 0, size >= 8 ? ((const UINT*)blob)[1] : 0, hr);
    }
    *out = r;
    return hr;
}

// The journal's root signatures first, in its order, before the title's first: the static-sampler sequence (and with
// it every cached pipeline's name) is then the same at every start and in the warm-up (xs_pcache.cpp).
void root_signatures_prime() {
    static std::once_flag once;
    std::call_once(once, [] {
        // README "#887": host samplers written before the journal's root signatures are made (whether the driver's
        // static-sampler slots could depend on them: the warm-up writes none before)
        const uint64_t samplers_before = g_host_samplers.load();
        g_roots_primed = pcache::journal_prime_roots([](const void* blob, size_t size) {
            RootIntern r{};
            uint64_t key = 0;
            uint32_t flags = 0;
            if (SUCCEEDED(root_intern(blob, size, &r, &key, &flags))) r.h->Release();   // the table keeps its own
        });
        xl::log("d3d12_xs root signatures: %llu primed from the journal after %llu host samplers had been written "
                "(%llu while priming)", (unsigned long long)g_roots_primed.load(), (unsigned long long)samplers_before,
                (unsigned long long)(g_host_samplers.load() - samplers_before));
    });
}

HRESULT root_signature_create(const void* blob, SIZE_T size, REFIID iid, void** out) {
    if (!out) {
        return E_INVALIDARG;
    }
    root_signatures_prime();
    g_roots_made++;
    RootIntern r{};
    uint64_t key = 0;
    uint32_t console_flags = 0;
    HRESULT hr = root_intern(blob, size, &r, &key, &console_flags);
    if (FAILED(hr)) {
        return hr;
    }
    RootSignature* signature = pool_new<RootSignature>();
    object_init(signature, &root_signature_table, K_RootSignature);
    signature->h = r.h;
    signature->console_flags = console_flags;
    signature->pc_flags = r.pc_flags;
    if (r.pc_flags & 0x400) {   // D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
        g_roots_index_heap.store(true, std::memory_order_relaxed);
    }
    signature->verdict = r.verdict;
    signature->key = key;
    signature->host_key = r.host_key;
    signature->static_samplers = r.static_samplers;
    signature->sampler_param = r.sampler_param;
    signature->global_param = r.global_param;
    signature->class_param = r.class_param;
    memcpy(signature->far_param, r.far_param, sizeof r.far_param);
    signature->far_mask = 0;
    for (unsigned i = 0; i < 64; ++i)
        if (r.far_param[i] != 0xFF) signature->far_mask |= 1ull << i;
    signature->table_span = r.table_span;
    signature->read_span = r.read_span;
    signature->params = r.params;
    signature->static_view_tables = r.static_view_tables;
    signature->static_uav_tables = r.static_uav_tables;
    signature->layout_params = r.layout_params;
    memcpy(signature->param_kind, r.param_kind, sizeof r.param_kind);
    memcpy(signature->param_values, r.param_values, sizeof r.param_values);
    hr = signature->m_pFunction->QueryInterface(signature, iid, out);
    signature->m_pFunction->Release(signature);
    return hr;
}

// Query heaps: the host's. The console's "no sync" kinds (results written without waiting for the GPU's caches) are
// the plain kinds here, its copy-engine timestamps the copy queue's.
host::D3D12_QUERY_HEAP_TYPE host_query_heap_type(uint32_t type) {
    switch (type) {
    case D3D12XBOX_QUERY_HEAP_TYPE_OCCLUSION_NO_SYNC: return host::D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    case D3D12XBOX_QUERY_HEAP_TYPE_TIMESTAMP_NO_SYNC: return host::D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    case D3D12XBOX_QUERY_HEAP_TYPE_DMA_TIMESTAMP:
    case D3D12XBOX_QUERY_HEAP_TYPE_DMA_TIMESTAMP_NO_SYNC: return host::D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP;
    default: return (host::D3D12_QUERY_HEAP_TYPE)type;
    }
}

HRESULT query_heap_create(const D3D12_QUERY_HEAP_DESC* desc, REFIID iid, void** out) {
    if (!desc) {
        return E_INVALIDARG;
    }
    host::D3D12_QUERY_HEAP_DESC d{};
    d.Type = host_query_heap_type(desc->Type);
    d.Count = desc->Count;
    host::ID3D12QueryHeap* h = nullptr;
    HRESULT hr = g_host.device->CreateQueryHeap(&d, __uuidof(host::ID3D12QueryHeap), (void**)&h);
    static std::atomic<long> said;
    if (said.fetch_add(1) < 8 || FAILED(hr)) {
        xl::log("d3d12_xs: CreateQueryHeap(type %d, %u queries) -> host type %d: %#lx", (int)desc->Type, desc->Count,
                (int)d.Type, hr);
    }
    if (FAILED(hr)) {
        return hr;
    }
    if (!out) {
        h->Release();
        return S_FALSE;
    }
    QueryHeap* heap = pool_new<QueryHeap>();
    object_init(heap, &query_heap_table, K_QueryHeap);
    heap->h = h;
    heap->type = desc->Type;
    heap->count = desc->Count;
    hr = heap->m_pFunction->QueryInterface(heap, iid, out);
    heap->m_pFunction->Release(heap);
    return hr;
}

// Command signatures (what one record of an ExecuteIndirect argument buffer holds): the PC's description. Records
// that carry buffer addresses (vertex/index buffer views, root views) carry TITLE addresses, written by the title
// or by its shaders: the host GPU cannot use those as they are. Such signatures are made, marked, and said.
HRESULT command_signature_create(const D3D12_COMMAND_SIGNATURE_DESC* desc, ID3D12RootSignature* root, REFIID iid,
                                 void** out) {
    if (!desc) {
        return E_INVALIDARG;
    }
    static_assert(sizeof(D3D12_INDIRECT_ARGUMENT_DESC) == sizeof(host::D3D12_INDIRECT_ARGUMENT_DESC));
    static_assert(sizeof(D3D12_COMMAND_SIGNATURE_DESC) == sizeof(host::D3D12_COMMAND_SIGNATURE_DESC));
    bool addresses = false, needs_root = false, console_only = false;
    char kinds[96] = "";
    host::D3D12_INDIRECT_ARGUMENT_DESC arguments[16];
    host::D3D12_COMMAND_SIGNATURE_DESC d;
    memcpy(&d, desc, sizeof d);
    d.pArgumentDescs = arguments;
    console_only = desc->NumArgumentDescs > 16;
    for (UINT i = 0; i < desc->NumArgumentDescs && i < 16; i++) {
        int type = desc->pArgumentDescs[i].Type;
        memcpy(&arguments[i], &desc->pArgumentDescs[i], sizeof arguments[i]);
        // The console's own kinds: its plain dispatch variants are the host's dispatch (three counts, 12 bytes);
        // the others (topology, descriptor table, pipeline per record, padding ...) have no host kind.
        if (type == D3D12XBOX_INDIRECT_ARGUMENT_TYPE_DISPATCHX || type == D3D12XBOX_INDIRECT_ARGUMENT_TYPE_DISPATCH_L2) {
            arguments[i].Type = host::D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        } else if (type >= 100) {
            console_only = true;
        }
        addresses |= type == D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW ||
                     type == D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW ||
                     type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW ||
                     type == D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW ||
                     type == D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW;
        if (root && type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT) {
            const auto* sig = static_cast<RootSignature*>(root);
            const auto& c = arguments[i].Constant;
            if (sig->global_param != 0xff && c.RootParameterIndex >= sig->global_param) return E_INVALIDARG;
        }
        needs_root |= type >= D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT && type <= D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW;
        sprintf_s(kinds + strlen(kinds), 6, " %d", type);
    }
    host::ID3D12CommandSignature* h = nullptr;
    HRESULT hr = console_only ? S_OK
                              : g_host.device->CreateCommandSignature(
                                    &d, root && needs_root ? static_cast<RootSignature*>(root)->h : nullptr,
                                    __uuidof(host::ID3D12CommandSignature), (void**)&h);
    static std::atomic<long> said;
    if (said.fetch_add(1) < 16 || FAILED(hr)) {
        xl::log("d3d12_xs: CreateCommandSignature(stride %u, %u arguments of types%s, root signature %p): %#lx%s%s",
                desc->ByteStride, desc->NumArgumentDescs, kinds, (void*)root, hr,
                addresses ? " (TODO its records carry title addresses)" : "",
                console_only ? " (TODO console-only argument kinds: no host signature, its draws are left out)" : "");
    }
    if (FAILED(hr)) {
        return hr;
    }
    if (!out) {
        if (h) {
            h->Release();
        }
        return S_FALSE;
    }
    CommandSignature* signature = pool_new<CommandSignature>();
    object_init(signature, &command_signature_table, K_CommandSignature);
    signature->h = h;
    signature->stride = desc->ByteStride;
    signature->carries_addresses = addresses;
    for (UINT i = 0; i < desc->NumArgumentDescs && i < 16; i++) {
        const int type = (int)arguments[i].Type;
        // (DISPATCH_MESH draws: the graphics pipeline decides, as for draws)
        signature->dispatch |= type == host::D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ||
                               type == host::D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
    }
    hr = signature->m_pFunction->QueryInterface(signature, iid, out);
    signature->m_pFunction->Release(signature);
    return hr;
}

static void D3DAPI heap_get_desc(ID3D12Heap* heap, D3D12_HEAP_DESC* desc) { *desc = static_cast<Heap*>(heap)->desc; }

// ---------------------------------------------------------------------------------------------------------------
// The end of an object.
// ---------------------------------------------------------------------------------------------------------------
void destroy(IGraphicsUnknown* object) {
    switch (kind_of(object)) {
    case K_Resource: resource_destroy(static_cast<Resource*>(static_cast<ID3D12Resource*>(object))); break;
    case K_DescriptorHeap: descriptor_heap_destroy(static_cast<DescriptorHeap*>(object)); break;
    case K_Fence: {
        Fence* fence = static_cast<Fence*>(object);
        sync_fence_destroy(fence);
        fence->h->Release();
        pool_delete(fence);
        break;
    }
    case K_RootSignature: {
        RootSignature* signature = static_cast<RootSignature*>(object);
        signature->h->Release();
        pool_delete(signature);
        break;
    }
    case K_Pipeline: pipeline_destroy(static_cast<Pipeline*>(object)); break;
    case K_Allocator: {
        Allocator* allocator = static_cast<Allocator*>(object);
        allocator_memory_free(allocator);   // AllocateFromCommandAllocatorX's pages (xs_list.cpp)
        allocator->h->Release();
        pool_delete(allocator);
        break;
    }
    case K_List: {
        List* list = static_cast<List*>(object);
        if (list->allocator && list->allocator->recording == list) {
            list->allocator->recording = nullptr;   // a list released while open frees its allocator on the host too
        }
        if (list->raw_epoch) raw_window::recording_reset(list);   // its raw-window table headers (xs_raw_window.cpp)
        sync_list_reset(list);
        list_forget(list);   // its barrier batch (xs_list.cpp)
        list->h->Release();
        pool_delete(list);
        break;
    }
    case K_Queue: {
        Queue* queue = static_cast<Queue*>(object);
        queue_forget(queue);   // also its own lists (xs_queue.cpp)
        sync_queue_stop(queue);
        queue->h->Release();
        pool_delete(queue);
        break;
    }
    case K_Heap: pool_delete(static_cast<Heap*>(object)); break;
    case K_QueryHeap: {
        QueryHeap* heap = static_cast<QueryHeap*>(object);
        heap->h->Release();
        pool_delete(heap);
        break;
    }
    case K_CommandSignature: {
        CommandSignature* signature = static_cast<CommandSignature*>(object);
        if (signature->h) {
            signature->h->Release();
        }
        pool_delete(signature);
        break;
    }
    case K_Blob: HeapFree(GetProcessHeap(), 0, object); break;
    default: xl::log("d3d12_xs: an object of kind %d ended without a destructor", (int)kind_of(object)); break;
    }
}

void resource_tables_init() {
    XS_TODO_FILL(8, resource_table, D3D12Resource2_Function_Table);
    D3D12Resource_Function_Table& r = resource_table.ParentFunction.ResourceTable;
    XS_SET(8, resource_table, r.Map, resource_map);
    XS_SET(8, resource_table, r.Unmap, resource_unmap);
    XS_SET(8, resource_table, r.GetDesc, resource_get_desc);
    XS_SET(8, resource_table, r.GetGPUVirtualAddress, resource_address);
    XS_SET(8, resource_table, r.GetHeapProperties, resource_heap_properties);
    XS_SET(8, resource_table, r.GetPlacementDescX, resource_placement_desc);

    XS_TODO_FILL(7, descriptor_heap_table, D3D12DescriptorHeap_Function_Table);
    XS_SET(7, descriptor_heap_table, descriptor_heap_table.GetDesc, descriptor_heap_desc);
    XS_SET(7, descriptor_heap_table, descriptor_heap_table.GetCPUDescriptorHandleForHeapStart, descriptor_heap_cpu);
    XS_SET(7, descriptor_heap_table, descriptor_heap_table.GetGPUDescriptorHandleForHeapStart, descriptor_heap_gpu);

    XS_TODO_FILL(6, fence_table, D3D12Fence1_Function_Table);
    XS_SET(6, fence_table, fence_table.FenceFunction.GetCompletedValue, fence_completed);
    XS_SET(6, fence_table, fence_table.FenceFunction.SetEventOnCompletion, fence_event);
    XS_SET(6, fence_table, fence_table.FenceFunction.Signal, fence_signal);
    XS_SET(6, fence_table, fence_table.GetCreationFlags, fence_flags);
    sync_fence_table_init(&fence_table);

    XS_TODO_FILL(9, root_signature_table, D3D12RootSignature_Function_Table);
    XS_TODO_FILL(10, pipeline_table, D3D12PipelineState_Function_Table);
    XS_TODO_FILL(11, heap_table, D3D12Heap_Function_Table);
    XS_TODO_FILL(12, query_heap_table, D3D12QueryHeap_Function_Table);
    XS_TODO_FILL(13, command_signature_table, D3D12CommandSignature_Function_Table);
    heap_table.GetDesc = heap_get_desc;
}

}  // namespace xs
