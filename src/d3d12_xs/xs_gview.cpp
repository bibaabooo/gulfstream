// d3d12_xs: XL_DEBUG_VIEW (see xs_gview.h). A diagnostic view, not a translation change.
//
// With the switch unset init() returns before it touches a table: no wrapper exists, no object is created, no command
// is recorded differently; present pays `if (xsg::g_on)`.
//
// How it works (switch set):
//  - CreateRenderTargetView / CopyDescriptorsSimple (RTV heaps) are wrapped to remember, per title RTV entry, the
//    resource record, the view's host format, mip and slice (the same entry key as the frame dump: heap shadow + index).
//  - OMSetRenderTargets starts a pass on a list (the same set again does not: one pass); the pass ends at the next
//    OMSetRenderTargets with another set, at Close, or at the first title barrier that touches rt0 or the copied
//    target (the copy is recorded BEFORE that barrier, while the target is still a render target). Its draws are the
//    list's draw counter's delta (no draw is wrapped).
//  - A pass qualifies when it has >= 3 colour targets, rt0 is an 8-bit RGBA/BGRA UNORM/SRGB view, rt0 >= 1280 x 720.
//    Qualifying passes add their draws per rt0 identity (title address, host view format, size) for the frame; at
//    present the identity with the most draws becomes the choice; the choices of the last two frames are kept (a
//    double-buffered G-buffer alternates between two addresses).
//  - Where the copy is recorded (on the title's host list: no CPU wait, no readback): before the title's own barrier that
//    moves the chosen target out of render target (legacy StateBefore / enhanced LayoutBefore RENDER_TARGET, after
//    something else), on whatever direct list it comes (each one: the last executed holds the complete pass; at most 32 per frame).
//    A frame without such a barrier makes the next frame copy at every end of a chosen pass segment instead (the title
//    splits its G-buffer pass over ~12 lists: measured 12.5 copies per frame that way, v2 run 2026-12-06).
//    The copy: the chosen slot's subresource into a layer-owned texture (same size, the format's typeless group),
//    barrier render target -> copy source, copy, back, in the barrier interface the title's own barrier used (legacy at
//    OMSetRenderTargets/Close when the list has shown none; the specs allow both on one resource).
//  - Present: after the title's picture is copied into the back buffer, one triangle samples the copy (bilinear, stretched)
//    into it. A frame in which no copy was recorded keeps the title's picture and is counted.
// The layer texture rests in COPY_DEST (legacy states): the title list copies into it as is, the present list moves it
// to PIXEL_SHADER_RESOURCE and back.
#define NOMINMAX
#include "xs_todo.h"
#include "xs_gview.h"
#include "xs_overlay.h"
#include "xs_gview_vs.h"
#include "xs_gview_ps.h"

#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <vector>

namespace xs {
host::DXGI_FORMAT host_format(DXGI_FORMAT format);
}

namespace xsg {
using namespace xs;

bool g_on = false;

namespace {
unsigned g_slot = 0;          // which render target of the pass is shown (0 albedo, 1, 2)
const char* g_name = "";
bool g_show = true, g_key_down = false;

// ---- RTV entries --------------------------------------------------------------------------------------------------------
struct Rtv {
    Resource* r;
    uint16_t format;   // host DXGI_FORMAT of the view
    uint16_t slice;
    uint8_t mip;
};
SRWLOCK g_rtv_lock = SRWLOCK_INIT;
std::unordered_map<uint64_t, Rtv>* g_rtvs;
std::atomic<uint64_t> g_rtv_unknown{0};

uint64_t entry_key(uint64_t handle) {
    DescriptorHeap* heap = heap_of(handle);
    return heap ? (uint64_t)(uintptr_t)heap->shadow + heap_index(heap, handle) : 0;
}
bool find_rtv(uint64_t key, Rtv* out) {
    if (!key) return false;
    AcquireSRWLockShared(&g_rtv_lock);
    const auto it = g_rtvs->find(key);
    const bool found = it != g_rtvs->end();
    if (found) *out = it->second;
    ReleaseSRWLockShared(&g_rtv_lock);
    return found;
}

// ---- formats --------------------------------------------------------------------------------------------------------
using F = host::DXGI_FORMAT;
// The typeless format of the copy group a format belongs to (copies within a group are allowed); UNKNOWN: none known.
F group_of(F f) {
    const unsigned v = (unsigned)f;
    if (v >= 1 && v <= 4) return host::DXGI_FORMAT_R32G32B32A32_TYPELESS;
    if (v >= 9 && v <= 14) return host::DXGI_FORMAT_R16G16B16A16_TYPELESS;
    if (v >= 15 && v <= 18) return host::DXGI_FORMAT_R32G32_TYPELESS;
    if (v >= 23 && v <= 25) return host::DXGI_FORMAT_R10G10B10A2_TYPELESS;
    if (v == 26) return host::DXGI_FORMAT_R11G11B10_FLOAT;
    if (v >= 27 && v <= 32) return host::DXGI_FORMAT_R8G8B8A8_TYPELESS;
    if (v >= 33 && v <= 38) return host::DXGI_FORMAT_R16G16_TYPELESS;
    if (v >= 39 && v <= 43) return host::DXGI_FORMAT_R32_TYPELESS;
    if (v >= 48 && v <= 52) return host::DXGI_FORMAT_R8G8_TYPELESS;
    if (v >= 53 && v <= 59) return host::DXGI_FORMAT_R16_TYPELESS;
    if (v >= 60 && v <= 64) return host::DXGI_FORMAT_R8_TYPELESS;
    if (v == 87 || v == 90 || v == 91) return host::DXGI_FORMAT_B8G8R8A8_TYPELESS;
    if (v == 88 || v == 92 || v == 93) return host::DXGI_FORMAT_B8G8R8X8_TYPELESS;
    return host::DXGI_FORMAT_UNKNOWN;
}
// The view's format for sampling the copy: sRGB views as their UNORM sibling (the stored, encoded values go to the
// plain back buffer unchanged, so they show as the title meant them); depth-like formats as their float/unorm colour.
F sample_format(F f) {
    switch ((unsigned)f) {
    case 29: return host::DXGI_FORMAT_R8G8B8A8_UNORM;
    case 91: return host::DXGI_FORMAT_B8G8R8A8_UNORM;
    case 93: return host::DXGI_FORMAT_B8G8R8X8_UNORM;
    case 40: return host::DXGI_FORMAT_R32_FLOAT;
    case 55: return host::DXGI_FORMAT_R16_UNORM;
    default: return f;
    }
}
bool albedo_like(unsigned f) { return f == 28 || f == 29 || f == 87 || f == 91; }

// ---- per-list passes ----------------------------------------------------------------------------------------------------
struct Key {
    uint64_t address = 0;
    uint32_t format = 0, wh = 0;
    bool operator==(const Key& o) const { return address == o.address && format == o.format && wh == o.wh; }
    explicit operator bool() const { return address || format || wh; }
};
struct ListState {
    uint64_t rtv[8] = {};
    uint32_t count = 0, start = 0;
    bool qualifies = false, have_source = false;
    bool style_known = false, style_enhanced = false;   // the title's barrier interface on the copied target, this list
    Key key;
    Resource* rt0 = nullptr;
    Rtv source{};
};
SRWLOCK g_list_lock = SRWLOCK_INIT;
std::unordered_map<const List*, ListState>* g_lists;
ListState* state_of(const List* l, bool make) {
    AcquireSRWLockShared(&g_list_lock);
    auto it = g_lists->find(l);
    ListState* s = it != g_lists->end() ? &it->second : nullptr;
    ReleaseSRWLockShared(&g_list_lock);
    if (s || !make) return s;
    AcquireSRWLockExclusive(&g_list_lock);
    s = &(*g_lists)[l];   // node-based: stays valid while other lists are added
    ReleaseSRWLockExclusive(&g_list_lock);
    return s;
}

// ---- the frame's passes and the choice ----------------------------------------------------------------------------------
SRWLOCK g_frame_lock = SRWLOCK_INIT;
std::vector<std::pair<Key, uint32_t>> g_frame_passes;   // this frame: draws per rt0 identity
Key g_choice[2];                                        // last frame's winner, the one before
uint32_t g_choice_draws = 0;
std::atomic<uint32_t> g_copied_now{0};                  // copies recorded since the last present
bool g_copied_frame = false;                            // ... as taken at this present (frame())

// ---- the layer's texture ------------------------------------------------------------------------------------------------
SRWLOCK g_tex_lock = SRWLOCK_INIT;
struct Tex {
    host::ID3D12Resource* r = nullptr;
    F format = host::DXGI_FORMAT_UNKNOWN, view = host::DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0;
} g_tex;
struct Retired {
    host::ID3D12Resource* r;
    uint64_t frame;
};
std::vector<Retired> g_retired;   // replaced textures, released 64 frames later (lists recorded with them have run)

// ---- counters (since the last log) ----------------------------------------------------------------------------------------
std::atomic<uint64_t> c_shown{0}, c_missed{0}, c_off{0}, c_copies{0}, c_passes{0}, c_state_skips{0}, c_list_skips{0},
    c_textures{0}, c_format_skips{0};
uint64_t c_frames = 0, c_draws_sum = 0;

Rtv g_exit_source{};                 // (g_frame_lock) the chosen pass's copied target, for the title's exit barrier
std::atomic<bool> g_exit_mode{false}; // (present thread writes) last frame had a copy at the exit barrier
std::atomic<uint32_t> g_exit_now{0}; // exit-barrier copies since the last present
std::atomic<uint64_t> c_exit_copies{0}, c_exit_seen{0};
void copy_now(List* l, const Rtv& source, bool use_enhanced);

bool can_copy(const List* l) {
    return l->h && l->host_open && !l->closed_by_us && l->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT;
}

// Under g_tex_lock (exclusive): a texture for `source` (host desc) and the view format.
bool ensure_texture(const host::D3D12_RESOURCE_DESC& source, F view, uint32_t width, uint32_t height) {
    F group = group_of(source.Format);
    F sampled = sample_format(view);
    if (group == host::DXGI_FORMAT_UNKNOWN || group_of(sampled) != group) {
        // Unknown group: the source's own format, sampled as itself when that is a typed format.
        if (group_of(source.Format) != host::DXGI_FORMAT_UNKNOWN || (unsigned)source.Format == 0) return false;
        group = source.Format;
        sampled = source.Format;
    }
    if (g_tex.r && g_tex.format == group && g_tex.view == sampled && g_tex.width == width && g_tex.height == height) {
        return true;
    }
    host::D3D12_HEAP_PROPERTIES hp{};
    hp.Type = host::D3D12_HEAP_TYPE_DEFAULT;
    host::D3D12_RESOURCE_DESC rd{};
    rd.Dimension = host::D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = width;
    rd.Height = height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = group;
    rd.SampleDesc.Count = 1;
    rd.Layout = host::D3D12_TEXTURE_LAYOUT_UNKNOWN;
    host::ID3D12Resource* r = nullptr;
    if (FAILED(g_host.device->CreateCommittedResource(&hp, host::D3D12_HEAP_FLAG_NONE, &rd, host::D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, __uuidof(host::ID3D12Resource), (void**)&r))) {
        return false;
    }
    if (g_tex.r) g_retired.push_back({g_tex.r, counters.frames.load(std::memory_order_relaxed)});
    g_tex.r = r;
    g_tex.format = group;
    g_tex.view = sampled;
    g_tex.width = width;
    g_tex.height = height;
    c_textures++;
    xl::log("d3d12_xs debug view: copy texture %u x %u, format %u (view %u, sampled as %u)", width, height, (unsigned)group,
            (unsigned)view, (unsigned)sampled);
    return true;
}

void target_barrier(List* l, host::ID3D12Resource* h, UINT sub, bool to_copy, bool enhanced) {
    if (enhanced) {
        host::D3D12_TEXTURE_BARRIER t{};
        t.pResource = h;
        t.Subresources.IndexOrFirstMipLevel = sub;   // NumMipLevels 0: one subresource by index
        t.SyncBefore = to_copy ? host::D3D12_BARRIER_SYNC_ALL : host::D3D12_BARRIER_SYNC_COPY;
        t.SyncAfter = to_copy ? host::D3D12_BARRIER_SYNC_COPY : host::D3D12_BARRIER_SYNC_ALL;
        t.AccessBefore = to_copy ? host::D3D12_BARRIER_ACCESS_RENDER_TARGET : host::D3D12_BARRIER_ACCESS_COPY_SOURCE;
        t.AccessAfter = to_copy ? host::D3D12_BARRIER_ACCESS_COPY_SOURCE : host::D3D12_BARRIER_ACCESS_RENDER_TARGET;
        t.LayoutBefore = to_copy ? host::D3D12_BARRIER_LAYOUT_RENDER_TARGET : host::D3D12_BARRIER_LAYOUT_COPY_SOURCE;
        t.LayoutAfter = to_copy ? host::D3D12_BARRIER_LAYOUT_COPY_SOURCE : host::D3D12_BARRIER_LAYOUT_RENDER_TARGET;
        host::D3D12_BARRIER_GROUP g{};
        g.Type = host::D3D12_BARRIER_TYPE_TEXTURE;
        g.NumBarriers = 1;
        g.pTextureBarriers = &t;
        l->h->Barrier(1, &g);
    } else {
        host::D3D12_RESOURCE_BARRIER b{};
        b.Transition.pResource = h;
        b.Transition.Subresource = sub;
        b.Transition.StateBefore = to_copy ? host::D3D12_RESOURCE_STATE_RENDER_TARGET : host::D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = to_copy ? host::D3D12_RESOURCE_STATE_COPY_SOURCE : host::D3D12_RESOURCE_STATE_RENDER_TARGET;
        l->h->ResourceBarrier(1, &b);
    }
}

// The pass on `l` ends here (before the title's next command). `ok`: the copied target is still a render target;
// `enhanced`: the barrier interface to use (-1: the list's, else legacy).
void pass_end(List* l, ListState* s, bool ok, int enhanced) {
    if (!s->count) return;
    const uint32_t now = l->calls.draws;
    const uint32_t draws = now >= s->start ? now - s->start : 0;
    s->start = now;
    if (!s->qualifies || !draws) return;
    c_passes++;
    bool chosen = false;
    AcquireSRWLockExclusive(&g_frame_lock);
    auto it = std::find_if(g_frame_passes.begin(), g_frame_passes.end(), [&](const auto& p) { return p.first == s->key; });
    if (it != g_frame_passes.end()) it->second += draws;
    else if (g_frame_passes.size() < 64) g_frame_passes.push_back({s->key, draws});
    chosen = (g_choice[0] && s->key == g_choice[0]) || (g_choice[1] && s->key == g_choice[1]);
    ReleaseSRWLockExclusive(&g_frame_lock);
    if (!chosen || !s->have_source) return;
    // This pass's target is the one the title's own "render target -> something else" barrier copies (below);
    // remembered for that barrier, which may come later or on another list.
    AcquireSRWLockExclusive(&g_frame_lock);
    g_exit_source = s->source;
    ReleaseSRWLockExclusive(&g_frame_lock);
    if (g_exit_mode) return;   // last frame was copied there: one copy per frame, not one per pass segment
    if (!ok) {
        c_state_skips++;
        return;
    }
    copy_now(l, s->source, enhanced >= 0 ? enhanced != 0 : (s->style_known && s->style_enhanced));
}

// Records the copy of `source` (a render target now) into the layer's texture on `l`.
void copy_now(List* l, const Rtv& source, bool use_enhanced) {
    if (!can_copy(l)) {
        c_list_skips++;
        return;
    }
    Resource* r = source.r;
    host::ID3D12Resource* h = r ? r->h : nullptr;
    if (!h) {
        c_state_skips++;
        return;
    }
    const host::D3D12_RESOURCE_DESC desc = h->GetDesc();
    const uint32_t mip = source.mip;
    if (desc.Dimension != host::D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 || mip >= desc.MipLevels ||
        source.slice >= desc.DepthOrArraySize) {
        c_format_skips++;
        return;
    }
    const uint32_t width = (uint32_t)std::max<uint64_t>(1, desc.Width >> mip), height = std::max(1u, desc.Height >> mip);
    const UINT sub = mip + source.slice * desc.MipLevels;
    AcquireSRWLockExclusive(&g_tex_lock);
    if (!ensure_texture(desc, (F)source.format, width, height)) {
        ReleaseSRWLockExclusive(&g_tex_lock);
        c_format_skips++;
        return;
    }
    target_barrier(l, h, sub, true, use_enhanced);
    host::D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = h;
    src.Type = host::D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = sub;
    dst.pResource = g_tex.r;
    dst.Type = host::D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    l->h->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    target_barrier(l, h, sub, false, use_enhanced);
    ReleaseSRWLockExclusive(&g_tex_lock);
    c_copies++;
    g_copied_now.fetch_add(1, std::memory_order_relaxed);
}

void set_targets(ListState* s, List* l, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL single) {
    *s = ListState{};
    s->start = l->calls.draws;
    s->count = count > 8 ? 8 : count;
    const uint64_t first = count ? entry_key(targets[0].ptr) : 0;
    for (UINT i = 0; i < s->count; i++) s->rtv[i] = single ? (first ? first + i : 0) : entry_key(targets[i].ptr);
    if (s->count < 3) return;
    Rtv rt0;
    if (!find_rtv(s->rtv[0], &rt0) || !rt0.r) {
        g_rtv_unknown++;
        return;
    }
    const uint32_t w = (uint32_t)std::max<uint64_t>(1, rt0.r->width >> rt0.mip), h = std::max(1u, (uint32_t)rt0.r->height >> rt0.mip);
    if (!albedo_like(rt0.format) || w < 1280 || h < 720) return;
    s->qualifies = true;
    s->rt0 = rt0.r;
    s->key = Key{rt0.r->address, rt0.format, w | h << 16};
    if (g_slot < s->count && find_rtv(s->rtv[g_slot], &s->source) && s->source.r) s->have_source = true;
}

List* LL(void* list) { return static_cast<List*>((ID3D12GraphicsCommandList*)list); }

decltype(D3D12Device_Function_Table::CreateRenderTargetView) o_rtv;
decltype(D3D12Device_Function_Table::CopyDescriptorsSimple) o_copy_simple;
decltype(D3D12GraphicsCommandList_Function_Table::OMSetRenderTargets) o_targets;
decltype(D3D12GraphicsCommandList_Function_Table::Close) o_close;
decltype(D3D12GraphicsCommandList_Function_Table::Reset) o_reset;
decltype(D3D12GraphicsCommandList6_Function_Table::ResetX) o_reset_x;
decltype(D3D12GraphicsCommandList_Function_Table::ResourceBarrier) o_rbarrier;
decltype(D3D12GraphicsCommandList6_Function_Table::ResourceBarrierX) o_rbarrier_x;
decltype(D3D12GraphicsCommandList7_Function_Table::Barrier) o_barrier;

void D3DAPI w_rtv(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    o_rtv(d, r, desc, dest);
    const uint64_t key = entry_key(dest.ptr);
    if (!key) return;
    Rtv v{static_cast<Resource*>(r), 0, 0, 0};
    if (desc) {
        v.format = (uint16_t)host_format(desc->Format);
        if (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D) {
            v.mip = (uint8_t)desc->Texture2D.MipSlice;
        } else if (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
            v.mip = (uint8_t)desc->Texture2DArray.MipSlice;
            v.slice = (uint16_t)desc->Texture2DArray.FirstArraySlice;
        } else if (desc->ViewDimension != D3D12_RTV_DIMENSION_UNKNOWN) {
            v.r = nullptr;   // not a plain 2D view: not shown
        }
    } else if (v.r) {
        v.format = (uint16_t)host_format((DXGI_FORMAT)v.r->format);
    }
    if (v.r && v.r->dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) v.r = nullptr;
    AcquireSRWLockExclusive(&g_rtv_lock);
    (*g_rtvs)[key] = v;
    ReleaseSRWLockExclusive(&g_rtv_lock);
}
void D3DAPI w_copy_simple(ID3D12Device* d, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest, D3D12_CPU_DESCRIPTOR_HANDLE source,
                          D3D12_DESCRIPTOR_HEAP_TYPE type) {
    o_copy_simple(d, count, dest, source, type);
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV) return;
    const uint64_t dk = entry_key(dest.ptr), sk = entry_key(source.ptr);
    if (!dk || !sk) return;
    AcquireSRWLockExclusive(&g_rtv_lock);
    for (UINT i = 0; i < count; i++) {
        const auto it = g_rtvs->find(sk + i);
        if (it != g_rtvs->end()) (*g_rtvs)[dk + i] = it->second;
        else g_rtvs->erase(dk + i);
    }
    ReleaseSRWLockExclusive(&g_rtv_lock);
}
void D3DAPI w_targets(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL single,
                      const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
    List* l = LL(list);
    ListState* s = state_of(l, true);
    // The same colour targets again (a depth or viewport change in between): still one pass.
    bool same = s->count && s->count == (count > 8 ? 8u : count);
    if (same) {
        const uint64_t first = count ? entry_key(targets[0].ptr) : 0;
        for (UINT i = 0; same && i < s->count; i++) same = s->rtv[i] == (single ? (first ? first + i : 0) : entry_key(targets[i].ptr));
    }
    if (!same) {
        pass_end(l, s, true, -1);
        set_targets(s, l, count, targets, single);
    }
    o_targets(list, count, targets, single, depth);
}
HRESULT D3DAPI w_close(ID3D12GraphicsCommandList* list) {
    List* l = LL(list);
    if (ListState* s = state_of(l, false)) {
        pass_end(l, s, true, -1);
        *s = ListState{};
    }
    return o_close(list);
}
void list_begins(List* l) {
    if (ListState* s = state_of(l, false)) *s = ListState{};
}
HRESULT D3DAPI w_reset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
    const HRESULT hr = o_reset(list, a, p);
    list_begins(LL(list));
    return hr;
}
HRESULT D3DAPI w_reset_x(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* a, ID3D12PipelineState* p,
                         D3D12XBOX_COMMAND_LIST_RESET_FLAGS f) {
    const HRESULT hr = o_reset_x(list, a, p, f);
    list_begins(LL(list));
    return hr;
}
// The title moves the chosen target out of render target (its G-buffer pass is over): the copy goes before that
// barrier, on that list (any direct list, also one that did not draw the pass). One per frame in the usual case.
Rtv exit_source() {
    AcquireSRWLockShared(&g_frame_lock);
    const Rtv v = g_exit_source;
    ReleaseSRWLockShared(&g_frame_lock);
    return v;
}
// Every exit is copied: the last one executed holds the complete pass (this title: 4.0 exits per frame, measured in the v4 world run).
// A cap at the first few (v3: 4) would miss the later, complete ones. Bounded at 32 per frame.
void exit_copy(List* l, const Rtv& v, bool enhanced) {
    c_exit_seen++;
    if (g_exit_now.fetch_add(1, std::memory_order_relaxed) >= 32) return;
    c_exit_copies++;
    copy_now(l, v, enhanced);
}

// A legacy barrier call: when it touches rt0 or the copied target of an open pass, the pass ends before it.
void legacy_barriers(List* l, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    if (const Rtv v = exit_source(); v.r) {
        for (UINT i = 0; i < n; i++) {
            const D3D12_RESOURCE_BARRIER& x = b[i];
            if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && x.Transition.pResource == v.r &&
                x.Transition.StateBefore == D3D12_RESOURCE_STATE_RENDER_TARGET &&
                x.Transition.StateAfter != D3D12_RESOURCE_STATE_RENDER_TARGET && x.Flags != D3D12_RESOURCE_BARRIER_FLAG_END_ONLY) {
                if (ListState* s = state_of(l, false); s && s->count && s->qualifies) pass_end(l, s, true, 0);
                exit_copy(l, v, false);
                break;
            }
        }
    }
    ListState* s = state_of(l, false);
    if (!s || !s->count || !s->qualifies) return;
    bool touches = false, ok = true;
    for (UINT i = 0; i < n; i++) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        Resource* r = nullptr;
        if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            r = static_cast<Resource*>(x.Transition.pResource);
        } else if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            Resource* a = static_cast<Resource*>(x.Aliasing.pResourceBefore);
            Resource* c = static_cast<Resource*>(x.Aliasing.pResourceAfter);
            r = a && (a == s->rt0 || a == s->source.r) ? a : c;
        }
        if (!r || (r != s->rt0 && r != s->source.r)) continue;
        touches = true;
        if (r == s->source.r && x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
            x.Transition.StateBefore != D3D12_RESOURCE_STATE_RENDER_TARGET) ok = false;
    }
    if (touches) {
        s->style_known = true;
        s->style_enhanced = false;
        pass_end(l, s, ok, 0);
    }
}
D3D12XBOX_RESOURCE_BARRIER_ACTIONS D3DAPI w_rbarrier(ID3D12GraphicsCommandList* list, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    legacy_barriers(LL(list), n, b);
    return o_rbarrier(list, n, b);
}
void D3DAPI w_rbarrier_x(ID3D12GraphicsCommandList6* list, UINT n, const D3D12_RESOURCE_BARRIER* b,
                         D3D12XBOX_RESOURCE_BARRIER_SHARED_FLAGS f, D3D12XBOX_RESOURCE_BARRIER_SUMMARY_ACTIONS* a) {
    legacy_barriers(LL(list), n, b);
    o_rbarrier_x(list, n, b, f, a);
}
void D3DAPI w_barrier(ID3D12GraphicsCommandList7* list, UINT32 n, const D3D12_BARRIER_GROUP* g) {
    List* l = LL(list);
    if (const Rtv v = exit_source(); v.r) {
        bool found = false;
        for (UINT32 group = 0; group < n && !found; ++group) {
            if (g[group].Type != D3D12_BARRIER_TYPE_TEXTURE) continue;
            for (UINT32 i = 0; i < g[group].NumBarriers && !found; ++i) {
                const auto& t = g[group].pTextureBarriers[i];
                found = t.pResource == v.r && t.LayoutBefore == D3D12_BARRIER_LAYOUT_RENDER_TARGET &&
                        t.LayoutAfter != D3D12_BARRIER_LAYOUT_RENDER_TARGET;
            }
        }
        if (found) {
            if (ListState* s = state_of(l, false); s && s->count && s->qualifies) pass_end(l, s, true, 1);
            exit_copy(l, v, true);
        }
    }
    ListState* s = state_of(l, false);
    if (s && s->count && s->qualifies) {
        bool touches = false, ok = true;
        for (UINT32 group = 0; group < n; ++group) {
            if (g[group].Type != D3D12_BARRIER_TYPE_TEXTURE) continue;
            for (UINT32 i = 0; i < g[group].NumBarriers; ++i) {
                const auto& t = g[group].pTextureBarriers[i];
                Resource* r = static_cast<Resource*>(t.pResource);
                if (!r || (r != s->rt0 && r != s->source.r)) continue;
                touches = true;
                if (r == s->source.r && t.LayoutBefore != D3D12_BARRIER_LAYOUT_RENDER_TARGET) ok = false;
            }
        }
        if (touches) {
            s->style_known = true;
            s->style_enhanced = true;
            pass_end(l, s, ok, 1);
        }
    }
    o_barrier(list, n, g);
}

// ---- present ------------------------------------------------------------------------------------------------------------
struct Gpu {
    host::ID3D12Device* device = nullptr;
    host::ID3D12RootSignature* root = nullptr;
    host::ID3D12PipelineState* pso = nullptr;
    host::ID3D12DescriptorHeap* rtv_heap = nullptr;
    host::ID3D12DescriptorHeap* srv_heap = nullptr;   // shader visible; one entry per present ring slot
    unsigned rtv_step = 0, srv_step = 0, buffer_count = 0, width = 0, height = 0;
} g;
const unsigned kSlots = 4;   // the present ring's entries (kOwnLists)

void release_gpu() {
    for (IUnknown** p : {(IUnknown**)&g.srv_heap, (IUnknown**)&g.rtv_heap, (IUnknown**)&g.pso, (IUnknown**)&g.root,
                         (IUnknown**)&g.device}) {
        if (*p) {
            (*p)->Release();
            *p = nullptr;
        }
    }
}
}  // namespace

void init() {
    wchar_t v[32] = {};
    // XL_DEBUG_VIEW=albedo|rt1|rt2 (diagnosis; unset or 0: off, nothing wrapped): that G-buffer target instead of the final picture, F8 toggles
    GetEnvironmentVariableW(L"XL_DEBUG_VIEW", v, 32);
    if (!v[0] || (v[0] == L'0' && !v[1])) return;
    if (!_wcsicmp(v, L"albedo") || !_wcsicmp(v, L"rt0")) {
        g_slot = 0;
        g_name = "G-BUFFER ALBEDO";
    } else if (!_wcsicmp(v, L"rt1")) {
        g_slot = 1;
        g_name = "G-BUFFER RT1";
    } else if (!_wcsicmp(v, L"rt2")) {
        g_slot = 2;
        g_name = "G-BUFFER RT2";
    } else {
        xl::log("d3d12_xs debug view: XL_DEBUG_VIEW=%ls is not known (albedo, rt1, rt2); off", v);
        return;
    }
    g_on = true;
    g_rtvs = new std::unordered_map<uint64_t, Rtv>;
    g_lists = new std::unordered_map<const List*, ListState>;
    D3D12GraphicsCommandList_Function_Table& t = *(D3D12GraphicsCommandList_Function_Table*)&list_table;
    D3D12GraphicsCommandList6_Function_Table& t6 = *(D3D12GraphicsCommandList6_Function_Table*)&list_table;
    D3D12GraphicsCommandList7_Function_Table& t7 = *(D3D12GraphicsCommandList7_Function_Table*)&list_table;
    D3D12Device_Function_Table& d = *(D3D12Device_Function_Table*)&device_table;
#define WRAP(member, orig, wrapper) (orig = (member), (member) = (wrapper))
    WRAP(d.CreateRenderTargetView, o_rtv, w_rtv);
    WRAP(d.CopyDescriptorsSimple, o_copy_simple, w_copy_simple);
    WRAP(t.OMSetRenderTargets, o_targets, w_targets);
    WRAP(t.Close, o_close, w_close);
    WRAP(t.Reset, o_reset, w_reset);
    WRAP(t6.ResetX, o_reset_x, w_reset_x);
    WRAP(t.ResourceBarrier, o_rbarrier, w_rbarrier);
    WRAP(t6.ResourceBarrierX, o_rbarrier_x, w_rbarrier_x);
    WRAP(t7.Barrier, o_barrier, w_barrier);
#undef WRAP
    xl::log("d3d12_xs debug view: XL_DEBUG_VIEW=%ls: render target %u of the G-buffer pass is shown instead of the title's "
            "picture (a diagnostic view, not the final picture); F8 toggles", v, g_slot);
}

void frame(void* window) {
    const bool down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    if (down && !g_key_down && GetForegroundWindow() == (HWND)window) {
        g_show = !g_show;
        xl::log("d3d12_xs debug view: %s (F8)", g_show ? "shown" : "off, the title's picture");
    }
    g_key_down = down;
    AcquireSRWLockExclusive(&g_frame_lock);
    Key best;
    uint32_t most = 0;
    for (const auto& p : g_frame_passes) {
        if (p.second > most) {
            most = p.second;
            best = p.first;
        }
    }
    g_frame_passes.clear();
    if (best && !(best == g_choice[0])) {
        g_choice[1] = g_choice[0];
        g_choice[0] = best;
    } else if (!best) {
        g_choice[1] = g_choice[0];
        g_choice[0] = Key{};
        if (!g_choice[1]) g_exit_source = Rtv{};   // two frames without the pass: no copy at an exit barrier either
    }
    g_choice_draws = most;
    ReleaseSRWLockExclusive(&g_frame_lock);
    c_frames++;
    c_draws_sum += most;
    g_copied_frame = g_copied_now.exchange(0, std::memory_order_relaxed) != 0;
    g_exit_mode = g_exit_now.exchange(0, std::memory_order_relaxed) != 0;   // else: copies at pass ends next frame
    // Replaced textures: released once the lists recorded with them have run (64 frames).
    if (!g_retired.empty()) {
        const uint64_t f = counters.frames.load(std::memory_order_relaxed);
        AcquireSRWLockExclusive(&g_tex_lock);
        for (size_t i = 0; i < g_retired.size();) {
            if (f - g_retired[i].frame > 64) {
                g_retired[i].r->Release();
                g_retired[i] = g_retired.back();
                g_retired.pop_back();
            } else {
                i++;
            }
        }
        ReleaseSRWLockExclusive(&g_tex_lock);
    }
}

bool create(void* device, void* const* buffers, unsigned count, unsigned format, unsigned width, unsigned height) {
    destroy();
    if (!g_on) return false;
    g.device = (host::ID3D12Device*)device;
    g.device->AddRef();
    host::D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.VS = {xs_gview_vs, sizeof xs_gview_vs};
    pd.PS = {xs_gview_ps, sizeof xs_gview_ps};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = host::D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = host::D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = host::D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = (host::DXGI_FORMAT)format;
    pd.SampleDesc.Count = 1;
    host::D3D12_DESCRIPTOR_HEAP_DESC rh{};
    rh.Type = host::D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rh.NumDescriptors = count;
    host::D3D12_DESCRIPTOR_HEAP_DESC sh{};
    sh.Type = host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    sh.NumDescriptors = kSlots;
    sh.Flags = host::D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g.device->CreateRootSignature(0, xs_gview_ps, sizeof xs_gview_ps, __uuidof(host::ID3D12RootSignature),
                                             (void**)&g.root)) ||
        (pd.pRootSignature = g.root,
         FAILED(g.device->CreateGraphicsPipelineState(&pd, __uuidof(host::ID3D12PipelineState), (void**)&g.pso))) ||
        FAILED(g.device->CreateDescriptorHeap(&rh, __uuidof(host::ID3D12DescriptorHeap), (void**)&g.rtv_heap)) ||
        FAILED(g.device->CreateDescriptorHeap(&sh, __uuidof(host::ID3D12DescriptorHeap), (void**)&g.srv_heap))) {
        xl::log("d3d12_xs debug view: could not create its GPU objects; the title's picture stays");
        release_gpu();
        return false;
    }
    g.rtv_step = g.device->GetDescriptorHandleIncrementSize(host::D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g.srv_step = g.device->GetDescriptorHandleIncrementSize(host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g.buffer_count = count;
    host::D3D12_CPU_DESCRIPTOR_HANDLE h = g.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    host::D3D12_RENDER_TARGET_VIEW_DESC vd{};
    vd.Format = (host::DXGI_FORMAT)format;
    vd.ViewDimension = host::D3D12_RTV_DIMENSION_TEXTURE2D;
    for (unsigned i = 0; i < count; i++) {
        g.device->CreateRenderTargetView((host::ID3D12Resource*)buffers[i], &vd, h);
        h.ptr += g.rtv_step;
    }
    g.width = width;
    g.height = height;
    xl::log("d3d12_xs debug view: ready, drawing into %u x %u", width, height);
    return true;
}

void destroy() { release_gpu(); }

bool record(void* list_, void* back, unsigned back_index, unsigned slot) {
    if (!g_show) {
        c_off++;
        return false;
    }
    if (!g.pso || slot >= kSlots || back_index >= g.buffer_count) return false;
    if (!g_copied_frame) {
        c_missed++;
        return false;
    }
    AcquireSRWLockShared(&g_tex_lock);
    host::ID3D12Resource* tex = g_tex.r;
    const F view = g_tex.view;
    ReleaseSRWLockShared(&g_tex_lock);
    if (!tex) {
        c_missed++;
        return false;
    }
    auto list = (host::ID3D12GraphicsCommandList*)list_;
    host::D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = view;
    sv.ViewDimension = host::D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    host::D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.srv_heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)slot * g.srv_step;   // this slot's previous use has completed (the present ring)
    g.device->CreateShaderResourceView(tex, &sv, cpu);
    host::D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.srv_heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += (UINT64)slot * g.srv_step;
    host::D3D12_RESOURCE_BARRIER b[2]{};
    b[0].Transition.pResource = (host::ID3D12Resource*)back;
    b[0].Transition.StateBefore = host::D3D12_RESOURCE_STATE_COPY_DEST;
    b[0].Transition.StateAfter = host::D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[1].Transition.pResource = tex;
    b[1].Transition.StateBefore = host::D3D12_RESOURCE_STATE_COPY_DEST;
    b[1].Transition.StateAfter = host::D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(2, b);
    host::D3D12_CPU_DESCRIPTOR_HANDLE rtv = g.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += (SIZE_T)back_index * g.rtv_step;
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->SetDescriptorHeaps(1, &g.srv_heap);
    list->SetGraphicsRootSignature(g.root);
    list->SetPipelineState(g.pso);
    list->SetGraphicsRootDescriptorTable(0, gpu);
    host::D3D12_VIEWPORT vp{0, 0, (float)g.width, (float)g.height, 0, 1};
    host::D3D12_RECT sc{0, 0, (LONG)g.width, (LONG)g.height};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->IASetPrimitiveTopology(host::D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    list->ResourceBarrier(2, b);
    c_shown++;
    return true;
}

const char* banner() {
    static char text[64];
    if (!g_on || !g_show || !g_copied_frame) return nullptr;
    if (!text[0]) snprintf(text, sizeof text, "DEBUG VIEW: %s (NOT THE FINAL PICTURE)", g_name);
    return text;
}

void log() {
    if (!g_on) return;
    const uint64_t frames = c_frames;
    xl::log("d3d12_xs debug view (%s): %llu frames, view shown %llu, no pass copied %llu, view off (F8) %llu; chosen pass "
            "draws %u now, %.0f per frame on average; qualifying pass ends %llu, copies %llu (at the title's exit barrier %llu of %llu seen), skipped: target not a render "
            "target %llu, list not copyable %llu, format %llu; RTVs not known %llu; copy textures made %llu",
            g_name, frames, c_shown.exchange(0), c_missed.exchange(0), c_off.exchange(0), g_choice_draws,
            frames ? (double)c_draws_sum / frames : 0.0, c_passes.exchange(0), c_copies.exchange(0), c_exit_copies.exchange(0), c_exit_seen.exchange(0),
            c_state_skips.exchange(0), c_list_skips.exchange(0), c_format_skips.exchange(0), g_rtv_unknown.exchange(0),
            c_textures.load());
    c_frames = 0;
    c_draws_sum = 0;
}

}  // namespace xsg
