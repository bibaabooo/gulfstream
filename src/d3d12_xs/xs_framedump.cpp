// d3d12_xs: selected pass statistics and short value series (see xs_framedump.h).
#define NOMINMAX
#include "xs_todo.h"
#include "xs_cost.h"
#include "xs_framedump.h"
#include "xs_framedump_formats.h"
#include "xs_framedump_selection.h"
#include "xs_capture.h"
#include "xs_dred_views.h"
#include "xs_translate.h"
#include "xshader.h"
#include "xl_mem.h"

#include <algorithm>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace xs {
bool gfxpipe_describe(const Pipeline* p, char* text, size_t n, std::vector<xs::Binding>* bindings);   // xs_gfxpipe.cpp
host::DXGI_FORMAT host_format(DXGI_FORMAT format);
void profile_graphics(const Pipeline* p, uint64_t* vs, uint64_t* ps, int* wave);
void D3DAPI dispatch_mesh(ID3D12GraphicsCommandList6* list, UINT x, UINT y, UINT z);

namespace {

bool g_on = false;
uint64_t g_frame = 0, g_frames = 1;   // XL_FRAME_DUMP_COUNT: frames taken apart from g_frame on
wchar_t g_dir[MAX_PATH] = L"C:\\gulfstream-work\\xl-scratch\\pic\\dump";
bool g_each_draw = false;
bool g_uav_snaps = false;
bool g_all_rows = false, g_png = false, g_last_pass = false, g_verbose = false;
// XL_FRAME_DUMP_ROWS_RAW=1: the four sampled rows of a texture snapshot also as <label>.r4 (16-byte header: width,
// rows, DXGI format, bytes per texel; then the rows packed), for a pass-by-pass diff of a target without full readbacks
bool g_rows_raw = false;
// XL_FRAME_DUMP_TARGET_SLOTS=<hex mask> (diagnosis, default all): the render target slots whose snapshots a pass end
// takes (bit i = rt i; the depth view is not affected), so that a full-picture pass-by-pass history of one G-buffer
// target fits the readback budget
uint32_t g_target_slots = ~0u;
dump::Selection* g_selection;
struct ValueSource { uint64_t key; uint32_t root, slot; };
std::vector<ValueSource>* g_value_bindings;
std::vector<uint64_t>* g_value_addresses;
uint64_t g_value_frames = 0;
uint64_t g_capture_frames = 1;
SRWLOCK g_submit = SRWLOCK_INIT; // only used when a recording contains diagnostic copies

uint64_t g_at_ms = 0;       // XL_FRAME_DUMP_SECONDS: time after initialization to start at the next present
std::vector<uint64_t> g_uav_programs;   // XL_FRAME_DUMP_UAV_PROGRAMS: optional comma-separated program hashes
std::vector<uint64_t> g_value_programs; // XL_FRAME_DUMP_VALUE_PROGRAMS: address selectors qualify compute keys
bool g_ei_values = false; // XL_FRAME_DUMP_EI_VALUES=1: read the argument record at the consumer, not a producer
std::atomic<uint64_t> g_ei_value_asks{0}, g_ei_value_records{0};
// XL_FRAME_DUMP_WORDS=<bytes> with XL_FRAME_DUMP_WORDS_PROGRAMS=<hashes> (graphics record, vertex or pixel program, or
// compute key): with XL_FRAME_DUMP_VERBOSE, the first <bytes> (at most 4096) of title memory behind each buffer binding
// of those programs (CBV, placed or resource buffer view), read on the CPU when the call is recorded.
uint32_t g_words_bytes = 0;
std::vector<uint64_t> g_words_programs;
// Optional diagnostic of the native CBV word behind a refused graphics record.
// Never used as a translation or binding proof; only a budgeted GPU copy in the
// selected full capture frame. Raw pools stay in COMMON (pool_transition).
uint64_t g_cbv_probe_key=0;
uint32_t g_cbv_probe_root=0,g_cbv_probe_slot=0,g_cbv_probe_offset=0;
std::atomic<uint32_t> g_cbv_probe_attempts{0},g_cbv_probe_copies{0};
// XL_FRAME_DUMP_DRAWS=1: a snapshot after every draw (else at the end of each pass)
std::atomic<int> g_phase{0};        // 0 waiting, 1 recording, 2 accepting late submissions, 3 capture closed
std::atomic<uint64_t> g_live_recordings{0};
std::atomic<bool> g_writer_done{false};
SRWLOCK g_lock = SRWLOCK_INIT;      // everything below
FILE* g_out = nullptr;
FILE* g_stats = nullptr;
std::atomic<long> g_enhanced{0}, g_legacy{0};   // which barrier interface the title uses

// ---- what each descriptor entry holds (from the start of the run) ---------------------------------------------------
enum : uint8_t { E_CBV = 1, E_SRV, E_UAV, E_RTV, E_DSV, E_SAMPLER };
struct Entry {
    uint8_t kind = 0, dim = 0, flags = 0;   // dim: the view dimension; flags: buffer view flags (raw)
    uint16_t format = 0;                    // the title's format
    uint32_t stride = 0, mip = 0, slice = 0;
    Resource* res = nullptr;
    uint64_t life = 0, title_identity = 0;
    uint64_t a = 0, b = 0;                  // CBV: address, size; buffer views: first element, elements
    uint64_t at = 0;                        // placed raw buffer view: the title address of element 0 (ResourceLocation)
};
std::unordered_map<uint64_t, Entry>* g_entries;
std::unordered_map<Resource*, uint64_t>* g_resources;
uint64_t g_lifetime = 0;

uint64_t title_address(const Entry& e);

bool live(const Entry& e) {
    if (!e.res) return true;
    const auto it = g_resources->find(e.res);
    return it != g_resources->end() && it->second == e.life;
}
uint64_t entry_key(uint64_t handle, DescriptorHeap** heap_out = nullptr) {
    DescriptorHeap* heap = heap_of(handle);
    if (heap_out) {
        *heap_out = heap;
    }
    return heap ? (uint64_t)(uintptr_t)heap->shadow + heap_index(heap, handle) : 0;
}
std::atomic<long> g_writes_said{0};
void note_entry(uint64_t handle, const Entry& e) {
    if (g_phase.load(std::memory_order_relaxed) >= 2) return;
    DescriptorHeap* heap;
    const uint64_t key = entry_key(handle, &heap);
    if (!key) {
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    Entry copy = e;
    if (e.res) {
        auto [it, added] = g_resources->try_emplace(e.res, 0);
        if (added) it->second = ++g_lifetime;
        copy.life = it->second;
    }
    copy.title_identity = title_address(copy);
    (*g_entries)[key] = copy;
    if (g_verbose && g_phase.load() == 1 && g_out && g_writes_said++ < 400) {
        fprintf(g_out, "descriptor write: %s at heap %p (type %d) entry %u, thread %lu\n",
                e.kind == 1 ? "CBV" : e.kind == 2 ? "SRV" : e.kind == 3 ? "UAV" : e.kind == 4 ? "RTV" : e.kind == 5 ? "DSV" : "sampler",
                heap->shadow, (int)heap->desc.Type, heap_index(heap, handle), GetCurrentThreadId());
    }
    ReleaseSRWLockExclusive(&g_lock);
}
bool find_entry(uint64_t key, Entry* out) {
    AcquireSRWLockShared(&g_lock);
    auto it = g_entries->find(key);
    const bool found = it != g_entries->end() && live(it->second);
    if (found) {
        *out = it->second;
    }
    ReleaseSRWLockShared(&g_lock);
    return found;
}

// ---- per-list state in the dump frame -------------------------------------------------------------------------------
struct RootArg {
    uint8_t type = 0;   // 0 unset, 1 table, 2 CBV, 3 SRV, 4 UAV, 5 constants
    bool zero = false;  // a root view bound to the zero buffer / a table bound to entry 0
    uint64_t value = 0; // table: entry key of its base; views: the title's address
    uint32_t base_index = 0;
    uint64_t shadow = 0;  // table: the heap's memory (the title's descriptor words)
    DescriptorHeap* heap = nullptr;   // table: the heap (its CPU-only mirror holds the entry's host view)
    uint32_t constants[16] = {};
    uint32_t constant_count = 0;
};
struct Snap;
struct TextureTransition {
    Resource* resource;
    host::ID3D12Resource* host_resource;
    D3D12_BARRIER_SUBRESOURCE_RANGE range;
    unsigned after;
    bool enhanced, usable;
};
struct ListState {
    int id = 0;
    bool dump = false, full = false, values = false, pass_selected = false;
    uint64_t frame = 0;
    unsigned last_pass = UINT_MAX;
    std::vector<std::shared_ptr<Snap>> snaps;
    std::vector<TextureTransition> transitions;
    uint32_t draws = 0, passes = 0, pass_draws = 0;
    RootArg graphics[64], compute[64];
    const RootSignature* root_graphics = nullptr;
    const RootSignature* root_compute = nullptr;
    uint64_t rtv[8] = {};
    uint32_t rt_count = 0;
    uint64_t dsv = 0;
    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    Pipeline* graphics_pipeline = nullptr;
    Pipeline* compute_pipeline = nullptr;
    uint32_t topology = 0;
    std::string text;
};
std::unordered_map<const List*, ListState>* g_lists;
int g_list_ids = 0;

ListState* state_of(const List* l) {
    if (g_phase.load(std::memory_order_acquire) != 1) {
        return nullptr;
    }
    AcquireSRWLockExclusive(&g_lock);
    auto it = g_lists->find(l);
    ListState* s = it != g_lists->end() && it->second.dump ? &it->second : nullptr;
    ReleaseSRWLockExclusive(&g_lock);
    return s;
}
void say(ListState* s, const char* format, ...) {
    char text[4096];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    s->text += text;
    s->text += '\n';
}

// Resource identities in old descriptors must not be mistaken for recycled wrappers.
ULONG D3DAPI w_release_resource(IGraphicsUnknown* object) {
    AcquireSRWLockExclusive(&g_lock);
    const ULONG left = (ULONG)_InterlockedDecrement((volatile long*)&object->m_RefCount);
    if (!left) g_resources->erase(static_cast<Resource*>(static_cast<ID3D12Resource*>(object)));
    ReleaseSRWLockExclusive(&g_lock);
    if (!left) {
        counters.alive[K_Resource].fetch_sub(1, std::memory_order_relaxed);
        destroy(object);
    }
    return left;
}

std::atomic<uint64_t> g_snap_bytes{0}, g_peak_bytes{0}, g_budget_skips{0}, g_recorded{0}, g_unsubmitted{0};
std::atomic<uint64_t> g_state_skips{0};
constexpr uint64_t kDefaultBudgetMiB = 512;
uint64_t kSnapBudget = kDefaultBudgetMiB << 20;
uint64_t g_value_reserve = 0;
struct FencePoint {
    host::ID3D12Fence* fence;
    uint64_t value;
};
struct Snap {
    std::string label;
    host::ID3D12Resource* readback = nullptr;
    host::ID3D12Resource* source = nullptr;
    host::D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    host::DXGI_FORMAT format = host::DXGI_FORMAT_UNKNOWN;
    uint64_t bytes = 0, charge = 0, title = 0, frame = 0;
    unsigned width = 0, height = 0, depth = 0, pass = 0;
    unsigned value = 0;  // one-based selector number
    unsigned submitting = 0;
    bool buffer = false, rows = false, queued = false, done = false;
    std::vector<FencePoint> fences;
    ~Snap() {
        for (auto point : fences) point.fence->Release();
        if (source) source->Release();
        if (readback) readback->Release();
        g_snap_bytes.fetch_sub(charge, std::memory_order_relaxed);
    }
};
std::vector<std::shared_ptr<Snap>>* g_pending;
HANDLE g_wake;

void give_up_recording(ListState& s) {
    if (s.snaps.empty()) return;
    --g_live_recordings;
    for (auto& snap : s.snaps) {
        if (!snap->queued) ++g_unsubmitted;
        // A replay may still be on a queue after its first snapshot was written.
        // Retire the resource references through the normal host lifetime path.
        snap->source->AddRef();
        snap->readback->AddRef();
        host_object_gone(snap->source, {});
        host_object_gone(snap->readback, {});
    }
}

ULONG D3DAPI w_release_list(IGraphicsUnknown* object) {
    List* l = static_cast<List*>(static_cast<ID3D12GraphicsCommandList*>(object));
    decltype(g_lists->extract(l)) recording;
    AcquireSRWLockExclusive(&g_lock);
    const ULONG left = (ULONG)_InterlockedDecrement((volatile long*)&object->m_RefCount);
    if (!left) recording = g_lists->extract(l);
    ReleaseSRWLockExclusive(&g_lock);
    if (!left) {
        if (recording) give_up_recording(recording.mapped());
        counters.alive[kind_of(object)].fetch_sub(1, std::memory_order_relaxed);
        destroy(object);
    }
    return left;
}

// Caller holds g_lock. Charge committed readbacks in 64 KiB increments.
bool allocate_readback(Snap& snap, uint64_t bytes, bool value) {
    if (!bytes || bytes > kSnapBudget) return false;
    const uint64_t charge = (bytes + 65535) & ~65535ull;
    const auto used = g_snap_bytes.load(std::memory_order_relaxed);
    const uint64_t limit = value ? kSnapBudget : kSnapBudget - g_value_reserve;
    if (used > limit || charge > limit - used) {
        ++g_budget_skips;
        return false;
    }
    host::D3D12_HEAP_PROPERTIES heap{};
    heap.Type = host::D3D12_HEAP_TYPE_READBACK;
    host::D3D12_RESOURCE_DESC b{};
    b.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = bytes;
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_host.device->CreateCommittedResource(&heap, host::D3D12_HEAP_FLAG_NONE, &b,
            host::D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&snap.readback)))) return false;
    snap.bytes = bytes;
    snap.charge = charge;
    const uint64_t now = g_snap_bytes.fetch_add(charge, std::memory_order_relaxed) + charge;
    g_peak_bytes.store(std::max(g_peak_bytes.load(std::memory_order_relaxed), now), std::memory_order_relaxed);
    return true;
}

host::DXGI_FORMAT decode_format(host::DXGI_FORMAT footprint, host::DXGI_FORMAT view) {
    // Enhanced creation can put the shared-exponent view on an R32 home.
    if (view == host::DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
        (footprint == host::DXGI_FORMAT_R32_TYPELESS || footprint == host::DXGI_FORMAT_R32_UINT ||
         footprint == host::DXGI_FORMAT_R32_FLOAT)) return view;
    if (footprint != view && texture_same_family(view, footprint)) return view;
    return footprint;
}

unsigned decode_stride(host::DXGI_FORMAT format);
unsigned element_size(const Entry& e) {
    if (e.stride) return e.stride;
    if (e.flags & 1) return 4;
    return decode_stride(host_format((DXGI_FORMAT)e.format));
}

uint64_t title_address(const Entry& e) {
    if (!e.res) {
        if ((e.flags & 0x80) && e.dim == 1) return e.at + e.a * element_size(e);   // a placed raw buffer view
        return (e.flags & 0x80) || e.kind == E_CBV ? e.a : 0;
    }
    if (!e.res->address || e.dim != 1) return e.res->address;
    return e.res->address + e.a * element_size(e);
}

bool can_copy(const List* l) {
    return l->host_open && !l->closed_by_us &&
           (l->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT || l->m_Type == D3D12_COMMAND_LIST_TYPE_COMPUTE);
}

enum class Usage { render, depth_write, depth_read, uav, shader_read };

constexpr host::D3D12_BARRIER_LAYOUT usage_layouts[] = {host::D3D12_BARRIER_LAYOUT_RENDER_TARGET,
    host::D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, host::D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ,
    host::D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, host::D3D12_BARRIER_LAYOUT_SHADER_RESOURCE};
constexpr host::D3D12_RESOURCE_STATES usage_states[] = {host::D3D12_RESOURCE_STATE_RENDER_TARGET,
    host::D3D12_RESOURCE_STATE_DEPTH_WRITE, host::D3D12_RESOURCE_STATE_DEPTH_READ,
    host::D3D12_RESOURCE_STATE_UNORDERED_ACCESS, host::D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};

bool includes(const TextureTransition& t, const Entry& e, UINT sub, const host::ID3D12Resource* raw) {
    if (raw ? t.host_resource != raw : t.resource != e.res) return false;
    const auto& r = t.range;
    if (!r.NumMipLevels) return r.IndexOrFirstMipLevel == UINT_MAX || r.IndexOrFirstMipLevel == sub;
    return !r.FirstPlane && r.NumPlanes && e.mip >= r.IndexOrFirstMipLevel &&
        e.mip - r.IndexOrFirstMipLevel < r.NumMipLevels && e.slice >= r.FirstArraySlice &&
        e.slice - r.FirstArraySlice < r.NumArraySlices;
}

struct CopyLayout {
    bool enhanced;
    host::D3D12_BARRIER_LAYOUT target, copy = host::D3D12_BARRIER_LAYOUT_COPY_SOURCE;
};

bool copy_layout(const ListState& s, const Entry& e, UINT sub, Usage usage, CopyLayout& layout,
                 const host::ID3D12Resource* raw) {
    const auto kind = unsigned(usage);
    for (auto it = s.transitions.rbegin(); it != s.transitions.rend(); ++it) {
        if (!includes(*it, e, sub, raw)) continue;
        if (!it->usable) return false;
        layout.enhanced = it->enhanced;
        if (!it->enhanced) return it->after == unsigned(usage_states[kind]);
        layout.target = host::D3D12_BARRIER_LAYOUT(it->after);
        if (usage == Usage::uav && layout.target == host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS) {
            layout.copy = host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_SOURCE;
            return true;
        }
        if (usage == Usage::uav && layout.target == host::D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS) {
            layout.copy = host::D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_SOURCE;
            return true;
        }
        return layout.target == usage_layouts[kind];
    }
    return e.res && (usage == Usage::render || usage == Usage::uav);
}

// Copy between two barriers that restore the source immediately. The call
// site supplies the layout used by the preceding clear/draw/dispatch.
void copy_barrier(List* l, host::ID3D12Resource* h, UINT sub, Usage usage, bool to_copy, bool buffer, const CopyLayout& layout) {
    if (buffer || layout.enhanced) {
        const auto sync_before = to_copy ? host::D3D12_BARRIER_SYNC_ALL : host::D3D12_BARRIER_SYNC_COPY;
        const auto sync_after = to_copy ? host::D3D12_BARRIER_SYNC_COPY : host::D3D12_BARRIER_SYNC_ALL;
        host::D3D12_BARRIER_GROUP group{};
        group.NumBarriers = 1;
        if (buffer) {
            host::D3D12_BUFFER_BARRIER b{};
            b.pResource = h;
            b.Size = UINT64_MAX;
            b.SyncBefore = sync_before;
            b.SyncAfter = sync_after;
            b.AccessBefore = to_copy ? host::D3D12_BARRIER_ACCESS_COMMON : host::D3D12_BARRIER_ACCESS_COPY_SOURCE;
            b.AccessAfter = to_copy ? host::D3D12_BARRIER_ACCESS_COPY_SOURCE : host::D3D12_BARRIER_ACCESS_COMMON;
            group.Type = host::D3D12_BARRIER_TYPE_BUFFER;
            group.pBufferBarriers = &b;
            l->h->Barrier(1, &group);
        } else {
            constexpr host::D3D12_BARRIER_ACCESS accesses[] = {host::D3D12_BARRIER_ACCESS_RENDER_TARGET,
                host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ,
                host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, host::D3D12_BARRIER_ACCESS_SHADER_RESOURCE};
            const unsigned i = unsigned(usage);
            host::D3D12_TEXTURE_BARRIER t{};
            t.pResource = h;
            t.Subresources.IndexOrFirstMipLevel = sub;
            t.SyncBefore = sync_before;
            t.SyncAfter = sync_after;
            t.AccessBefore = to_copy ? accesses[i] : host::D3D12_BARRIER_ACCESS_COPY_SOURCE;
            t.AccessAfter = to_copy ? host::D3D12_BARRIER_ACCESS_COPY_SOURCE : accesses[i];
            t.LayoutBefore = to_copy ? layout.target : layout.copy;
            t.LayoutAfter = to_copy ? layout.copy : layout.target;
            group.Type = host::D3D12_BARRIER_TYPE_TEXTURE;
            group.pTextureBarriers = &t;
            l->h->Barrier(1, &group);
        }
    } else {
        const auto from = usage_states[unsigned(usage)];
        host::D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition.pResource = h;
        barrier.Transition.Subresource = sub;
        barrier.Transition.StateBefore = to_copy ? from : host::D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter = to_copy ? host::D3D12_RESOURCE_STATE_COPY_SOURCE : from;
        l->h->ResourceBarrier(1, &barrier);
    }
}

// g_lock protects the resource wrapper and the recording's vector. The resource
// itself stays in the title's original layout after these commands.
bool snapshot(List* l, ListState* s, const Entry& e, Usage usage, const char* what,
              unsigned value = 0, uint64_t requested = 0, bool before_dispatch = false,
              host::ID3D12Resource* raw = nullptr) {
    if (!can_copy(l) || g_phase.load() != 1) return false;
    if (!raw && (!e.res || !live(e) || !e.res->h || twin_kind(e.res))) return false;
    const uint64_t address = title_address(e);
    if (!value && !g_selection->target(address)) return false;
    auto* h = raw ? raw : e.res->h;
    const auto desc = h->GetDesc();
    const bool buffer = desc.Dimension == host::D3D12_RESOURCE_DIMENSION_BUFFER;
    if (value && std::any_of(s->snaps.begin(), s->snaps.end(), [=](const auto& a) { return a->value == value; }))
        return true;
    auto snap = std::make_shared<Snap>();
    snap->frame = s->frame;
    snap->title = requested ? requested : address;
    snap->pass = s->passes;
    snap->value = value;
    snap->buffer = buffer;
    char label[128];
    snprintf(label, sizeof label, "F%llu_L%02d_P%02u_%s", snap->frame, s->id, s->passes, what);
    snap->label = label;
    uint64_t total = 0, offset = 0;
    bool order = true;
    const UINT sub = e.mip + e.slice * desc.MipLevels;
    CopyLayout layout{g_enhanced.load() > g_legacy.load(), usage_layouts[unsigned(usage)]};
    if (buffer) {
        if (raw) return false;
        const unsigned stride = element_size(e);
        if (!stride || !e.b || requested && requested < address) return false;
        const uint64_t delta = requested ? requested - address : 0;
        offset = resource_buffer_offset(e.res) + e.a * stride + delta;
        if (delta >= e.b * stride || offset >= desc.Width) return false;
        total = std::min({uint64_t(16), e.b * stride - delta, desc.Width - offset});
        host::D3D12_HEAP_PROPERTIES props{};
        if (FAILED(h->GetHeapProperties(&props, nullptr)) || props.Type == host::D3D12_HEAP_TYPE_READBACK) return false;
        order = props.Type != host::D3D12_HEAP_TYPE_UPLOAD;
    } else {
        if (desc.SampleDesc.Count != 1 || desc.Dimension < host::D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
            desc.Dimension > host::D3D12_RESOURCE_DIMENSION_TEXTURE3D || e.mip >= desc.MipLevels ||
            (desc.Dimension != host::D3D12_RESOURCE_DIMENSION_TEXTURE3D && e.slice >= desc.DepthOrArraySize)) return false;
        if (usage == Usage::uav && !(desc.Flags & host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return false;
        if (!copy_layout(*s, e, sub, usage, layout, raw)) {
            ++g_state_skips;
            return false;
        }
        g_host.device->GetCopyableFootprints(&desc, sub, 1, 0, &snap->footprint, nullptr, nullptr, &total);
        auto& fp = snap->footprint.Footprint;
        snap->format = decode_format(fp.Format, host_format((DXGI_FORMAT)e.format));
        snap->width = fp.Width;
        snap->height = fp.Height;
        snap->depth = fp.Depth;
        if (value && uint64_t(fp.Width) * fp.Height * fp.Depth > 64) return false;
        const unsigned step = decode_stride(snap->format);
        if (!step || uint64_t(fp.Width) * step > fp.RowPitch) return false;
        const bool depth = usage == Usage::depth_write || usage == Usage::depth_read;
        // Depth/stencil copies must cover an entire subresource. Never take a
        // full-size depth readback implicitly in four-row mode.
        if (depth && !g_all_rows && !value && fp.Height > 4) return false;
        snap->rows = !depth && !value && !g_all_rows && fp.Height > 4;
        if (snap->rows) {
            fp.Height = 1;
            fp.Depth = 1;
            total = uint64_t(4) * snap->depth * ((uint64_t(fp.RowPitch) + 511) & ~511ull);
        }
    }
    if (!allocate_readback(*snap, total, value != 0)) return false;
    if (before_dispatch) list_work(l);
    if (order) copy_barrier(l, h, sub, usage, true, buffer, layout);
    if (buffer) {
        l->h->CopyBufferRegion(snap->readback, 0, h, offset, total);
    } else {
        host::D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = h;
        src.Type = host::D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = sub;
        dst.pResource = snap->readback;
        dst.Type = host::D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = snap->footprint;
        if (snap->rows) {
            const uint64_t pitch = (uint64_t(dst.PlacedFootprint.Footprint.RowPitch) + 511) & ~511ull;
            for (UINT z = 0; z < snap->depth; ++z) {
                for (UINT row = 0; row < 4; ++row) {
                    const UINT y = dump::sample_row(snap->height, row);
                    const host::D3D12_BOX box{0, y, z, snap->width, y + 1, z + 1};
                    l->h->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                    dst.PlacedFootprint.Offset += pitch;
                }
            }
        } else {
            l->h->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
    }
    if (order) copy_barrier(l, h, sub, usage, false, buffer, layout);
    h->AddRef();
    snap->source = h;
    if (s->snaps.empty()) ++g_live_recordings;
    s->snaps.push_back(std::move(snap));
    ++g_recorded;
    return true;
}

void target_values(List* l, ListState* s, const Entry& e, Usage usage, const char* what,
                   host::ID3D12Resource* raw = nullptr, uint64_t compute_key = 0) {
    if (g_ei_values || !s->values || !live(e)) return;
    // Address selectors normally report the first completed write. With an
    // explicit producer filter, do not capture a reset/clear or another
    // producer of the same indirect-argument buffer before its final writer.
    if (!g_value_programs.empty() && (!compute_key ||
        !std::binary_search(g_value_programs.begin(), g_value_programs.end(), compute_key))) return;
    const auto base = title_address(e);
    const auto size = e.dim == 1 ? e.b * element_size(e) : uint64_t(1);
    for (size_t i = 0; i < g_value_addresses->size(); ++i) {
        const auto addr = (*g_value_addresses)[i];
        if (base && addr >= base && addr - base < size) snapshot(l, s, e, usage, what, unsigned(i + 1), addr, false, raw);
    }
}

// At an actual pass boundary, before the title transitions any of the targets.
void pass_end(List* l, ListState* s, const char* why) {
    if (!s->pass_draws) return;
    if (s->full) say(s, "  pass %u ends (%s) after %u draws or clears", s->passes, why, s->pass_draws);
    AcquireSRWLockExclusive(&g_lock);
    auto take = [&](uint64_t key, uint8_t kind, Usage usage, const char* what) {
        const auto it = g_entries->find(key);
        if (it == g_entries->end() || it->second.kind != kind || !live(it->second)) return;
        const Entry& e = it->second;
        if (s->full && s->pass_selected && snapshot(l, s, e, usage, what)) s->last_pass = s->passes;
        target_values(l, s, e, usage, what);
    };
    for (uint32_t i = 0; i < s->rt_count; i++) {
        if (!(g_target_slots >> i & 1)) continue;
        char what[16];
        snprintf(what, sizeof what, "rt%u", i);
        take(s->rtv[i], E_RTV, Usage::render, what);
    }
    if (s->dsv) {
        const auto it = g_entries->find(s->dsv);
        if (it != g_entries->end() && (it->second.flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH))
            take(s->dsv, E_DSV, Usage::depth_read, "depth");
        // A writable descriptor can still be bound for a read-only pass. Its
        // layout cannot be inferred from the descriptor alone.
    }
    ReleaseSRWLockExclusive(&g_lock);
    s->pass_draws = 0;
    s->pass_selected = false;
    ++s->passes;
}

const char* kind_name(uint8_t k) {
    static const char* const n[] = {"never written", "CBV", "SRV", "UAV", "RTV", "DSV", "sampler"};
    return k < 7 ? n[k] : "?";
}
std::string entry_text(const Entry& e) {
    char t[700];
    switch (e.kind) {
    case E_CBV:
        // (the module serves a constant buffer view as a dword view of its bytes, which must start on 4: xs_device.cpp cbv_view)
        snprintf(t, sizeof t, "CBV at %#llx, %llu bytes%s", e.a, e.b,
                 !e.a ? " (null)" : (e.a & 3) ? " (NOT ON 4 BYTES: the host view is null)" : !e.b ? " (0 bytes: a null view)" : "");
        break;
    case E_SRV:
    case E_UAV:
        if (e.dim == 1) {   // BUFFER
            snprintf(t, sizeof t, "%s buffer (%s%s, stride %u, format %u), elements %llu from %llu, resource %p (host %p)",
                     kind_name(e.kind), e.flags & 0x80 ? "placed raw view, " : "", e.flags & 1 ? "raw" : e.stride ? "structured" : "typed", e.stride, e.format, e.b,
                     e.a, e.res, nullptr);
        } else {
            snprintf(t, sizeof t, "%s dimension %u format %u, resource %p (host %p%s%s)", kind_name(e.kind), e.dim,
                     e.format, e.res, nullptr, e.res ? "" : e.flags & 0x80 ? ", placed raw view" : ", a null view",
                     "");
        }
        break;
    default:
        snprintf(t, sizeof t, "%s", kind_name(e.kind));
    }
    char suffix[80];
    snprintf(suffix, sizeof suffix, "; captured descriptor address %#llx", e.title_identity);
    return std::string(t) + suffix;
}
// What a binding of a translated stage expects in its entry, and whether the entry has it.
const char* expected(const xs::Binding& b) {
    if (b.cls == 2) return "CBV";
    if (b.cls == 3) return "sampler";
    const bool buffer = b.kind >= 10 && b.kind <= 12;
    if (b.cls == 1) return buffer ? (b.kind == 11 ? "UAV raw buffer" : b.kind == 12 ? "UAV structured buffer" : "UAV typed buffer") : "UAV texture";
    return buffer ? (b.kind == 11 ? "SRV raw buffer" : b.kind == 12 ? "SRV structured buffer" : "SRV typed buffer") : "SRV texture";
}
bool fits(const xs::Binding& b, const Entry& e) {
    if (b.cls == 2) return e.kind == E_CBV;
    if (b.cls == 3) return e.kind == E_SAMPLER;
    // the module writes constant buffer, structured, raw and typeless views as dword views (translator 118,
    // xs_dword_view.h), which is what a translation's dword reads take (src\shader\README.md section 0)
    if (b.cls == 0 && b.kind == 11 && e.kind == E_CBV) return true;
    if (e.kind != (b.cls == 1 ? E_UAV : E_SRV)) return false;
    const bool buffer = b.kind >= 10 && b.kind <= 12;
    if (buffer != (e.dim == 1)) return false;
    if (!buffer) return true;
    // a buffer view of R32_TYPELESS without a stride is a dword view on the host (xs_device.cpp raw_buffer_view);
    // a structured view of any stride is one when its bytes are whole dwords
    const bool raw = dump::host_raw(e.flags & 1, e.flags & 0x80, e.format, e.stride), structured = !raw && e.stride;
    return b.kind == 11 ? raw || (structured && (uint64_t(e.stride) * e.b) % 4 == 0) : b.kind == 12 ? structured
                                                                                                    : (!raw && !structured);
}

// Title memory at `address`, `bytes` of it, as dwords (ReadProcessMemory: an address without readable pages says so).
void title_words(ListState* s, uint64_t address, uint32_t bytes) {
    if (!address || !bytes) return;
    std::vector<uint32_t> w((bytes + 3) / 4);
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), w.data(), w.size() * 4, &got) &&
        !got) {
        // a GPU-only mapping (ALIAS) has no CPU view: xmem's window of the page shows the same bytes
        xl_mem_info q;
        if (!xl_mem_query(reinterpret_cast<const void*>(address), &q) || !q.here ||
            !ReadProcessMemory(GetCurrentProcess(), q.here, w.data(),
                               std::min<size_t>(w.size() * 4, 65536 - q.page_offset), &got) || !got) {
            say(s, "        title words at %#llx: not readable", address);
            return;
        }
        say(s, "        title words at %#llx through xmem's window (page %u):", address, q.page);
    }
    for (size_t i = 0; i < got / 4; i += 8) {
        std::string line;
        for (size_t k = i; k < i + 8 && k < got / 4; ++k) {
            char t[12];
            snprintf(t, sizeof t, " %08x", w[k]);
            line += t;
        }
        say(s, "        title words +%#05zx:%s", i * 4, line.c_str());
    }
}

// (diagnosis, branch spikes2) A root view into a paged run: the bytes the host GPU reads from the address on (the home buffer
// in order: home view + region offset) against the title's bytes as the console's GPU sees them (each 64 KiB page through
// xmem's window), page by page for 1 MiB or to the home's end. Says the first page whose bytes differ.
void paged_compare(ListState* s, const Region* r, uint64_t address) {
    xl_mem_home h;
    if (!xl_mem_home_get(r->home, &h) || !h.view) {
        say(s, "        compare: home %u not known", r->home);
        return;
    }
    const uint64_t at = r->buffer_offset + (address - r->base);   // the address' byte in the home (whole-group buffer)
    unsigned same = 0, differ = 0, unmapped = 0;
    long long first_differ = -1;
    // one letter per 64 KiB page: = the home's bytes, ~ other bytes, and for a page without CPU bytes its xmem state
    // (n nothing, p private, g page, a alias), r if the GPU may read it, then its class digit (? unknown to xmem)
    std::string pages;
    for (uint64_t off = 0; off < (1u << 20); ) {
        const uint64_t a = address + off;
        const uint64_t page_left = 65536 - (a & 0xFFFF);
        if (at + off + page_left > h.size) break;
        xl_mem_info q;
        const bool known = xl_mem_query(reinterpret_cast<const void*>(a), &q);
        if (!known || !q.here) {
            ++unmapped;
            if (!known) {
                pages += " ?";
            } else {
                pages += ' ';
                pages += "npga"[q.state & 3];
                if (q.gpu_access & XL_MEM_GPU_READ) pages += 'r';
                pages += char('0' + (q.cls % 10));
                if (q.page != ~0u) pages += q.home ? 'H' : 'C';
            }
        } else if (!memcmp(q.here, static_cast<const uint8_t*>(h.view) + at + off, page_left)) {
            ++same;
            pages += " =";
        } else {
            ++differ;
            pages += " ~";
            if (first_differ < 0) first_differ = (long long)off;
        }
        off += page_left;
    }
    say(s, "        compare (1 MiB from here): host reads the title's bytes in %u pages, other bytes in %u (first at +%#llx), "
           "title pages without bytes %u; pages:%s", same, differ, first_differ < 0 ? 0ull : (unsigned long long)first_differ,
        unmapped, pages.c_str());
}

void bindings_text(ListState* s, const RootArg* args, const std::vector<xs::Binding>& bindings,
                   const List* list = nullptr, bool compute = false, bool words = false) {
    for (const xs::Binding& b : bindings) {
        char head[160];
        snprintf(head, sizeof head, "      %s %s%s param %u", compute ? "cs" : b.pad ? "ps" : "vs", expected(b),
                 (b.cls == 0 || b.cls == 1) && !(b.kind >= 10 && b.kind <= 12) && !b.float_typed ? " (integer channels)" : "",
                 b.root_param);
        const RootArg& a = args[b.root_param & 63];
        switch (b.root_type) {
        case 0: {
            std::string v;
            for (uint32_t i = 0; i < a.constant_count && i < 8; i++) {
                char w[16];
                snprintf(w, sizeof w, " %08x", a.constants[i]);
                v += w;
            }
            say(s, "%s root constants (%u dwords):%s%s", head, b.count, v.c_str(), a.type == 5 ? "" : " NOT SET");
            break;
        }
        case 1:
            say(s, "%s root view: %s%#llx%s", head, a.type >= 2 && a.type <= 4 ? "" : "NOT SET ", a.value,
                a.zero ? " -> THE ZERO BUFFER" : "");
            // (spikes2) how far the host buffer behind the address shows the title's bytes in order: a root view has no
            // size, so a read past the region's end (a paged run ends where the next page is stored elsewhere) reads
            // whatever the host buffer holds there, not the title's next page
            if (a.type >= 2 && a.type <= 4 && !a.zero && a.value) {
                if (const Region* r = region_find(a.value); r && a.value - r->base < region_size(r)) {
                    say(s, "        region kind %u, %llu bytes from here to its end%s", r->kind,
                        (unsigned long long)(r->base + region_size(r) - a.value), r->kind == kRegionPaged ? " (a paged run)" : "");
                    if (r->kind == kRegionPaged && !r->run) paged_compare(s, r, a.value);
                } else
                    say(s, "        no region in the map at that address now");
            }
            if (words && a.type >= 2 && a.type <= 4 && !a.zero) title_words(s, a.value, g_words_bytes);
            break;
        case 3: {
            if (a.type != 1) {
                say(s, "%s table entry %u: the table is NOT SET", head, b.table_index);
                break;
            }
            Entry e;
            bool found = find_entry(a.value + b.table_index, &e);
            // The title's own words of the entry now: a constant buffer view written in place (no device call) replaces
            // the dump's record, which is then an older view of the slot (before 2026-12-04 such entries read as that
            // older view, e.g. "placed raw view ... format 39 ... MISMATCH" for the tonemap's constants).
            const uint64_t at_index = uint64_t(a.base_index) + b.table_index;
            const uint32_t* title = a.heap && a.heap->shadow && at_index < a.heap->count
                ? reinterpret_cast<const uint32_t*>(a.heap->shadow + at_index * 32) : nullptr;
            uint32_t v[8] = {};
            if (title) memcpy(v, title, sizeof v);
            uint64_t inplace_at = 0, inplace_bytes = 0;
            const bool inplace = title && b.cls != 3 &&
                dump::inplace_cbv(v, D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE,
                                  D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT, &inplace_at, &inplace_bytes);
            if (inplace) {
                e = Entry{};
                e.kind = E_CBV;
                e.a = inplace_at;
                e.b = inplace_bytes;
                e.title_identity = inplace_at;
                found = true;
            }
            const bool ok = found ? fits(b, e) : b.cls == 3;   // (CreateSamplerX is not noted)
            say(s, "%s table entry %u (heap entry %u%s): %s%s%s", head, b.table_index, a.base_index + b.table_index,
                a.zero ? ", table bound to entry 0" : "", found ? entry_text(e).c_str() : "never written (null)",
                inplace ? " (written in place by the title)" : "", ok ? "" : "  <== MISMATCH");
            if (list && b.cls != 3) {
                auto view = dred::bound_view(list, compute, b.root_param, b.table_index);
                const char* where = "installed host view";
                if (!view.version && g_dred_markers && a.heap && a.heap->host_increment) {
                    // A table of a windowed heap (graphics) is bound at the draw, so the list keeps no host handle: the
                    // entry's view in the heap's CPU-only mirror, which every window copies (as of this recording).
                    const uint64_t index = uint64_t(a.base_index) + b.table_index;
                    if (a.heap->mirror ? index < a.heap->mirror_count : index < a.heap->host_count) {
                        view = dred::read((a.heap->mirror ? a.heap->mirror_cpu : a.heap->host_cpu) +
                                          SIZE_T(index) * a.heap->host_increment);
                        where = a.heap->mirror ? "mirror host view" : "host view";
                    }
                }
                if (view.version) {
                    say(s, "        %s: object %#llx kind %u dimension %u format %u flags %#x, "
                           "first %llu elements %u stride %u, title bytes at %#llx, view words %08x %08x %08x %08x %08x %08x",
                        where, (uint64_t)view.object, view.kind, view.dimension, view.format, view.flags, view.first,
                        view.elements, view.stride, view.title_bytes_at, view.words[0], view.words[1], view.words[2],
                        view.words[3], view.words[4], view.words[5]);
                }
            }
            if (words && b.cls != 3 && title) {
                say(s, "        title words of the entry: %08x %08x %08x %08x %08x %08x %08x %08x", v[0], v[1], v[2], v[3], v[4],
                    v[5], v[6], v[7]);
                if (inplace) title_words(s, inplace_at, uint32_t(std::min<uint64_t>(inplace_bytes, g_words_bytes)));
                else if (found && (e.kind == E_CBV || e.dim == 1)) title_words(s, e.title_identity, g_words_bytes);
            }
            break;
        }
        case 4:
            say(s, "%s static sampler s%u", head, b.host_register);
            break;
        default:
            say(s, "%s heap (root type %u)", head, b.root_type);
        }
    }
}

// Why a call was left out: the skip counters (g_skipped_by_verdict) that rose across it (another recording thread can
// add one of its own: a diagnosis aid, not a proof).
struct SkipProbe {
    uint64_t before[512];
    void take() { for (int i = 0; i < 512; i++) before[i] = g_skipped_by_verdict[i].load(std::memory_order_relaxed); }
    std::string rose() const {
        std::string t;
        for (int i = 1; i < 512; i++) {
            if (g_skipped_by_verdict[i].load(std::memory_order_relaxed) != before[i]) {
                const char* v = xsb::verdict_text((uint16_t)i);
                t += t.empty() ? " [skip: " : "; ";
                t += v ? v : "?";
            }
        }
        return t.empty() ? t : t + "]";
    }
};
thread_local SkipProbe g_draw_probe;   // taken by the draw wrappers before the call

// The native descriptor can live outside the declared root range. This is
// intentionally only an observation of the actual title slot, not permission
// to bind it on the PC. A CPU observation of the index is logged separately
// from the command-position GPU readback; mismatches remain meaningful.
void probe_cbv_word(List* l,ListState* s,const char* description){
    if(!g_cbv_probe_key||!can_copy(l)||g_phase.load()!=1)return;
    char needle[48];snprintf(needle,sizeof needle,"record %016llx,",(unsigned long long)g_cbv_probe_key);
    if(!strstr(description,needle))return;
    if(g_cbv_probe_attempts.fetch_add(1)>=16)return;
    const RootArg& a=s->graphics[g_cbv_probe_root];
    if(a.type!=1||!a.heap||a.zero||!a.heap->shadow){say(s,"        CBV probe: no native table");return;}
    const uint64_t slot=uint64_t(a.base_index)+g_cbv_probe_slot;
    if(slot>=a.heap->count){say(s,"        CBV probe: slot outside heap");return;}
    uint32_t words[8];memcpy(words,a.heap->shadow+slot*32,sizeof words);
    uint64_t at=0,bytes=0;
    if(!dump::inplace_cbv(words,D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE,
                          D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT,&at,&bytes)||
       (words[0]|uint64_t(words[1])<<32)<D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE||
       (words[2]|uint64_t(words[3])<<32)<D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT||bytes>65536){
        say(s,"        CBV probe: unproved native CBV identity");return;
    }
    if(!at||g_cbv_probe_offset>bytes||bytes-g_cbv_probe_offset<4||at>UINT64_MAX-g_cbv_probe_offset){say(s,"        CBV probe: word outside native CBV");return;}
    const uint64_t address=at+g_cbv_probe_offset;
    const uint32_t generation=descriptor_publication(a.heap,uint32_t(slot));
    xl_mem_info mi{};
    const bool known=xl_mem_query(reinterpret_cast<const void*>(address),&mi);
    if(known)say(s,"        CBV probe XMem: base %p size %#llx class %u state %u flags %#llx protect %#x kind %#x GPU access %#x range changes %llu",
        mi.range_base,(unsigned long long)mi.range_size,mi.cls,mi.state,(unsigned long long)mi.xmem_flags,mi.protect,mi.kind,mi.gpu_access,(unsigned long long)mi.range_changes);
    else say(s,"        CBV probe XMem: unknown range (no immutability proof)");
    uint32_t index=0;SIZE_T got=0;
    const bool cpu=known&&(mi.kind&XL_MEM_CPU_READ)&&!(mi.kind&(XL_MEM_BAR|XL_MEM_WRITE_COMBINE))&&
        ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(address),&index,4,&got)&&got==4;
    say(s,"        CBV probe: table %u native slot %llu cbv %#llx size %llu word %#x address %#llx pub %#x; CPU index %s%u",
        g_cbv_probe_root,(unsigned long long)slot,(unsigned long long)at,(unsigned long long)bytes,g_cbv_probe_offset,
        (unsigned long long)address,generation,cpu?"":"unavailable ",index);
    if(cpu&&index<a.heap->count){
        const auto pub=descriptor_publication(a.heap,index);
        const auto* h=a.heap;const uint32_t limit=h->mirror?h->mirror_count:h->host_count;
        if(index<limit){
            auto v=dred::read((h->mirror?h->mirror_cpu:h->host_cpu)+SIZE_T(index)*h->host_increment);
            say(s,"        CBV probe CPU-selected slot %u pub %#x host version %llu kind %u dim %u format %u object %#llx title %#llx",
                index,pub,(unsigned long long)v.version,v.kind,v.dimension,v.format,(unsigned long long)v.object,(unsigned long long)v.title_bytes_at);
        }
    }
    // The exact host buffer over these title bytes. Refuse non-contiguous
    // mappings and owned resources of unknown state rather than inserting
    // a speculative barrier. Raw pools stay in COMMON per pool_transition.
    const Region* r=region_find(address);
    if(!r||!r->buffer||address<r->base||address-r->base>=region_size(r)||region_size(r)-(address-r->base)<4){say(s,"        CBV probe: no contiguous host range");return;}
    auto* h=r->buffer;const auto desc=h->GetDesc();
    host::D3D12_HEAP_PROPERTIES hp{};
    if(FAILED(h->GetHeapProperties(&hp,nullptr))||hp.Type==host::D3D12_HEAP_TYPE_READBACK||desc.Dimension!=host::D3D12_RESOURCE_DIMENSION_BUFFER)return;
    const bool order=hp.Type!=host::D3D12_HEAP_TYPE_UPLOAD;
    if(order&&(r->kind!=kRegionPinned&&r->kind!=kRegionPaged&&r->kind!=kRegionBar)){
        say(s,"        CBV probe: host source has unknown resource state (heap %u kind %u)",unsigned(hp.Type),unsigned(r->kind));return;
    }
    const uint64_t delta=address-r->base;
    if(r->buffer_offset>UINT64_MAX-delta)return;
    const uint64_t offset=r->buffer_offset+delta;
    if(offset>desc.Width||desc.Width-offset<4)return;
    AcquireSRWLockExclusive(&g_lock);
    auto snap=std::make_shared<Snap>();
    snap->frame=s->frame;snap->title=address;snap->pass=s->passes;snap->buffer=true;
    char label[160];snprintf(label,sizeof label,"F%llu_L%02d_D%u_cbv_probe_slot%llu_cpu%u",
        (unsigned long long)s->frame,s->id,s->draws,(unsigned long long)slot,index);snap->label=label;
    if(allocate_readback(*snap,4,false)){
        list_work(l);
        CopyLayout layout{true,host::D3D12_BARRIER_LAYOUT_COMMON};
        if(order)copy_barrier(l,h,0,Usage::shader_read,true,true,layout);
        l->h->CopyBufferRegion(snap->readback,0,h,offset,4);
        if(order)copy_barrier(l,h,0,Usage::shader_read,false,true,layout);
        h->AddRef();snap->source=h;
        if(s->snaps.empty())++g_live_recordings;
        s->snaps.push_back(std::move(snap));++g_recorded;++g_cbv_probe_copies;
        say(s,"        CBV probe: GPU copy recorded, offset %#llx",(unsigned long long)offset);
    }
    ReleaseSRWLockExclusive(&g_lock);
}
void draw_text(List* l, ListState* s, const char* what, bool ran) {
    ++s->draws;
    Pipeline* p = s->graphics_pipeline;
    uint64_t vs = 0, ps = 0;
    if (p && (!g_selection->programs.empty() || !g_words_programs.empty())) {
        int wave = 0;
        profile_graphics(p->base ? p->base : p, &vs, &ps, &wave);
    }
    const uint64_t key = p ? p->graphics_key : 0;
    const bool selected = g_selection->program(key) || g_selection->program(vs) || g_selection->program(ps);
    if (ran) {
        ++s->pass_draws;
        s->pass_selected |= selected;
    }
    if (!s->full || !selected) return;
    say(s, "  draw %u: %s %s, record %016llx, scissor (%ld,%ld)-(%ld,%ld)", s->draws, what, ran ? "RAN ON THE HOST" : "left out",
        key, s->scissor.left, s->scissor.top, s->scissor.right, s->scissor.bottom);
    if (!g_verbose || !p) return;
    char text[1200] = "";
    std::vector<xs::Binding> bindings;
    if (gfxpipe_describe(p, text, sizeof text, &bindings)) say(s, "    %s", text);
    if (!ran) say(s, "    %s", g_draw_probe.rose().c_str());
    if(!ran)probe_cbv_word(l,s,text);
    const auto listed = [](uint64_t k) {
        return k && std::find(g_words_programs.begin(), g_words_programs.end(), k) != g_words_programs.end();
    };
    bindings_text(s, s->graphics, bindings, l, false, g_words_bytes && (listed(key) || listed(vs) || listed(ps)));
}

// ---- the originals ----------------------------------------------------------------------------------------------------
decltype(D3D12GraphicsCommandList_Function_Table::DrawInstanced) o_draw;
decltype(D3D12GraphicsCommandList_Function_Table::DrawIndexedInstanced) o_draw_indexed;
decltype(D3D12GraphicsCommandList_Function_Table::Dispatch) o_dispatch;
decltype(D3D12GraphicsCommandList_Function_Table::DispatchX) o_dispatch_x;
decltype(D3D12GraphicsCommandList_Function_Table::ExecuteIndirect) o_indirect;
decltype(D3D12GraphicsCommandList_Function_Table::Close) o_close;
decltype(D3D12GraphicsCommandList_Function_Table::Reset) o_reset;
decltype(D3D12GraphicsCommandList6_Function_Table::ResetX) o_reset_x;
decltype(D3D12GraphicsCommandList_Function_Table::SetPipelineState) o_pipeline;
decltype(D3D12GraphicsCommandList_Function_Table::SetGraphicsRootSignature) o_groot;
decltype(D3D12GraphicsCommandList_Function_Table::SetComputeRootSignature) o_croot;
decltype(D3D12GraphicsCommandList_Function_Table::SetGraphicsRootDescriptorTable) o_gtable;
decltype(D3D12GraphicsCommandList_Function_Table::SetComputeRootDescriptorTable) o_ctable;
decltype(D3D12GraphicsCommandList_Function_Table::SetGraphicsRootConstantBufferView) o_gcbv, o_gsrv, o_guav, o_ccbv, o_csrv, o_cuav;
decltype(D3D12GraphicsCommandList_Function_Table::SetGraphicsRoot32BitConstant) o_gconst, o_cconst;
decltype(D3D12GraphicsCommandList_Function_Table::SetGraphicsRoot32BitConstants) o_gconsts, o_cconsts;
decltype(D3D12GraphicsCommandList_Function_Table::OMSetRenderTargets) o_targets;
decltype(D3D12GraphicsCommandList_Function_Table::RSSetViewports) o_viewports;
decltype(D3D12GraphicsCommandList_Function_Table::RSSetScissorRects) o_scissors;
decltype(D3D12GraphicsCommandList_Function_Table::IASetPrimitiveTopology) o_topology;
decltype(D3D12GraphicsCommandList_Function_Table::ClearRenderTargetView) o_clear_rt;
decltype(D3D12GraphicsCommandList_Function_Table::ClearDepthStencilView) o_clear_depth;
decltype(D3D12GraphicsCommandList_Function_Table::CopyResource) o_copy_resource;
decltype(D3D12GraphicsCommandList_Function_Table::CopyTextureRegion) o_copy_texture;
decltype(D3D12GraphicsCommandList_Function_Table::CopyBufferRegion) o_copy_buffer;
decltype(D3D12GraphicsCommandList_Function_Table::ResourceBarrier) o_rbarrier;
decltype(D3D12GraphicsCommandList6_Function_Table::ResourceBarrierX) o_rbarrier_x;
decltype(D3D12GraphicsCommandList7_Function_Table::Barrier) o_barrier;
decltype(D3D12GraphicsCommandList6_Function_Table::DispatchMesh) o_mesh;
decltype(D3D12Device_Function_Table::CreateConstantBufferView) o_cbv;
decltype(D3D12Device_Function_Table::CreateShaderResourceView) o_srv;
decltype(D3D12Device_Function_Table::CreateUnorderedAccessView) o_uav;
decltype(D3D12Device_Function_Table::CreateRenderTargetView) o_rtv;
decltype(D3D12Device_Function_Table::CreateDepthStencilView) o_dsv;
decltype(D3D12Device_Function_Table::CreateSampler) o_sampler;
decltype(D3D12Device_Function_Table::CopyDescriptorsSimple) o_copy_simple;
decltype(D3D12Device_Function_Table::CreateSamplerX) o_sampler_x;
decltype(D3D12Device_Function_Table::CreatePlacedRawShaderResourceViewX) o_raw_srv;
decltype(D3D12Device_Function_Table::CreatePlacedRawUnorderedAccessViewX) o_raw_uav;
decltype(D3D12Device_Function_Table::CopyDescriptors) o_copy_many;
decltype(D3D12CommandQueue_Function_Table::ExecuteCommandLists) o_execute;
decltype(D3D12CommandQueue_Function_Table::ExecuteCommandLists2X) o_execute2;
decltype(D3D12CommandQueue_Function_Table::PresentX) o_present;
decltype(D3D12CommandQueue_Function_Table::CopyPageMappingsX) o_page_map;
decltype(D3D12CommandQueue_Function_Table::CopyPageMappingsBatchX) o_page_map_batch;
decltype(D3D12CommandQueue_Function_Table::Signal) o_qsignal;
decltype(D3D12CommandQueue_Function_Table::SignalX) o_qsignal_x;
decltype(D3D12CommandQueue_Function_Table::Wait) o_qwait;
decltype(D3D12CommandQueue_Function_Table::WaitX) o_qwait_x;

List* LL(void* list) { return static_cast<List*>((ID3D12GraphicsCommandList*)list); }

// ---- descriptor writes ------------------------------------------------------------------------------------------------
void D3DAPI w_cbv(ID3D12Device* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    o_cbv(d, desc, dest);
    Entry e;
    e.kind = E_CBV;
    e.a = desc ? desc->BufferLocation : 0;
    e.b = desc ? desc->SizeInBytes : 0;
    note_entry(dest.ptr, e);
}
void D3DAPI w_srv(ID3D12Device* d, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                  D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    o_srv(d, r, desc, dest);
    Entry e;
    e.kind = E_SRV;
    e.res = static_cast<Resource*>(r);
    if (desc) {
        e.dim = (uint8_t)desc->ViewDimension;
        e.format = (uint16_t)desc->Format;
        if (desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
            e.flags = (uint8_t)desc->Buffer.Flags;
            e.stride = desc->Buffer.StructureByteStride;
            e.a = desc->Buffer.FirstElement;
            e.b = desc->Buffer.NumElements;
        } else {
            e.mip = desc->Texture2D.MostDetailedMip;
        }
    } else if (e.res) {
        e.dim = (uint8_t)(e.res->dimension == 1 ? 1 : e.res->dimension + 1);
    }
    note_entry(dest.ptr, e);
}
void D3DAPI w_uav(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                  D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    o_uav(d, r, counter, desc, dest);
    Entry e;
    e.kind = E_UAV;
    e.res = static_cast<Resource*>(r);
    if (desc) {
        e.dim = (uint8_t)desc->ViewDimension;
        e.format = (uint16_t)desc->Format;
        if (desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            e.flags = (uint8_t)desc->Buffer.Flags;
            e.stride = desc->Buffer.StructureByteStride;
            e.a = desc->Buffer.FirstElement;
            e.b = desc->Buffer.NumElements;
        } else if (desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D) {
            e.mip = desc->Texture2D.MipSlice;
        } else if (desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
            e.mip = desc->Texture2DArray.MipSlice;
            e.slice = desc->Texture2DArray.FirstArraySlice;
        } else if (desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D) {
            e.mip = desc->Texture3D.MipSlice;
        }
    }
    note_entry(dest.ptr, e);
}
void D3DAPI w_rtv(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    o_rtv(d, r, desc, dest);
    Entry e;
    e.kind = E_RTV;
    e.res = static_cast<Resource*>(r);
    if (desc) {
        e.format = (uint16_t)desc->Format;
        e.dim = (uint8_t)desc->ViewDimension;
        if (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D) {
            e.mip = desc->Texture2D.MipSlice;
        } else if (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
            e.mip = desc->Texture2DArray.MipSlice;
            e.slice = desc->Texture2DArray.FirstArraySlice;
        }
    } else if (e.res) {
        e.format = e.res->format;
    }
    note_entry(dest.ptr, e);
}
void D3DAPI w_dsv(ID3D12Device* d, ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    o_dsv(d, r, desc, dest);
    Entry e;
    e.kind = E_DSV;
    e.res = static_cast<Resource*>(r);
    if (desc) {
        e.format = (uint16_t)desc->Format;
        e.flags = (uint8_t)desc->Flags;
        if (desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D) {
            e.mip = desc->Texture2D.MipSlice;
        } else if (desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY) {
            e.mip = desc->Texture2DArray.MipSlice;
            e.slice = desc->Texture2DArray.FirstArraySlice;
        }
    }
    note_entry(dest.ptr, e);
}
void D3DAPI w_sampler(ID3D12Device* d, const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    o_sampler(d, desc, dest);
    Entry e;
    e.kind = E_SAMPLER;
    note_entry(dest.ptr, e);
}
void D3DAPI w_sampler_x(ID3D12Device* d, const D3D12XBOX_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    o_sampler_x(d, desc, dest);
    Entry e;
    e.kind = E_SAMPLER;
    note_entry(dest.ptr, e);
}
void D3DAPI w_raw_srv(ID3D12Device* d, const D3D12_RESOURCE_DESC* rd, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* desc,
                      D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    o_raw_srv(d, rd, desc, dest);
    Entry e;
    e.kind = E_SRV;
    e.flags = 0x80;   // a placed raw view (no resource record: title memory described by the call)
    if (desc) {
        e.dim = (uint8_t)desc->ViewDimension;
        e.format = (uint16_t)desc->Format;
        if (e.dim != D3D12_SRV_DIMENSION_BUFFER) {
            e.a = desc->ResourceLocation;
        } else {
            // (the buffer's description: before 2026-12-04 not noted, so the dump said "elements 0, address 0")
            e.at = desc->ResourceLocation;
            e.a = desc->Buffer.FirstElement;
            e.b = desc->Buffer.NumElements;
            e.stride = desc->Buffer.StructureByteStride;
            e.flags |= (uint8_t)(desc->Buffer.Flags & 1);
        }
    }
    note_entry(dest.ptr, e);
}
void D3DAPI w_raw_uav(ID3D12Device* d, const D3D12_RESOURCE_DESC* rd, const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC* desc,
                      D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    o_raw_uav(d, rd, desc, dest);
    Entry e;
    e.kind = E_UAV;
    e.flags = 0x80;
    if (desc) {
        e.dim = (uint8_t)desc->ViewDimension;
        e.format = (uint16_t)desc->Format;
        if (e.dim == D3D12_UAV_DIMENSION_BUFFER) {
            e.at = desc->ResourceLocation;
            e.a = desc->Buffer.FirstElement;
            e.b = desc->Buffer.NumElements;
            e.stride = desc->Buffer.StructureByteStride;
            e.flags |= (uint8_t)(desc->Buffer.Flags & 1);
        } else {
            e.a = desc->ResourceLocation;
            if (e.dim == D3D12_UAV_DIMENSION_TEXTURE2D) e.mip = desc->Texture2D.MipSlice;
            if (e.dim == D3D12_UAV_DIMENSION_TEXTURE3D) e.mip = desc->Texture3D.MipSlice;
            if (e.dim == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
                e.mip = desc->Texture2DArray.MipSlice;
                e.slice = desc->Texture2DArray.FirstArraySlice;
            }
        }
    }
    note_entry(dest.ptr, e);
}
void copy_entries(uint64_t dest, uint64_t source, UINT count) {
    if (g_phase.load(std::memory_order_relaxed) >= 2) return;
    DescriptorHeap *dh, *sh;
    const uint64_t dk = entry_key(dest, &dh), sk = entry_key(source, &sh);
    if (!dk || !sk) {
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    if (g_verbose && g_phase.load() == 1 && g_out && g_writes_said++ < 400) {
        fprintf(g_out, "descriptor copy: %u from heap %p (type %d) entry %u (%s) to heap %p entry %u, thread %lu\n", count,
                sh->shadow, (int)sh->desc.Type, heap_index(sh, source), g_entries->count(sk) ? "known" : "NOT KNOWN", dh->shadow,
                heap_index(dh, dest), GetCurrentThreadId());
    }
    for (UINT i = 0; i < count; i++) {
        auto it = g_entries->find(sk + i);
        if (it != g_entries->end()) {
            (*g_entries)[dk + i] = it->second;
        } else {
            g_entries->erase(dk + i);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}
void D3DAPI w_copy_simple(ID3D12Device* d, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest, D3D12_CPU_DESCRIPTOR_HANDLE source,
                          D3D12_DESCRIPTOR_HEAP_TYPE type) {
    o_copy_simple(d, count, dest, source, type);
    copy_entries(dest.ptr, source.ptr, count);
}
void D3DAPI w_copy_many(ID3D12Device* d, UINT dest_count, const D3D12_CPU_DESCRIPTOR_HANDLE* dests, const UINT* dest_sizes,
                        UINT source_count, const D3D12_CPU_DESCRIPTOR_HANDLE* sources, const UINT* source_sizes,
                        D3D12_DESCRIPTOR_HEAP_TYPE type) {
    o_copy_many(d, dest_count, dests, dest_sizes, source_count, sources, source_sizes, type);
    const UINT stride = d->GetDescriptorSizeInOwordsFromHeapType(type) * 16;
    UINT di = 0, si = 0, doff = 0, soff = 0;
    while (di < dest_count && si < source_count) {
        const UINT dn = dest_sizes ? dest_sizes[di] : 1, sn = source_sizes ? source_sizes[si] : 1;
        if (doff >= dn) { di++; doff = 0; continue; }
        if (soff >= sn) { si++; soff = 0; continue; }
        const UINT run = (dn - doff) < (sn - soff) ? dn - doff : sn - soff;
        for (UINT i = 0; i < run; i++) {
            copy_entries(dests[di].ptr + (SIZE_T)(doff + i) * stride, sources[si].ptr + (SIZE_T)(soff + i) * stride, 1);
        }
        doff += run;
        soff += run;
    }
}

// ---- list state ---------------------------------------------------------------------------------------------------------
void list_begins(List* l) {
    decltype(g_lists->extract(l)) prior;
    AcquireSRWLockExclusive(&g_lock);
    prior = g_lists->extract(l);
    if (g_phase.load() == 1) {
        const uint64_t frame = counters.frames.load(std::memory_order_relaxed);
        const int id = g_list_ids++;
        const bool full = frame - g_frame < g_frames && g_selection->list(id);
        const bool values = frame - g_frame < g_value_frames;
        if (full || values) {
            auto& s = (*g_lists)[l];
            s.id = id;
            s.frame = frame;
            s.dump = true;
            s.full = full;
            s.values = values;
            if (full) say(&s, "list L%02d (%p, type %d) reset in the dump frame (frames %llu)", id, l, (int)l->m_Type, frame);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (prior) give_up_recording(prior.mapped());
}
HRESULT D3DAPI w_reset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
    HRESULT hr = o_reset(list, a, p);
    if (SUCCEEDED(hr)) {
        list_begins(LL(list));
    }
    return hr;
}
HRESULT D3DAPI w_reset_x(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* a, ID3D12PipelineState* p,
                         D3D12XBOX_COMMAND_LIST_RESET_FLAGS f) {
    HRESULT hr = o_reset_x(list, a, p, f);
    if (SUCCEEDED(hr)) {
        list_begins(LL(list));
    }
    return hr;
}
HRESULT D3DAPI w_close(ID3D12GraphicsCommandList* list) {
    List* l = LL(list);
    if (ListState* s = state_of(l)) {
        pass_end(l, s, "Close");
        if (!s->full) return o_close(list);
        say(s, "list L%02d closed: %u draws, %u passes", s->id, s->draws, s->passes);
        AcquireSRWLockExclusive(&g_lock);
        if (g_out) {
            fputs(s->text.c_str(), g_out);
        }
        s->text.clear();
        ReleaseSRWLockExclusive(&g_lock);
    }
    return o_close(list);
}
void D3DAPI w_pipeline(ID3D12GraphicsCommandList* list, ID3D12PipelineState* p) {
    o_pipeline(list, p);
    if (ListState* s = state_of(LL(list))) {
        Pipeline* q = static_cast<Pipeline*>(p);
        (q && q->compute ? s->compute_pipeline : s->graphics_pipeline) = q;
    }
}
void D3DAPI w_groot(ID3D12GraphicsCommandList* list, ID3D12RootSignature* r) {
    o_groot(list, r);
    if (ListState* s = state_of(LL(list))) {
        s->root_graphics = static_cast<RootSignature*>(r);
        for (RootArg& a : s->graphics) a = RootArg{};
    }
}
void D3DAPI w_croot(ID3D12GraphicsCommandList* list, ID3D12RootSignature* r) {
    o_croot(list, r);
    if (ListState* s = state_of(LL(list))) {
        s->root_compute = static_cast<RootSignature*>(r);
        for (RootArg& a : s->compute) a = RootArg{};
    }
}
void table(ListState* s, RootArg* args, UINT index, uint64_t handle, bool zero) {
    RootArg& a = args[index & 63];
    a.type = 1;
    DescriptorHeap* heap;
    a.value = entry_key(handle, &heap);
    a.base_index = heap ? heap_index(heap, handle) : 0;
    a.shadow = heap ? (uint64_t)(uintptr_t)heap->shadow : 0;
    a.heap = heap;
    a.zero = zero;
}
void D3DAPI w_gtable(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE base) {
    const uint32_t zero = LL(list)->calls.zero_tables;
    o_gtable(list, index, base);
    if (ListState* s = state_of(LL(list))) table(s, s->graphics, index, base.ptr, LL(list)->calls.zero_tables != zero);
}
void D3DAPI w_ctable(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE base) {
    const uint32_t zero = LL(list)->calls.zero_tables;
    o_ctable(list, index, base);
    if (ListState* s = state_of(LL(list))) table(s, s->compute, index, base.ptr, LL(list)->calls.zero_tables != zero);
}
#define W_VIEW(name, orig, args, type_)                                                                  \
    void D3DAPI name(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS at) {      \
        const uint32_t zero = LL(list)->calls.zero_root_views;                                         \
        orig(list, index, at);                                                                         \
        if (ListState* s = state_of(LL(list))) {                                                       \
            RootArg& a = s->args[index & 63];                                                          \
            a.type = type_;                                                                            \
            a.value = at;                                                                              \
            a.zero = LL(list)->calls.zero_root_views != zero;                                          \
        }                                                                                              \
    }
W_VIEW(w_gcbv, o_gcbv, graphics, 2)
W_VIEW(w_gsrv, o_gsrv, graphics, 3)
W_VIEW(w_guav, o_guav, graphics, 4)
W_VIEW(w_ccbv, o_ccbv, compute, 2)
W_VIEW(w_csrv, o_csrv, compute, 3)
W_VIEW(w_cuav, o_cuav, compute, 4)
void constants(ListState* s, RootArg* args, UINT index, UINT count, const void* data, UINT offset) {
    RootArg& a = args[index & 63];
    a.type = 5;
    for (UINT i = 0; i < count; i++) {
        if (offset + i < 16) {
            a.constants[offset + i] = ((const uint32_t*)data)[i];
        }
    }
    if (offset + count > a.constant_count) {
        a.constant_count = offset + count < 16 ? offset + count : 16;
    }
}
void D3DAPI w_gconst(ID3D12GraphicsCommandList* list, UINT index, UINT value, UINT offset) {
    o_gconst(list, index, value, offset);
    if (ListState* s = state_of(LL(list))) constants(s, s->graphics, index, 1, &value, offset);
}
void D3DAPI w_cconst(ID3D12GraphicsCommandList* list, UINT index, UINT value, UINT offset) {
    o_cconst(list, index, value, offset);
    if (ListState* s = state_of(LL(list))) constants(s, s->compute, index, 1, &value, offset);
}
void D3DAPI w_gconsts(ID3D12GraphicsCommandList* list, UINT index, UINT count, const void* data, UINT offset) {
    o_gconsts(list, index, count, data, offset);
    if (ListState* s = state_of(LL(list))) constants(s, s->graphics, index, count, data, offset);
}
void D3DAPI w_cconsts(ID3D12GraphicsCommandList* list, UINT index, UINT count, const void* data, UINT offset) {
    o_cconsts(list, index, count, data, offset);
    if (ListState* s = state_of(LL(list))) constants(s, s->compute, index, count, data, offset);
}
void D3DAPI w_targets(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL single,
                      const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
    List* l = LL(list);
    ListState* s = state_of(l);
    if (s) {
        pass_end(l, s, "OMSetRenderTargets");
    }
    o_targets(list, count, targets, single, depth);
    if (s) {
        s->rt_count = count > 8 ? 8 : count;
        const uint64_t first = count ? entry_key(targets[0].ptr) : 0;   // one range: entries first, first + 1, ...
        for (UINT i = 0; i < s->rt_count; i++) {
            s->rtv[i] = single ? first + i : entry_key(targets[i].ptr);
        }
        s->dsv = depth ? entry_key(depth->ptr) : 0;
        say(s, "  render targets: %u%s%s", count, depth ? " + depth" : "", single && count > 1 ? " (one range)" : "");
    }
}
void D3DAPI w_viewports(ID3D12GraphicsCommandList* list, UINT count, const D3D12_VIEWPORT* v) {
    o_viewports(list, count, v);
    if (ListState* s = state_of(LL(list)); s && count && v) s->viewport = v[0];
}
void D3DAPI w_scissors(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RECT* r) {
    o_scissors(list, count, r);
    if (ListState* s = state_of(LL(list)); s && count && r) s->scissor = r[0];
}
void D3DAPI w_topology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY t) {
    o_topology(list, t);
    if (ListState* s = state_of(LL(list))) s->topology = (uint32_t)t;
}
void D3DAPI w_clear_rt(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE view, const FLOAT c[4], UINT n, const D3D12_RECT* r) {
    List* l = LL(list);
    ListState* s = state_of(l);
    if (s) {
        pass_end(l, s, "ClearRenderTargetView");
        Entry e;
        const bool found = find_entry(entry_key(view.ptr), &e);
        say(s, "  clear render target %s (resource %p host %p) to %.3f %.3f %.3f %.3f, %u rects", found ? "" : "(unknown view)",
            found ? e.res : nullptr, found && nullptr, c[0], c[1], c[2], c[3], n);
    }
    const uint32_t before = l->host_work;
    o_clear_rt(list, view, c, n, r);
    if (!s || before == l->host_work) return;
    const uint64_t key = entry_key(view.ptr);
    if (std::find(s->rtv, s->rtv + s->rt_count, key) != s->rtv + s->rt_count) {
        ++s->pass_draws;
        s->pass_selected |= g_selection->program(0);
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    const auto it = g_entries->find(key);
    if (it != g_entries->end() && it->second.kind == E_RTV) {
        if (s->full && g_selection->program(0) && snapshot(l, s, it->second, Usage::render, "clear"))
            s->last_pass = s->passes;
        target_values(l, s, it->second, Usage::render, "clear");
    }
    ReleaseSRWLockExclusive(&g_lock);
    ++s->passes;
}
void D3DAPI w_clear_depth(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE view, D3D12_CLEAR_FLAGS f, FLOAT d,
                          UINT8 st, UINT n, const D3D12_RECT* r) {
    List* l = LL(list);
    if (ListState* s = state_of(l)) {
        pass_end(l, s, "ClearDepthStencilView");
        say(s, "  clear depth (flags %#x) to %.3f stencil %u", (unsigned)f, d, st);
    }
    o_clear_depth(list, view, f, d, st, n, r);
}
const char* host_name(ID3D12Resource* r) {
    static thread_local char t[64];
    Resource* x = static_cast<Resource*>(r);
    snprintf(t, sizeof t, "%p (host %p)", x, x ? x->h : nullptr);
    return t;
}

void remember_legacy(ListState& s, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
    for (UINT i = 0; i < count; ++i) {
        const auto& b = barriers[i];
        if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
        auto* r = static_cast<Resource*>(b.Transition.pResource);
        if (!r || !r->h || r->dimension == D3D12_RESOURCE_DIMENSION_BUFFER) continue;
        s.transitions.push_back({r, r->h, {b.Transition.Subresource}, unsigned(host_state(b.Transition.StateAfter)), false,
                                 b.Flags != D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY});
    }
}
void D3DAPI w_copy_resource(ID3D12GraphicsCommandList* list, ID3D12Resource* d, ID3D12Resource* src) {
    List* l = LL(list);
    if (ListState* s = state_of(l)) {
        pass_end(l, s, "CopyResource");
        std::string a = host_name(d);
        say(s, "  CopyResource to %s from %s", a.c_str(), host_name(src));
    }
    o_copy_resource(list, d, src);
}
void D3DAPI w_copy_texture(ID3D12GraphicsCommandList* list, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z,
                           const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    List* l = LL(list);
    if (ListState* s = state_of(l)) {
        pass_end(l, s, "CopyTextureRegion");
        std::string a = host_name(d->pResource);
        say(s, "  CopyTextureRegion to %s (type %d) from %s (type %d)", a.c_str(), (int)d->Type, host_name(src->pResource),
            (int)src->Type);
    }
    o_copy_texture(list, d, x, y, z, src, box);
}
void D3DAPI w_copy_buffer(ID3D12GraphicsCommandList* list, ID3D12Resource* d, UINT64 doff, ID3D12Resource* src, UINT64 soff,
                          UINT64 bytes) {
    List* l = LL(list);
    if (ListState* s = state_of(l)) {
        pass_end(l, s, "CopyBufferRegion");
        std::string a = host_name(d);
        say(s, "  CopyBufferRegion %llu bytes to %s from %s", bytes, a.c_str(), host_name(src));
    }
    o_copy_buffer(list, d, doff, src, soff, bytes);
}
D3D12XBOX_RESOURCE_BARRIER_ACTIONS D3DAPI w_rbarrier(ID3D12GraphicsCommandList* list, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    g_legacy++;
    List* l = LL(list);
    if (ListState* s = state_of(l)) {
        pass_end(l, s, "ResourceBarrier");
        remember_legacy(*s, n, b);
    }
    const auto result = o_rbarrier(list, n, b);
    return result;
}
void D3DAPI w_rbarrier_x(ID3D12GraphicsCommandList6* list, UINT n, const D3D12_RESOURCE_BARRIER* b,
                         D3D12XBOX_RESOURCE_BARRIER_SHARED_FLAGS f, D3D12XBOX_RESOURCE_BARRIER_SUMMARY_ACTIONS* a) {
    g_legacy++;
    List* l = LL(list);
    if (ListState* s = state_of(l)) {
        pass_end(l, s, "ResourceBarrierX");
        remember_legacy(*s, n, b);
    }
    o_rbarrier_x(list, n, b, f, a);
}
void D3DAPI w_barrier(ID3D12GraphicsCommandList7* list, UINT32 n, const D3D12_BARRIER_GROUP* g) {
    g_enhanced++;
    List* l = LL(list);
    if (ListState* s = state_of(l)) {
        pass_end(l, s, "Barrier");
        for (UINT32 group = 0; group < n; ++group) {
            if (g[group].Type != D3D12_BARRIER_TYPE_TEXTURE) continue;
            for (UINT32 i = 0; i < g[group].NumBarriers; ++i) {
                const auto& b = g[group].pTextureBarriers[i];
                auto* r = static_cast<Resource*>(b.pResource);
                if (!r || !r->h) continue;
                s->transitions.push_back({r, r->h, b.Subresources, unsigned(host_layout(b.LayoutAfter)), true,
                                          b.SyncAfter != D3D12_BARRIER_SYNC_SPLIT && b.SyncAfter != D3D12_BARRIER_SYNC_NONE});
            }
        }
    }
    o_barrier(list, n, g);
}
uint32_t host_work(const List* l) { return l->calls.draws + l->calls.dispatches; }
void D3DAPI w_draw(ID3D12GraphicsCommandList* list, UINT v, UINT i, UINT fv, UINT fi) {
    List* l = LL(list);
    const uint32_t before = host_work(l);
    if (g_verbose && g_phase.load(std::memory_order_relaxed) == 1) g_draw_probe.take();
    o_draw(list, v, i, fv, fi);
    if (ListState* s = state_of(l)) {
        char what[96];
        snprintf(what, sizeof what, "DrawInstanced(%u vertices, %u instances)", v, i);
        draw_text(l, s, what, host_work(l) != before);
        if (g_each_draw) pass_end(l, s, "after the draw");
    }
}
void D3DAPI w_draw_indexed(ID3D12GraphicsCommandList* list, UINT n, UINT i, UINT fi, INT bv, UINT fin) {
    List* l = LL(list);
    const uint32_t before = host_work(l);
    if (g_verbose && g_phase.load(std::memory_order_relaxed) == 1) g_draw_probe.take();
    o_draw_indexed(list, n, i, fi, bv, fin);
    if (ListState* s = state_of(l)) {
        char what[96];
        snprintf(what, sizeof what, "DrawIndexedInstanced(%u indices, %u instances)", n, i);
        draw_text(l, s, what, host_work(l) != before);
        if (g_each_draw) pass_end(l, s, "after the draw");
    }
}
void D3DAPI w_mesh(ID3D12GraphicsCommandList6* list, UINT x, UINT y, UINT z) {
    List* l = LL(list);
    const uint32_t before = host_work(l);
    if (g_verbose && g_phase.load(std::memory_order_relaxed) == 1) g_draw_probe.take();
    o_mesh(list, x, y, z);
    if (ListState* s = state_of(l)) {
        char what[96];
        snprintf(what, sizeof what, "DispatchMesh(%u, %u, %u)", x, y, z);
        draw_text(l, s, what, host_work(l) != before);
    }
}
// No shader reflection exists for a refused translation. Still report a
// bounded candidate binding set so a missing producer's table can be traced.
// The entries describe the table, NOT proof of any shader read or write.
// This diagnostic is metadata-only and takes no additional GPU snapshots.
void leftout_compute_tables(ListState* s) {
    const RootSignature* rs = s->root_compute;
    if (!rs) return;
    for (uint32_t p = 0; p < rs->params && p < 64; ++p) {
        const RootArg& a = s->compute[p];
        if (a.type >= 2 && a.type <= 4) {
            say(s, "      cs left-out candidate param %u root %s: %#llx%s", p,
                a.type == 2 ? "CBV" : a.type == 3 ? "SRV" : "UAV", a.value,
                a.zero ? " -> THE ZERO BUFFER" : "");
        } else if (a.type == 1 && rs->table_span) {
            const uint32_t span = rs->table_span[p];
            const uint32_t bounded = (std::min)(span, 64u);
            if (span == UINT32_MAX) {
                say(s, "      cs left-out candidate param %u table at heap entry %u: unbounded (not listed)", p, a.base_index);
                continue;
            }
            say(s, "      cs left-out candidate param %u table at heap entry %u: %u of %u slots%s",
                p, a.base_index, bounded, span, a.zero ? " (table bound to entry 0)" : "");
            for (uint32_t i = 0; i < bounded; ++i) {
                Entry e;
                if (find_entry(a.value + i, &e))
                    say(s, "      cs left-out candidate param %u table entry %u (heap entry %u): %s",
                        p, i, a.base_index + i, entry_text(e).c_str());
            }
        }
    }
}
void dispatch_text(List* l, ListState* s, const char* call, bool ran, const SkipProbe& probe) {
    const Pipeline* p = s->compute_pipeline;
    const Pipeline* b = p && p->base ? p->base : p;
    if (!b) return;
    const auto state = b->state.load(std::memory_order_acquire);
    const bool selected = s->full && g_selection->program(b->key);
    const auto* refl = state == kPipelineReady ? static_cast<const xs::Reflection*>(b->dred_reflection) : nullptr;
    if (selected) {
        const auto why = state == kPipelineStandin ? b->verdict : l->compute_verdict;
        say(s, "  %s %s; key %016llx, verdict %u%s", call, ran ? "RAN ON THE HOST" : "left out",
            b->key, why, g_verbose && !ran ? probe.rose().c_str() : "");
        if (g_verbose && refl)
            bindings_text(s, s->compute, refl->bindings, l, true,
                          g_words_bytes && std::find(g_words_programs.begin(), g_words_programs.end(), b->key) != g_words_programs.end());
        else if (g_verbose && !ran)
            leftout_compute_tables(s);
    }
    const bool uav = ran && selected && (g_uav_snaps || !g_selection->addresses.empty()) &&
        (g_uav_programs.empty() || std::binary_search(g_uav_programs.begin(), g_uav_programs.end(), b->key));
    if (!refl || !(uav || s->values)) return;
    bool taken = false;
    for (const auto& binding : refl->bindings) {
        if (binding.root_type != 3 || binding.cls > 1 || binding.root_param >= 64) continue;
        const bool writes = binding.cls == 1 && binding.written && ran;
        const RootArg& root = s->compute[binding.root_param];
        if (root.type != 1 || root.zero) continue;
        unsigned selector = 0;
        if (s->values) {
            for (size_t i = 0; i < g_value_bindings->size(); ++i) {
                const auto& source = (*g_value_bindings)[i];
                if (source.key == b->key && source.root == binding.root_param && source.slot == binding.table_index) {
                    selector = unsigned(g_value_addresses->size() + i + 1);
                    break;
                }
            }
        }
        if (!writes && !selector) continue;
        AcquireSRWLockExclusive(&g_lock);
        const auto it = g_entries->find(root.value + binding.table_index);
        if (it != g_entries->end() && it->second.kind == (binding.cls == 1 ? E_UAV : E_SRV) && live(it->second)) {
            const Entry& e = it->second;
            // If installed-view evidence is available, never copy a different
            // backing from the mutable title descriptor at this slot.
            const auto installed = dred::bound_view(l, true, binding.root_param, binding.table_index);
            auto* raw = writes && !e.res && (e.flags & 0x80) && e.dim != 1 && e.a && installed.object ? texture_target_ref(e.a) : nullptr;
            const bool matching = e.res ? !writes || !installed.version || installed.object == (uintptr_t)e.res->h :
                                         raw && installed.object == (uintptr_t)raw;
            if (matching) {
                char what[60];
                snprintf(what, sizeof what, "%s%u_%u", binding.cls == 1 ? "uav" : "srv",
                         binding.root_param, binding.table_index);
                if (writes && uav && snapshot(l, s, e, Usage::uav, what, 0, 0, false, raw)) {
                    s->last_pass = s->passes;
                    taken = true;
                }
                if (writes) {
                    const size_t old = s->snaps.size();
                    target_values(l, s, e, Usage::uav, what, raw, b->key);
                    taken |= old != s->snaps.size();
                }
                if (selector && (writes || (binding.cls == 0 && e.dim == 1))) {
                    const size_t old = s->snaps.size();
                    snapshot(l, s, e, writes ? Usage::uav : Usage::shader_read, what, selector, 0, !ran, raw);
                    taken |= old != s->snaps.size();
                }
            }
            if (raw) raw->Release();
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (taken) ++s->passes;
}

void D3DAPI w_dispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z) {
    List* l = LL(list);
    ListState* s = state_of(l);
    thread_local SkipProbe probe;
    if (s) {
        pass_end(l, s, "Dispatch");
        if (g_verbose) probe.take();
    }
    const uint32_t before = host_work(l);
    o_dispatch(list, x, y, z);
    if (s) {
        char call[72];
        snprintf(call, sizeof call, "Dispatch(%u, %u, %u)", x, y, z);
        dispatch_text(l, s, call, host_work(l) != before, probe);
    }
}
void D3DAPI w_dispatch_x(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z, D3D12XBOX_DISPATCH_FLAGS flags) {
    List* l = LL(list);
    ListState* s = state_of(l);
    thread_local SkipProbe probe;
    if (s) {
        pass_end(l, s, "DispatchX");
        if (g_verbose) probe.take();
    }
    const uint32_t before = host_work(l);
    o_dispatch_x(list, x, y, z, flags);
    if (s) {
        char call[96];
        snprintf(call, sizeof call, "DispatchX(%u, %u, %u, flags %#x)", x, y, z, (unsigned)flags);
        dispatch_text(l, s, call, host_work(l) != before, probe);
    }
}
void D3DAPI w_indirect(ID3D12GraphicsCommandList* list, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args,
                       UINT64 off, ID3D12Resource* count, UINT64 coff) {
    List* l = LL(list);
    ListState* s = state_of(l);
    const bool compute = sig && static_cast<CommandSignature*>(sig)->dispatch;
    thread_local SkipProbe probe;
    if (s) {
        pass_end(l, s, "ExecuteIndirect");
        if (g_verbose) (compute ? probe : g_draw_probe).take();
    }
    // Diagnostic only, before even a refused ExecuteIndirect. The record's
    // own resource is authoritative; the recorded UAV bindings cannot prove
    // who last wrote the argument bytes. Copy only one ordinary dispatch
    // record, through the existing budgeted and fence-owned readback path.
    if (g_ei_values && s && s->values && compute && max == 1 && !count && args &&
        static_cast<const CommandSignature*>(sig)->stride == sizeof(D3D12_DISPATCH_ARGUMENTS)) {
        auto* a = static_cast<Resource*>(args);
        const Pipeline* p = s->compute_pipeline;
        const Pipeline* base = p && p->base ? p->base : p;
        const bool selected = g_value_programs.empty() ||
            (base && std::binary_search(g_value_programs.begin(), g_value_programs.end(), base->key));
        if (selected && a->dimension == D3D12_RESOURCE_DIMENSION_BUFFER && a->address &&
            off <= a->width && a->width - off >= sizeof(D3D12_DISPATCH_ARGUMENTS) &&
            !(off & 3) && a->h) {
            const uint64_t address = a->address + off;
            auto at = std::find(g_value_addresses->begin(), g_value_addresses->end(), address);
            if (address >= a->address && at != g_value_addresses->end()) {
                AcquireSRWLockExclusive(&g_lock);
                auto [it, added] = g_resources->try_emplace(a, 0);
                if (added) it->second = ++g_lifetime;
                Entry e{};
                e.kind = E_SRV;
                e.dim = 1;
                e.stride = 4;
                e.b = off / 4 + sizeof(D3D12_DISPATCH_ARGUMENTS) / 4;
                e.res = a;
                e.life = it->second;
                const unsigned selector = unsigned(at - g_value_addresses->begin() + 1);
                const size_t old = s->snaps.size();
                ++g_ei_value_asks;
                if (snapshot(l, s, e, Usage::shader_read, "ei_args", selector, address) &&
                    s->snaps.size() > old) ++g_ei_value_records, ++s->passes;
                ReleaseSRWLockExclusive(&g_lock);
            }
        }
    }
    const uint32_t before = l->host_work;
    o_indirect(list, sig, max, args, off, count, coff);
    if (!s) return;
    char call[160];
    // (chain2: the title addresses of the argument and count buffers, so the producer of an indirect dispatch's
    // arguments can be found among the UAV writers of the frame)
    const auto* a = static_cast<const Resource*>(args);
    const auto* c = static_cast<const Resource*>(count);
    snprintf(call, sizeof call, "ExecuteIndirect(max %u, %s, stride %u, args %#llx, count %#llx)", max,
             compute ? "dispatches" : "draws", sig ? static_cast<const CommandSignature*>(sig)->stride : 0,
             a ? (unsigned long long)(a->address + off) : 0ull, c ? (unsigned long long)(c->address + coff) : 0ull);
    const bool recorded = l->host_work != before;
    if (compute) {
        dispatch_text(l, s, call, recorded, probe);
    } else {
        draw_text(l, s, call, recorded);
    }
}

// ---- queues: order of submission, the present, the end of the frame -------------------------------------------------
// Block the reader from mapping destinations while a replay is being handed
// to D3D12. The title's submission itself runs outside the diagnostic locks.
void mark_submitting(UINT count, ID3D12CommandList* const* lists) {
    AcquireSRWLockExclusive(&g_submit);
    AcquireSRWLockExclusive(&g_lock);
    for (UINT i = 0; i < count; ++i) {
        const auto it = g_lists->find(LL((ID3D12GraphicsCommandList*)lists[i]));
        if (it == g_lists->end()) continue;
        for (const auto& snap : it->second.snaps) ++snap->submitting;
    }
    ReleaseSRWLockExclusive(&g_lock);
    ReleaseSRWLockExclusive(&g_submit);
}

void submitted(Queue* q, UINT count, ID3D12CommandList* const* lists) {
    AcquireSRWLockExclusive(&g_lock);
    std::vector<Snap*> batch;
    for (UINT i = 0; i < count; i++) {
        const auto* l = LL((ID3D12GraphicsCommandList*)lists[i]);
        const auto it = g_lists->find(l);
        if (it == g_lists->end()) continue;
        auto& s = it->second;
        const bool executed = !l->open && !l->host_empty && !l->close_failed && !l->closed_by_us && !l->host_refused &&
            !l->gpu_left_out && !(l->d16_checks && l->d16_refused_at_submit) && !l->typed_refused_at_submit &&
            !l->alias_refused_at_submit;
        // Why a submitted list's GPU work was left out (the checks of xs_queue.cpp execute()), so a pass whose
        // commands "RAN ON THE HOST" at recording but never reached the GPU can be told apart in frame.txt.
        if (g_out && s.full)
            fprintf(g_out, "submitted: list L%02d on queue %p (type %d)%s%s%s%s%s%s%s\n", s.id, q, (int)q->desc.Type,
                    executed ? "" : "; GPU WORK LEFT OUT:", l->host_refused ? " host state" : "",
                    l->d16_checks && l->d16_refused_at_submit ? " d16 view proof" : "",
                    l->typed_refused_at_submit ? " typed view proof" : "",
                    l->alias_refused_at_submit ? " volatile raw UAV alias table changed" : "",
                    l->open || l->close_failed || l->closed_by_us ? " not closed by the title" : "",
                    l->host_empty ? " empty" : "");
        for (auto& snap : s.snaps) {
            --snap->submitting;
            if (!executed || snap->done || (!snap->value && g_last_pass && snap->pass != s.last_pass)) continue;
            if (!snap->queued) {
                if (g_phase.load() >= 3) continue;
                snap->queued = true;
                g_pending->push_back(snap);
            }
            batch.push_back(snap.get());
        }
    }
    if (!batch.empty()) {
        AcquireSRWLockExclusive(&q->submit_lock);
        const uint64_t value = ++q->progress_value;
        const HRESULT hr = q->h->Signal(q->progress, value);
        ReleaseSRWLockExclusive(&q->submit_lock);
        for (auto* snap : batch) {
            const auto it = std::find_if(snap->fences.begin(), snap->fences.end(),
                [&](const auto& point) { return point.fence == q->progress; });
            if (it == snap->fences.end()) {
                q->progress->AddRef();
                snap->fences.push_back({q->progress, SUCCEEDED(hr) ? value : UINT64_MAX});
            } else {
                it->value = SUCCEEDED(hr) ? value : UINT64_MAX;
            }
        }
        SetEvent(g_wake);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// (rootfar2, diagnosis) the queue's own events while the dump frame is recorded and submitted, in order with the
// "submitted:" lines: page mappings (the console applies them on the queue's timeline; the layer at the call, TODO D10),
// signals and waits. One line each.
static bool queue_events_on() {
    const int phase = g_phase.load(std::memory_order_relaxed);
    return (phase == 1 || phase == 2) && g_out;
}
static void queue_event(const char* fmt, ...) {
    char text[1600];
    va_list a;
    va_start(a, fmt);
    vsnprintf(text, sizeof text, fmt, a);
    va_end(a);
    AcquireSRWLockExclusive(&g_lock);
    if (g_out) fprintf(g_out, "%s\n", text);
    ReleaseSRWLockExclusive(&g_lock);
}
static void page_map_text(ID3D12CommandQueue* q, UINT n, const D3D12XBOX_PAGE_MAPPING_BATCH* b, UINT64 pool, UINT flags) {
    std::string out;
    uint64_t pages = 0;
    const uint64_t page = (flags & D3D12XBOX_PAGE_MAPPING_FLAG_2MB_PAGES) ? (2ull << 20) : 65536;
    unsigned shown = 0;
    for (UINT i = 0; i < n; ++i) {
        uint64_t to = b[i].DestinationAddress;
        for (UINT r = 0; r < b[i].RangeCount; ++r) {
            const auto& g = b[i].pRanges[r];
            pages += g.PageCount;
            if (shown++ < 24) {
                char t[96];
                snprintf(t, sizeof t, " [%#llx +%u %s]", (unsigned long long)to, g.PageCount,
                         g.RangeType == D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_NULL_PAGES ? "null"
                         : g.RangeType == D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_CONSTANT_PAGE_INDEX ? "const"
                         : g.RangeType == D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES ? "pages" : "skip");
                out += t;
            }
            to += (uint64_t)g.PageCount * page;
        }
    }
    queue_event("queue %p: page mappings, %u batches, %llu pages (pool %#llx, flags %#x):%s%s", q, n,
                (unsigned long long)pages, (unsigned long long)pool, flags, out.c_str(), shown > 24 ? " ..." : "");
}
HRESULT D3DAPI w_page_map(ID3D12CommandQueue* q, D3D12_GPU_VIRTUAL_ADDRESS to, UINT n, const D3D12XBOX_PAGE_MAPPING_RANGE* r,
                          D3D12_GPU_VIRTUAL_ADDRESS pool, UINT pool_pages, D3D12XBOX_PAGE_MAPPING_FLAGS f) {
    if (queue_events_on()) {
        D3D12XBOX_PAGE_MAPPING_BATCH b{to, n, r};
        page_map_text(q, 1, &b, pool, (UINT)f);
    }
    return o_page_map(q, to, n, r, pool, pool_pages, f);
}
HRESULT D3DAPI w_page_map_batch(ID3D12CommandQueue* q, UINT n, const D3D12XBOX_PAGE_MAPPING_BATCH* b,
                                D3D12_GPU_VIRTUAL_ADDRESS pool, UINT pool_pages, D3D12XBOX_PAGE_MAPPING_FLAGS f) {
    if (queue_events_on()) page_map_text(q, n, b, pool, (UINT)f);
    return o_page_map_batch(q, n, b, pool, pool_pages, f);
}
HRESULT D3DAPI w_qsignal(ID3D12CommandQueue* q, ID3D12Fence* fence, UINT64 v) {
    if (queue_events_on()) queue_event("queue %p: Signal(fence %p, %llu)", q, fence, (unsigned long long)v);
    return o_qsignal(q, fence, v);
}
HRESULT D3DAPI w_qsignal_x(ID3D12CommandQueue* q, ID3D12Fence* fence, UINT64 v, D3D12XBOX_FLUSH flush) {
    if (queue_events_on()) queue_event("queue %p: SignalX(fence %p, %llu)", q, fence, (unsigned long long)v);
    return o_qsignal_x(q, fence, v, flush);
}
HRESULT D3DAPI w_qwait(ID3D12CommandQueue* q, ID3D12Fence* fence, UINT64 v) {
    if (queue_events_on()) queue_event("queue %p: Wait(fence %p, %llu)", q, fence, (unsigned long long)v);
    return o_qwait(q, fence, v);
}
HRESULT D3DAPI w_qwait_x(ID3D12CommandQueue* q, ID3D12Fence* fence, UINT64 v, D3D12XBOX_SYNC_PARAMS* p) {
    if (queue_events_on()) queue_event("queue %p: WaitX(fence %p, %llu)", q, fence, (unsigned long long)v);
    return o_qwait_x(q, fence, v, p);
}

void D3DAPI w_execute(ID3D12CommandQueue* q, UINT count, ID3D12CommandList* const* lists) {
    const bool copying = !g_writer_done.load(std::memory_order_relaxed) && g_live_recordings.load(std::memory_order_acquire);
    if (copying) mark_submitting(count, lists);
    o_execute(q, count, lists);
    if (copying) submitted(static_cast<Queue*>(q), count, lists);
}
void D3DAPI w_execute2(ID3D12CommandQueue* q, UINT count, ID3D12CommandList* const* lists, D3D12XBOX_FRAME_PIPELINE_TOKEN t,
                       D3D12XBOX_EXECUTE_COMMAND_LIST_FLAGS f) {
    const bool copying = !g_writer_done.load(std::memory_order_relaxed) && g_live_recordings.load(std::memory_order_acquire);
    if (copying) mark_submitting(count, lists);
    o_execute2(q, count, lists, t, f);
    if (copying) submitted(static_cast<Queue*>(q), count, lists);
}

// Statistics and a picture of one snapshot.
void decode(const uint8_t* p, host::DXGI_FORMAT f, double out[4], unsigned* bytes) {
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    using dump_format::half;
    switch (f) {
    case host::DXGI_FORMAT_R8G8B8A8_UNORM: case host::DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case host::DXGI_FORMAT_R8G8B8A8_TYPELESS:
        for (int c = 0; c < 4; c++) out[c] = p[c] / 255.0f;
        *bytes = 4; return;
    case host::DXGI_FORMAT_R8G8B8A8_UINT:
        for (int c = 0; c < 4; c++) out[c] = p[c];
        *bytes = 4; return;
    case host::DXGI_FORMAT_B8G8R8A8_UNORM: case host::DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case host::DXGI_FORMAT_B8G8R8A8_TYPELESS:
        out[0] = p[2] / 255.0f, out[1] = p[1] / 255.0f, out[2] = p[0] / 255.0f, out[3] = p[3] / 255.0f;
        *bytes = 4; return;
    case host::DXGI_FORMAT_B8G8R8X8_UNORM: case host::DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case host::DXGI_FORMAT_B8G8R8X8_TYPELESS:
        out[0] = p[2] / 255.0f, out[1] = p[1] / 255.0f, out[2] = p[0] / 255.0f;
        *bytes = 4; return;
    case host::DXGI_FORMAT_R10G10B10A2_UNORM: case host::DXGI_FORMAT_R10G10B10A2_TYPELESS: {
        const uint32_t v = *(const uint32_t*)p;
        out[0] = (v & 1023) / 1023.0f, out[1] = ((v >> 10) & 1023) / 1023.0f, out[2] = ((v >> 20) & 1023) / 1023.0f;
        out[3] = (v >> 30) / 3.0f;
        *bytes = 4; return;
    }
    case host::DXGI_FORMAT_R11G11B10_FLOAT: case host::DXGI_FORMAT_R9G9B9E5_SHAREDEXP: {
        const uint32_t v = *(const uint32_t*)p;
        float rgba[4];
        if (f == host::DXGI_FORMAT_R9G9B9E5_SHAREDEXP) dump_format::rgb9e5(v, rgba);
        else dump_format::r11g11b10(v, rgba);
        for (int c = 0; c < 4; c++) out[c] = rgba[c];
        *bytes = 4; return;
    }
    case host::DXGI_FORMAT_R16G16B16A16_FLOAT: case host::DXGI_FORMAT_R16G16B16A16_TYPELESS:
        for (int c = 0; c < 4; c++) out[c] = half(((const uint16_t*)p)[c]);
        *bytes = 8; return;
    case host::DXGI_FORMAT_R16G16B16A16_UNORM:
        for (int c = 0; c < 4; c++) out[c] = ((const uint16_t*)p)[c] / 65535.0f;
        *bytes = 8; return;
    case host::DXGI_FORMAT_R16G16_FLOAT: case host::DXGI_FORMAT_R16G16_TYPELESS:
        out[0] = half(((const uint16_t*)p)[0]), out[1] = half(((const uint16_t*)p)[1]);
        *bytes = 4; return;
    case host::DXGI_FORMAT_R16G16_UNORM:
        out[0] = ((const uint16_t*)p)[0] / 65535.0f, out[1] = ((const uint16_t*)p)[1] / 65535.0f;
        *bytes = 4; return;
    case host::DXGI_FORMAT_R16_FLOAT:
        out[0] = half(*(const uint16_t*)p);
        *bytes = 2; return;
    case host::DXGI_FORMAT_R16_UNORM: case host::DXGI_FORMAT_R16_TYPELESS: case host::DXGI_FORMAT_D16_UNORM:
        out[0] = *(const uint16_t*)p / 65535.0f;
        *bytes = 2; return;
    case host::DXGI_FORMAT_R32_FLOAT: case host::DXGI_FORMAT_R32_TYPELESS: case host::DXGI_FORMAT_D32_FLOAT:
        out[0] = *(const float*)p;
        *bytes = 4; return;
    case host::DXGI_FORMAT_R32_UINT:
        out[0] = *(const uint32_t*)p;
        *bytes = 4; return;
    case host::DXGI_FORMAT_R24G8_TYPELESS: case host::DXGI_FORMAT_D24_UNORM_S8_UINT: case host::DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        out[0] = (*(const uint32_t*)p & 0xFFFFFF) / 16777215.0f;
        *bytes = 4; return;
    case host::DXGI_FORMAT_R32G32_FLOAT:
        out[0] = ((const float*)p)[0], out[1] = ((const float*)p)[1];
        *bytes = 8; return;
    case host::DXGI_FORMAT_R32G32B32A32_FLOAT:
        for (int c = 0; c < 4; c++) out[c] = ((const float*)p)[c];
        *bytes = 16; return;
    case host::DXGI_FORMAT_R8_UNORM: case host::DXGI_FORMAT_R8_TYPELESS:
        out[0] = p[0] / 255.0f;
        *bytes = 1; return;
    case host::DXGI_FORMAT_R8_UINT:
        out[0] = p[0];
        *bytes = 1; return;
    case host::DXGI_FORMAT_R16_UINT:
        out[0] = *(const uint16_t*)p;
        *bytes = 2; return;
    case host::DXGI_FORMAT_R8G8_UNORM:
        out[0] = p[0] / 255.0f, out[1] = p[1] / 255.0f;
        *bytes = 2; return;
    default:
        *bytes = 0;
    }
}
unsigned decode_stride(host::DXGI_FORMAT format) {
    uint8_t pixel[16]{};
    double channels[4];
    unsigned bytes;
    decode(pixel, format, channels, &bytes);
    return bytes;
}

void write_snap(const Snap& s, const uint8_t* mapped) {
    const auto& fp = s.footprint.Footprint;
    if (s.value) fprintf(g_stats, "value frame %llu selector %u title %#llx %s\n", s.frame, s.value, s.title, s.label.c_str());
    if (s.buffer) {
        fprintf(g_stats, "snapshot %s (title %#llx, %llu bytes):\n  float32:", s.label.c_str(), s.title, s.bytes);
        for (uint64_t i = 0; i + 4 <= s.bytes; i += 4) {
            float f;
            memcpy(&f, mapped + i, 4);
            fprintf(g_stats, " %.9g", f);
        }
        fprintf(g_stats, "\n  hex:");
        for (uint64_t i = 0; i < s.bytes; ++i) fprintf(g_stats, " %02x", unsigned(mapped[i]));
        fputc('\n', g_stats);
        return;
    }
    const unsigned step = decode_stride(s.format);
    const unsigned rows = s.rows ? 4 : s.height;
    const size_t pitch = s.rows ? ((size_t(fp.RowPitch) + 511) & ~size_t(511)) : fp.RowPitch;
    struct Channel {
        double lo = std::numeric_limits<double>::infinity(), hi = -lo, sum = 0;
        uint64_t n = 0, pos_inf = 0, neg_inf = 0, nan = 0;
    } stats[4];
    uint64_t pixels = 0, not_zero = 0;
    const unsigned scale = s.width > 2048 ? 2 : 1;
    const unsigned png_w = (s.width + scale - 1) / scale, png_h = (s.height + scale - 1) / scale;
    std::vector<uint8_t> bgr;
    if (g_png && !s.value) bgr.resize(size_t(png_w) * png_h * 3);
    for (unsigned z = 0; z < s.depth; ++z) {
        for (unsigned y = 0; y < rows; ++y) {
            const auto* row = mapped + s.footprint.Offset + (size_t(z) * rows + y) * pitch;
            for (unsigned x = 0; x < s.width; ++x) {
                double v[4];
                unsigned bytes;
                const uint8_t* p = row + size_t(x) * step;
                decode(p, s.format, v, &bytes);
                unsigned nonzero = 0;
                for (unsigned k = 0; k < step; ++k) nonzero |= p[k];
                not_zero += nonzero != 0;
                ++pixels;
                for (int c = 0; c < 4; ++c) {
                    Channel& a = stats[c];
                    const double f = v[c];
                    if (std::isnan(f)) ++a.nan;
                    else if (f == std::numeric_limits<double>::infinity()) ++a.pos_inf;
                    else if (f == -std::numeric_limits<double>::infinity()) ++a.neg_inf;
                    else {
                        a.lo = std::min(a.lo, f);
                        a.hi = std::max(a.hi, f);
                        a.sum += f;
                        ++a.n;
                    }
                }
                if (s.value) fprintf(g_stats, "  texel (%u,%u,%u): %.9g %.9g %.9g %.9g\n", x, y, z, v[0], v[1], v[2], v[3]);
                // a volume read whole (a colour LUT): its corners, its grey diagonal and its red axis, every ninth texel
                const bool edge = (x == 0 || x + 1 == s.width) && (y == 0 || y + 1 == rows) && (z == 0 || z + 1 == s.depth);
                if (!s.value && s.depth > 1 && !s.rows &&
                    (edge || (x == y && y == z && x % 9 == 0) || (y == 0 && z == 0 && x % 9 == 0)))
                    fprintf(g_stats, "  volume texel (%u,%u,%u): %.6g %.6g %.6g %.6g\n", x, y, z, v[0], v[1], v[2], v[3]);
                if (!bgr.empty() && z == 0 && y % scale == 0 && x % scale == 0) {
                    uint8_t* out = &bgr[(size_t(y / scale) * png_w + x / scale) * 3];
                    for (int c = 0; c < 3; ++c) {
                        const double clamped = v[c] > 0 ? std::min(v[c], 1.0) : 0;
                        out[2 - c] = uint8_t(std::sqrt(clamped) * 255 + 0.5);
                    }
                }
            }
        }
    }
    double lo[4], hi[4], mean[4];
    const double missing = std::numeric_limits<double>::quiet_NaN();
    for (int c = 0; c < 4; ++c) {
        const auto& a = stats[c];
        lo[c] = a.n ? a.lo : missing;
        hi[c] = a.n ? a.hi : missing;
        mean[c] = a.n ? a.sum / a.n : missing;
    }
    fprintf(g_stats, "snapshot %s (title %#llx, %u x %u x %u, format %d): "
            "%llu texels sampled (%s), %.3f %% nonzero; "
            "RGBA +inf %llu %llu %llu %llu, -inf %llu %llu %llu %llu, NaN %llu %llu %llu %llu; "
            "raw min %.9g %.9g %.9g %.9g, max %.9g %.9g %.9g %.9g, mean %.9g %.9g %.9g %.9g\n",
            s.label.c_str(), s.title, s.width, s.height, s.depth, int(s.format), pixels,
            s.rows ? "four rows" : "all rows", 100.0 * not_zero / pixels,
            stats[0].pos_inf, stats[1].pos_inf, stats[2].pos_inf, stats[3].pos_inf,
            stats[0].neg_inf, stats[1].neg_inf, stats[2].neg_inf, stats[3].neg_inf,
            stats[0].nan, stats[1].nan, stats[2].nan, stats[3].nan,
            lo[0], lo[1], lo[2], lo[3], hi[0], hi[1], hi[2], hi[3], mean[0], mean[1], mean[2], mean[3]);
    fflush(g_stats);
    if (g_rows_raw && s.rows && !s.value && s.depth == 1 && step) {
        wchar_t path[MAX_PATH + 140];
        swprintf_s(path, L"%s\\%hs.r4", g_dir, s.label.c_str());
        FILE* f = nullptr;
        if (!_wfopen_s(&f, path, L"wb") && f) {
            const uint32_t head[4] = {s.width, rows, uint32_t(s.format), step};
            fwrite(head, sizeof head, 1, f);
            for (unsigned y = 0; y < rows; ++y) fwrite(mapped + s.footprint.Offset + size_t(y) * pitch, size_t(s.width) * step, 1, f);
            fclose(f);
        }
    }
    if (!bgr.empty()) {
        wchar_t path[MAX_PATH + 140];
        swprintf_s(path, L"%s\\%hs.png", g_dir, s.label.c_str());
        if (!xsc::png(path, png_w, png_h, bgr.data())) fprintf(g_stats, "PNG failed for %s\n", s.label.c_str());
    }
}

DWORD WINAPI writer(void*) {
    SetThreadDescription(GetCurrentThread(), L"xl frame dump writer");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const size_t selectors = g_value_addresses->size() + g_value_bindings->size();
    std::vector<bool> seen(size_t(g_value_frames) * selectors);
    size_t written = 0, refused = 0, unready = 0;
    uint64_t close_at = 0;
    for (;;) {
        std::shared_ptr<Snap> ready;
        bool failed = false;
        // A replay can write the same destination again. Serialize just its
        // submission and our memcpy, and check the latest signal from each
        // queue. Decoding, PNGs and filesystem work run outside both locks.
        AcquireSRWLockShared(&g_submit);
        AcquireSRWLockExclusive(&g_lock);
        for (size_t i = 0; i < g_pending->size(); ++i) {
            const auto& snap = (*g_pending)[i];
            if (snap->submitting) continue;
            bool pending = snap->fences.empty(), bad = false;
            for (const auto& fp : snap->fences) {
                const uint64_t value = fp.fence->GetCompletedValue();
                bad |= fp.value == UINT64_MAX || value == UINT64_MAX;
                pending |= value < fp.value;
            }
            if (pending && !bad) continue;
            failed = bad;
            ready = std::move((*g_pending)[i]);
            g_pending->erase(g_pending->begin() + i);
            ready->done = true;
            break;
        }
        const bool closing = g_phase.load() == 3;
        const bool empty = g_pending->empty();
        ReleaseSRWLockExclusive(&g_lock);
        std::vector<uint8_t> copy;
        size_t selector = 0;
        if (ready && ready->value) selector = size_t(ready->frame - g_frame) * selectors + ready->value - 1;
        const bool duplicate = ready && ready->value && seen[selector];
        if (ready && !failed && !duplicate) {
            void* mapped = nullptr;
            const host::D3D12_RANGE range{0, SIZE_T(ready->bytes)}, none{0, 0};
            if (SUCCEEDED(ready->readback->Map(0, &range, &mapped))) {
                const auto* bytes = static_cast<const uint8_t*>(mapped);
                copy.assign(bytes, bytes + ready->bytes);
                ready->readback->Unmap(0, &none);
            }
        }
        ReleaseSRWLockShared(&g_submit);
        if (ready) {
            if (!copy.empty()) {
                if (ready->value) seen[selector] = true;
                write_snap(*ready, copy.data());
                ++written;
            } else if (!duplicate) {
                fprintf(g_stats, "snapshot %s: readback unavailable\n", ready->label.c_str());
                ++refused;
            }
            fflush(g_stats);
        }
        if (closing) {
            if (empty) break;
            if (!close_at) close_at = GetTickCount64() + 10000;
            if (GetTickCount64() >= close_at) {
                AcquireSRWLockExclusive(&g_lock);
                unready = g_pending->size();
                g_pending->clear();
                ReleaseSRWLockExclusive(&g_lock);
                break;
            }
        }
        if (!ready) WaitForSingleObject(g_wake, 20);
    }
    size_t missing = 0;
    for (size_t i = 0; i < seen.size(); ++i) {
        if (seen[i]) continue;
        ++missing;
        fprintf(g_stats, "value frame %llu selector %zu unavailable\n", g_frame + i / selectors, 1 + i % selectors);
    }
    fprintf(g_stats, "capture complete: %zu written, %llu recorded, %llu budget refusals, %llu state refusals, %llu discarded before submission, "
            "%zu unreadable, %zu unfinished, %zu missing values; %.2f MiB peak readback\n",
            written, g_recorded.load(), g_budget_skips.load(), g_state_skips.load(), g_unsubmitted.load(), refused, unready, missing,
            g_peak_bytes.load() / 1048576.0);
    if (g_ei_values) fprintf(g_stats, "indirect argument values: %llu selected calls, %llu recorded copies\n",
                             g_ei_value_asks.load(), g_ei_value_records.load());
    if(g_cbv_probe_key)fprintf(g_stats,"CBV probe: %u attempted, %u exact GPU copies\n",g_cbv_probe_attempts.load(),g_cbv_probe_copies.load());
    fclose(g_stats);
    g_writer_done.store(true, std::memory_order_release);
    if (SUCCEEDED(com)) CoUninitialize();
    xl::log("d3d12_xs frame dump: %zu snapshots written, %llu budget refusals, %zu missing values, %.2f MiB peak -> %ls",
            written, g_budget_skips.load(), missing, g_peak_bytes.load() / 1048576.0, g_dir);
    return 0;
}

HRESULT D3DAPI w_present(ID3D12CommandQueue* queue, UINT n, const D3D12XBOX_PRESENT_PLANE_PARAMETERS* planes,
                         const D3D12XBOX_PRESENT_PARAMETERS* params) {
    const HRESULT hr = o_present(queue, n, planes, params);
    const uint64_t f = counters.frames.load();
    if (g_phase.load() == 0 && ((g_at_ms && GetTickCount64() >= g_at_ms) || (!g_at_ms && f == g_frame))) {
        g_frame = f;
        g_phase.store(1, std::memory_order_release);
        if (HANDLE thread = CreateThread(nullptr, 0, writer, nullptr, 0, nullptr)) CloseHandle(thread);
        else {
            g_phase = 3;
            xl::log("d3d12_xs frame dump: could not start writer");
        }
        xl::log("d3d12_xs frame dump: capture starts at frame %llu", f);
    } else if (g_phase.load() == 1 && f - g_frame >= g_capture_frames) {
        g_phase = 2;
    } else if (g_phase.load() == 2 && f - g_frame >= g_capture_frames + 3) {
        AcquireSRWLockExclusive(&g_lock);
        if (g_out) fclose(g_out);
        g_out = nullptr;
        g_phase = 3;
        SetEvent(g_wake);
        ReleaseSRWLockExclusive(&g_lock);
    }
    return hr;
}

}  // namespace

bool framedump_on() { return g_on; }
void framedump_copied(uint64_t dest, uint64_t source) {
    if (g_on) {
        copy_entries(dest, source, 1);
    }
}

void framedump_init() {
    wchar_t value[MAX_PATH];
    if (!GetEnvironmentVariableW(L"XL_FRAME_DUMP", value, MAX_PATH) || !value[0]) return;
    auto setting = [](const wchar_t* name) {
        const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
        if (!size) return std::wstring{};
        std::wstring text(size, L'\0');
        const DWORD read = GetEnvironmentVariableW(name, text.data(), size);
        text.resize(read < size ? read : 0);
        return text;
    };
    auto count = [&](const wchar_t* name, uint64_t fallback, uint64_t max) {
        uint64_t n;
        return dump::number(setting(name), 10, n) && n > 0 && n <= max ? n : fallback;
    };
    g_frame = _wtoi64(value);
    const uint64_t seconds = count(L"XL_FRAME_DUMP_SECONDS", 0, 86400);
    if (seconds) g_at_ms = GetTickCount64() + 1000 * seconds;
    const auto dir = setting(L"XL_FRAME_DUMP_DIR");
    if (!dir.empty() && dir.size() < MAX_PATH) wcscpy_s(g_dir, dir.c_str());
    g_each_draw = setting(L"XL_FRAME_DUMP_DRAWS") == L"1";
    const auto uav = setting(L"XL_FRAME_DUMP_UAV");
    g_uav_snaps = uav == L"1" || uav == L"2";
    g_png = setting(L"XL_FRAME_DUMP_PNG") == L"1";
    g_rows_raw = setting(L"XL_FRAME_DUMP_ROWS_RAW") == L"1";
    if (const auto slots = setting(L"XL_FRAME_DUMP_TARGET_SLOTS"); !slots.empty()) g_target_slots = wcstoul(slots.c_str(), nullptr, 16);
    g_all_rows = g_png || setting(L"XL_FRAME_DUMP_ALL_ROWS") == L"1";
    g_last_pass = uav == L"2" || setting(L"XL_FRAME_DUMP_LAST_PASS") == L"1";
    g_verbose = setting(L"XL_FRAME_DUMP_VERBOSE") == L"1";
    g_ei_values = setting(L"XL_FRAME_DUMP_EI_VALUES") == L"1";
    g_words_bytes = uint32_t(count(L"XL_FRAME_DUMP_WORDS", 0, 4096));
    if(const auto probe=setting(L"XL_FRAME_DUMP_CBV_PROBE");!probe.empty()){
        const std::wstring_view v=probe;
        const auto a=v.find(L':'),b=a==v.npos?v.npos:v.find(L':',a+1),c=b==v.npos?v.npos:v.find(L':',b+1);
        uint64_t key=0,root=0,slot=0,offset=0;
        if(c==v.npos||!dump::number(v.substr(0,a),16,key)||!key||
           !dump::number(v.substr(a+1,b-a-1),10,root)||root>=64||
           !dump::number(v.substr(b+1,c-b-1),10,slot)||slot>UINT32_MAX||
           !dump::number(v.substr(c+1),16,offset)||offset>UINT32_MAX||(offset&3)){
            xl::log("d3d12_xs frame dump: invalid CBV probe; off");
        }else{g_cbv_probe_key=key;g_cbv_probe_root=uint32_t(root);g_cbv_probe_slot=uint32_t(slot);g_cbv_probe_offset=uint32_t(offset);}
    }
    dump::Selection selection;
    std::vector<uint64_t> addresses;
    std::vector<ValueSource> bindings;
    if (!selection.parse_lists(setting(L"XL_FRAME_DUMP_LISTS")) ||
        !dump::hex_list(setting(L"XL_FRAME_DUMP_PROGRAMS"), selection.programs) ||
        !dump::hex_list(setting(L"XL_FRAME_DUMP_ADDRS"), selection.addresses) ||
        !dump::hex_list(setting(L"XL_FRAME_DUMP_VALUES"), addresses) ||
        !dump::hex_list(setting(L"XL_FRAME_DUMP_VALUE_PROGRAMS"), g_value_programs) ||
        !dump::hex_list(setting(L"XL_FRAME_DUMP_UAV_PROGRAMS"), g_uav_programs) ||
        !dump::hex_list(setting(L"XL_FRAME_DUMP_WORDS_PROGRAMS"), g_words_programs) ||
        !dump::csv(setting(L"XL_FRAME_DUMP_VALUE_BINDINGS"), [&](auto token) {
            const size_t first = token.find(L':');
            if (first == std::wstring_view::npos) return false;
            const size_t second = token.find(L':', first + 1);
            uint64_t key, root, slot;
            if (second == std::wstring_view::npos || !dump::number(token.substr(0, first), 16, key) || !key ||
                !dump::number(token.substr(first + 1, second - first - 1), 10, root) || root >= 64 ||
                !dump::number(token.substr(second + 1), 10, slot) || slot > UINT32_MAX) return false;
            bindings.push_back({key, uint32_t(root), uint32_t(slot)});
            return true;
        })) {
        xl::log("d3d12_xs frame dump: invalid list, program, address or value selector; capture disabled");
        return;
    }
    g_frames = setting(L"XL_FRAME_DUMP_COUNT") == L"0" ? 0 : count(L"XL_FRAME_DUMP_COUNT", 1, 10000);
    if (!addresses.empty() || !bindings.empty()) g_value_frames = count(L"XL_FRAME_DUMP_VALUE_FRAMES", 1, 10000);
    g_capture_frames = std::max(g_frames, g_value_frames);
    if (!g_capture_frames) return;
    kSnapBudget = count(L"XL_FRAME_DUMP_BUDGET_MB", kDefaultBudgetMiB, 3072) << 20;
    if (g_value_frames) {
        // Every permitted small value fits in one 64 KiB allocation. Allow
        // for the whole series even if the writer has not run yet, within
        // half the cap when ordinary pass snapshots are also requested.
        const uint64_t series_bytes = g_value_frames * (addresses.size() + bindings.size()) * (64u << 10);
        g_value_reserve = std::clamp(series_bytes, kSnapBudget / 8, kSnapBudget / 2);
    }
    g_selection = new dump::Selection(std::move(selection));
    g_value_addresses = new std::vector<uint64_t>(std::move(addresses));
    g_value_bindings = new std::vector<ValueSource>(std::move(bindings));
    for (wchar_t* c = g_dir + 3; *c; c++) {   // the folder and its parents
        if (*c == L'\\') {
            *c = 0;
            CreateDirectoryW(g_dir, nullptr);
            *c = L'\\';
        }
    }
    CreateDirectoryW(g_dir, nullptr);
    wchar_t path[MAX_PATH + 40];
    swprintf_s(path, L"%s\\frame.txt", g_dir);
    if (_wfopen_s(&g_out, path, L"w")) g_out = nullptr;
    if (!g_out) {
        xl::log("d3d12_xs frame dump: %ls cannot be written; off", path);
        return;
    }
    swprintf_s(path, L"%s\\snapshots.txt", g_dir);
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_wake || _wfopen_s(&g_stats, path, L"w")) {
        fclose(g_out);
        g_out = nullptr;
        if (g_wake) CloseHandle(g_wake);
        xl::log("d3d12_xs frame dump: could not open the snapshot stream; capture disabled");
        return;
    }
    g_entries = new std::unordered_map<uint64_t, Entry>;
    g_resources = new std::unordered_map<Resource*, uint64_t>;
    g_lists = new std::unordered_map<const List*, ListState>;
    g_pending = new std::vector<std::shared_ptr<Snap>>;
    g_on = true;
    D3D12GraphicsCommandList_Function_Table& t = *(D3D12GraphicsCommandList_Function_Table*)&list_table;
    D3D12GraphicsCommandList6_Function_Table& t6 = *(D3D12GraphicsCommandList6_Function_Table*)&list_table;
    D3D12GraphicsCommandList7_Function_Table& t7 = *(D3D12GraphicsCommandList7_Function_Table*)&list_table;
    D3D12Device_Function_Table& d = *(D3D12Device_Function_Table*)&device_table;
#define WRAP(member, orig, wrapper) (orig = (member), (member) = (wrapper))
    WRAP(t.DrawInstanced, o_draw, w_draw);
    WRAP(t.DrawIndexedInstanced, o_draw_indexed, w_draw_indexed);
    WRAP(t.Dispatch, o_dispatch, w_dispatch);
    WRAP(t.DispatchX, o_dispatch_x, w_dispatch_x);
    WRAP(t.ExecuteIndirect, o_indirect, w_indirect);
    WRAP(t.Close, o_close, w_close);
    WRAP(t.Reset, o_reset, w_reset);
    WRAP(t6.ResetX, o_reset_x, w_reset_x);
    WRAP(t.SetPipelineState, o_pipeline, w_pipeline);
    WRAP(t.SetGraphicsRootSignature, o_groot, w_groot);
    WRAP(t.SetComputeRootSignature, o_croot, w_croot);
    WRAP(t.SetGraphicsRootDescriptorTable, o_gtable, w_gtable);
    WRAP(t.SetComputeRootDescriptorTable, o_ctable, w_ctable);
    WRAP(t.SetGraphicsRootConstantBufferView, o_gcbv, w_gcbv);
    WRAP(t.SetGraphicsRootShaderResourceView, o_gsrv, w_gsrv);
    WRAP(t.SetGraphicsRootUnorderedAccessView, o_guav, w_guav);
    WRAP(t.SetComputeRootConstantBufferView, o_ccbv, w_ccbv);
    WRAP(t.SetComputeRootShaderResourceView, o_csrv, w_csrv);
    WRAP(t.SetComputeRootUnorderedAccessView, o_cuav, w_cuav);
    WRAP(t.SetGraphicsRoot32BitConstant, o_gconst, w_gconst);
    WRAP(t.SetComputeRoot32BitConstant, o_cconst, w_cconst);
    WRAP(t.SetGraphicsRoot32BitConstants, o_gconsts, w_gconsts);
    WRAP(t.SetComputeRoot32BitConstants, o_cconsts, w_cconsts);
    WRAP(t.OMSetRenderTargets, o_targets, w_targets);
    WRAP(t.RSSetViewports, o_viewports, w_viewports);
    WRAP(t.RSSetScissorRects, o_scissors, w_scissors);
    WRAP(t.IASetPrimitiveTopology, o_topology, w_topology);
    WRAP(t.ClearRenderTargetView, o_clear_rt, w_clear_rt);
    WRAP(t.ClearDepthStencilView, o_clear_depth, w_clear_depth);
    WRAP(t.CopyResource, o_copy_resource, w_copy_resource);
    WRAP(t.CopyTextureRegion, o_copy_texture, w_copy_texture);
    WRAP(t.CopyBufferRegion, o_copy_buffer, w_copy_buffer);
    WRAP(t.ResourceBarrier, o_rbarrier, w_rbarrier);
    WRAP(t6.ResourceBarrierX, o_rbarrier_x, w_rbarrier_x);
    WRAP(t7.Barrier, o_barrier, w_barrier);
    WRAP(t6.DispatchMesh, o_mesh, w_mesh);
    WRAP(d.CreateConstantBufferView, o_cbv, w_cbv);
    WRAP(d.CreateShaderResourceView, o_srv, w_srv);
    WRAP(d.CreateUnorderedAccessView, o_uav, w_uav);
    WRAP(d.CreateRenderTargetView, o_rtv, w_rtv);
    WRAP(d.CreateDepthStencilView, o_dsv, w_dsv);
    WRAP(d.CreateSampler, o_sampler, w_sampler);
    WRAP(d.CopyDescriptorsSimple, o_copy_simple, w_copy_simple);
    WRAP(d.CreateSamplerX, o_sampler_x, w_sampler_x);
    WRAP(d.CreatePlacedRawShaderResourceViewX, o_raw_srv, w_raw_srv);
    WRAP(d.CopyDescriptors, o_copy_many, w_copy_many);
    WRAP(queue_table.ExecuteCommandLists, o_execute, w_execute);
    WRAP(queue_table.ExecuteCommandLists2X, o_execute2, w_execute2);
    WRAP(queue_table.PresentX, o_present, w_present);
    WRAP(queue_table.CopyPageMappingsX, o_page_map, w_page_map);            // (rootfar2, diagnosis)
    WRAP(queue_table.CopyPageMappingsBatchX, o_page_map_batch, w_page_map_batch);
    WRAP(queue_table.Signal, o_qsignal, w_qsignal);
    WRAP(queue_table.SignalX, o_qsignal_x, w_qsignal_x);
    WRAP(queue_table.Wait, o_qwait, w_qwait);
    WRAP(queue_table.WaitX, o_qwait_x, w_qwait_x);
    WRAP(d.CreatePlacedRawUnorderedAccessViewX, o_raw_uav, w_raw_uav);
    ((GraphicsUnknown_Function_Table*)&resource_table)->Release = w_release_resource;
    ((GraphicsUnknown_Function_Table*)&list_table)->Release = w_release_list;
#undef WRAP
    xl::log("d3d12_xs frame dump: frame %llu will be taken apart into %ls (%s)", g_frame, g_dir,
            g_each_draw ? "a snapshot after every draw" : "a snapshot at the end of each pass");
}

}  // namespace xs
