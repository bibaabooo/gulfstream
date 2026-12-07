// d3d12_xs: video memory and addresses.
//
// vram: ONE allocator of ours over large host heaps ("blocks"). No host resource is committed on its own: a
// committed resource of the title is a placed resource in a block, and CPU-visible buffers (upload, readback) are
// not even host resources of their own but ranges of the one buffer that spans their block. What is allowed is
// taken from IDXGIAdapter3::QueryVideoMemoryInfo, not guessed.
//
// Address map: which host buffer is at a title address (console GPU addresses are CPU addresses).
#include "xs.h"
#include "xl_mem.h"
#include "xs_compact_epoch.h"

#include <algorithm>

namespace xs {

// ---------------------------------------------------------------------------------------------------------------
// Free ranges: sorted lists of (offset, size) in units, nodes from one growing array shared by all lists.
// ---------------------------------------------------------------------------------------------------------------
struct RangeNode { uint32_t offset, size, next; };
static RangeNode* g_nodes;             // reserved once, committed as it grows
static uint32_t g_node_count = 1, g_node_committed, g_node_free;
static const uint32_t kMaxNodes = 4u << 20;   // 48 MiB of address space at most, committed 64 KiB at a time

static uint32_t node_take() {
    if (g_node_free) {
        uint32_t n = g_node_free;
        g_node_free = g_nodes[n].next;
        return n;
    }
    if (!g_nodes) {
        g_nodes = (RangeNode*)VirtualAlloc(nullptr, sizeof(RangeNode) * (size_t)kMaxNodes, MEM_RESERVE, PAGE_READWRITE);
    }
    if (g_node_count >= g_node_committed) {
        VirtualAlloc(g_nodes + g_node_committed, 65536, MEM_COMMIT, PAGE_READWRITE);
        g_node_committed += 65536 / sizeof(RangeNode);
    }
    return g_node_count++;
}
static void node_give(uint32_t n) {
    g_nodes[n].next = g_node_free;
    g_node_free = n;
}

struct Ranges {
    uint32_t head = 0;
    uint32_t free_units = 0;
    void init(uint32_t units) {
        head = node_take();
        g_nodes[head] = {0, units, 0};
        free_units = units;
    }
    void clear() {
        for (uint32_t n = head; n;) {
            uint32_t next = g_nodes[n].next;
            node_give(n);
            n = next;
        }
        head = 0;
        free_units = 0;
    }
    // First fit. ~0u: no room.
    uint32_t take(uint32_t units, uint32_t align) {
        for (uint32_t n = head, prev = 0; n; prev = n, n = g_nodes[n].next) {
            RangeNode& r = g_nodes[n];
            uint32_t at = (r.offset + align - 1) / align * align;
            uint32_t pad = at - r.offset;
            if (r.size < pad || r.size - pad < units) {
                continue;
            }
            uint32_t tail = r.size - pad - units;
            if (pad && tail) {
                uint32_t t = node_take();   // may move nothing: nodes are indices
                g_nodes[t] = {at + units, tail, g_nodes[n].next};
                g_nodes[n].size = pad;
                g_nodes[n].next = t;
            } else if (pad) {
                g_nodes[n].size = pad;
            } else if (tail) {
                g_nodes[n].offset = at + units;
                g_nodes[n].size = tail;
            } else {
                (prev ? g_nodes[prev].next : head) = g_nodes[n].next;
                node_give(n);
            }
            free_units -= units;
            return at;
        }
        return ~0u;
    }
    void give(uint32_t offset, uint32_t units) {
        uint32_t prev = 0, n = head;
        while (n && g_nodes[n].offset < offset) {
            prev = n;
            n = g_nodes[n].next;
        }
        free_units += units;
        if (prev && g_nodes[prev].offset + g_nodes[prev].size == offset) {
            g_nodes[prev].size += units;
            if (n && g_nodes[prev].offset + g_nodes[prev].size == g_nodes[n].offset) {
                g_nodes[prev].size += g_nodes[n].size;
                g_nodes[prev].next = g_nodes[n].next;
                node_give(n);
            }
            return;
        }
        if (n && offset + units == g_nodes[n].offset) {
            g_nodes[n].offset = offset;
            g_nodes[n].size += units;
            return;
        }
        uint32_t fresh = node_take();
        g_nodes[fresh] = {offset, units, n};
        (prev ? g_nodes[prev].next : head) = fresh;
    }
};

static SRWLOCK g_lock = SRWLOCK_INIT;   // creation and destruction of resources; never taken by a draw or a bind

// ---------------------------------------------------------------------------------------------------------------
// Blocks
// ---------------------------------------------------------------------------------------------------------------
namespace vram {

static const uint64_t kUnit = 4096;
struct Block {
    host::ID3D12Heap* heap;
    host::ID3D12Resource* buffer;   // CPU-visible classes: the one buffer spanning the block
    void* mapped;
    uint64_t gpu;                   // its host GPU address
    uint64_t size;
    Ranges ranges;
    uint32_t region;                // CPU-visible classes: the block's entry in the address map
    uint8_t cls;
    bool dedicated;
    bool spare;                     // empty and kept (the last of its class): the layer's, in the ledger's spare row
    uint8_t tier;                   // section 16 D25.2: 0 general; 1..3 host textures of one size class only
};
static const uint32_t kMaxBlocks = 4096;
static Block g_blocks[kMaxBlocks];
static uint32_t g_block_count;
// A failed evacuation candidate is not tried again until a texture
// placement or release changes the actual allocator topology. Failed
// sources may still provide holes for another source's evacuation.
static NoFitEpoch<kMaxBlocks> g_no_fit;
static std::atomic<uint64_t> g_no_fit_skips;
static uint64_t g_block_size[ClassCount] = {64ull << 20, 16ull << 20, 16ull << 20, 64ull << 20};
static uint64_t g_limit_override;
static bool g_over_budget_said;
static std::atomic<uint64_t> g_priority_updates, g_priority_failed, g_pressure_spare_bytes;
// XL_VRAM_TRACE=<file> (development): every placement and release of a block, for replays against other allocators
// (the D3D12MA evaluation, docs\unified-memory-design.md 14.7). Written under g_lock; off by default.
static FILE* g_trace;

void start() {
    wchar_t value[32];
    if (GetEnvironmentVariableW(L"XL_VRAM_LIMIT_MB", value, 32)) {
        g_limit_override = (uint64_t)_wtoi64(value) << 20;
    }
    wchar_t path[MAX_PATH];
    if (GetEnvironmentVariableW(L"XL_VRAM_TRACE", path, MAX_PATH) && !g_trace) {
        _wfopen_s(&g_trace, path, L"w");
    }
    if (GetEnvironmentVariableW(L"XL_VRAM_BLOCK_MB", value, 32) && _wtoi(value) >= 1 && _wtoi(value) <= 128) {
        g_block_size[GPU] = g_block_size[GPU_MSAA] = (uint64_t)_wtoi(value) << 20;
    }
}

Budget budget(bool local) {
    host::DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (g_host.adapter) {
        g_host.adapter->QueryVideoMemoryInfo(
            0, local ? host::DXGI_MEMORY_SEGMENT_GROUP_LOCAL : host::DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &info);
    }
    return {info.Budget, info.CurrentUsage, info.CurrentReservation, info.AvailableForReservation};
}

// What we allow our GPU blocks to add up to: the OS's budget for this process minus a reserve for what is not in
// blocks (swap chain, descriptor heaps, the driver's own). XL_VRAM_LIMIT_MB overrides (to test eviction).
uint64_t limit() {
    if (g_limit_override) {
        return g_limit_override;
    }
    uint64_t b = budget().budget;
    // The reserve (design D12.1: 1 GiB) is for what is not ours to place: swap chain, descriptor heaps (30.5 MiB per
    // million), pipelines, the driver's own, other programs' growth. The same number xmem's governor reports.
    const uint64_t reserve = 1024ull << 20;
    return b > 2 * reserve ? b - reserve : b / 2;
}
uint64_t explicit_limit() { return g_limit_override; }

void residency_priority(host::ID3D12Pageable* object, host::D3D12_RESIDENCY_PRIORITY priority) {
    if (FAILED(g_host.device->SetResidencyPriority(1, &object, &priority))) {
        if (g_priority_failed++ == 0) xl::log("d3d12_xs vram: SetResidencyPriority failed");
    } else {
        g_priority_updates++;
    }
}

uint64_t heap_bytes() {
    return counters.host_heap_bytes[GPU].load(std::memory_order_relaxed) + counters.host_heap_bytes[GPU_MSAA].load(std::memory_order_relaxed) +
           counters.host_heap_bytes[UPLOAD].load(std::memory_order_relaxed) + home::pool_bytes() + home::target_bytes();
}

uint64_t in_use() {
    return counters.host_heap_used[GPU].load(std::memory_order_relaxed) + counters.host_heap_used[GPU_MSAA].load(std::memory_order_relaxed) +
           counters.host_heap_bytes[UPLOAD].load(std::memory_order_relaxed) + home::pool_bytes() + home::target_bytes();
}

// Every byte of a host heap is charged to system commit too (L6): xmem's report shows the sum; the ledger has a row
// per class.
static void block_account(uint8_t cls, int64_t bytes) {
    static const mem::Row row[ClassCount] = {mem::R_VRAM_GPU, mem::R_VRAM_UPLOAD, mem::R_VRAM_READBACK, mem::R_VRAM_MSAA};
    if (bytes > 0) {
        mem::rows[row[cls]].make(bytes);
    } else {
        mem::rows[row[cls]].drop(-bytes);
    }
    xl_mem_report_commit(cls == READBACK ? XL_COMMIT_READBACK : XL_COMMIT_VRAM_HEAPS, bytes);
}

static HRESULT block_create(Class cls, uint64_t size, bool dedicated, uint32_t* index) {
    uint32_t at = 0;
    while (at < g_block_count && g_blocks[at].heap) {
        at++;
    }
    if (at == kMaxBlocks) {
        return E_OUTOFMEMORY;
    }
    if (cls == GPU || cls == GPU_MSAA) {
        uint64_t have = counters.host_heap_bytes[GPU].load() + counters.host_heap_bytes[GPU_MSAA].load();
        if (have + size > limit() && !g_over_budget_said) {
            g_over_budget_said = true;
            xl::log("d3d12_xs vram: %.0f MiB of GPU blocks + %.0f MiB would pass our limit of %.0f MiB (said once): host "
                    "textures evict the least recently used before they grow (xs_texture.cpp); what still passes is "
                    "counted there as 'over budget'",
                    have / 1048576.0, size / 1048576.0, limit() / 1048576.0);
        }
    }
    host::D3D12_HEAP_DESC desc{};
    desc.SizeInBytes = size;
    desc.Properties.Type = cls == UPLOAD     ? host::D3D12_HEAP_TYPE_UPLOAD
                           : cls == READBACK ? host::D3D12_HEAP_TYPE_READBACK
                                             : host::D3D12_HEAP_TYPE_DEFAULT;
    desc.Alignment = cls == GPU_MSAA ? (4ull << 20) : 65536;
    // GPU blocks hold buffers and every kind of texture together (resource heap tier 2): fewer half-empty heaps.
    // Tier 1 hardware would need three classes; said in the log once, at start.
    desc.Flags = (cls == UPLOAD || cls == READBACK) ? host::D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS
                                                    : host::D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
    Block& b = g_blocks[at];
    HRESULT hr = g_host.device->CreateHeap(&desc, __uuidof(host::ID3D12Heap), (void**)&b.heap);
    XS_PROBE("vram: CreateHeap (block)", ((uint64_t)cls << 48) | size, hr);
    if (FAILED(hr)) {
        xl::log("d3d12_xs vram: no host heap of %.0f MiB (class %d): %#lx", size / 1048576.0, cls, hr);
        return hr;
    }
    b.size = size;
    b.cls = cls;
    b.dedicated = dedicated;
    b.spare = false;
    b.buffer = nullptr;
    b.mapped = nullptr;
    b.region = 0;
    b.tier = 0;
    b.ranges.init((uint32_t)(size / kUnit));
    if (cls == UPLOAD || cls == READBACK) {
        host::D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = size;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = g_host.device->CreatePlacedResource(b.heap, 0, &buffer,
                                                 cls == UPLOAD ? host::D3D12_RESOURCE_STATE_GENERIC_READ
                                                               : host::D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, __uuidof(host::ID3D12Resource), (void**)&b.buffer);
        if (SUCCEEDED(hr)) {
            hr = b.buffer->Map(0, nullptr, &b.mapped);
        }
        if (FAILED(hr)) {
            xl::log("d3d12_xs vram: the buffer of a CPU-visible block was not made: %#lx", hr);
            if (b.buffer) {
                b.buffer->Release();
            }
            b.heap->Release();
            b.heap = nullptr;
            b.ranges.clear();
            return hr;
        }
        b.gpu = b.buffer->GetGPUVirtualAddress();
        Region region;
        region.base = (uint64_t)(uintptr_t)b.mapped;
        region.size = size;
        region.host_gpu = b.gpu;
        region.buffer = b.buffer;
        b.region = region_add(region);
    }
    if (at == g_block_count) {
        g_block_count++;
    }
    counters.host_heaps[cls]++;
    counters.host_heap_bytes[cls] += size;
    block_account(cls, (int64_t)size);
    *index = at;
    return S_OK;
}

// A block goes back to the host: its ledger row (the class's, or the spare row) and the commit report.
static void block_gone(Block& b) {
    if (b.spare) {
        b.spare = false;
        mem::rows[mem::R_VRAM_SPARE].drop((int64_t)b.size);
        xl_mem_report_commit(b.cls == READBACK ? XL_COMMIT_READBACK : XL_COMMIT_VRAM_HEAPS, -(int64_t)b.size);
    } else {
        block_account(b.cls, -(int64_t)b.size);
    }
}

HRESULT place(Class cls, uint64_t size, uint64_t alignment, Place* out, host::ID3D12Heap** heap, uint64_t* offset) {
    uint64_t rounded = (size + kUnit - 1) & ~(kUnit - 1);
    uint32_t units = (uint32_t)(rounded / kUnit);
    uint32_t align = (uint32_t)((alignment < kUnit ? kUnit : alignment) / kUnit);
    AcquireSRWLockExclusive(&g_lock);
    uint32_t found = ~0u, at = ~0u;
    bool dedicated = rounded > g_block_size[cls] / 2;
    if (!dedicated) {
        for (uint32_t i = 0; i < g_block_count; i++) {
            Block& b = g_blocks[i];
            if (b.heap && b.cls == cls && !b.dedicated && !b.tier && b.ranges.free_units >= units) {
                at = b.ranges.take(units, align);
                if (at != ~0u) {
                    found = i;
                    if (b.spare) {   // in use again: back in the class's row
                        b.spare = false;
                        static const mem::Row row[ClassCount] = {mem::R_VRAM_GPU, mem::R_VRAM_UPLOAD, mem::R_VRAM_READBACK,
                                                                 mem::R_VRAM_MSAA};
                        mem::rows[mem::R_VRAM_SPARE].drop((int64_t)b.size);
                        mem::rows[row[cls]].make((int64_t)b.size);
                    }
                    break;
                }
            }
        }
    }
    if (found == ~0u) {
        uint64_t block_size = dedicated ? ((rounded + 65535) & ~65535ull) : g_block_size[cls];
        if (cls == GPU_MSAA) {
            block_size = (block_size + (4ull << 20) - 1) & ~((4ull << 20) - 1);
        }
        HRESULT hr = block_create(cls, block_size, dedicated, &found);
        if (FAILED(hr)) {
            ReleaseSRWLockExclusive(&g_lock);
            return hr;
        }
        at = g_blocks[found].ranges.take(units, align);
    }
    counters.host_heap_used[cls] += rounded;
    out->block = (uint16_t)found;
    out->offset4k = (uint16_t)at;
    out->size4k = units;
    *heap = g_blocks[found].heap;
    *offset = (uint64_t)at * kUnit;
    if (g_trace) {
        fprintf(g_trace, "P %u %llu %llu %u %u %u\n", (unsigned)cls, (unsigned long long)size, (unsigned long long)alignment, found, at,
                units);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return S_OK;
}

// Section 16 D25: host textures by size class. A freed place is refilled by its own class (a 4 KiB texture never
// splits the hole a 1 MiB one left), placement is best fit (the fullest block that takes it: holes gather in the
// emptiest blocks, which compaction then empties), and the block under evacuation takes nothing. Measured before
// (16.1 T1): first fit over all blocks left 62 % of the GPU blocks' bytes as holes.
static const uint64_t kTierBlock[4] = {0, 8ull << 20, 16ull << 20, 32ull << 20};   // (64 MiB blocks: 1.21 x in xstest --blocks)
static uint32_t g_evacuating = ~0u;
static uint8_t tier_of(uint64_t rounded) { return rounded <= (64ull << 10) ? 1 : rounded <= (1ull << 20) ? 2 : 3; }

static uint64_t used_of(const Block& b) { return b.size - (uint64_t)b.ranges.free_units * kUnit; }
// a is fuller than b (by fill fraction; equal fractions prefer earlier indices)
static bool fuller(uint32_t a, uint32_t b) {
    const auto& x=g_blocks[a]; const auto& y=g_blocks[b];
    return fuller_than(used_of(x),x.size,a,used_of(y),y.size,b);
}

HRESULT place_texture(uint64_t size, uint64_t alignment, uint64_t limit, bool force, Place* out, host::ID3D12Heap** heap,
                      uint64_t* offset, bool compaction) {
    const uint64_t rounded = (size + kUnit - 1) & ~(kUnit - 1);
    const uint32_t units = (uint32_t)(rounded / kUnit);
    const uint32_t align = (uint32_t)((alignment < kUnit ? kUnit : alignment) / kUnit);
    const uint8_t tier = tier_of(rounded);
    const bool dedicated = rounded > kTierBlock[tier] / 2;
    AcquireSRWLockExclusive(&g_lock);
    if (compaction && (dedicated || g_evacuating == ~0u)) {
        ReleaseSRWLockExclusive(&g_lock);
        return E_OUTOFMEMORY;
    }
    uint32_t found = ~0u, at = ~0u;
    if (!dedicated) {
        // Best fit by block: the block with the least free space that takes it. EVERY block of the class with room
        // is tried, fullest first: the fullest are the most cut up, and the first game run gave up after 8 of them
        // (60 % holes in the texture blocks, 144,127 textures refused while 4.8 GiB of them were free).
        static uint32_t cand[kMaxBlocks];
        uint32_t nc = 0;
        for (uint32_t i = 0; i < g_block_count; i++) {
            const Block& b = g_blocks[i];
            if (b.heap && b.tier == tier && !b.dedicated && i != g_evacuating && b.ranges.free_units >= units &&
                (!compaction || fuller(i, g_evacuating))) {
                cand[nc++] = i;
            }
        }
        std::sort(cand, cand + nc, [](uint32_t x, uint32_t y) { return g_blocks[x].ranges.free_units < g_blocks[y].ranges.free_units; });
        for (uint32_t c = 0; c < nc && found == ~0u; c++) {
            at = g_blocks[cand[c]].ranges.take(units, align);
            if (at != ~0u) {
                found = cand[c];
            }
        }
        if (found != ~0u && g_blocks[found].spare) {
            g_blocks[found].spare = false;
            residency_priority(g_blocks[found].heap, host::D3D12_RESIDENCY_PRIORITY_NORMAL);
            mem::rows[mem::R_VRAM_SPARE].drop((int64_t)g_blocks[found].size);
            mem::rows[mem::R_VRAM_GPU].make((int64_t)g_blocks[found].size);
        }
    }
    if (found == ~0u && compaction) {
        ReleaseSRWLockExclusive(&g_lock);
        return E_OUTOFMEMORY;
    }
    if (found == ~0u) {
        uint64_t block_size = dedicated ? ((rounded + 65535) & ~65535ull) : kTierBlock[tier];
        const uint64_t have = heap_bytes();
        if (!force && have + block_size > limit) {
            // Less room than a whole block: a smaller block that still takes the texture (4 MiB steps): nothing is
            // refused while the budget has room for it.
            const uint64_t room = limit > have ? (limit - have) & ~((4ull << 20) - 1) : 0;
            const uint64_t need = (rounded + (4ull << 20) - 1) & ~((4ull << 20) - 1);
            if (dedicated || room < need) {
                ReleaseSRWLockExclusive(&g_lock);
                return E_OUTOFMEMORY;
            }
            block_size = room < block_size ? room : block_size;
        }
        HRESULT hr = block_create(GPU, block_size, dedicated, &found);
        if (FAILED(hr)) {
            ReleaseSRWLockExclusive(&g_lock);
            return hr;
        }
        g_blocks[found].tier = tier;
        residency_priority(g_blocks[found].heap, host::D3D12_RESIDENCY_PRIORITY_NORMAL);
        at = g_blocks[found].ranges.take(units, align);
    }
    g_no_fit.changed();
    counters.host_heap_used[GPU] += rounded;
    out->block = (uint16_t)found;
    out->offset4k = (uint16_t)at;
    out->size4k = units;
    *heap = g_blocks[found].heap;
    *offset = (uint64_t)at * kUnit;
    if (g_trace) {
        fprintf(g_trace, "T %u %llu %llu %u %u %u\n", (unsigned)tier, (unsigned long long)size, (unsigned long long)alignment,
                found, at, units);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return S_OK;
}

TextureBlocks texture_blocks() {
    TextureBlocks t{};
    AcquireSRWLockShared(&g_lock);
    for (uint32_t i = 0; i < g_block_count; i++) {
        const Block& b = g_blocks[i];
        if (b.heap && b.tier) {
            if (b.dedicated) {
                t.dedicated++;
                t.dedicated_bytes += b.size;
                continue;
            }
            t.blocks++;
            t.bytes += b.size;
            t.used += b.size - (uint64_t)b.ranges.free_units * kUnit;
        }
    }
    ReleaseSRWLockShared(&g_lock);
    return t;
}

uint32_t evacuate_pick(uint32_t percent, const uint8_t* skip) {
    AcquireSRWLockExclusive(&g_lock);
    uint64_t bytes = 0, used = 0, emptiest_used = 0;
    uint32_t emptiest = ~0u, skipped_no_fit = 0;
    for (uint32_t i = 0; i < g_block_count; i++) {
        const Block& b = g_blocks[i];
        if (!b.heap || !b.tier || b.dedicated) {
            continue;
        }
        const uint64_t u = b.size - (uint64_t)b.ranges.free_units * kUnit;
        bytes += b.size;
        used += u;
        // The emptiest block that still holds something (an empty one goes back by itself), by fill fraction, and only
        // when the holes of the FULLER blocks of its class take what it holds (compaction never makes a block and moves
        // records only into fuller or tied-earlier blocks: each move increases the squared-fill potential).
        if (g_no_fit.skip(i)) {
            ++skipped_no_fit;
            continue;
        }
        if (!u || (skip && skip[i]) || (emptiest != ~0u && u * g_blocks[emptiest].size >= emptiest_used * b.size)) {
            continue;
        }
        uint64_t elsewhere = 0;
        for (uint32_t j = 0; j < g_block_count; j++) {
            const Block& o = g_blocks[j];
            if (j != i && o.heap && o.tier == b.tier && !o.dedicated && !(skip && skip[j]) && fuller(j, i)) {
                elsewhere += (uint64_t)o.ranges.free_units * kUnit;
            }
        }
        if (elsewhere >= u) {
            emptiest = i;
            emptiest_used = u;
        }
    }
    const bool holey = bytes && (bytes - used) * 100 > bytes * percent;
    g_evacuating = holey ? emptiest : ~0u;
    g_no_fit.start();
    if (skipped_no_fit) g_no_fit_skips.fetch_add(skipped_no_fit, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_lock);
    return g_evacuating;
}
void evacuate_end(bool no_fit) {
    AcquireSRWLockExclusive(&g_lock);
    g_no_fit.finish(g_evacuating, no_fit);
    g_evacuating = ~0u;
    ReleaseSRWLockExclusive(&g_lock);
}
uint32_t evacuating() { return g_evacuating; }
uint64_t compaction_no_fit_skips() { return g_no_fit_skips.load(std::memory_order_relaxed); }

void release(Place place) {
    // (records come zeroed from their pool: block 0, nothing placed; a target over the tile arena (xs_home.cpp) marks
    // its place with a block number beyond the table)
    if (!place.valid() || !place.size4k || place.block >= kMaxBlocks) {
        return;
    }
    uint64_t rounded = (uint64_t)place.size4k * kUnit;
    AcquireSRWLockExclusive(&g_lock);
    Block& b = g_blocks[place.block];
    if (g_trace) {
        fprintf(g_trace, "R %u %u %u\n", (unsigned)place.block, (unsigned)place.offset4k, (unsigned)place.size4k);
        fflush(g_trace);
    }
    b.ranges.give(place.offset4k, place.size4k);
    if (b.tier) g_no_fit.changed();
    counters.host_heap_used[b.cls] -= rounded;
    // An empty block goes back to the host at once, unless it is the only one of its class (a title that frees and
    // allocates one resource per frame must not create and destroy a heap per frame).
    // "The last of its class": of its class AND kind (general or a texture size class, section 16): a texture block
    // must not make the general class's last block go back (xmem_vram_test: three 64 MiB blocks made again each round).
    uint32_t alike = 0;
    for (uint32_t i = 0; i < g_block_count && alike < 2; i++) {
        alike += g_blocks[i].heap && g_blocks[i].cls == b.cls && g_blocks[i].tier == b.tier && !g_blocks[i].dedicated;
    }
    if (b.ranges.free_units == b.size / kUnit && !b.dedicated && alike <= 1 && !b.spare) {
        // Kept for the next placement (a title that frees and allocates one resource a frame must not make a heap a
        // frame): the layer's spare from now on.
        static const mem::Row row[ClassCount] = {mem::R_VRAM_GPU, mem::R_VRAM_UPLOAD, mem::R_VRAM_READBACK, mem::R_VRAM_MSAA};
        b.spare = true;
        if (b.tier) residency_priority(b.heap, host::D3D12_RESIDENCY_PRIORITY_LOW);
        mem::rows[row[b.cls]].drop((int64_t)b.size);
        mem::rows[mem::R_VRAM_SPARE].make((int64_t)b.size);
    }
    if (b.ranges.free_units == b.size / kUnit && (b.dedicated || alike > 1)) {
        if (b.region) {
            region_remove(b.region);
        }
        if (b.buffer) {
            b.buffer->Release();
        }
        b.heap->Release();
        XS_PROBE("vram: block heap released", b.size, b.cls);
        b.heap = nullptr;
        b.buffer = nullptr;
        b.ranges.clear();
        counters.host_heaps[b.cls]--;
        counters.host_heap_bytes[b.cls] -= b.size;
        block_gone(b);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// The buffer, CPU address and region of a CPU-visible place.
void block_buffer(Place place, host::ID3D12Resource** buffer, void** mapped, uint32_t* region) {
    Block& b = g_blocks[place.block];
    *buffer = b.buffer;
    *mapped = (char*)b.mapped + (uint64_t)place.offset4k * kUnit;
    *region = b.region;
}

void trim() {
    AcquireSRWLockExclusive(&g_lock);
    for (uint32_t i = 0; i < g_block_count; i++) {
        Block& b = g_blocks[i];
        if (b.heap && b.ranges.free_units == b.size / kUnit) {
            if (b.region) {
                region_remove(b.region);
            }
            if (b.buffer) {
                b.buffer->Release();
            }
            b.heap->Release();
            XS_PROBE("vram: block heap released (trim)", b.size, b.cls);
            b.heap = nullptr;
            b.buffer = nullptr;
            b.ranges.clear();
            counters.host_heaps[b.cls]--;
            counters.host_heap_bytes[b.cls] -= b.size;
            block_gone(b);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

uint64_t trim_texture_spares() {
    uint64_t bytes = 0;
    AcquireSRWLockExclusive(&g_lock);
    for (uint32_t i = 0; i < g_block_count; i++) {
        Block& b = g_blocks[i];
        if (!b.heap || !b.tier || !b.spare) continue;
        bytes += b.size;
        b.heap->Release();
        b.heap = nullptr;
        b.ranges.clear();
        counters.host_heaps[b.cls]--;
        counters.host_heap_bytes[b.cls] -= b.size;
        block_gone(b);
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_pressure_spare_bytes += bytes;
    return bytes;
}

// The audit's part here (D16 (c), I5): the block table against the counters and the ledger, class by class.
size_t audit_blocks() {
    static const mem::Row row[ClassCount] = {mem::R_VRAM_GPU, mem::R_VRAM_UPLOAD, mem::R_VRAM_READBACK, mem::R_VRAM_MSAA};
    uint64_t bytes[ClassCount]{}, used[ClassCount]{};
    uint32_t heaps[ClassCount]{};
    uint64_t spare_bytes[ClassCount]{};
    uint32_t spare_heaps[ClassCount]{};
    int64_t spare_all = 0;
    AcquireSRWLockShared(&g_lock);
    for (uint32_t i = 0; i < g_block_count; i++) {
        if (g_blocks[i].heap) {
            bytes[g_blocks[i].cls] += g_blocks[i].size;
            used[g_blocks[i].cls] += g_blocks[i].size - (uint64_t)g_blocks[i].ranges.free_units * kUnit;
            heaps[g_blocks[i].cls]++;
            if (g_blocks[i].spare) {
                spare_bytes[g_blocks[i].cls] += g_blocks[i].size;
                spare_heaps[g_blocks[i].cls]++;
                spare_all += (int64_t)g_blocks[i].size;
            }
        }
    }
    size_t bad = 0;
    for (unsigned c = 0; c < ClassCount; c++) {
        if (bytes[c] != counters.host_heap_bytes[c].load() || heaps[c] != counters.host_heaps[c].load() ||
            used[c] != counters.host_heap_used[c].load() || (int64_t)(bytes[c] - spare_bytes[c]) != mem::rows[row[c]].bytes.load() ||
            (int64_t)(heaps[c] - spare_heaps[c]) != mem::rows[row[c]].objects.load()) {
            xl::log("d3d12_xs AUDIT: blocks of class %u: table %u heaps %llu bytes (%llu used), counters %u / %llu (%llu), "
                    "ledger %lld / %lld",
                    c, heaps[c], bytes[c], used[c], counters.host_heaps[c].load(), counters.host_heap_bytes[c].load(),
                    counters.host_heap_used[c].load(), (long long)mem::rows[row[c]].objects.load(),
                    (long long)mem::rows[row[c]].bytes.load());
            bad++;
        }
    }
    if (spare_all != mem::rows[mem::R_VRAM_SPARE].bytes.load()) {
        xl::log("d3d12_xs AUDIT: spare blocks: table %lld bytes, ledger %lld", (long long)spare_all,
                (long long)mem::rows[mem::R_VRAM_SPARE].bytes.load());
        bad++;
    }
    ReleaseSRWLockShared(&g_lock);
    return bad;
}

void residency_log() {
    xl::log("d3d12_xs vram: residency priorities set %llu, failed %llu; pressure returned %.1f MiB in texture spares",
            g_priority_updates.load(), g_priority_failed.load(), g_pressure_spare_bytes.load() / 1048576.0);
}

void log_state() {
    xl::log("d3d12_xs vram compaction: unchanged no-fit source skips %llu", g_no_fit_skips.load());
    AcquireSRWLockShared(&g_lock);
    for (uint32_t i = 0; i < g_block_count; i++) {
        Block& b = g_blocks[i];
        if (b.heap) {
            uint32_t pieces = 0;
            for (uint32_t n = b.ranges.head; n; n = g_nodes[n].next) {
                pieces++;
            }
            xl::log("d3d12_xs vram: block %u class %d %s%.1f MiB, free %.1f MiB in %u ranges", i, b.cls,
                    b.dedicated ? "dedicated " : "", b.size / 1048576.0, b.ranges.free_units * kUnit / 1048576.0,
                    pieces);
        }
    }
    ReleaseSRWLockShared(&g_lock);
}

}  // namespace vram

// ---------------------------------------------------------------------------------------------------------------
// The address map. Readers take no lock: a region's slot is written before the page table points at it, size last
// (region_size reads it first), and a removed region's pages are cleared and its size zeroed at once, but its slot is
// reused only after the frame it was removed in has retired (frame_retired, xs_sync.cpp: the GPU and every list
// recorded meanwhile are past it), so that a list's one-entry cache or a reader between its two reads never sees a
// slot rewritten under it (audit gpumem #13: before, a recycled slot was rewritten field by field at once, and its
// base was the free list's link). Retired slots wait in a FIFO, stamped with the frame; region_reap moves them to
// the free list at each present.
// ---------------------------------------------------------------------------------------------------------------
static const uint32_t kMaxRegions = 1u << 20;
static Region* g_regions;                      // reserved once; committed as it grows
static uint32_t g_region_count = 1, g_region_committed, g_region_free;
static uint32_t g_retired_first, g_retired_last;   // FIFO through Region::link; the frame in g_retired_frame
static uint64_t* g_retired_frame;                  // by slot: counters.frames when it was removed
static uint64_t g_regions_live, g_regions_retired, g_regions_reused, g_regions_reaped, g_regions_peak;
static std::atomic<uint32_t*> g_leaf[1u << 15];             // by address >> 32: 65536 entries of region index per 4 GiB
static SRWLOCK g_region_lock = SRWLOCK_INIT;

static uint32_t* leaf_of(uint64_t address, bool make) {
    uint64_t top = address >> 32;
    if (top >= (1u << 15)) {
        return nullptr;
    }
    auto* leaf = g_leaf[top].load(std::memory_order_acquire);
    if (!leaf && make) {   // only a writer under g_region_lock creates a leaf
        leaf = (uint32_t*)VirtualAlloc(nullptr, 65536 * sizeof(uint32_t), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        g_leaf[top].store(leaf, std::memory_order_release);
    }
    return leaf;
}

static void map_pages(const Region& region, uint32_t index) {
    // One entry per 64 KiB page the region touches. Regions are made 64 KiB apart (host heaps, the GPU-only
    // address range, title pages), so a page has one region.
    for (uint64_t page = region.base >> 16; page <= (region.base + region.size - 1) >> 16; page++) {
        if (uint32_t* leaf = leaf_of(page << 16, true)) {
            std::atomic_ref(leaf[page & 0xFFFF]).store(index, std::memory_order_release);
        }
    }
}

uint32_t region_add(const Region& region, bool map) {
    AcquireSRWLockExclusive(&g_region_lock);
    if (!g_regions) {
        g_regions = (Region*)VirtualAlloc(nullptr, sizeof(Region) * (size_t)kMaxRegions, MEM_RESERVE, PAGE_READWRITE);
        g_retired_frame = (uint64_t*)VirtualAlloc(nullptr, sizeof(uint64_t) * (size_t)kMaxRegions, MEM_RESERVE, PAGE_READWRITE);
    }
    uint32_t index;
    if (g_region_free) {
        index = g_region_free;
        g_region_free = g_regions[index].link;
        g_regions_reused++;
    } else {
        if (g_region_count >= kMaxRegions) {
            const uint64_t waiting = g_regions_retired;
            ReleaseSRWLockExclusive(&g_region_lock);
            static std::atomic<long> said;
            if (said.fetch_add(1) < 4) {
                xl::log("d3d12_xs: the address map is full (%u regions, %llu retired ones waiting for their frame): "
                        "%#llx + %#llx not mapped",
                        kMaxRegions, waiting, region.base, region.size);
            }
            return 0;
        }
        if (g_region_count >= g_region_committed) {
            const uint32_t step = 65536 / sizeof(uint64_t);   // slots per commit step of the frame stamps
            VirtualAlloc((char*)g_regions + (size_t)g_region_committed * sizeof(Region), (size_t)step * sizeof(Region),
                         MEM_COMMIT, PAGE_READWRITE);
            VirtualAlloc(g_retired_frame + g_region_committed, 65536, MEM_COMMIT, PAGE_READWRITE);
            g_region_committed += step;
        }
        index = g_region_count++;
    }
    Region& slot = g_regions[index];
    // Size last: a reader that still holds this slot (it retired a frame ago, so none should) sees either size 0 or
    // the whole new region.
    std::atomic_ref(slot.size).store(0, std::memory_order_release);
    slot.base = region.base;
    slot.host_gpu = region.host_gpu;
    slot.buffer = region.buffer;
    slot.owner = region.owner;
    slot.buffer_offset = region.buffer_offset;
    slot.range_id = region.range_id;
    slot.home = region.home;
    slot.link = 0;
    slot.holds = 0;
    slot.run = region.run;
    slot.kind = region.kind;
    std::atomic_ref(slot.size).store(region.size, std::memory_order_release);
    if (map && region.size) {
        map_pages(region, index);
    }
    if (++g_regions_live > g_regions_peak) {
        g_regions_peak = g_regions_live;
    }
    ReleaseSRWLockExclusive(&g_region_lock);
    return index;
}

// Under g_region_lock: the entries of the map that show region `index` are cleared (not those of a later region).
static void unmap_locked(uint32_t index) {
    Region& region = g_regions[index];
    const uint64_t size = region_size(&region);
    if (!size) {
        return;
    }
    for (uint64_t page = region.base >> 16; page <= (region.base + size - 1) >> 16; page++) {
        uint32_t* leaf = leaf_of(page << 16, false);
        if (leaf && std::atomic_ref(leaf[page & 0xFFFF]).load(std::memory_order_relaxed) == index) {
            std::atomic_ref(leaf[page & 0xFFFF]).store(0, std::memory_order_release);
        }
    }
}

void region_unmap(uint32_t index) {
    if (!index) {
        return;
    }
    AcquireSRWLockExclusive(&g_region_lock);
    unmap_locked(index);
    ReleaseSRWLockExclusive(&g_region_lock);
}

void region_remove(uint32_t index) {
    if (!index) {
        return;
    }
    AcquireSRWLockExclusive(&g_region_lock);
    Region& region = g_regions[index];
    unmap_locked(index);
    std::atomic_ref(region.size).store(0, std::memory_order_release);   // a cached pointer to it finds nothing from now on; base stays as it was
    region.link = 0;
    g_retired_frame[index] = counters.frames.load(std::memory_order_relaxed);
    if (g_retired_last) {
        g_regions[g_retired_last].link = index;
    } else {
        g_retired_first = index;
    }
    g_retired_last = index;
    g_regions_live--;
    g_regions_retired++;
    ReleaseSRWLockExclusive(&g_region_lock);
}

// At each present: retired slots whose frame the GPU (and every list recorded meanwhile) is past become free.
void region_reap() {
    if (!g_retired_first) {
        return;
    }
    AcquireSRWLockExclusive(&g_region_lock);
    while (g_retired_first && frame_retired(g_retired_frame[g_retired_first])) {
        const uint32_t index = g_retired_first;
        g_retired_first = g_regions[index].link;
        if (!g_retired_first) {
            g_retired_last = 0;
        }
        g_regions[index].link = g_region_free;
        g_region_free = index;
        g_regions_retired--;
        g_regions_reaped++;
    }
    ReleaseSRWLockExclusive(&g_region_lock);
}

RegionStats region_stats() {
    AcquireSRWLockShared(&g_region_lock);
    RegionStats s{g_regions_live, g_regions_retired, g_regions_reused, g_regions_reaped, g_regions_peak};
    ReleaseSRWLockShared(&g_region_lock);
    return s;
}

uint32_t region_slot(uint64_t address) {
    const uint32_t* leaf = leaf_of(address, false);
    return leaf ? std::atomic_ref(leaf[(address >> 16) & 0xFFFF]).load(std::memory_order_acquire) : 0;
}

// Allocate every required leaf before changing any slots. An allocation failure must leave the previous extent valid.
bool region_slots_set(uint64_t from, uint64_t to, uint32_t index) {
    AcquireSRWLockExclusive(&g_region_lock);
    for (uint64_t top = from >> 32; top <= (to - 1) >> 32; ++top) {
        if (!leaf_of(top << 32, true)) {
            ReleaseSRWLockExclusive(&g_region_lock);
            return false;
        }
    }
    while (from < to) {
        uint32_t* leaf = leaf_of(from, false);
        const uint64_t next_leaf = ((from >> 32) + 1) << 32;
        const uint64_t end = to < next_leaf ? to : next_leaf;
        for (; from < end; from += 65536)
            std::atomic_ref(leaf[(from >> 16) & 0xFFFF]).store(index, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_region_lock);
    return true;
}

// A paged region grows at its end only (its base and its host address stay): readers see the old size or the new.
void region_grow(uint32_t index, uint64_t size) {
    if (index) {
        std::atomic_ref(g_regions[index].size).store(size, std::memory_order_release);
    }
}

const Region* region_find(uint64_t address) {
    const uint32_t index = region_slot(address);
    if (!index) {
        return nullptr;
    }
    const Region* region = &g_regions[index];
    const uint64_t size = region_size(region);
    return address - region->base < size ? region : nullptr;
}

const Region* region_at(uint32_t index) { return index ? &g_regions[index] : nullptr; }
uint32_t region_index(const Region* region) { return region ? (uint32_t)(region - g_regions) : 0; }

namespace mem {
size_t audit_pins();
size_t audit_textures();
size_t audit() {
    size_t bad = vram::audit_blocks() + audit_pins() + audit_textures() + paged::audit() + home::audit();
    xl::log("d3d12_xs AUDIT: %zu mismatches (blocks against counters and ledger, pools against the address map, textures "
            "against the ledger, paged regions against the map and their homes)",
            bad);
    return bad;
}
}  // namespace mem

// Addresses of resources no CPU may touch: 64 GiB reserved, never committed. A title that reads one faults at once
// and the log names the address, instead of reading something stale.
static char* g_gpu_only;
static Ranges g_gpu_only_ranges;
static const uint64_t kGpuOnlyBytes = 64ull << 30;

uint64_t gpu_only_address_take(uint64_t size) {
    AcquireSRWLockExclusive(&g_lock);
    if (!g_gpu_only) {
        g_gpu_only = (char*)VirtualAlloc(nullptr, kGpuOnlyBytes, MEM_RESERVE, PAGE_NOACCESS);
        g_gpu_only_ranges.init((uint32_t)(kGpuOnlyBytes >> 16));
    }
    uint32_t at = g_gpu_only_ranges.take((uint32_t)((size + 65535) >> 16), 1);
    ReleaseSRWLockExclusive(&g_lock);
    return at == ~0u ? 0 : (uint64_t)(uintptr_t)g_gpu_only + ((uint64_t)at << 16);
}

void gpu_only_address_give(uint64_t address, uint64_t size) {
    if (!address) {
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    g_gpu_only_ranges.give((uint32_t)((address - (uint64_t)(uintptr_t)g_gpu_only) >> 16), (uint32_t)((size + 65535) >> 16));
    ReleaseSRWLockExclusive(&g_lock);
}

}  // namespace xs
