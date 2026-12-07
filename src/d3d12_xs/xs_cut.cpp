// d3d12_xs: a title list cut into two host lists where the console's order needs it (README "Lists cut at a wait").
//
// The console GPU waits inside a command list (Wait*BitValueX) and writes values at the bottom of its pipe after the
// work before them (Write*BitValueBottomOfPipeX). The host can wait only between submissions, so a list's waits go
// before it and its writes after it (xs_sync.cpp). That fails when the title writes a value after some work and then
// waits, in the same list, for a value another queue writes only after it has seen the first one: the game's compute
// queues every frame of play,
//     Wait(fe00 >= n)@0  [1 dispatch]  Write(fe08 = n)@1  Wait(fef8 >= n)@1  [8 dispatches]  Write(ff00 = n)@9
// while the direct queue waits for fe08 before it writes fef8. Written at the list's end, fe08 came after the wait for
// fef8: both queues stood until the gates' timeout (500 ms, in 45 % of the frames of play; the gate then opened without
// the value, which is also an ordering error).
//
// Here the list is cut at the wait, while it is recorded: the host list so far is closed and the recording goes on in a
// second host list of the same type and allocator, given first the state the first one has at that point (List::shadow:
// descriptor heaps, root signatures and arguments, pipeline, and on direct lists the fixed-function state and render
// targets). At submission (xs_sync.cpp) each part goes to the host queue on its own, with its writes after it and the
// next part's waits before that part: the console's order. A cut is made only where it is needed (a write after work of
// the current part, then a wait); everything else records into one host list as before.
//
// Refused by name (the recording goes on in the same host list; the old order, counted and said): a query is open (its
// Begin and End must be in one host list), render-target descriptors were written since the targets were set or while
// the cut copied them (the second list would read other ones), the root constants' shadow lost track (never seen), more
// than kCutHosts - 1 cuts in one recording, the host list records into another allocator than the title's (a Reset of
// the title's failed), a host list could not be made.
//
// Render targets: OMSetRenderTargets reads the descriptors when it is called. Before the first host list closes, the
// bound RTV/DSV descriptors are copied into heaps of the cut's own (ListCut::views) and the count of descriptor writes
// (g_target_views_written, bumped by every writer BEFORE its host write) is read again: unchanged, the copies are the
// descriptors the first host list read, and the second one is given the copies (no window in which a title thread's
// create_rtv / copy could reach it); changed, the cut is refused while nothing is closed yet.
//
// Cost: nothing for a list that is not cut but the shadow's stores at each state call (none with XL_SYNC_SPLIT=0); per
// cut one Close, one Reset and the replay of the state (a compute list of the game: ~20 host calls; with targets bound up
// to 9 descriptor copies), and per part at submission one host ExecuteCommandLists and one Signal of the queue's fence.
// The extra host lists (and the two small descriptor heaps of a list cut with targets) are made once per title list and
// kept.
#include "xs.h"

#include <bit>

namespace xs {

std::atomic<uint64_t> g_target_views_written;

// XL_SYNC_SPLIT=0: lists are not cut at a wait after a write after work (the write at the list's end, the old order; the
// control of xstest --sync case handoff_mid) and the hs:: calls keep no shadow (xs.h). Default on. Read once when the
// module loads (a cut and the shadow it reads must agree for the whole run).
const bool g_cut_split = [] {
    wchar_t value[8];
    return !(GetEnvironmentVariableW(L"XL_SYNC_SPLIT", value, 8) && value[0] == L'0');
}();

namespace {
enum Refusal : unsigned { R_CLOSED, R_QUERY, R_TARGETS, R_CONSTANTS, R_MANY, R_MAKE, R_RESET, R_ALLOCATOR, R_COUNT };
const char* const kRefusal[R_COUNT] = {
    "the host list is not open (nothing more of this recording reaches the host: no order to keep)",
    "a query is open",
    "render-target descriptors were written since the targets were set, or while the cut copied them",
    "the root constants' shadow lost track",
    "too many cuts in one recording",
    "no host list or descriptor heap could be made",
    "the second host list's Reset failed (the first one is closed: the rest of this recording reaches no host list and "
    "its executions are left out)",
    "the host list records into another allocator than the title's (a Reset of the title's failed)"};
std::atomic<uint64_t> g_cuts, g_hosts_made, g_view_heaps_made, g_replayed_calls, g_refused[R_COUNT], g_constants_compacted;

bool refuse(List* l, Refusal why) {
    static std::atomic<long> said;
    g_refused[why].fetch_add(1, std::memory_order_relaxed);
    if (said.fetch_add(1) < 8) {
        // (Not open: the recording does not reach the host anyway, which is no missing piece; the rest are.)
        xl::log("%sd3d12_xs: list %p (type %d, host work %u) is NOT cut at a wait after a write after work: %s; the "
                "write is done at the list's end (the old order)",
                why == R_CLOSED ? "" : "TODO ", l, (int)l->m_Type, l->host_work, kRefusal[why]);
    }
    return false;
}

// The bound targets copied into the cut's own heaps (ListCut::views), and the count of descriptor writes checked again
// after the copy. false: refused (R_TARGETS or R_MAKE); nothing is closed yet.
bool copy_targets(List* l, ListCut& c, host::D3D12_CPU_DESCRIPTOR_HANDLE rtv[8], host::D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    const HostShadow& s = l->shadow;
    if (s.target_views != g_target_views_written.load(std::memory_order_acquire)) return refuse(l, R_TARGETS);
    const host::D3D12_DESCRIPTOR_HEAP_TYPE types[2] = {host::D3D12_DESCRIPTOR_HEAP_TYPE_RTV, host::D3D12_DESCRIPTOR_HEAP_TYPE_DSV};
    for (unsigned k = 0; k < 2; ++k) {
        if (c.views[k] || (k == 0 ? !s.targets_n : !s.has_depth)) continue;
        const host::D3D12_DESCRIPTOR_HEAP_DESC d{types[k], k == 0 ? 8u : 1u, host::D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(g_host.device->CreateDescriptorHeap(&d, __uuidof(host::ID3D12DescriptorHeap), (void**)&c.views[k])) ||
            !c.views[k]) {
            c.views[k] = nullptr;
            xl::log("d3d12_xs: a descriptor heap for the targets of a cut of list %p could not be made", l);
            return refuse(l, R_MAKE);
        }
        g_view_heaps_made.fetch_add(1, std::memory_order_relaxed);
    }
    const SIZE_T step = g_host.increment[host::D3D12_DESCRIPTOR_HEAP_TYPE_RTV];
    for (uint32_t i = 0; i < s.targets_n; ++i) {
        const host::D3D12_CPU_DESCRIPTOR_HANDLE from = {s.single_range ? s.targets[0].ptr + i * step : s.targets[i].ptr};
        if (!from.ptr) return refuse(l, R_TARGETS);   // (a handle in no heap of the title: nothing to copy)
        rtv[i] = {c.views[0]->GetCPUDescriptorHandleForHeapStart().ptr + i * step};
        g_host.device->CopyDescriptorsSimple(1, rtv[i], from, host::D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    if (s.has_depth) {
        if (!s.depth.ptr) return refuse(l, R_TARGETS);
        *dsv = c.views[1]->GetCPUDescriptorHandleForHeapStart();
        g_host.device->CopyDescriptorsSimple(1, *dsv, s.depth, host::D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    }
    // The copies' reads before the second look at the count (a writer bumps it before it writes: unchanged = no write
    // of a descriptor had begun before the copies ended).
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (s.target_views != g_target_views_written.load(std::memory_order_relaxed)) return refuse(l, R_TARGETS);
    return true;
}

// The state of the first host list, given to the second (the same calls the layer made, last value of each).
// Targets: from the cut's copies (`rtv`, `dsv`, copy_targets), never from the title's slots.
uint32_t replay(List* l, host::ID3D12GraphicsCommandList7* h, const host::D3D12_CPU_DESCRIPTOR_HANDLE* rtv,
                const host::D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    const HostShadow& s = l->shadow;
    uint32_t calls = 0;
    const bool direct = l->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!direct && l->m_Type != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return 0;   // copy lists have no state
    }
    if (s.heaps_n) {
        host::ID3D12DescriptorHeap* heaps[2] = {s.heaps[0], s.heaps[1]};
        h->SetDescriptorHeaps(s.heaps_n, heaps);
        ++calls;
    }
    for (unsigned k = direct ? 0 : 1; k < 2; ++k) {   // after the heaps (the SM 6.6 rule for heap-indexing signatures)
        const HostShadow::Side& d = s.side[k];
        const bool compute = k == 1;
        if (!d.root) continue;
        if (compute) h->SetComputeRootSignature(d.root);
        else h->SetGraphicsRootSignature(d.root);
        ++calls;
        for (uint64_t m = d.tables; m; m &= m - 1) {
            const UINT p = (UINT)std::countr_zero(m);
            if (compute) h->SetComputeRootDescriptorTable(p, {d.value[p]});
            else h->SetGraphicsRootDescriptorTable(p, {d.value[p]});
            ++calls;
        }
        for (uint64_t m = d.views; m; m &= m - 1) {
            const UINT p = (UINT)std::countr_zero(m);
            const uint64_t a = d.value[p];
            if (d.view_kind[p] == kParamCbv) compute ? h->SetComputeRootConstantBufferView(p, a) : h->SetGraphicsRootConstantBufferView(p, a);
            else if (d.view_kind[p] == kParamSrv) compute ? h->SetComputeRootShaderResourceView(p, a) : h->SetGraphicsRootShaderResourceView(p, a);
            else compute ? h->SetComputeRootUnorderedAccessView(p, a) : h->SetGraphicsRootUnorderedAccessView(p, a);
            ++calls;
        }
        for (uint32_t at = 0; at < d.constants_n;) {   // in the order given: the last value of each dword wins
            const uint32_t head = d.constants[at];
            const UINT p = head & 0xFF, offset = head >> 8 & 0xFF, count = head >> 16;
            if (compute) h->SetComputeRoot32BitConstants(p, count, d.constants + at + 1, offset);
            else h->SetGraphicsRoot32BitConstants(p, count, d.constants + at + 1, offset);
            at += 1 + count;
            ++calls;
        }
    }
    if (!direct) {
        return calls;
    }
    if (s.fixed & kFixedTopology) h->IASetPrimitiveTopology(s.topology), ++calls;
    if (s.fixed & kFixedViewports) h->RSSetViewports(s.viewports_n, s.viewports_n ? s.viewports : nullptr), ++calls;
    if (s.fixed & kFixedScissors) h->RSSetScissorRects(s.scissors_n, s.scissors_n ? s.scissors : nullptr), ++calls;
    if (s.fixed & kFixedBlend) h->OMSetBlendFactor(s.blend), ++calls;
    if (s.fixed & kFixedStencil) h->OMSetStencilRef(s.stencil_ref), ++calls;
    if (s.fixed & kFixedIndex) h->IASetIndexBuffer(s.index.BufferLocation ? &s.index : nullptr), ++calls;
    for (uint32_t m = s.vertex_set; m; m &= m - 1) {
        const UINT slot = (UINT)std::countr_zero(m);
        h->IASetVertexBuffers(slot, 1, &s.vertex[slot]);
        ++calls;
    }
    if (s.fixed & kFixedTargets) {
        h->OMSetRenderTargets(s.targets_n, s.targets_n ? rtv : nullptr, FALSE, s.has_depth ? dsv : nullptr);
        ++calls;
    }
    if (s.fixed & kFixedDepthBounds) h->OMSetDepthBounds(s.depth_low, s.depth_high), ++calls;
    if (s.fixed & kFixedRate) h->RSSetShadingRate(s.rate, s.combiners_set ? s.combiners : nullptr), ++calls;
    return calls;
}
}  // namespace

// The root constants' log is full: compacted to the last value of each (parameter, dword), the new values included,
// as runs per parameter. A valid host root signature holds at most 64 dwords, so the result (at most 64 values and 64
// headers) always fits; more distinct dwords than that cannot be the host's state: the side is marked lost (no cut).
void shadow_constants_full(HostShadow::Side& side, UINT param, UINT count, const uint32_t* data, UINT offset) {
    g_constants_compacted.fetch_add(1, std::memory_order_relaxed);
    struct E { uint8_t p, off; uint32_t v; } e[64];
    uint32_t n = 0;
    bool lost = side.constants_lost || param >= 64 || offset >= 64 || count > 64;
    auto put = [&](UINT p, UINT off, uint32_t v) {
        for (uint32_t i = 0; i < n; ++i) {
            if (e[i].p == p && e[i].off == off) {
                e[i].v = v;
                return;
            }
        }
        if (n == 64) {
            lost = true;
            return;
        }
        e[n++] = {(uint8_t)p, (uint8_t)off, v};
    };
    for (uint32_t at = 0; at < side.constants_n && !lost;) {
        const uint32_t head = side.constants[at];
        const UINT c = head >> 16;
        for (UINT i = 0; i < c; ++i) put(head & 0xFF, (head >> 8 & 0xFF) + i, side.constants[at + 1 + i]);
        at += 1 + c;
    }
    for (UINT i = 0; i < count && !lost; ++i) put(param, offset + i, data[i]);
    if (lost) {
        side.constants_lost = true;
        side.constants_n = 0;
        return;
    }
    for (uint32_t i = 1; i < n; ++i) {   // by parameter, then dword
        const E x = e[i];
        uint32_t j = i;
        for (; j && (e[j - 1].p > x.p || (e[j - 1].p == x.p && e[j - 1].off > x.off)); --j) e[j] = e[j - 1];
        e[j] = x;
    }
    uint32_t at = 0;
    for (uint32_t i = 0; i < n;) {
        uint32_t k = i + 1;
        while (k < n && e[k].p == e[i].p && e[k].off == e[k - 1].off + 1) ++k;
        side.constants[at++] = e[i].p | (uint32_t)e[i].off << 8 | (k - i) << 16;
        for (uint32_t m = i; m < k; ++m) side.constants[at++] = e[m].v;
        i = k;
    }
    side.constants_n = (uint16_t)at;
}

void shadow_reset(List* l, host::ID3D12PipelineState* pso) {
    HostShadow& s = l->shadow;
    s.pso = pso;
    s.heaps_n = 0;
    s.queries_open = 0;
    s.fixed = 0;
    s.vertex_set = 0;
    for (HostShadow::Side& d : s.side) {
        d.root = nullptr;
        d.tables = d.views = 0;
        d.constants_n = 0;
        d.constants_lost = false;
    }
}

bool list_cut(List* l) {
    if (!l->open || l->closed_by_us || l->close_failed || !l->host_open) return refuse(l, R_CLOSED);
    // The second host list is Reset on the title's allocator; a host list still recording into another one (the
    // title's Reset failed on the host, xs_list.cpp list_reset) cannot be continued there (audit NIT 3).
    if (l->host_allocator != l->allocator) return refuse(l, R_ALLOCATOR);
    const HostShadow& s = l->shadow;
    if (s.queries_open) return refuse(l, R_QUERY);
    const bool views = (s.fixed & kFixedTargets) && (s.targets_n || s.has_depth);
    if (views && s.target_views != g_target_views_written.load(std::memory_order_acquire)) return refuse(l, R_TARGETS);
    if (s.side[0].constants_lost || s.side[1].constants_lost) return refuse(l, R_CONSTANTS);
    if (!l->cut) {
        l->cut = pool_new<ListCut>();
        if (!l->cut) return refuse(l, R_MAKE);
        l->cut->hosts[0] = l->h;
        l->cut->made = 1;
    }
    ListCut& c = *l->cut;
    const uint32_t next = c.n + 1u;
    if (next >= kCutHosts) return refuse(l, R_MANY);
    if (next >= c.made) {
        host::ID3D12GraphicsCommandList7* made = nullptr;
        const HRESULT hr = g_host.device->CreateCommandList1(0, l->h->GetType(), host::D3D12_COMMAND_LIST_FLAG_NONE,
                                                            __uuidof(host::ID3D12GraphicsCommandList7), (void**)&made);
        if (FAILED(hr) || !made) {
            xl::log("d3d12_xs: a host list for a cut of list %p could not be made: %#lx", l, hr);
            return refuse(l, R_MAKE);
        }
        c.hosts[next] = made;
        c.made = (uint8_t)(next + 1);
        g_hosts_made.fetch_add(1, std::memory_order_relaxed);
    }
    host::D3D12_CPU_DESCRIPTOR_HANDLE rtv[8]{}, dsv{};
    if (views && !copy_targets(l, c, rtv, &dsv)) return false;   // (refused inside, by name)
    // (Barriers recorded before the wait went out into the first part at the wait (record_wait); those recorded since
    // are still batched and go out into the second part: the cut is made before their flush (flush_barriers), at the
    // first host work or barrier flush after the wait, whichever comes first.)
    HRESULT hr = l->h->Close();
    if (FAILED(hr)) {
        l->close_failed = true;   // (as a failed Close of the title's: its executions are left out)
        xl::log("d3d12_xs: Close of host list %p of list %p at a cut failed: %#lx", l->h, l, hr);
        host_device_check("Close at a cut");
        return refuse(l, R_CLOSED);
    }
    l->host_open = false;
    host::ID3D12GraphicsCommandList7* second = c.hosts[next];
    hr = second->Reset(l->allocator->h, s.pso);
    if (FAILED(hr)) {
        l->close_failed = true;   // the recording cannot reach the host whole: its executions are left out
        xl::log("d3d12_xs: Reset of host list %p for a cut of list %p failed: %#lx", second, l, hr);
        host_device_check("Reset at a cut");
        return refuse(l, R_RESET);
    }
    c.work[c.n] = l->host_work;
    c.n = (uint8_t)next;
    l->h = second;
    l->host_open = true;
    const uint32_t calls = replay(l, second, rtv, &dsv);
    g_replayed_calls.fetch_add(calls, std::memory_order_relaxed);
    l->seg_work = l->host_work;
    l->seg_wrote = false;
    const uint64_t cuts = g_cuts.fetch_add(1, std::memory_order_relaxed);
    if (cuts < 4) {
        xl::log("d3d12_xs: list %p (type %d) cut at host work %u (cut %u of this recording): a write after work, then a "
                "wait; the second host list %p got %u state calls",
                l, (int)l->m_Type, l->host_work, (unsigned)c.n, second, calls);
    }
    return true;
}

// The cut made at the first host work after the wait (work(), xs_list.cpp); refused: the ops of the pending part go
// back to the current one (the old order: the write at the list's end, the wait before it).
void list_cut_now(List* l) {
    l->cut_pending = false;
    if (!list_cut(l)) {
        list_cut_settle(l);
    }
}

void list_cut_reset(List* l) {
    l->seg_work = 0;
    l->seg_wrote = false;
    l->cut_pending = false;
    if (!l->cut || !l->cut->n) return;
    if (l->host_open) {
        l->h->Close();   // a recording the title resets without closing it (it is abandoned)
    }
    l->h = l->cut->hosts[0];
    l->cut->n = 0;
    // (host_open stays as the first host list's: closed since its cut; the caller's Reset makes it open)
    l->host_open = false;
}

void list_cut_free(List* l) {
    if (!l->cut) return;
    for (uint32_t k = 1; k < l->cut->made; ++k) l->cut->hosts[k]->Release();
    for (host::ID3D12DescriptorHeap* heap : l->cut->views) {
        if (heap) heap->Release();
    }
    l->h = l->cut->hosts[0];
    pool_delete(l->cut);
    l->cut = nullptr;
}

void cut_log() {
    uint64_t refused = 0;
    for (auto& r : g_refused) refused += r.load();
    if (!g_cuts.load() && !refused) {
        return;
    }
    xl::log("d3d12_xs cuts: lists cut at a wait after a write after work %llu (host lists made %llu, target descriptor "
            "heaps made %llu, state calls replayed %llu, constant logs compacted %llu); refused: not open %llu, query "
            "open %llu, target views written %llu, constants lost %llu, too many %llu, no host list %llu, reset failed "
            "%llu, other allocator %llu",
            g_cuts.load(), g_hosts_made.load(), g_view_heaps_made.load(), g_replayed_calls.load(),
            g_constants_compacted.load(), g_refused[R_CLOSED].load(), g_refused[R_QUERY].load(),
            g_refused[R_TARGETS].load(), g_refused[R_CONSTANTS].load(), g_refused[R_MANY].load(),
            g_refused[R_MAKE].load(), g_refused[R_RESET].load(), g_refused[R_ALLOCATOR].load());
}

uint64_t cut_test_counter(const char* name) {
    if (!strcmp(name, "list_cuts")) return g_cuts.load();
    if (!strcmp(name, "cut_hosts_made")) return g_hosts_made.load();
    if (!strcmp(name, "cut_replayed_calls")) return g_replayed_calls.load();
    if (!strcmp(name, "cuts_refused_targets")) return g_refused[R_TARGETS].load();
    if (!strcmp(name, "cuts_refused")) {
        uint64_t sum = 0;
        for (auto& r : g_refused) sum += r.load();
        return sum;
    }
    return ~0ull;
}

}  // namespace xs
