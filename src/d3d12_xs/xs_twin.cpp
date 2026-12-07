// d3d12_xs: twins of depth resources: the UAV home of a depth plane and the stencil home of D16_UNORM_S8_UINT
// (declarations and the authority rule in xs.h "Twins of depth resources"; README "Depth twins and the stencil home").
// This file keeps the registry, makes and ends the twins and counts; the barrier side (copies at the title's layout
// changes) is xs_list.cpp twin_barrier, the view side xs_device.cpp create_uav / create_srv.
//
// The idea of a colour twin of a depth plane is also El1xr's (GPL-3.0; xl-scratch\claude-el1xr\IMAGE-MEMORY.md item 1);
// no code of theirs is here. Differences: our D16S8 depth plane IS the host's D16 (theirs a D24: a pass through SV_Depth
// and a proof per value), so twin and depth copy into each other bit for bit; authority follows the title's own UAV
// layout changes per subresource (theirs: whole textures, every bound DSV counted as written); the stencil plane is a
// texture of its own that the views use directly (theirs: copied through a buffer).
#include "xs.h"

#include <unordered_map>

namespace xs {

TwinCounters twin_counters;
// xs_resource.cpp: the host textures (a reserved one when `tiles` is given) and the memory under a reserved one.
HRESULT twin_texture_make(const host::D3D12_RESOURCE_DESC* d, host::ID3D12Resource** out, vram::Place* place, uint32_t* tiles);
HRESULT twin_texture_bind(host::ID3D12Resource* h, uint32_t tiles, vram::Place* place);

namespace {
struct Twin {
    host::ID3D12Resource* depth = nullptr;
    vram::Place depth_place{};   // its memory (a reserved twin: from its first entry; a placed one: from the make)
    uint32_t depth_tiles = 0;    // a reserved twin's 64 KiB tiles; 0: a placed texture (the fallback)
    bool depth_bound = false;    // memory under the depth twin
    bool entered = false;        // the title has had it in a UAV layout (counted once)
    uint8_t texel = 0;           // bytes per texel of the depth twin
    host::ID3D12Resource* stencil = nullptr;
    vram::Place stencil_place{};
    bool depth_failed = false, stencil_failed = false, bind_failed = false;   // asked once, could not: not asked again
    uint32_t records = 0;                                 // the title's records that share it
};
// Records of the same title memory with the same shape share one twin: the title makes aliases of its depth targets
// (placed resources over the same memory, xs_home.cpp "aliasing another"), writes through one and reads through
// another, as one memory on the console. Different shapes over the same memory keep twins of their own (their
// contents are not each other's on the console either: the title discards between them).
struct TwinKey {
    uint64_t address, width;
    uint32_t height, slices, mips, format;
    bool operator==(const TwinKey& o) const {
        return address == o.address && width == o.width && height == o.height && slices == o.slices && mips == o.mips &&
               format == o.format;
    }
};
struct TwinKeyHash {
    size_t operator()(const TwinKey& k) const {
        return std::hash<uint64_t>()(k.address ^ (k.width << 40) ^ ((uint64_t)k.height << 20) ^ ((uint64_t)k.slices << 52) ^
                                     ((uint64_t)k.mips << 58) ^ ((uint64_t)k.format << 32));
    }
};
// XL_DEPTH_TWIN_SHARE=0: every record a twin of its own (the control of xstest --depth-twin check F).
bool share() {
    static const bool on = [] {
        wchar_t v[4];
        return !(GetEnvironmentVariableW(L"XL_DEPTH_TWIN_SHARE", v, 4) && v[0] == L'0');
    }();
    return on;
}
// XL_DEPTH_TWIN_LAZY=1 (opt-in): a depth twin is a reserved texture whose memory is bound at the title's first barrier
// into a UAV layout (or at the make when the record starts in a layout with unordered access). Off by default since
// the world run of depthcls 4 (xl-scratch\claude-depthcls\branch4): the title creates its depth targets in a UAV layout,
// so 311 of 313 twins were bound at the make anyway (no VRAM saved, +6.75 MiB of 64 KiB tile rounding), and a barrier
// into a UAV layout on a record not yet realised is left out by the barrier path (`barriers_unbacked`), so a twin made
// after it misses its first entry (1 barrier out of a UAV layout on a twin without memory, the G-buffer depth). Default:
// a placed texture with its memory at the make, as before. xstest --depth-twin turns it on (check G; control =0).
bool lazy() {
    static const bool on = [] {
        wchar_t v[4];
        const bool yes = GetEnvironmentVariableW(L"XL_DEPTH_TWIN_LAZY", v, 4) && v[0] == L'1';
        if (yes) {
            xl::log("d3d12_xs: XL_DEPTH_TWIN_LAZY=1: depth twins are reserved textures, memory at the first barrier into a UAV layout");
        }
        return yes;
    }();
    return on;
}
TwinKey key_of(const Resource* r) {
    return {share() ? r->address : (uint64_t)(uintptr_t)r, r->width, (uint32_t)r->height, r->depth_or_array,
            (uint32_t)r->mips, r->format};
}
// Two locks. g_lock guards the registry and the published fields of every Twin (held briefly: lookups on every barrier
// of a twinned record take it shared). g_make_lock serialises making twins and binding their memory (host calls that can
// take milliseconds: the target-init queue's list recycling waits up to 2 s); it is never taken under g_lock. Twin
// fields change only under both (made outside g_lock, published under it); a Twin is deleted only under both.
// With the descriptor entry stripes (xs_device.cpp): stripe -> twin g_lock (shared, lookup only: twin_find in a view's
// redo); g_make_lock and D3D12 creation never under a stripe (AUDIT-merge-fable S1/N1: views make their twins before
// their begin). make() checks it: an ask under a stripe is counted (under_stripe), said, and answered by a lookup.
SRWLOCK g_lock = SRWLOCK_INIT;
SRWLOCK g_make_lock = SRWLOCK_INIT;
std::unordered_map<const Resource*, Twin*>* g_twins;    // record -> its (shared) twin; made at the first twin
std::unordered_map<TwinKey, Twin*, TwinKeyHash>* g_shared;   // memory and shape -> the twin
std::atomic<uint64_t> g_shared_records;                  // records that found a twin made for an alias
uint64_t g_window_frame, g_window[6];                 // twin_log's window: frame and counters at its start

// XL_DEPTH_TWIN=0: no twins (the module before this change: UAVs of depth resources and stencil views are null views).
bool enabled() {
    static const bool on = [] {
        wchar_t v[4];
        const bool off = GetEnvironmentVariableW(L"XL_DEPTH_TWIN", v, 4) && v[0] == L'0';
        if (off) {
            xl::log("d3d12_xs: XL_DEPTH_TWIN=0: depth resources get no twins (their UAVs and stencil views are null views)");
        }
        return !off;
    }();
    return on;
}

// XL_DEPTH_TWIN_D32S8=1 (opt-in): D32_FLOAT_S8X24_UINT depths (19/20) get an R32 twin of their depth plane, so their
// UAVs write the depth (xstest --depth-twin check O sets it; its control =0 fails O). Off by default since the world
// run f1 of depthfix (xl-scratch\claude-depthfix\HANG-f1.md): the first run with the two 2560 x 1440 G-buffer depths
// of format 19 as live twins ended in a TDR in a compute program; until a run attributes it, the default is the module
// before depthfix: no twin, the UAVs stay null views, said by name with this switch in make().
bool d32s8_twins() {
    static const bool on = [] {
        wchar_t v[4];
        const bool yes = GetEnvironmentVariableW(L"XL_DEPTH_TWIN_D32S8", v, 4) && v[0] == L'1';
        xl::log("d3d12_xs: XL_DEPTH_TWIN_D32S8=%d: D32_FLOAT_S8X24_UINT depths %s", yes ? 1 : 0,
                yes ? "get R32 twins of their depth plane (their UAVs write the depth)"
                    : "get no twins (their UAVs are null views, as before depthfix; =1 turns the twins on)");
        return yes;
    }();
    return on;
}
bool d32s8_family(host::DXGI_FORMAT f) {
    return f == host::DXGI_FORMAT_R32G8X24_TYPELESS || f == host::DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

// The typeless colour family of a host depth format's depth plane; UNKNOWN when the plane is not a single colour plane
// (and for D32_FLOAT_S8X24 unless XL_DEPTH_TWIN_D32S8=1).
host::DXGI_FORMAT depth_family(host::DXGI_FORMAT f) {
    switch (f) {
    case host::DXGI_FORMAT_R16_TYPELESS:
    case host::DXGI_FORMAT_D16_UNORM: return host::DXGI_FORMAT_R16_TYPELESS;
    case host::DXGI_FORMAT_R32_TYPELESS:
    case host::DXGI_FORMAT_D32_FLOAT: return host::DXGI_FORMAT_R32_TYPELESS;
    // D32_FLOAT_S8X24_UINT: plane 0 is the R32 family (its copy footprint is R32_TYPELESS), plane 1 the stencil. Before
    // this case the family was UNKNOWN and make() logged its own initial E_INVALIDARG as if the host had refused (the
    // world run of depthcls: two 2560 x 1440 targets of format 19); the host was never asked.
    case host::DXGI_FORMAT_R32G8X24_TYPELESS:
    case host::DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return d32s8_twins() ? host::DXGI_FORMAT_R32_TYPELESS : host::DXGI_FORMAT_UNKNOWN;
    default: return host::DXGI_FORMAT_UNKNOWN;
    }
}

// Under g_make_lock: the record's Twin, registered (and shared with an alias of the same memory and shape) at the first ask.
Twin* entry(Resource* r) {
    AcquireSRWLockExclusive(&g_lock);
    if (!g_twins) {
        g_twins = new std::unordered_map<const Resource*, Twin*>();
        g_shared = new std::unordered_map<TwinKey, Twin*, TwinKeyHash>();
    }
    Twin*& mine = (*g_twins)[r];
    bool fresh = false;
    if (!mine) {
        Twin*& shared = (*g_shared)[key_of(r)];
        if (!shared) {
            shared = new Twin();
            fresh = true;
        } else {
            g_shared_records.fetch_add(1, std::memory_order_relaxed);
        }
        shared->records++;
        mine = shared;
    }
    Twin* t = mine;
    ReleaseSRWLockExclusive(&g_lock);
    // Audit S3 (minimal): a depth target that shares tiles of the tile arena with another target (xs_home.cpp) and still
    // gets a twin of its own: the twins do not share what the targets share (a twin keyed by home identity is the
    // design note in README "Depth twins: memory"). Counted, the first 8 said with their key.
    if (fresh && share() && home::target_is_aliased(r)) {
        if (twin_counters.aliased_unshared.fetch_add(1, std::memory_order_relaxed) < 8) {
            xl::log("d3d12_xs twin: TODO aliased target without a shared twin: %p (title %#llx, %llu x %u x %u, %u mips, "
                    "format %u) shares tiles with another target, its twin key matches no other record's",
                    r, (unsigned long long)r->address, (unsigned long long)r->width, (unsigned)r->height,
                    (unsigned)r->depth_or_array, (unsigned)r->mips, (unsigned)r->format);
        }
    }
    return t;
}

// Under g_make_lock: memory under a reserved depth twin (once). False when it has none.
bool bind(Twin* t) {
    if (t->depth_bound) {
        return true;
    }
    if (!t->depth || t->bind_failed || !t->depth_tiles) {
        return false;
    }
    vram::Place place{};
    const HRESULT hr = twin_texture_bind(t->depth, t->depth_tiles, &place);
    AcquireSRWLockExclusive(&g_lock);
    if (SUCCEEDED(hr)) {
        t->depth_place = place;
        t->depth_bound = true;
    } else {
        t->bind_failed = true;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (FAILED(hr)) {
        twin_counters.make_failed.fetch_add(1, std::memory_order_relaxed);
        xl::log("d3d12_xs twin: no memory for depth twin %p (%u tiles): %#lx; its views stay without memory", t->depth,
                t->depth_tiles, hr);
        return false;
    }
    twin_counters.bytes.fetch_add((uint64_t)place.size4k * 4096, std::memory_order_relaxed);
    return true;
}

host::ID3D12Resource* make(Resource* r, bool stencil) {
    if (!enabled() || !twin_kind(r) || (stencil && !is_d16s8(r))) {
        return nullptr;
    }
    const bool under_stripe = entry_stripe_held();
    if (under_stripe && twin_counters.under_stripe.fetch_add(1, std::memory_order_relaxed) < 8) {
        xl::log("d3d12_xs twin: BUG: a %s of %p asked for under a descriptor entry stripe (made before the view's begin, "
                "never here): answered from the registry only", stencil ? "stencil home" : "depth twin", r);
    }
    {
        AcquireSRWLockShared(&g_lock);
        host::ID3D12Resource* have = nullptr;
        bool failed = false;
        if (g_twins) {
            auto it = g_twins->find(r);
            if (it != g_twins->end()) {
                have = stencil ? it->second->stencil : it->second->depth;
                failed = stencil ? it->second->stencil_failed : it->second->depth_failed;
            }
        }
        ReleaseSRWLockShared(&g_lock);
        if (have || failed || under_stripe) {
            return have;
        }
    }
    AcquireSRWLockExclusive(&g_make_lock);   // one maker at a time: two threads asking at once get one twin
    Twin* t = entry(r);
    host::ID3D12Resource* have = stencil ? t->stencil : t->depth;   // (changed only under g_make_lock: read without g_lock)
    if (!have && !(stencil ? t->stencil_failed : t->depth_failed)) {
        host::D3D12_RESOURCE_DESC d{};
        d.Dimension = host::D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = r->width;
        d.Height = (UINT)r->height;
        d.DepthOrArraySize = r->depth_or_array;
        d.MipLevels = (UINT16)r->mips;
        d.SampleDesc.Count = 1;
        d.Layout = host::D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.Flags = host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const host::DXGI_FORMAT host_depth = !stencil && r->format != kD16S8 && r->h ? r->h->GetDesc().Format
                                                                                      : host::DXGI_FORMAT_UNKNOWN;
        if (stencil) {
            d.Format = host::DXGI_FORMAT_R8_TYPELESS;
            d.Flags = (host::D3D12_RESOURCE_FLAGS)(d.Flags | host::D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);   // clears
        } else {
            d.Format = r->format == kD16S8 ? host::DXGI_FORMAT_R16_TYPELESS : depth_family(host_depth);
        }
        host::ID3D12Resource* made = nullptr;
        vram::Place place{};
        uint32_t tiles = 0;
        HRESULT hr = E_INVALIDARG;
        // (refused before the host is asked: say why by name, not by our own initial code)
        const char* refused = r->samples != 1 ? "a multisampled depth (the host's UAVs take no MSAA)"
                              : d.Format != host::DXGI_FORMAT_UNKNOWN ? nullptr
                              : d32s8_family(host_depth)
                                  ? "a D32_FLOAT_S8X24_UINT depth and XL_DEPTH_TWIN_D32S8 is not 1 (off by default since "
                                    "the TDR of world run f1)"
                                  : "its host depth format has no one-plane colour family";
        if (!refused) {
            hr = stencil || !lazy() ? E_FAIL : twin_texture_make(&d, &made, &place, &tiles);   // reserved, memory later
            if (FAILED(hr)) {
                if (!stencil && lazy()) {
                    twin_counters.placed.fetch_add(1, std::memory_order_relaxed);
                }
                tiles = 0;
                hr = twin_texture_make(&d, &made, &place, nullptr);
            }
        }
        AcquireSRWLockExclusive(&g_lock);   // published
        if (SUCCEEDED(hr)) {
            if (stencil) {
                t->stencil = made;
                t->stencil_place = place;
            } else {
                t->depth = made;
                t->depth_place = place;
                t->depth_tiles = tiles;
                t->depth_bound = tiles == 0;
                t->texel = d.Format == host::DXGI_FORMAT_R32_TYPELESS ? 4 : 2;
            }
        } else {
            (stencil ? t->stencil_failed : t->depth_failed) = true;
        }
        ReleaseSRWLockExclusive(&g_lock);
        if (SUCCEEDED(hr)) {
            const uint64_t bytes = (uint64_t)place.size4k * 4096;
            twin_counters.bytes.fetch_add(bytes, std::memory_order_relaxed);
            (stencil ? twin_counters.stencil_homes : twin_counters.depth_twins).fetch_add(1, std::memory_order_relaxed);
            if (!stencil && d32s8_family(host_depth)) {
                twin_counters.d32s8_twins.fetch_add(1, std::memory_order_relaxed);
                twin_counters.d32s8_bytes.fetch_add(bytes, std::memory_order_relaxed);
            }
            static std::atomic<long> said;
            if (said.fetch_add(1) < 16) {
                xl::log("d3d12_xs twin: %s of %p (title %#llx, %llu x %u x %u, %u mips, format %u, flags %#x): host %p, %s",
                        stencil ? "stencil home" : "depth twin", r, (unsigned long long)r->address,
                        (unsigned long long)r->width, (unsigned)r->height, (unsigned)r->depth_or_array,
                        (unsigned)r->mips, (unsigned)r->format, r->flags, made,
                        tiles ? "reserved (memory at its first barrier into a UAV layout)" : "placed");
            }
        } else {
            twin_counters.make_failed.fetch_add(1, std::memory_order_relaxed);
            if (refused) {
                xl::log("d3d12_xs twin: no %s for %p (%llu x %u x %u, format %u, samples %u): %s; its UAVs stay null views",
                        stencil ? "stencil home" : "depth twin", r, (unsigned long long)r->width, (unsigned)r->height,
                        (unsigned)r->depth_or_array, (unsigned)r->format, (unsigned)r->samples, refused);
            } else {
                xl::log("d3d12_xs twin: no %s for %p (%llu x %u x %u, format %u, samples %u, twin format %u): the host "
                        "refused %#lx; its UAVs stay null views", stencil ? "stencil home" : "depth twin", r,
                        (unsigned long long)r->width, (unsigned)r->height, (unsigned)r->depth_or_array, (unsigned)r->format,
                        (unsigned)r->samples, (unsigned)d.Format, hr);
            }
        }
        have = made;
    }
    if (!stencil && have && !t->depth_bound && initial_allows_uav(r)) {
        bind(t);   // no barrier into a UAV layout comes first: memory now
    }
    ReleaseSRWLockExclusive(&g_make_lock);
    return have;
}

TwinPair find(const Resource* r, bool* entered) {
    TwinPair p;
    AcquireSRWLockShared(&g_lock);
    if (g_twins) {
        auto it = g_twins->find(r);
        if (it != g_twins->end()) {
            const Twin& t = *it->second;
            p.depth = t.depth;
            p.stencil = t.stencil;
            p.bound = t.depth_bound;
            p.texel = t.texel;
            *entered = t.entered;
        }
    }
    ReleaseSRWLockShared(&g_lock);
    return p;
}
}  // namespace

TwinPair twin_find(const Resource* r) {
    bool entered = false;
    return find(r, &entered);
}

host::ID3D12Resource* twin_depth(Resource* r) { return make(r, false); }
host::ID3D12Resource* twin_stencil(Resource* r) { return make(r, true); }

TwinPair twin_enter(Resource* r) {
    bool entered = false;
    TwinPair p = find(r, &entered);
    if (p.depth && p.bound && entered) {
        return p;   // every entry after the first: one shared lookup
    }
    if (!p.depth && !make(r, false)) {
        return p;
    }
    AcquireSRWLockExclusive(&g_make_lock);
    Twin* t = nullptr;
    AcquireSRWLockShared(&g_lock);
    if (g_twins) {
        auto it = g_twins->find(r);
        t = it != g_twins->end() ? it->second : nullptr;
    }
    ReleaseSRWLockShared(&g_lock);
    if (t && t->depth) {
        bind(t);
        if (!t->entered) {
            AcquireSRWLockExclusive(&g_lock);
            t->entered = true;
            ReleaseSRWLockExclusive(&g_lock);
            twin_counters.entered.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockExclusive(&g_make_lock);
    return find(r, &entered);
}

void twin_gone(Resource* r) {
    if (!twin_kind(r)) {
        return;
    }
    if (is_d16s8(r)) {
        d16s8_dsv_targets_of_resource_gone(r);
    }
    Twin t;
    bool last = false;
    AcquireSRWLockExclusive(&g_make_lock);   // (no maker holds this Twin while it goes)
    AcquireSRWLockExclusive(&g_lock);
    if (g_twins) {
        auto it = g_twins->find(r);
        if (it != g_twins->end()) {
            Twin* shared = it->second;
            g_twins->erase(it);
            if (--shared->records == 0) {   // the last record of that memory and shape: the twin goes
                t = *shared;
                last = true;
                g_shared->erase(key_of(r));   // (every record of a shared twin has the key it was made under)
                delete shared;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    ReleaseSRWLockExclusive(&g_make_lock);
    if (!last) {
        return;
    }
    // Lists recorded before the title released the resource may still name the twins: they go when no list can.
    if (t.depth) {
        twin_counters.bytes.fetch_sub((uint64_t)t.depth_place.size4k * 4096, std::memory_order_relaxed);
        twin_counters.depth_twins.fetch_sub(1, std::memory_order_relaxed);
        host_object_gone(t.depth, t.depth_place);   // (a reserved twin's tiles go with it, behind the GPU)
    }
    if (t.stencil) {
        twin_counters.bytes.fetch_sub((uint64_t)t.stencil_place.size4k * 4096, std::memory_order_relaxed);
        twin_counters.stencil_homes.fetch_sub(1, std::memory_order_relaxed);
        host_object_gone(t.stencil, t.stencil_place);
    }
}

void twin_log() {
    const TwinCounters& c = twin_counters;
    const uint64_t frames = counters.frames.load();
    const uint64_t now[6] = {c.copies_to_twin.load(), c.copies_to_depth.load(), c.copy_bytes.load(), c.uav_syncs.load(),
                             c.stencil_syncs.load(), c.stencil_clears.load()};
    const double n = frames > g_window_frame ? double(frames - g_window_frame) : 0.0;
    auto per = [&](int i) { return n ? (now[i] - g_window[i]) / n : 0.0; };
    xl::log("d3d12_xs depth twins: alive %llu depth twins + %llu stencil homes (%.2f MiB of memory); depth twins ever entered "
            "a UAV layout %llu, placed (no reserved texture) %llu; UAV views on twins %llu, on stencil homes %llu, stencil "
            "views backed %llu (null views of plane 1: %llu); copies depth->twin %llu, twin->depth %llu (%.2f MiB; whole-"
            "resource %llu), discards without a copy %llu, UAV syncs %llu, stencil syncs %llu, stencil clears %llu; left as "
            "before: barriers on non-direct lists or in compute-queue layouts %llu, legacy barriers %llu, unordered access "
            "outside the UAV layouts %llu, out of a UAV layout without memory %llu; twins not made %llu, asked under a "
            "descriptor stripe %llu (0: S1)",
            c.depth_twins.load(), c.stencil_homes.load(), c.bytes.load() / 1048576.0, c.entered.load(), c.placed.load(),
            c.uav_views.load(), c.stencil_uav_views.load(), c.stencil_srvs.load(), d16s8_counters.stencil_views.load(),
            now[0], now[1], now[2] / 1048576.0, c.whole_copies.load(), c.discards.load(), now[3], now[4], now[5],
            c.not_direct.load(), c.legacy.load(), c.uav_unseen.load(), c.out_unbound.load(), c.make_failed.load(),
            c.under_stripe.load());
    xl::log("d3d12_xs depth twins, frames %llu-%llu: per frame copies to twin %.2f, to depth %.2f, %.3f MiB, UAV syncs %.2f, "
            "stencil syncs %.2f, stencil clears %.2f; records that share an alias's twin %llu, aliased targets without a "
            "shared twin %llu",
            (unsigned long long)g_window_frame, (unsigned long long)frames, per(0), per(1), per(2) / 1048576.0, per(3),
            per(4), per(5), (unsigned long long)g_shared_records.load(), (unsigned long long)c.aliased_unshared.load());
    xl::log("d3d12_xs depth twins of D32_FLOAT_S8X24 (XL_DEPTH_TWIN_D32S8=%d): made %llu (%.2f MiB at the make), copies "
            "depth->twin %llu, twin->depth %llu (%.2f MiB); views with a twin written under XL_D3D_DRED %llu",
            d32s8_twins() ? 1 : 0, (unsigned long long)c.d32s8_twins.load(), c.d32s8_bytes.load() / 1048576.0,
            (unsigned long long)c.d32s8_copies_to_twin.load(), (unsigned long long)c.d32s8_copies_to_depth.load(),
            c.d32s8_copy_bytes.load() / 1048576.0, (unsigned long long)c.dred_twin_views.load());
    g_window_frame = frames;
    memcpy(g_window, now, sizeof now);
}

uint64_t twin_test_counter(const char* name) {
    if (strncmp(name, "twin_", 5)) {
        return ~0ull;
    }
    const TwinCounters& c = twin_counters;
    struct Row { const char* name; const std::atomic<uint64_t>* value; };
    static const Row rows[] = {
        {"twin_depth_twins", &c.depth_twins},       {"twin_stencil_homes", &c.stencil_homes},
        {"twin_bytes", &c.bytes},                   {"twin_uav_views", &c.uav_views},
        {"twin_stencil_uav_views", &c.stencil_uav_views}, {"twin_stencil_srvs", &c.stencil_srvs},
        {"twin_copies_to_twin", &c.copies_to_twin}, {"twin_copies_to_depth", &c.copies_to_depth},
        {"twin_copy_bytes", &c.copy_bytes},         {"twin_discards", &c.discards},
        {"twin_uav_syncs", &c.uav_syncs},           {"twin_stencil_syncs", &c.stencil_syncs},
        {"twin_not_direct", &c.not_direct},         {"twin_legacy", &c.legacy},
        {"twin_make_failed", &c.make_failed},       {"twin_stencil_clears", &c.stencil_clears},
        {"twin_shared_records", &g_shared_records}, {"twin_entered", &c.entered},
        {"twin_uav_unseen", &c.uav_unseen},         {"twin_out_unbound", &c.out_unbound},
        {"twin_whole_copies", &c.whole_copies},     {"twin_aliased_unshared", &c.aliased_unshared},
        {"twin_placed", &c.placed},                 {"twin_under_stripe", &c.under_stripe},
        {"twin_d32s8_twins", &c.d32s8_twins},       {"twin_d32s8_bytes", &c.d32s8_bytes},
        {"twin_d32s8_copies_to_twin", &c.d32s8_copies_to_twin},
        {"twin_d32s8_copies_to_depth", &c.d32s8_copies_to_depth},
        {"twin_d32s8_copy_bytes", &c.d32s8_copy_bytes}, {"twin_dred_views", &c.dred_twin_views},
    };
    for (const Row& r : rows) {
        if (!strcmp(name, r.name)) {
            return r.value->load();
        }
    }
    return ~0ull;
}

}  // namespace xs
