// Heap windows (README "Heap windows"): the title's shader-visible view heap of 1,245,184 entries on three host heaps
// of the 1,000,000 the host allows. Each window shows the prefix (single slots and long-lived tables, 0..360,447) and
// two of the three thirds of the title's 216 transient blocks; any two entries share a window, so a draw whose tables
// lie in at most two thirds is bound directly, without a copy, in the window that shows them.
//
// Writes: a view is made once in the CPU-only mirror (copies read it there) and copied into every window that shows
// the entry (heap_fan_out). Invariant: a window that shows an entry holds the entry's current descriptor, so a write
// between a bind and the GPU's execution is seen, as on the console.
//
// Binds: a table of the windowed heap is kept per root parameter (entry, span, the mask of windows that show it) and
// given to the host for the window the list has bound when that window shows it, else at the next draw: the draw picks
// a window that shows all of the side's tables (SetDescriptorHeaps, then every table of the side again; heap-indexing
// root signatures also the signature and all its root arguments, as the SM 6.6 rule asks). A draw whose tables need
// all three thirds takes the window that shows the latest table and the most others and copies the rest into that
// window's bind ring (xs_ring.cpp, per recording, freed by fence as before). The other side of the list is set again
// lazily before its next draw.
//
// Nothing here owns host memory per bind: a direct bind names a host entry that the title itself rewrites only after
// the fence of the submission that used it.
#include "xs.h"
#include "xs_dred_views.h"
#include "xs_translate.h"
#include "xs_cost.h"
#include <bit>

namespace xs {
namespace {
constexpr uint32_t kBlock = 4096;      // the title's transient block (the cuts are multiples of it)
constexpr uint32_t kRingMin = 16384;   // a window's bind ring is at least this long (else no windows)
std::atomic<uint64_t> g_direct[3], g_deferred, g_switches, g_title_heaps, g_reemitted, g_root_again, g_residue_draws,
    g_residue_tables, g_residue_failed, g_indexing_draws, g_indexing_outside, g_cut_crossings, g_slow_draws;
std::atomic<uint64_t> g_fan_calls, g_fan_copies, g_fan_entries, g_fan_ticks, g_fan_timed;
std::atomic<uint32_t> g_slot_high, g_window_count;
std::atomic<uint64_t> g_window_bytes;   // host descriptor bytes of the windows beyond `h` (VRAM)
// Negative controls of xstest --windows (never set in production; read once):
//   XL_WINDOWS_TEST_SHIFT=<entries>: writes treat every gap as that many entries further up than binds do.
//   XL_WINDOWS_TEST_WRITE_ONE=1: writes reach the identity window only.
//   XL_WINDOWS_TEST_NO_REEMIT=1: after a change of window the tables are not set again.
//   XL_WINDOWS_TEST_CONSTANTS_ALL=1: a heap-indexing signature set again gets every root constant from the shadow,
//     also those the shadow never saw (zeros over what the title set before the recording's SetDescriptorHeaps).
//   XL_WINDOWS_TEST_KEEP_ALIASES=1: a change of window keeps the list's raw-alias tables (List::alias_params) as bound.
//   XL_WINDOWS_TEST_ALIAS_WINDOW0=1: raw-alias copies go into window 0's ring whatever window the list has bound.
//     (both: controls of xstest --raw-outputs case 5, the raw UAV aliases of xs_list.cpp raw_uav_tables.)
uint32_t env_u32(const wchar_t* name, uint32_t fallback) {
    wchar_t v[16];
    return GetEnvironmentVariableW(name, v, 16) ? (uint32_t)_wtoi(v) : fallback;
}
const uint32_t g_test_shift = env_u32(L"XL_WINDOWS_TEST_SHIFT", 0);
const bool g_test_write_one = env_u32(L"XL_WINDOWS_TEST_WRITE_ONE", 0) != 0;
const bool g_test_no_reemit = env_u32(L"XL_WINDOWS_TEST_NO_REEMIT", 0) != 0;
const bool g_test_constants_all = env_u32(L"XL_WINDOWS_TEST_CONSTANTS_ALL", 0) != 0;
const bool g_test_keep_aliases = env_u32(L"XL_WINDOWS_TEST_KEEP_ALIASES", 0) != 0;
const bool g_test_alias_window0 = env_u32(L"XL_WINDOWS_TEST_ALIAS_WINDOW0", 0) != 0;

// Per-thread counts of the write fan-out, added to the totals every 256 writes (one of which is timed).
struct FanCounts { uint32_t calls, copies, entries; };
thread_local FanCounts t_fan;

inline void copy_out(DescriptorHeap* heap, uint32_t n, SIZE_T to, SIZE_T from, host::D3D12_DESCRIPTOR_HEAP_TYPE type) {
    XS_PROBE_CALL("heap_fan_out: CopyDescriptorsSimple (mirror -> a window)", nullptr, n, type, to, g_host.device->CopyDescriptorsSimple(n, {to}, {from}, type));
    if (g_dred_markers && type == host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        dred::copy(n, {to}, {from}, heap->host_increment);
}
}  // namespace

void heap_fan_out(DescriptorHeap* heap, uint32_t index, uint32_t count, host::D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (!heap->mirror || !count) return;
    const bool timed = (t_fan.calls & 255) == 255;
    const uint64_t t0 = timed ? __rdtsc() : 0;
    const SIZE_T inc = heap->host_increment, from = heap->mirror_cpu + SIZE_T(index) * inc;
    const uint32_t end = index + count;
    uint32_t copies = 0;
    for (unsigned w = 0; w < heap->window_count; ++w) {
        if (g_test_write_one && w != heap->window_identity) continue;
        const DescriptorHeap::Window& win = heap->win[w];
        uint32_t begin = win.gap_begin, after = win.gap_end;
        if (g_test_shift && heap->window_count > 1) begin += g_test_shift, after += g_test_shift;
        if (index < begin) {   // the part below the gap: same index
            const uint32_t n = (end < begin ? end : begin) - index;
            copy_out(heap, n, win.cpu + SIZE_T(index) * inc, from, type);
            ++copies;
        }
        if (end > after && after > begin) {   // the part above the gap: moved down by the gap's length
            const uint32_t first = index > after ? index : after;
            copy_out(heap, end - first, win.cpu + SIZE_T(first - (after - begin)) * inc, from + SIZE_T(first - index) * inc,
                     type);
            ++copies;
        }
    }
    t_fan.copies += copies;
    t_fan.entries += count;
    if (++t_fan.calls == 256) {
        g_fan_calls.fetch_add(t_fan.calls, std::memory_order_relaxed);
        g_fan_copies.fetch_add(t_fan.copies, std::memory_order_relaxed);
        g_fan_entries.fetch_add(t_fan.entries, std::memory_order_relaxed);
        t_fan = {};
    }
    if (timed) {
        g_fan_ticks.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
        g_fan_timed.fetch_add(1, std::memory_order_relaxed);
    }
    if (probe::on) probe::check("heap_fan_out (a descriptor write into the windows)", index, count);
}

// XL_DESCRIPTOR_WINDOWS: 3 (default), 2 (cheaper: one heap less, no guarantee for two thirds), 1 (one heap and the
// bind ring as before the windows).
static unsigned windows_wanted() {
    static const unsigned n = [] {
        const uint32_t v = env_u32(L"XL_DESCRIPTOR_WINDOWS", 3);
        return v < 1 ? 1u : v > 3 ? 3u : (unsigned)v;
    }();
    return n;
}

bool windows_create(DescriptorHeap* heap, const host::D3D12_DESCRIPTOR_HEAP_DESC& desc) {
    const unsigned k = windows_wanted();
    if (k < 2 || !heap->mirror || !heap->null_first || heap->count <= kWindowPrefix) return false;
    const uint32_t count = heap->count, transient = count - kWindowPrefix, room = heap->null_first;
    uint32_t gap[3][2]{};
    unsigned identity;
    if (k == 3) {
        // Window w lacks third w: cuts at 360,448 / 655,360 / 950,272 / 1,245,184 for the title.
        const uint32_t third = (transient / 3 + kBlock - 1) / kBlock * kBlock;
        for (unsigned w = 0; w < 3; ++w) {
            gap[w][0] = kWindowPrefix + w * third;
            gap[w][1] = gap[w][0] + third < count ? gap[w][0] + third : count;
        }
        identity = 2;
    } else {
        // Window 0 shows 0 .. P0 + S - 1 (identity), window 1 the prefix and the last S transient entries.
        const uint32_t s = room > kRingMin + kWindowPrefix ? (room - kRingMin - kWindowPrefix) / kBlock * kBlock : 0;
        if (s >= transient || 2 * s < transient) return false;
        gap[0][0] = kWindowPrefix + s, gap[0][1] = count;
        gap[1][0] = kWindowPrefix, gap[1][1] = count - s;
        identity = 0;
    }
    uint32_t shown = 0;
    for (unsigned w = 0; w < k; ++w) {
        const uint32_t n = count - (gap[w][1] - gap[w][0]);
        shown = n > shown ? n : shown;
    }
    if (shown + kRingMin > room) {
        xl::log("d3d12_xs heap windows: %u windows of %u title entries do not fit a host heap of %u (room %u)", k, count,
                heap->host_total, room);
        return false;
    }
    const UINT inc = heap->host_increment;
    for (unsigned w = 0; w < k; ++w) {
        DescriptorHeap::Window& win = heap->win[w];
        win.gap_begin = gap[w][0];
        win.gap_end = gap[w][1];
        if (w == identity) {
            win.h = heap->h;
            win.cpu = heap->host_cpu;
            win.gpu = heap->host_gpu;
            continue;
        }
        const HRESULT hr = g_host.device->CreateDescriptorHeap(&desc, __uuidof(host::ID3D12DescriptorHeap), (void**)&win.h);
        if (FAILED(hr)) {
            xl::log("d3d12_xs heap windows: host heap %u of %u entries refused (%#lx): one heap and the bind ring instead",
                    w, desc.NumDescriptors, hr);
            for (unsigned v = 0; v < w; ++v)
                if (v != identity && heap->win[v].h) heap->win[v].h->Release();
            memset(heap->win, 0, sizeof heap->win);
            return false;
        }
        win.cpu = win.h->GetCPUDescriptorHandleForHeapStart().ptr;
        win.gpu = win.h->GetGPUDescriptorHandleForHeapStart().ptr;
        g_window_bytes.fetch_add(uint64_t(desc.NumDescriptors) * inc, std::memory_order_relaxed);
        counters.shader_visible_descriptor_bytes += uint64_t(desc.NumDescriptors) * inc;
        if (g_dred_markers) dred::register_range(win.cpu, desc.NumDescriptors, inc);
    }
    heap->window_count = (uint8_t)k;
    heap->window_identity = (uint8_t)identity;
    heap->host_count = heap->win[identity].gap_begin;   // `h`: entries 0..host_count - 1 at their own index
    heap->ring_first = shown;
    heap->ring_size = (room - shown) & ~127u;
    bool rings = ring_create(heap, heap->ring_size);
    for (unsigned w = 0; rings && w < k; ++w) rings = ring_create_window(heap, w, heap->ring_size);
    if (!rings) {
        xl::log("d3d12_xs heap windows: no memory for the windows' bind rings (copies are refused, counted)");
    }
    g_window_count.store(k, std::memory_order_relaxed);
    xl::log("d3d12_xs heap windows: the title's %u entries on %u host heaps of %u (%s): window w shows every entry outside "
            "[%u, %u) / [%u, %u) / [%u, %u); entries 0..%u at their own index in window %u (the heap-indexing window), "
            "bind ring of %u entries at host entries %u.. in each window, %u null entries at %u..; %.1f MiB more "
            "shader-visible descriptor memory than one heap",
            count, k, desc.NumDescriptors, k == 3 ? "each lacks one third of the transient blocks" : "two, cheaper",
            gap[0][0], gap[0][1], gap[1][0], gap[1][1], gap[2][0], gap[2][1], heap->host_count - 1, identity,
            heap->ring_size, heap->ring_first, kNullEntries, heap->null_first,
            double(k - 1) * desc.NumDescriptors * inc / 1048576.0);
    return true;
}

void windows_destroy(DescriptorHeap* heap) {
    for (unsigned w = 0; w < heap->window_count; ++w) {
        DescriptorHeap::Window& win = heap->win[w];
        if (win.h && win.h != heap->h) {
            const uint64_t bytes = uint64_t(heap->host_total) * heap->host_increment;
            g_window_bytes.fetch_sub(bytes, std::memory_order_relaxed);
            counters.shader_visible_descriptor_bytes -= bytes;
            if (g_dred_markers) dred::forget_range(win.cpu);
            win.h->Release();
        }
        win.h = nullptr;
    }
}

// ---- the list side ------------------------------------------------------------------------------------------------
static void side_root(WindowSide& s, const RootSignature* root) {
    s.views = s.fixed = s.nulls = s.dirty = s.root_views = s.constants_seen = 0;
    s.stale = s.check = false;
    s.indexing = root && (root->pc_flags & 0x400);   // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
    memset(s.constant_base, 0xFF, sizeof s.constant_base);
    memset(s.constants, 0, sizeof s.constants);
    memset(s.far_values, 0, sizeof s.far_values);   // (translator 132: a new signature's far parameters are zero)
    if (s.indexing && root->layout_params != 0xFF) {
        unsigned flat = 0;
        for (unsigned p = 0; p < root->layout_params && p < 64; ++p) {
            if (root->param_kind[p] != kParamConstants) continue;
            if (flat < 64) s.constant_base[p] = (uint8_t)flat;
            flat += root->param_values[p];
        }
    }
}

void windows_heaps(List* l, DescriptorHeap* old_view_heap) {
    DescriptorHeap* heap = l->view_heap;
    if (!heap || heap->window_count < 2) {
        l->windowed = false;
        return;
    }
    if (!l->win) {
        l->win = pool_new<ListWindows>();
        if (!l->win) {   // (out of memory: binds go to `h` and the ring as without windows)
            l->windowed = false;
            return;
        }
    }
    if (!l->windowed || heap != old_view_heap) {
        side_root(l->win->side[0], l->root_graphics);
        side_root(l->win->side[1], l->root_compute);
        l->window = heap->window_identity;
    }
    // The heaps changed on the host: table state is undefined; whatever the side holds is given again before its draw.
    l->win->side[0].stale = l->win->side[1].stale = true;
    l->windowed = true;
    g_title_heaps.fetch_add(1, std::memory_order_relaxed);
}

host::ID3D12DescriptorHeap* windows_host_heap(const List* l) {
    return l->windowed ? l->view_heap->win[l->window].h : l->view_heap->h;
}

void windows_root(List* l, bool compute, const RootSignature* root, bool changed) {
    if (changed) side_root(l->win->side[compute], root);   // a new signature: every argument unset, nothing to repeat
}

void windows_constants(List* l, bool compute, UINT param, UINT offset, UINT count, const void* data) {
    WindowSide& s = l->win->side[compute];
    if (!s.indexing || param >= 64 || s.constant_base[param] == 0xFF) return;
    const uint32_t* v = static_cast<const uint32_t*>(data);
    for (unsigned at = s.constant_base[param] + offset; count && at < 64; --count) {
        s.constants_seen |= 1ull << at;
        s.constants[at++] = *v++;
    }
}

void windows_root_view(List* l, bool compute, UINT param, uint64_t address) {
    WindowSide& s = l->win->side[compute];
    if (!s.indexing || param >= 64) return;
    s.gpu[param] = address;
    s.root_views |= 1ull << param;
}

void windows_root_far(List* l, bool compute, UINT param, const uint32_t values[3]) {
    WindowSide& s = l->win->side[compute];
    if (!s.indexing || param >= 64) return;
    memcpy(s.far_values[param], values, sizeof s.far_values[param]);
}

static void switch_window(List* l, unsigned target) {
    host::ID3D12DescriptorHeap* heaps[2];
    UINT n = 0;
    heaps[n++] = l->view_heap->win[target].h;
    if (l->sampler_heap) heaps[n++] = l->sampler_heap->h;
    hs::heaps(l, n, heaps);
    l->window = (uint8_t)target;
    g_switches.fetch_add(1, std::memory_order_relaxed);
    if (!g_test_no_reemit) l->win->side[0].stale = l->win->side[1].stale = true;
    // What hangs on the heaps: the raw-window table, the immediate samplers, a raw-alias copy (set again lazily).
    l->global_version[0] = l->global_version[1] = 0;
    l->block_graphics = l->block_compute = 0;
    // Raw-alias copies (xs_list.cpp raw_uav_tables) lie in the old window's ring: the tables are set again plainly by
    // emit (stale), and raw_uav_tables copies them anew into this window's ring when a program needs them.
    if (!g_test_keep_aliases) l->alias_params = 0;
}

static void emit(List* l, bool compute) {
    WindowSide& s = l->win->side[compute];
    DescriptorHeap* heap = l->view_heap;
    const DescriptorHeap::Window& win = heap->win[l->window];
    const UINT inc = heap->host_increment;
    const RootSignature* root = compute ? l->root_compute : l->root_graphics;
    uint64_t which = s.dirty;
    if (s.stale) {
        if (s.indexing && root) {
            // SM 6.6: the heaps are set before a heap-indexing signature; set it again, then all of its arguments.
            g_root_again.fetch_add(1, std::memory_order_relaxed);
            hs::root(l, compute, root->h);
            for (unsigned p = 0; p < 64 && root->layout_params != 0xFF && p < root->layout_params; ++p) {
                if (root->param_kind[p] == kParamConstants && s.constant_base[p] != 0xFF) {
                    const unsigned base = s.constant_base[p];
                    const unsigned n = root->param_values[p] < 64u - base ? root->param_values[p] : 64u - base;
                    if (!n) continue;
                    // Only the values the shadow holds. The shadow begins at the recording's SetDescriptorHeaps (and
                    // anew when the view heap changes): what the title set before is not in it, and is still the
                    // host's (a signature set again keeps its arguments). Given from the shadow all the same, those
                    // values became zeros (audit 2026-12-02; xstest --windows case 5b).
                    uint64_t seen = (s.constants_seen >> base) & (n == 64 ? ~0ull : (1ull << n) - 1);
                    if (g_test_constants_all) seen = n == 64 ? ~0ull : (1ull << n) - 1;
                    while (seen) {
                        const unsigned first = (unsigned)std::countr_zero(seen);
                        const unsigned run = (unsigned)std::countr_one(seen >> first);
                        hs::constants(l, compute, p, run, s.constants + base + first, first);
                        seen &= first + run >= 64 ? 0 : ~0ull << (first + run);
                    }
                } else if (s.root_views >> p & 1) {
                    const uint8_t kind = root->param_kind[p];
                    if (kind == kParamCbv || kind == kParamSrv || kind == kParamUav) hs::view(l, compute, kind, p, s.gpu[p]);
                    // (translator 132) the view's far constants with it (windows_root_far: set with every bind of the view)
                    // (rootfar2, audit finding 6) only on a side whose views are routed (compute: XL_ROOT_FAR=all)
                    if (kind == kParamSrv && (root->far_mask >> p & 1) && (!compute || xsb::root_far_option() == 2))
                        hs::constants(l, compute, root->far_param[p], 3, s.far_values[p], 0);
                }
            }
        }
        which = s.views | s.fixed | s.nulls;
        (compute ? l->block_compute : l->block_graphics) = 0;
        l->global_version[compute] = 0;
        if (compute && !g_test_keep_aliases) l->alias_params = 0;   // raw-alias copies: every table is set again below
    }
    for (uint64_t m = which; m; m &= m - 1) {
        const unsigned p = (unsigned)std::countr_zero(m);
        const uint64_t bit = 1ull << p;
        uint64_t gpu;
        if (s.views & bit) {
            uint64_t float_inputs = 0, float_outputs = 0;   // hang4's channel evidence: direct tables read it live
            if (s.mask[p] >> l->window & 1) {
                gpu = win.gpu + uint64_t(window_entry(win, s.entry[p])) * inc;
                ++l->win->direct[l->window];
            } else if (ring_table(l, heap, s.entry[p], s.span[p], &gpu, nullptr, 0, 0, l->window)) {
                g_residue_tables.fetch_add(1, std::memory_order_relaxed);   // a draw over all three thirds: a copy
                l->calls.ring_tables++;
                float_inputs = l->bound_float_inputs;   // the copy's snapshot (ring_table)
                float_outputs = l->bound_float_outputs;
            } else {
                gpu = win.gpu + uint64_t(heap->null_first) * inc;   // refused (ring full, too long): the draw is left out
                l->failed_tables[compute] |= bit;
                if (compute) l->compute_view_tables_bound &= ~bit;
                else l->graphics_view_tables_bound &= ~bit;
                g_residue_failed.fetch_add(1, std::memory_order_relaxed);
            }
            if (compute) {
                auto& table = l->compute_tables[p];
                table.gpu = gpu;   // (the revision stays the bind's: D16Stale and RawUav::Revision mean "unchanged since bind")
                table.float_inputs = float_inputs;
                table.float_outputs = float_outputs;
                if (!g_test_keep_aliases) table.aliases = 0;   // as the title bound it (no raw-alias copy)
            } else {
                l->graphics_tables[p].gpu = gpu;
            }
        } else if (s.nulls & bit) {
            gpu = win.gpu + uint64_t(heap->null_first) * inc;
        } else {
            gpu = s.gpu[p];
        }
        hs::table(l, compute, p, gpu);
        if (s.stale) g_reemitted.fetch_add(1, std::memory_order_relaxed);
    }
    const bool stale = s.stale;
    s.dirty = 0;
    s.stale = false;
    if (stale) list_block_bind(l, compute);
}

void windows_draw(List* l, bool compute) {
    WindowSide& s = l->win->side[compute];
    const DescriptorHeap* heap = l->view_heap;
    const unsigned identity = heap->window_identity, count = heap->window_count;
    const uint8_t all = uint8_t((1u << count) - 1);
    for (uint64_t v = s.views & ~s.masked; v; v &= v - 1) {   // masks of the tables bound since (lazy: binds compare one)
        const unsigned p = (unsigned)std::countr_zero(v);
        const uint32_t entry = s.entry[p], end = entry + s.span[p];
        uint8_t mask = 0;
        bool cut = false;
        for (unsigned w = 0; w < count; ++w) {
            const uint32_t begin = heap->win[w].gap_begin, after = heap->win[w].gap_end;
            mask |= uint8_t(end <= begin || entry >= after) << w;
            cut |= (entry < begin && end > begin) || (entry < after && end > after);
        }
        s.mask[p] = mask;
        l->win->cuts += cut;
    }
    s.masked = s.views;
    uint8_t need = all;
    for (uint64_t v = s.views; v; v &= v - 1) need &= s.mask[std::countr_zero(v)];
    unsigned target = l->window;
    const bool indexing = l->heap_indexing >> (compute ? 1 : 0) & 1;
    g_slow_draws.fetch_add(1, std::memory_order_relaxed);
    s.check = false;
    if (indexing && (need >> identity & 1)) {
        target = identity;   // heap indices are exact there (README "Heap windows", the bound that remains, 2)
    } else if (!(need >> target & 1)) {
        if (need) {
            target = indexing && (need >> identity & 1) ? identity : (unsigned)std::countr_zero(need);
        } else {
            // Tables in all three thirds (or one longer than a third): the window that shows the latest table and the
            // most others (the bound one on a tie); the rest are copied into its ring.
            uint8_t candidates = (s.views >> s.last & 1) && s.mask[s.last] ? s.mask[s.last] : all;
            int best = -1, best_n = -1;
            for (unsigned w = 0; w < count; ++w) {
                if (!(candidates >> w & 1)) continue;
                int n = 0;
                for (uint64_t v = s.views; v; v &= v - 1) n += s.mask[std::countr_zero(v)] >> w & 1;
                if (n > best_n || (n == best_n && w == l->window)) best = (int)w, best_n = n;
            }
            target = (unsigned)best;
            g_residue_draws.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (target != l->window) switch_window(l, target);
    if (indexing) {
        g_indexing_draws.fetch_add(1, std::memory_order_relaxed);
        if (l->window != identity) g_indexing_outside.fetch_add(1, std::memory_order_relaxed);
    }
    emit(l, compute);
    if (probe::on) probe::check("windows_draw (a window's tables given to the host list)", l->window, compute);
}

void windows_close(List* l) {
    ListWindows& c = *l->win;
    for (unsigned w = 0; w < 3; ++w)
        if (c.direct[w]) g_direct[w].fetch_add(c.direct[w], std::memory_order_relaxed);
    if (c.deferred) g_deferred.fetch_add(c.deferred, std::memory_order_relaxed);
    if (c.cuts) g_cut_crossings.fetch_add(c.cuts, std::memory_order_relaxed);
    c.direct[0] = c.direct[1] = c.direct[2] = c.deferred = c.cuts = 0;
}

unsigned windows_alias_window(const List* l) {
    return g_test_alias_window0 ? 0u : l->windowed ? l->window : l->view_heap->window_identity;
}

bool windows_direct(const DescriptorHeap* heap, uint64_t gpu) {
    const uint64_t direct = uint64_t(heap->ring_first ? heap->ring_first : heap->host_count) * heap->host_increment;
    for (unsigned w = 0; w < heap->window_count; ++w)
        if (gpu >= heap->win[w].gpu && gpu < heap->win[w].gpu + direct) return true;
    return false;
}
SIZE_T windows_cpu_of(const DescriptorHeap* heap, uint64_t gpu) {
    const uint64_t bytes = uint64_t(heap->host_total) * heap->host_increment;
    for (unsigned w = 0; w < heap->window_count; ++w)
        if (gpu >= heap->win[w].gpu && gpu < heap->win[w].gpu + bytes) return heap->win[w].cpu + SIZE_T(gpu - heap->win[w].gpu);
    return heap->host_cpu + SIZE_T(gpu - heap->host_gpu);
}

void windows_written(DescriptorHeap* heap, uint32_t index) {
    if (index >= kTitleSlots) return;
    uint32_t high = g_slot_high.load(std::memory_order_relaxed);
    while (index + 1 > high && !g_slot_high.compare_exchange_weak(high, index + 1, std::memory_order_relaxed)) {}
    (void)heap;
}

void windows_log() {
    const uint64_t frames = counters.frames.load() ? counters.frames.load() : 1;
    const uint64_t timed = g_fan_timed.load();
    xl::log("d3d12_xs heap windows: %u windows (%.1f MiB of host descriptors beyond the first); table binds given "
            "directly in window 0 / 1 / 2: %llu / %llu / %llu, held for the draw %llu; window changes %llu (%.2f per frame, "
            "draws that looked %llu), title SetDescriptorHeaps %llu; tables set again after a change %llu, root signatures "
            "set again %llu; draws over all three thirds %llu (tables copied into the ring %llu, refused %llu); "
            "heap-indexing draws %llu, of them outside the identity window %llu; tables across a cut (of those a draw placed) %llu; slot "
            "high-water %u of %u",
            g_window_count.load(), g_window_bytes.load() / 1048576.0, g_direct[0].load(), g_direct[1].load(),
            g_direct[2].load(), g_deferred.load(), g_switches.load(), double(g_switches.load()) / frames,
            g_slow_draws.load(), g_title_heaps.load(), g_reemitted.load(), g_root_again.load(), g_residue_draws.load(),
            g_residue_tables.load(), g_residue_failed.load(), g_indexing_draws.load(), g_indexing_outside.load(),
            g_cut_crossings.load(), g_slot_high.load(), kTitleSlots);
    xl::log("d3d12_xs heap windows, writes: %llu fanned out (counted per 256 a thread), %llu host copies, %llu entries "
            "(%.2f per frame), %.1f ns per write (sampled %llu)",
            g_fan_calls.load(), g_fan_copies.load(), g_fan_entries.load(), double(g_fan_entries.load()) / frames,
            timed ? tsc_ms(g_fan_ticks.load()) * 1e6 / timed : 0.0, timed);
}

uint64_t windows_count(const char* name) {
    struct Row { const char* name; const std::atomic<uint64_t>* value; };
    static const Row rows[] = {
        {"win_direct0", &g_direct[0]}, {"win_direct1", &g_direct[1]}, {"win_direct2", &g_direct[2]},
        {"win_deferred", &g_deferred}, {"win_switches", &g_switches}, {"win_reemitted", &g_reemitted},
        {"win_root_again", &g_root_again}, {"win_residue_draws", &g_residue_draws},
        {"win_residue_tables", &g_residue_tables}, {"win_residue_failed", &g_residue_failed},
        {"win_indexing_draws", &g_indexing_draws}, {"win_indexing_outside", &g_indexing_outside},
        {"win_cut_crossings", &g_cut_crossings}, {"win_fan_copies", &g_fan_copies}, {"win_slow_draws", &g_slow_draws},
        {"win_bytes", &g_window_bytes}};
    if (!name) return UINT64_MAX;
    for (const Row& r : rows)
        if (!strcmp(name, r.name)) return r.value->load();
    if (!strcmp(name, "win_count")) return g_window_count.load();
    if (!strcmp(name, "win_slot_high")) return g_slot_high.load();
    return UINT64_MAX;
}
}  // namespace xs
