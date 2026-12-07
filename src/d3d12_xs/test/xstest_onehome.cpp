// xstest --blocks / --supersede: textures with one home, steps S1 and S2 (docs\unified-memory-design.md 16.7).
//
// --blocks (S1, D25): 3,000 textures in the game's size mix (4 KiB .. 2 MiB, mean ~190 KiB) in a pool, a random two
// thirds dropped (their slots written over, their bytes written: D24.5 ends them), then
//   1. 300 more textures under a budget whose room is 32 MiB of NEW heap while the holes are hundreds of MiB: placed in
//      the holes, 0 refused (the control XL_TEXTURE_LIMIT_OLD=1, the old formula that counted holes as foreign memory,
//      must refuse >= 1);
//   2. compaction: the texture blocks' bytes <= 1.15 x the bytes placed in them within 300 frames' time (the control
//      XL_VRAM_COMPACT=0 must stay above 40 % holes);
//   3. every survivor texel-exact through its own slot, and 64 descriptor copies (tracked) of survivors show the moved
//      textures; the ledger audit is 0.
// --supersede (S2, D24): physical pages written by number with exact extents (as DirectStorage reports them):
//   1. A viewed and uploaded, its pages written with B's bytes, B (another layout) viewed there: A ended, its slot null,
//      the live texture bytes are B's (control XL_TEXTURE_SUPERSEDE=0 must fail);
//   2. twins: an R8_UNORM and an R8_UINT view of the same bytes: one host texture, both slots exact;
//   3. A viewed again after the write: uploaded again, not ended;
//   4. a sub-view without a write: both live;
//   5. a write to OTHER bytes of a page a small texture shares: neither uploaded nor ended (a write to its own bytes:
//      uploaded once);
//   6. once-upload: a texture written by 8 requests of one submission (pending counted as xcrdapi does) is uploaded
//      once (control XL_TEXTURE_PENDING=0 must upload more);
//   7. 10,000 cycles of write / view another layout on one slot: at most two records, the last view exact, audit 0.
#include <d3d12_xs.h>
#include <xmem.h>
#include <xg_xs.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

#include "xl_mem.h"
#include "xs_test.h"
#include "xstest_onehome_cs.h"
#include "xstest_onehome_cs_uint.h"
#include "xstest_lost_tex.h"

namespace {

int g_failed, g_checks;
#define EXPECT(what)                                                     \
    do {                                                                 \
        g_checks++;                                                      \
        if (!(what)) {                                                   \
            printf("FAILED: %s (line %d)\n", #what, __LINE__);           \
            g_failed++;                                                  \
        }                                                                \
    } while (0)
#define HR(what)                                                         \
    do {                                                                 \
        HRESULT hr_ = (what);                                            \
        if (FAILED(hr_)) {                                               \
            printf("FAILED %#lx: %s (line %d)\n", hr_, #what, __LINE__); \
            return 1;                                                    \
        }                                                                \
    } while (0)

const size_t M = 1 << 20;

uint64_t counter(const char* name) {
    static decltype(&XsTestCounter) fn =
        (decltype(fn))GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    return fn ? fn(name) : ~0ull;
}
size_t audit() {
    typedef size_t (*CountFn)();
    CountFn fn = (CountFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsMemAudit");
    return fn ? fn() : ~(size_t)0;
}
void log_counters() {
    typedef void (*LogFn)();
    if (LogFn log = (LogFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsLogCounters")) {
        log();
    }
}

uint32_t expect(uint32_t x, uint32_t y, uint32_t id) {
    uint32_t h = (x * 73856093u) ^ (y * 19349663u) ^ (id * 83492791u);
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h & 255u;
}

struct Gpu {
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    ID3D12CommandAllocator* allocator;
    ID3D12GraphicsCommandList* list;
    ID3D12Fence* fence;
    UINT64 value;
    HANDLE event;
    ID3D12RootSignature* signature;
    ID3D12PipelineState *pipeline, *pipeline_uint;
    ID3D12DescriptorHeap* heap;
    UINT stride;
    unsigned char* out;   // SHARED_CACHED pool: 16 bytes of result per check
};

int gpu_make(Gpu& g, UINT descriptors) {
    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    D3D12ConfigureVirtualMemoryX(&memory);
    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    HR(D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&g.device)));
    D3D12XBOX_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HR(g.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&g.queue)));
    HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&g.allocator)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HR(g.device->CreateCommandListX(&ld, g.allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&g.list)));
    g.list->Close();
    HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&g.fence)));
    g.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    D3D12_DESCRIPTOR_RANGE1 srv_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
    D3D12_ROOT_PARAMETER1 p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {1, &srv_range};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.NumParameters = 2;
    rs.Desc_1_1.pParameters = p;
    ID3DBlob *blob = nullptr, *errors = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rs, &blob, &errors));
    HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&g.signature)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = g.signature;
    cd.CS = {xstest_onehome_cs, sizeof xstest_onehome_cs};
    HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&g.pipeline)));
    cd.CS = {xstest_onehome_cs_uint, sizeof xstest_onehome_cs_uint};
    HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&g.pipeline_uint)));
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, descriptors, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    HR(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&g.heap)));
    g.stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g.out = (unsigned char*)XMemVirtualAlloc(nullptr, 4 * M, 0x20003000, 0x183, 0x22004);
    if (!g.out) {
        printf("FAILED: no result pool\n");
        return 1;
    }
    Sleep(300);   // the result pool's heap is opened on the module's worker
    return 0;
}
D3D12_CPU_DESCRIPTOR_HANDLE cpu_slot(Gpu& g, UINT k) {
    return {g.heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)k * g.stride};
}
bool run(Gpu& g) {
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 20000);
    }
    return g.fence->GetCompletedValue() >= g.value;
}
struct Seen { uint32_t id, bad, w, h; };
// Reads slots[i] into result i (16 bytes each, at most 65,536 per call), as the kernel sees them.
bool read_slots(Gpu& g, const std::vector<UINT>& slots, std::vector<Seen>& seen, bool as_uint = false) {
    seen.assign(slots.size(), Seen{});
    for (size_t from = 0; from < slots.size(); from += 4096) {
        const size_t n = slots.size() - from < 4096 ? slots.size() - from : 4096;
        memset(g.out, 0, n * 16);
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {g.heap};
        g.list->SetDescriptorHeaps(1, heaps);
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetPipelineState(as_uint ? g.pipeline_uint : g.pipeline);
        for (size_t i = 0; i < n; i++) {
            g.list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(g.out + i * 16));
            g.list->SetComputeRootDescriptorTable(1, {g.heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)slots[from + i] * g.stride});
            g.list->Dispatch(64, 1, 1);
        }
        if (!run(g)) {
            printf("the queue did not finish a read in 20 s\n");
            return false;
        }
        memcpy(&seen[from], g.out, n * 16);
    }
    return true;
}

// The console's layout of an R8 texture through the SDK's layout library.
struct Layout {
    D3D12_RESOURCE_DESC desc;
    XGTextureAddressComputer* computer;
    uint64_t bytes;
};
Layout layout(UINT w, UINT h, DXGI_FORMAT format = DXGI_FORMAT_R8_UNORM) {
    typedef HRESULT(__cdecl * CreateFn)(const XG_RESOURCE_DESC*, XGTextureAddressComputer**);
    static CreateFn create = [] {
        HMODULE xg = LoadLibraryW(L"xg_xs.dll");
        if (!xg) {
            wchar_t dir[MAX_PATH]{}, path[MAX_PATH]{};
            const DWORD n = GetEnvironmentVariableW(L"GULFSTREAM_SDK_BIN", dir, MAX_PATH);
            if (!n || n >= MAX_PATH) {
                wcscpy_s(dir, L"C:\\gulfstream-work\\gdkx-ref\\sdk\\devpctools");
            }
            _snwprintf_s(path, _TRUNCATE, L"%s\\xg_xs.dll", dir);
            xg = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        }
        return xg ? (CreateFn)GetProcAddress(xg, "XGCreateTextureComputer") : (CreateFn) nullptr;
    }();
    Layout l{};
    l.desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    l.desc.Width = w;
    l.desc.Height = h;
    l.desc.DepthOrArraySize = l.desc.MipLevels = 1;
    l.desc.Format = format;
    l.desc.SampleDesc.Count = 1;
    XG_RESOURCE_DESC xd;
    memcpy(&xd, &l.desc, sizeof xd);
    if (create && SUCCEEDED(create(&xd, &l.computer))) {
        l.bytes = l.computer->GetResourceSizeBytes();
    }
    return l;
}
// Texture `id` in layout `l`, tiled into `to` (l.bytes): its body is one of 16 patterns (id & 15, tiled once per
// layout by the library: it is slow), its id in texels (0,0) and (1,0) patched at their tiled offsets.
void tiled(const Layout& l, uint32_t id, unsigned char* to) {
    struct Base { const XGTextureAddressComputer* c; uint32_t v; std::vector<unsigned char> bytes; };
    static std::vector<Base> bases;
    const Base* base = nullptr;
    for (const Base& b : bases) {
        if (b.c == l.computer && b.v == (id & 15)) {
            base = &b;
        }
    }
    if (!base) {
        const UINT w = (UINT)l.desc.Width, h = l.desc.Height;
        std::vector<unsigned char> linear((size_t)w * h);
        for (UINT y = 0; y < h; y++) {
            for (UINT x = 0; x < w; x++) {
                linear[(size_t)y * w + x] = (unsigned char)expect(x, y, id & 15);
            }
        }
        bases.push_back({l.computer, id & 15, std::vector<unsigned char>(l.bytes)});
        l.computer->CopyIntoSubresource(bases.back().bytes.data(), 0, 0, linear.data(), w, (UINT)linear.size());
        base = &bases.back();
    }
    memcpy(to, base->bytes.data(), l.bytes);
    to[l.computer->GetTexelElementOffsetBytes(0, 0, 0, 0, 0, 0, nullptr)] = (unsigned char)(id & 255);
    to[l.computer->GetTexelElementOffsetBytes(0, 0, 1, 0, 0, 0, nullptr)] = (unsigned char)(id >> 8);
}
void view(Gpu& g, const Layout& l, const void* at, UINT slot, DXGI_FORMAT format = DXGI_FORMAT_R8_UNORM) {
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = format;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)at;
    g.device->CreatePlacedRawShaderResourceViewX(&l.desc, &sv, cpu_slot(g, slot));
}
void null_view(Gpu& g, UINT slot) {
    D3D12_SHADER_RESOURCE_VIEW_DESC null{};
    null.Format = DXGI_FORMAT_R8_UNORM;
    null.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    null.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null.Texture2D.MipLevels = 1;
    g.device->CreateShaderResourceView(nullptr, &null, cpu_slot(g, slot));
}
// Waits (bounded) until every slot shows its id with no mismatch; returns the slots that do not.
size_t until_exact(Gpu& g, const std::vector<UINT>& slots, const std::vector<uint32_t>& ids, DWORD ms, bool as_uint = false) {
    std::vector<Seen> seen;
    size_t wrong = slots.size();
    for (const ULONGLONG until = GetTickCount64() + ms;;) {
        if (!read_slots(g, slots, seen, as_uint)) {
            return slots.size();
        }
        wrong = 0;
        for (size_t i = 0; i < slots.size(); i++) {
            wrong += seen[i].id != ids[i] || seen[i].bad != 0;
        }
        if (!wrong || GetTickCount64() >= until) {
            return wrong;
        }
        Sleep(20);
    }
}
bool wait_counter(const char* name, uint64_t target, DWORD ms, bool at_most = false) {
    for (const ULONGLONG until = GetTickCount64() + ms;;) {
        const uint64_t v = counter(name);
        if (at_most ? v <= target : v >= target) {
            return true;
        }
        if (GetTickCount64() >= until) {
            return false;
        }
        Sleep(10);
    }
}
uint32_t rng(uint64_t& s) {
    s = s * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(s >> 33);
}

}  // namespace

int valve_tests() {
    printf("xstest --valve: 32 MiB cap with 4 MiB textures\n");
    SetEnvironmentVariableW(L"XL_VRAM_LIMIT_MB", L"32");
    SetEnvironmentVariableW(L"XL_TEXTURE_ORPHAN_MS", L"50"); // pressure survivors must keep their restore identity
    Gpu g{};
    if (gpu_make(g, 32)) return 2;
    const Layout l = layout(2048, 2048);
    if (!l.computer || !l.bytes) return 2;
    constexpr UINT first_count = 8, total_count = 12;
    auto* source = static_cast<unsigned char*>(XMemVirtualAlloc(nullptr, total_count * l.bytes, 0x20003000, 0x183, 0x22004));
    if (!source) return 2;
    std::vector<UINT> slots;
    std::vector<uint32_t> ids;
    for (UINT i = 0; i < total_count; ++i) {
        tiled(l, i + 1, source + i * l.bytes);
        if (i < first_count) {
            view(g, l, source + i * l.bytes, i);
            slots.push_back(i);
            ids.push_back(i + 1);
        }
    }
    EXPECT(until_exact(g, slots, ids, 15000) == 0);
    EXPECT(counter("texture_limit") == 32 * M);
    EXPECT(counter("vram_heap_bytes") <= 32 * M);
    char legacy[16]{};
    if (!GetEnvironmentVariableA("XL_TEXTURE_VALVE", legacy, ARRAYSIZE(legacy)) || strcmp(legacy, "legacy")) {
        EXPECT(wait_counter("vram_budget_events", 1, 2000));
        EXPECT(wait_counter("vram_reservations", 1, 2000));
    }

    auto wait_exact_frames = [&](const std::vector<UINT>& wanted, const std::vector<uint32_t>& expected) {
        const ULONGLONG until = GetTickCount64() + 15000;
        do {
            if (until_exact(g, {6, 7}, {7, 8}, 0)) return false;
            if (!until_exact(g, wanted, expected, 0)) return true;
            g.queue->PresentX(0, nullptr, nullptr);
            Sleep(20);
        } while (GetTickCount64() < until);
        return false;
    };

    // Four placements are needed. Four old textures lose every slot, while
    // slots 6 and 7 are sampled throughout pressure and restoration.
    for (UINT i = 0; i < 4; ++i) null_view(g, i);
    const uint64_t refusals = counter("texture_budget_refused");
    for (UINT i = first_count; i < total_count; ++i) view(g, l, source + i * l.bytes, i);
    EXPECT(wait_exact_frames({6, 7, 8, 9, 10, 11}, {7, 8, 9, 10, 11, 12}));
    EXPECT(counter("texture_demoted") >= 4);
    EXPECT(counter("texture_demotion_reads") >= 4);
    EXPECT(counter("texture_demotion_samples") > 0);
    EXPECT(counter("texture_demotion_failures") == 0);
    EXPECT(counter("texture_budget_refused") == refusals);
    EXPECT(counter("vram_heap_bytes") <= 32 * M);

    null_view(g, 8);
    view(g, l, source, 0);
    EXPECT(wait_exact_frames({0, 6, 7, 9, 10, 11}, {1, 7, 8, 10, 11, 12}));
    null_view(g, 9);
    view(g, l, source + l.bytes, 1);
    EXPECT(wait_exact_frames({0, 1, 6, 7, 10, 11}, {1, 2, 7, 8, 11, 12}));
    EXPECT(counter("texture_restored") >= 2);
    EXPECT(counter("texture_budget_refused") == refusals);
    EXPECT(audit() == 0 && xl_mem_audit() == 0);
    printf("valve: demoted %llu, read back %llu, restored %llu, refused %llu, deferred %llu, budget events %llu, reservations %llu\n",
           counter("texture_demoted"), counter("texture_demotion_reads"), counter("texture_restored"),
           counter("texture_budget_refused"), counter("texture_budget_waited"), counter("vram_budget_events"),
           counter("vram_reservations"));
    for (UINT i = 0; i < total_count; ++i) null_view(g, i);
    VirtualFree(source, 0, MEM_RELEASE);
    l.computer->Release();
    log_counters();
    printf("xstest --valve: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}

int vram_target_tests() {
    // Leave the OS budget open. Only the soft target can make this trim happen.
    wchar_t target[16];
    if (!GetEnvironmentVariableW(L"XL_VRAM_TARGET_MB", target, ARRAYSIZE(target))) {
        SetEnvironmentVariableW(L"XL_VRAM_TARGET_MB", L"1");
    }
    Gpu g{};
    if (gpu_make(g, 16)) return 2;
    const Layout l = layout(2048, 2048);
    if (!l.computer || !l.bytes) return 2;
    constexpr UINT count = 12, remove = 8;
    auto* source = static_cast<unsigned char*>(XMemVirtualAlloc(nullptr, count * l.bytes, 0x20003000, 0x183, 0x22004));
    if (!source) return 2;
    std::vector<UINT> slots;
    std::vector<uint32_t> ids;
    for (UINT i = 0; i < count; ++i) {
        tiled(l, i + 1, source + i * l.bytes);
        view(g, l, source + i * l.bytes, i);
        slots.push_back(i);
        ids.push_back(i + 1);
    }
    EXPECT(until_exact(g, slots, ids, 15000) == 0);
    EXPECT(wait_counter("vram_live_bytes", 48 * M, 2000));
    EXPECT(counter("vram_target") == M);
    EXPECT(counter("vram_target_demotions") == 0);
    EXPECT(counter("texture_budget_refused") == 0);
    const uint64_t blocks = counter("vram_texture_block_bytes");
    EXPECT(blocks >= 64 * M);

    for (UINT i = 0; i < remove; ++i) null_view(g, i);
    slots.erase(slots.begin(), slots.begin() + remove);
    ids.erase(ids.begin(), ids.begin() + remove);
    const auto until = GetTickCount64() + 5000;
    size_t survivor_errors = 0;
    while (counter("vram_texture_block_bytes") >= blocks && GetTickCount64() < until) {
        g.queue->PresentX(0, nullptr, nullptr);
        survivor_errors += until_exact(g, slots, ids, 0);
        Sleep(20);
    }
    EXPECT(survivor_errors == 0);
    EXPECT(counter("vram_target_demotions") == remove);
    EXPECT(counter("vram_target_bytes") == 32 * M);
    EXPECT(counter("vram_texture_block_bytes") <= blocks - 32 * M);
    EXPECT(counter("texture_demotion_reads") == 0);

    // Change the original tiled texels while the first texture is demoted.
    // The restored image must reflect the latest RAM bytes.
    tiled(l, 99, source);
    view(g, l, source, 0);
    slots.push_back(0);
    ids.push_back(99);
    EXPECT(until_exact(g, slots, ids, 5000) == 0);
    EXPECT(counter("texture_restored") == 1);
    EXPECT(counter("texture_budget_refused") == 0);

    const Layout partial = layout(512, 512);
    constexpr size_t page = 65536;
    ULONG_PTR pages[4], n = ARRAYSIZE(pages);
    auto* mapped = static_cast<unsigned char*>(XMemVirtualAlloc(nullptr, sizeof(pages) / sizeof(*pages) * page,
                                                                0x20402000, 0x27, 0x2004));
    if (!partial.computer || partial.bytes != ARRAYSIZE(pages) * page || !mapped ||
        !XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) || n != ARRAYSIZE(pages)) return 2;
    if (XMemMapPhysicalPages(mapped, n, pages) != mapped) return 2;
    tiled(partial, 103, mapped);
    if (XMemMapPhysicalPages(mapped + page, n - 1, nullptr) != mapped + page) return 2;
    const uint64_t before = counter("texture_unpublished_returns");
    const uint64_t placed = counter("vram_texture_placed_bytes");
    view(g, partial, mapped, 1);
    EXPECT(wait_counter("texture_unpublished_returns", before + 1, 3000));
    EXPECT(wait_counter("vram_texture_placed_bytes", placed, 3000, true));
    if (XMemMapPhysicalPages(mapped + page, n - 1, pages + 1) != mapped + page) return 2;
    EXPECT(until_exact(g, {1}, {103}, 5000) == 0);
    null_view(g, 1);
    XMemMapPhysicalPages(mapped, n, nullptr);
    XMemFreePhysicalPages(n, pages);
    VirtualFree(mapped, 0, MEM_RELEASE);
    partial.computer->Release();

    EXPECT(audit() == 0 && xl_mem_audit() == 0);
    printf("target: %llu MiB, %llu demotions, %llu MiB released, %llu restores, %llu survivor errors\n",
           counter("vram_target") / M, counter("vram_target_demotions"), counter("vram_target_bytes") / M,
           counter("texture_restored"), (uint64_t)survivor_errors);
    for (UINT i = 0; i < count; ++i) null_view(g, i);
    VirtualFree(source, 0, MEM_RELEASE);
    l.computer->Release();
    log_counters();
    printf("xstest --vram-target: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Four equal half-full Tier2 blocks reproduce the strict-fullness dead end
// observed in the randomized allocator trace. No new allocation occurs once
// the holes are made; the old policy cannot choose any source.
int equal_fill_blocks_test() {
    SetEnvironmentVariableW(L"XL_TEXTURE_ORPHAN_FRAMES", L"0");
    SetEnvironmentVariableW(L"XL_VRAM_COMPACT", L"hold");
    Gpu g{};
    if (gpu_make(g,128)) return 2;
    Layout l=layout(1024,1024);
    EXPECT(l.computer && l.bytes==M);
    if(!l.computer||l.bytes!=M)return 2;
    constexpr UINT count=64;
    auto* pool=(unsigned char*)XMemVirtualAlloc(nullptr,count*M,0x20003000,0x183,0x22004);
    EXPECT(pool!=nullptr);if(!pool)return 2;
    const uint64_t before=counter("textures_made");
    for(UINT k=0;k<count;++k) {
        tiled(l,k+1,pool+k*M);view(g,l,pool+k*M,k);
        // Sequential placement fixes the topology independently of upload
        // scheduling; 16 contiguous 1 MiB placements per Tier2 block.
        if(!wait_counter("textures_made",before+k+1,5000))return 2;
    }
    EXPECT(wait_counter("textures_queued",0,10000,true));
    EXPECT(counter("vram_texture_block_bytes")==64*M);
    EXPECT(counter("vram_texture_placed_bytes")==64*M);
    std::vector<UINT> survivors,copies;std::vector<uint32_t> ids,copy_ids;
    for(UINT k=0;k<count;++k)if(k%16<8) {
        survivors.push_back(k);ids.push_back(k+1);
        if(k%16<2){const UINT dest=100+(UINT)copies.size();
            g.device->CopyDescriptorsSimple(1,cpu_slot(g,dest),cpu_slot(g,k),D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            copies.push_back(dest);copy_ids.push_back(k+1);}
    }
    const uint64_t records=counter("texture_records");
    for(UINT k=0;k<count;++k)if(k%16>=8){null_view(g,k);xl_mem_wrote(pool+k*M,l.bytes);}
    EXPECT(wait_counter("texture_records",records-32,10000,true));
    EXPECT(wait_counter("texture_deferred",0,10000,true));
    const uint64_t initial=counter("vram_texture_block_bytes"), used=counter("vram_texture_placed_bytes");
    printf("equal blocks before: %.1f MiB reserved, %.1f MiB placed\n",initial/1048576.0,used/1048576.0);
    EXPECT(initial==64*M && used==32*M);
    SetEnvironmentVariableW(L"XL_VRAM_COMPACT",L"1");
    uint64_t blocks=initial;const auto start=GetTickCount64();
    while(GetTickCount64()-start<10000) {
        blocks=counter("vram_texture_block_bytes");
        if(blocks==32*M&&counter("texture_deferred")==0)break;
        Sleep(25);
    }
    printf("equal blocks after: %.1f MiB reserved, %.1f MiB placed, %llu moves, %llu ms\n",
        blocks/1048576.0,counter("vram_texture_placed_bytes")/1048576.0,counter("compact_moves"),GetTickCount64()-start);
    if(counter("compact_no_fit_skips")!=~0ull)printf("equal blocks counters: %llu no-fit skips, %llu restored reservations\n",counter("compact_no_fit_skips"),counter("compact_empty_restore"));
    EXPECT(blocks==32*M && counter("vram_texture_placed_bytes")==32*M);
    const size_t wrong=until_exact(g,survivors,ids,10000),wrong_copies=until_exact(g,copies,copy_ids,5000);
    printf("equal blocks: %zu survivors, %zu wrong; %zu copies, %zu wrong\n",survivors.size(),wrong,copies.size(),wrong_copies);
    EXPECT(!wrong&&!wrong_copies);
    log_counters();const size_t findings=audit();EXPECT(findings==0);
    printf("equal blocks audit %zu, %d checks, %d failed\n",findings,g_checks,g_failed);
    l.computer->Release();
    return g_failed?3:0;
}
int blocks_tests() {
    if (GetEnvironmentVariableW(L"XL_VRAM_TEST_EQUAL_FILL", nullptr, 0)) return equal_fill_blocks_test();
    char v[8] = {};
    const bool no_compact = GetEnvironmentVariableA("XL_VRAM_COMPACT", v, sizeof v) && v[0] == '0';
    const bool old_limit = GetEnvironmentVariableA("XL_TEXTURE_LIMIT_OLD", v, sizeof v) && v[0] == '1';
    printf("xstest --blocks%s\n", no_compact ? " (control: XL_VRAM_COMPACT=0, expected to FAIL)"
                                  : old_limit ? " (control: XL_TEXTURE_LIMIT_OLD=1, expected to FAIL)" : "");
    SetEnvironmentVariableW(L"XL_TEXTURE_ORPHAN_FRAMES", L"0");   // no presents here
    if (!no_compact) {
        SetEnvironmentVariableW(L"XL_VRAM_COMPACT", L"hold");     // until check 2
    }
    Gpu g{};
    if (gpu_make(g, 8192)) {
        return 2;
    }
    // The game's size mix (16.1 T6: mean 152 KiB): 30 % 4 KiB, 25 % 16 KiB, 20 % 64 KiB, 15 % 256 KiB, 7 % 1 MiB, 3 % 2 MiB.
    const UINT kN = 3000, kMore = 300;
    static const UINT sides[6][2] = {{64, 64}, {128, 128}, {256, 256}, {512, 512}, {1024, 1024}, {2048, 1024}};
    Layout lay[6];
    for (int i = 0; i < 6; i++) {
        lay[i] = layout(sides[i][0], sides[i][1]);
        EXPECT(lay[i].computer && lay[i].bytes);
        if (!lay[i].computer) {
            return 2;
        }
    }
    auto pick = [](uint64_t& s) {
        const uint32_t r = rng(s) % 100;
        return r < 30 ? 0 : r < 55 ? 1 : r < 75 ? 2 : r < 90 ? 3 : r < 97 ? 4 : 5;
    };
    uint64_t seed = 12345;
    std::vector<int> kind(kN + kMore);
    std::vector<uint64_t> at(kN + kMore);
    uint64_t total = 0;
    for (UINT k = 0; k < kN + kMore; k++) {
        kind[k] = pick(seed);
        at[k] = total;
        total += (lay[kind[k]].bytes + 65535) & ~65535ull;
    }
    unsigned char* pool = (unsigned char*)XMemVirtualAlloc(nullptr, (total + M - 1) & ~(M - 1), 0x20003000, 0x183, 0x22004);
    EXPECT(pool != nullptr);
    if (!pool) {
        return 2;
    }
    printf("%u + %u textures, %.1f MiB of title bytes\n", kN, kMore, total / 1048576.0);
    const uint64_t made0 = counter("textures_made"), refused0 = counter("texture_budget_refused");
    for (UINT k = 0; k < kN; k++) {
        tiled(lay[kind[k]], k + 1, pool + at[k]);
        view(g, lay[kind[k]], pool + at[k], k);
    }
    EXPECT(wait_counter("textures_made", made0 + kN, 60000));
    EXPECT(wait_counter("textures_queued", 0, 60000, true));
    const uint64_t refused_first = counter("texture_budget_refused") - refused0;
    printf("made %llu host textures, refused %llu\n", counter("textures_made") - made0, refused_first);
    EXPECT(refused_first == 0);
    // 64 descriptor copies (tracked) of survivors, slots 7000..7063.
    std::vector<UINT> survivors, copies;
    std::vector<uint32_t> survivor_ids, copy_ids;
    std::vector<char> dropped(kN, 0);
    uint64_t dseed = 777;
    for (UINT k = 0; k < kN; k++) {
        dropped[k] = rng(dseed) % 3 != 0;
    }
    for (UINT k = 0; k < kN && copies.size() < 64; k++) {
        if (!dropped[k]) {
            g.device->CopyDescriptorsSimple(1, cpu_slot(g, 7000 + (UINT)copies.size()), cpu_slot(g, k),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            copy_ids.push_back(k + 1);
            copies.push_back(7000 + (UINT)copies.size());
        }
    }
    // Two thirds dropped: the title writes their slots over and its streaming writes their bytes (D24.5 ends them).
    const uint64_t records_before = counter("texture_records");
    UINT n_dropped = 0;
    for (UINT k = 0; k < kN; k++) {
        if (dropped[k]) {
            null_view(g, k);
            xl_mem_wrote(pool + at[k], lay[kind[k]].bytes);
            n_dropped++;
        } else {
            survivors.push_back(k);
            survivor_ids.push_back(k + 1);
        }
    }
    EXPECT(wait_counter("texture_records", records_before - n_dropped, 10000, true));
    EXPECT(wait_counter("texture_deferred", 0, 10000, true));   // the freed places came back (no presents: ~1 s)
    uint64_t blocks = counter("vram_texture_block_bytes"), placed = counter("vram_texture_placed_bytes");
    printf("dropped %u: texture blocks %.1f MiB, placed %.1f MiB, holes %.1f %%\n", n_dropped, blocks / 1048576.0,
           placed / 1048576.0, blocks ? 100.0 * (blocks - placed) / blocks : 0.0);

    // 1. More textures with 32 MiB of room for NEW heap under the budget (the owner's heaps + 1 GiB outside + 512 MiB
    // reserve + 32 MiB), the holes far larger: placed in the holes, nothing refused.
    {
        wchar_t b[32];
        const uint64_t heaps = counter("vram_heap_bytes");
        swprintf(b, 32, L"%llu", (heaps >> 20) + 1024 + 512 + 32);
        SetEnvironmentVariableW(L"XL_VRAM_TEST_BUDGET_MB", b);
        SetEnvironmentVariableW(L"XL_VRAM_TEST_OUTSIDE_MB", L"1024");
        Sleep(250);   // the limit is asked again after 100 ms
        const uint64_t made1 = counter("textures_made"), refused1 = counter("texture_budget_refused");
        uint64_t more_bytes = 0;
        for (UINT k = kN; k < kN + kMore; k++) {
            tiled(lay[kind[k]], k + 1, pool + at[k]);
            view(g, lay[kind[k]], pool + at[k], k);
            more_bytes += lay[kind[k]].bytes;
        }
        for (const ULONGLONG until = GetTickCount64() + 20000; GetTickCount64() < until;) {
            if (counter("textures_made") - made1 + counter("texture_budget_refused") - refused1 >= kMore) {
                break;
            }
            Sleep(10);
        }
        const uint64_t made_n = counter("textures_made") - made1, refused_n = counter("texture_budget_refused") - refused1;
        printf("1. %u more textures (%.1f MiB) with 32 MiB of room for new heap and %.1f MiB of holes: made %llu, refused "
               "%llu (limit %.1f MiB, the owner's heaps %.1f MiB)\n", kMore, more_bytes / 1048576.0,
               (blocks - placed) / 1048576.0, made_n, refused_n, counter("texture_limit") / 1048576.0,
               counter("vram_heap_bytes") / 1048576.0);
        EXPECT(refused_n == 0);
        EXPECT(made_n == kMore);
        SetEnvironmentVariableW(L"XL_VRAM_TEST_BUDGET_MB", nullptr);
        SetEnvironmentVariableW(L"XL_VRAM_TEST_OUTSIDE_MB", nullptr);
        for (UINT k = kN; k < kN + kMore; k++) {
            survivors.push_back(k);
            survivor_ids.push_back(k + 1);
        }
        EXPECT(wait_counter("textures_queued", 0, 30000, true));
    }

    // 2. Compaction: within 300 frames' time (10 s; no presents here: its budget is per 33 ms).
    if (!no_compact) {
        SetEnvironmentVariableW(L"XL_VRAM_COMPACT", L"1");
    }
    const uint64_t moves0 = counter("compact_moves");
    double ratio = 0;
    for (const ULONGLONG until = GetTickCount64() + 10000;;) {
        blocks = counter("vram_texture_block_bytes");
        placed = counter("vram_texture_placed_bytes");
        ratio = placed ? (double)blocks / placed : 0;
        if ((ratio && ratio <= 1.15 && counter("texture_deferred") == 0) || GetTickCount64() >= until) {
            break;
        }
        Sleep(50);
    }
    printf("2. compaction: texture blocks %.1f MiB, placed %.1f MiB: %.3f x (holes %.1f %%), moves %llu (%.1f MiB)\n",
           blocks / 1048576.0, placed / 1048576.0, ratio, blocks ? 100.0 * (blocks - placed) / blocks : 0.0,
           counter("compact_moves") - moves0, counter("compact_bytes") / 1048576.0);
    EXPECT(ratio > 0 && ratio <= 1.15);

    // 3. Every survivor exact through its slot; the copies show the (moved) textures.
    const size_t wrong = until_exact(g, survivors, survivor_ids, 10000);
    const size_t wrong_copies = until_exact(g, copies, copy_ids, 5000);
    printf("3. %zu survivors: %zu not exact; %zu descriptor copies: %zu not exact\n", survivors.size(), wrong,
           copies.size(), wrong_copies);
    EXPECT(wrong == 0);
    EXPECT(wrong_copies == 0);
    log_counters();
    const size_t findings = audit();
    printf("ledger audit: %zu findings\n", findings);
    EXPECT(findings == 0);
    printf("blocks: %d checks, %d failed%s\n", g_checks, g_failed, no_compact || old_limit ? " (control)" : "");
    return g_failed ? 3 : 0;
}

// ---------------------------------------------------------------------------------------------------------------
int supersede_tests() {
    char v[8] = {};
    const bool off = GetEnvironmentVariableA("XL_TEXTURE_SUPERSEDE", v, sizeof v) && v[0] == '0';
    const bool no_pending = GetEnvironmentVariableA("XL_TEXTURE_PENDING", v, sizeof v) && v[0] == '0';
    printf("xstest --supersede%s\n", off ? " (control: XL_TEXTURE_SUPERSEDE=0, expected to FAIL)"
                                     : no_pending ? " (control: XL_TEXTURE_PENDING=0, expected to FAIL)" : "");
    Gpu g{};
    if (gpu_make(g, 64)) {
        return 2;
    }
    // 64 physical pages shown at W (PAGED_SHARED); each case its own 4 pages (W + 256 KiB * case).
    const UINT kPages = 64;
    ULONG_PTR pages[kPages], got = kPages;
    EXPECT(XMemAllocatePhysicalPages(MEM_64K_PAGES, &got, pages) && got == kPages);
    unsigned char* W = (unsigned char*)XMemVirtualAlloc(nullptr, kPages * 65536, 0x20402000, 0x27, 0x2004);
    EXPECT(W && got == kPages);
    if (!W || got != kPages) {
        return 2;
    }
    EXPECT(XMemMapPhysicalPages(W, kPages, pages) == W);
    // DirectStorage's way: through xmem's window (never a title view: no CPU write watch), then by page number with
    // the exact extent.
    auto write = [&](UINT first_page, uint32_t offset, const unsigned char* bytes, size_t n, bool report = true) {
        size_t done = 0;
        for (UINT p = first_page; done < n; p++) {
            const size_t in_page = (p == first_page ? offset : 0);
            const size_t len = 65536 - in_page < n - done ? 65536 - in_page : n - done;
            xl_mem_info pi{};
            if (xl_mem_hold(W + (size_t)p * 65536, &pi)) {
                memcpy((unsigned char*)pi.here + in_page, bytes + done, len);
                xl_mem_unhold(pi.page);
            }
            done += len;
        }
        if (report) {
            uintptr_t numbers[kPages];
            for (UINT p = 0; p < kPages - first_page; p++) {
                numbers[p] = pages[first_page + p];
            }
            xl_mem_pages_wrote2(numbers, kPages - first_page, offset, n);
        }
    };
    const Layout A = layout(512, 512), B = layout(1024, 256), S = layout(64, 64);
    EXPECT(A.computer && B.computer && S.computer && A.bytes <= 4 * 65536 && B.bytes <= 4 * 65536 && S.bytes <= 4096);
    printf("layouts: R8 512 x 512 = %llu bytes, R8 1024 x 256 = %llu, R8 64 x 64 = %llu\n", A.bytes, B.bytes, S.bytes);
    std::vector<unsigned char> buf(4 * 65536);

    // 1. Supersede.
    {
        tiled(A, 101, buf.data());
        write(0, 0, buf.data(), A.bytes);
        view(g, A, W, 0);
        EXPECT(until_exact(g, {0}, {101}, 5000) == 0);
        const uint64_t live0 = counter("textures_live_bytes"), sup0 = counter("texture_superseded");
        tiled(B, 102, buf.data());
        write(0, 0, buf.data(), B.bytes);   // the pages are recycled: B's bytes
        view(g, B, W, 1);
        const size_t b_wrong = until_exact(g, {1}, {102}, 5000);
        wait_counter("texture_superseded", sup0 + 1, 2000);
        std::vector<Seen> seen;
        read_slots(g, {0}, seen);
        const uint64_t live1 = counter("textures_live_bytes");
        printf("1. A (512 x 512) viewed, its pages written with B's bytes, B (1024 x 256) viewed: B %s; superseded %llu; "
               "A's slot shows id %u, %u x %u; live texture bytes %lld -> %lld\n", b_wrong ? "WRONG" : "exact",
               counter("texture_superseded") - sup0, seen[0].id, seen[0].w, seen[0].h, (long long)live0, (long long)live1);
        EXPECT(b_wrong == 0);
        EXPECT(counter("texture_superseded") - sup0 == 1);
        EXPECT(seen[0].w == 0 && seen[0].id == 0);   // A's slot: a null view
        EXPECT(live1 <= live0);                      // VRAM = B (A's host texture went, B's came)
    }
    // 2. Twins: R8_UNORM and R8_UINT views of the same bytes.
    {
        tiled(A, 201, buf.data());
        write(4, 0, buf.data(), A.bytes);
        const uint64_t made0 = counter("textures_made"), twins0 = counter("texture_twins");
        view(g, A, W + 4 * 65536, 2, DXGI_FORMAT_R8_UNORM);
        view(g, A, W + 4 * 65536, 3, DXGI_FORMAT_R8_UINT);
        const size_t w1 = until_exact(g, {2}, {201}, 5000), w2 = until_exact(g, {3}, {201}, 5000, true);
        printf("2. twins (R8_UNORM, R8_UINT views): host textures made %llu, twins %llu; UNORM %s, UINT %s\n",
               counter("textures_made") - made0, counter("texture_twins") - twins0, w1 ? "WRONG" : "exact", w2 ? "WRONG" : "exact");
        EXPECT(counter("textures_made") - made0 == 1);
        EXPECT(counter("texture_twins") - twins0 == 1);
        EXPECT(w1 == 0 && w2 == 0);
    }
    // 3. A viewed again after the write: uploaded again, not ended.
    {
        tiled(A, 301, buf.data());
        write(8, 0, buf.data(), A.bytes);
        view(g, A, W + 8 * 65536, 4);
        EXPECT(until_exact(g, {4}, {301}, 5000) == 0);
        const uint64_t sup0 = counter("texture_superseded"), made0 = counter("textures_made");
        tiled(A, 302, buf.data());
        write(8, 0, buf.data(), A.bytes);
        view(g, A, W + 8 * 65536, 5);   // the same texture declared again
        view(g, B, W + 8 * 65536, 6);   // another layout over the same bytes
        const size_t w = until_exact(g, {4, 5}, {302, 302}, 5000);
        wait_counter("textures_made", made0 + 1, 3000);
        Sleep(200);
        printf("3. A viewed again after the write, then B: A's slots %s, superseded %llu, host textures made %llu\n",
               w ? "WRONG" : "exact (new bytes)", counter("texture_superseded") - sup0, counter("textures_made") - made0);
        EXPECT(w == 0);
        EXPECT(counter("texture_superseded") == sup0);
    }
    // 4. A sub-view without a write: both live.
    {
        tiled(A, 401, buf.data());
        write(12, 0, buf.data(), A.bytes);
        view(g, A, W + 12 * 65536, 7);
        EXPECT(until_exact(g, {7}, {401}, 5000) == 0);
        const uint64_t sup0 = counter("texture_superseded"), made0 = counter("textures_made");
        view(g, B, W + 12 * 65536, 8);
        wait_counter("textures_made", made0 + 1, 3000);
        Sleep(200);
        const size_t w = until_exact(g, {7}, {401}, 1000);
        printf("4. another layout over A's bytes without a write: A %s, superseded %llu\n", w ? "WRONG" : "exact",
               counter("texture_superseded") - sup0);
        EXPECT(w == 0 && counter("texture_superseded") == sup0);
    }
    // 5. Other bytes of a shared page: a 4 KiB texture at the start of page 16.
    {
        std::vector<unsigned char> tiny(4096);
        tiled(S, 501, tiny.data());
        write(16, 0, tiny.data(), S.bytes);
        view(g, S, W + 16 * 65536, 9);
        EXPECT(until_exact(g, {9}, {501}, 5000) == 0);
        const uint64_t up0 = counter("texture_uploads"), stale0 = counter("texture_marked_stale");
        std::vector<unsigned char> junk(32768, 0x5A);
        write(16, 32768, junk.data(), junk.size());   // bytes 32 KiB .. 64 KiB of its page
        Sleep(300);
        const uint64_t up1 = counter("texture_uploads");
        const size_t w = until_exact(g, {9}, {501}, 500);
        tiled(S, 502, tiny.data());
        write(16, 0, tiny.data(), S.bytes);          // its own bytes
        const size_t w2 = until_exact(g, {9}, {502}, 5000);
        printf("5. a write to other bytes of its page: uploads %llu, stale marks %llu, %s; to its own bytes: uploads %llu, %s\n",
               up1 - up0, counter("texture_marked_stale") - stale0 - (w2 ? 0 : 1), w ? "WRONG" : "exact",
               counter("texture_uploads") - up1, w2 ? "WRONG" : "exact");
        EXPECT(up1 == up0 && w == 0);
        EXPECT(w2 == 0 && counter("texture_uploads") - up1 == 1);
    }
    // 6. Once-upload: 8 requests of 32 KiB each, submitted together (pending counted per page), done one by one.
    {
        tiled(A, 601, buf.data());
        write(20, 0, buf.data(), A.bytes);
        view(g, A, W + 20 * 65536, 10);
        EXPECT(until_exact(g, {10}, {601}, 5000) == 0);
        const uint64_t up0 = counter("texture_uploads");
        tiled(A, 602, buf.data());
        const UINT parts = 8;
        const size_t part = (A.bytes + parts - 1) / parts;
        uintptr_t numbers[kPages];
        for (UINT p = 0; p < kPages - 20; p++) {
            numbers[p] = pages[20 + p];
        }
        for (UINT r = 0; r < parts; r++) {   // Submit
            const size_t from = r * part, to = from + part < A.bytes ? from + part : A.bytes;
            xl_mem_pages_pending(numbers + (from >> 16), ((to - 1) >> 16) - (from >> 16) + 1, +1);
        }
        for (UINT r = 0; r < parts; r++) {   // each request done: written, reported, pending down
            const size_t from = r * part, to = from + part < A.bytes ? from + part : A.bytes;
            write(20 + (UINT)(from >> 16), (uint32_t)(from & 0xFFFF), buf.data() + from, to - from);
            xl_mem_pages_pending(numbers + (from >> 16), ((to - 1) >> 16) - (from >> 16) + 1, -1);
            Sleep(30);
        }
        const size_t w = until_exact(g, {10}, {602}, 5000);
        Sleep(200);
        const uint64_t ups = counter("texture_uploads") - up0;
        printf("6. a texture written by %u requests of one submission: %s, uploads %llu (parked %llu)\n", parts,
               w ? "WRONG" : "exact", ups, counter("texture_parked"));
        EXPECT(w == 0);
        EXPECT(ups == 1);
    }
    // 7. 10,000 cycles: write a layout's bytes, view that layout on one slot (alternating).
    {
        const uint64_t records0 = counter("texture_records"), live0 = counter("textures_live");
        const Layout* L[2] = {&A, &B};
        const ULONGLONG t0 = GetTickCount64();
        for (UINT i = 0; i < 10000; i++) {
            tiled(*L[i & 1], 1000 + (i & 0x7FFF), buf.data());
            write(24, 0, buf.data(), L[i & 1]->bytes);
            view(g, *L[i & 1], W + 24 * 65536, 11);
        }
        const size_t w = until_exact(g, {11}, {1000 + 9999}, 10000);
        EXPECT(wait_counter("textures_queued", 0, 10000, true));
        Sleep(300);
        const uint64_t records1 = counter("texture_records"), live1 = counter("textures_live");
        const size_t findings = audit();
        printf("7. 10,000 cycles in %llu ms: last view %s; records %llu -> %llu, live host textures %llu -> %llu; superseded "
               "%llu, ended at a write %llu; audit %zu\n", GetTickCount64() - t0, w ? "WRONG" : "exact",
               records0, records1, live0, live1, counter("texture_superseded"), counter("texture_orphans_at_write"), findings);
        EXPECT(w == 0);
        EXPECT(records1 <= records0 + 2 && live1 <= live0 + 2);
        EXPECT(findings == 0);
    }
    log_counters();
    printf("supersede: %d checks, %d failed%s\n", g_checks, g_failed, off || no_pending ? " (control)" : "");
    return g_failed ? 3 : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// xstest --x4fix classes|tail|grace: the fixes after the audit of X4 C1/C2 for raw views (docs\unified-memory-design.md
// 15.9, "After the audit"; the placed cases are in xstest_video.cpp).
//   classes (#6, #7) 1. a raw texture the title's CPU fills and keeps writing (a glyph atlas: never written by the layer):
//                    every write shows within 2 s, read again by the upload worker, no ticket; 2. 200 small streamed
//                    textures (written by page number, as DirectStorage) whose pages the CPU then rewrites every frame
//                    (their memory has a new owner; their slots stay): no re-upload while it goes on (main and the control
//                    XL_SYNC_SELECT=shown: a re-upload per texture and submission), each uploaded at most once by the
//                    valve afterwards; 3. one of them declared again after the CPU wrote it: read again, exact.
//   tail    (#13)   a raw texture whose last page is not mapped yet waits for it (main: uploaded with zeros there), and
//                    is uploaded exact when the page comes.
//   grace   (#16)   a record no slot shows and not viewed for 4 s (no presents: 0 frames) ends at the next write over its
//                    bytes; control XL_TEXTURE_ORPHAN_MS=600000 (frames only, as before): it stays.
int x4fix_raw_tests(const char* which) {
    const bool classes = !strcmp(which, "classes"), tail = !strcmp(which, "tail"), grace = !strcmp(which, "grace");
    char v[16] = {};
    const bool select_shown = GetEnvironmentVariableA("XL_SYNC_SELECT", v, sizeof v) && v[0] == 's';
    const bool grace_old = GetEnvironmentVariableA("XL_TEXTURE_ORPHAN_MS", v, sizeof v) && atoi(v) > 100000;
    printf("xstest --x4fix %s%s\n", which, select_shown ? " (control: XL_SYNC_SELECT=shown, expected to FAIL)"
                                          : grace_old ? " (control: XL_TEXTURE_ORPHAN_MS large, expected to FAIL)" : "");
    Gpu g{};
    if (gpu_make(g, 1024)) {
        return 2;
    }
    const UINT kPages = 64;
    ULONG_PTR pages[kPages], got = kPages;
    EXPECT(XMemAllocatePhysicalPages(MEM_64K_PAGES, &got, pages) && got == kPages);
    unsigned char* W = (unsigned char*)XMemVirtualAlloc(nullptr, kPages * 65536, 0x20402000, 0x27, 0x2004);
    if (!W || got != kPages || XMemMapPhysicalPages(W, kPages, pages) != W) {
        printf("FAILED: set-up\n");
        return 2;
    }
    auto write = [&](UINT first_page, uint32_t offset, const unsigned char* bytes, size_t n) {   // DirectStorage's way
        size_t done = 0;
        for (UINT p = first_page; done < n; p++) {
            const size_t in_page = (p == first_page ? offset : 0);
            const size_t len = 65536 - in_page < n - done ? 65536 - in_page : n - done;
            xl_mem_info pi{};
            if (xl_mem_hold(W + (size_t)p * 65536, &pi)) {
                memcpy((unsigned char*)pi.here + in_page, bytes + done, len);
                xl_mem_unhold(pi.page);
            }
            done += len;
        }
        uintptr_t numbers[kPages];
        for (UINT p = 0; p < kPages - first_page; p++) {
            numbers[p] = pages[first_page + p];
        }
        xl_mem_pages_wrote2(numbers, kPages - first_page, offset, n);
    };
    const Layout R = layout(512, 512), S = layout(64, 64), T = layout(512, 264);
    EXPECT(R.computer && S.computer && T.computer && S.bytes <= 4096);
    std::vector<unsigned char> buf(16 * 65536);

    if (classes) {
        // 1. The atlas: the title's CPU writes it through its own view (never the layer).
        tiled(R, 201, W);
        view(g, R, W, 0);
        EXPECT(until_exact(g, {0}, {201}, 5000) == 0);
        Sleep(50);
        const uint64_t tickets0 = counter("sync_tickets"), raw0 = counter("raw_reuploads");
        double worst = 0;
        size_t missed = 0;
        for (UINT k = 0; k < 20; k++) {
            const ULONGLONG t0 = GetTickCount64();
            tiled(R, 202 + k, W);   // a new glyph: the CPU rewrites the atlas
            missed += until_exact(g, {0}, {202 + k}, 2000);
            const double ms = (double)(GetTickCount64() - t0);
            worst = ms > worst ? ms : worst;
        }
        printf("1. a CPU-filled raw texture (an atlas) rewritten 20 times: %zu writes not shown within 2 s, slowest %.0f ms; "
               "re-read by the worker %llu, tickets %llu, raw hits %llu\n", missed, worst, counter("raw_reuploads") - raw0,
               counter("sync_tickets") - tickets0, counter("cls_hits_raw"));
        EXPECT(missed == 0);
        EXPECT(counter("raw_reuploads") - raw0 >= 20 || select_shown);
        EXPECT(counter("sync_tickets") - tickets0 == 0 || select_shown);

        // 2. 200 streamed textures, 16 a page, written by page number, viewed in slots 1..200.
        const UINT kN = 200, first = 8, used_pages = (kN * 4096 + 65535) / 65536;
        std::vector<UINT> slots;
        std::vector<uint32_t> ids;
        for (UINT k = 0; k < kN; k++) {
            tiled(S, 300 + k, buf.data() + (size_t)k * 4096);
        }
        write(first, 0, buf.data(), (size_t)kN * 4096);
        for (UINT k = 0; k < kN; k++) {
            view(g, S, W + (size_t)first * 65536 + (size_t)k * 4096, 1 + k);
            slots.push_back(1 + k);
            ids.push_back(300 + k);
        }
        EXPECT(until_exact(g, slots, ids, 10000) == 0);
        Sleep(100);
        const uint64_t up0 = counter("texture_uploads"), sr0 = counter("sync_records"), st0 = counter("streamed_stale"),
                       valve0 = counter("stale_valve");
        // The CPU reuses that memory: every "frame" it rewrites the pages (the slots still name the old textures), and
        // the title submits (a read of the atlas).
        std::vector<Seen> seen;
        const ULONGLONG f0 = GetTickCount64();
        UINT frames = 0;
        while (GetTickCount64() - f0 < 500) {
            memset(W + (size_t)first * 65536, 0x40 + (frames & 15), (size_t)used_pages * 65536);
            read_slots(g, {0}, seen);
            frames++;
        }
        Sleep(100);
        const uint64_t during = counter("texture_uploads") - up0 + counter("sync_records") - sr0;
        printf("2. %u streamed textures over %u pages the CPU rewrote in %u frames: re-uploads meanwhile %llu (worker %llu, "
               "sync rounds %llu), made stale %llu, streamed hits %llu\n", kN, used_pages, frames, during,
               counter("texture_uploads") - up0, counter("sync_records") - sr0, counter("streamed_stale") - st0,
               counter("cls_hits_streamed"));
        EXPECT(during < kN / 4);
        EXPECT(counter("streamed_stale") - st0 >= kN / 2 || select_shown);
        Sleep(1600);   // the valve: still shown, not declared again after 1 s: once each
        const uint64_t valve = counter("stale_valve") - valve0, after = counter("texture_uploads") - up0 + counter("sync_records") - sr0;
        printf("   1.6 s later: the valve uploaded %llu (re-uploads in all %llu)\n", valve, after);
        EXPECT((valve >= 1 && valve <= kN) || select_shown);
        EXPECT(after <= 2 * kN);
        // 3. Declared again after a CPU write: read again.
        tiled(S, 777, W + (size_t)first * 65536);
        view(g, S, W + (size_t)first * 65536, 1);
        const size_t w3 = until_exact(g, {1}, {777}, 3000);
        printf("3. a streamed texture declared again after the CPU wrote it: %s (census: declared again within 60 frames "
               "%llu, memory reused %llu)\n", w3 ? "WRONG" : "exact", counter("census_update"), counter("census_reuse"));
        EXPECT(w3 == 0);
    }

    if (tail) {
        // V: two pages mapped of the 2.5 the console layout of 512 x 264 takes; its third page is mapped later.
        unsigned char* V = (unsigned char*)XMemVirtualAlloc(nullptr, 1 * M, 0x20402000, 0x27, 0x2004);
        EXPECT(V != nullptr && T.bytes > 2 * 65536 && T.bytes <= 3 * 65536);
        tiled(T, 501, buf.data());
        memcpy(W + 40 * 65536, buf.data(), (size_t)T.bytes);   // (pages 40..42 at W: the CPU fills them first)
        EXPECT(XMemMapPhysicalPages(V, 2, &pages[40]) == V);
        const uint64_t tail0 = counter("tail_zero_reads"), up0 = counter("texture_uploads");
        view(g, T, V, 0);
        Sleep(600);
        std::vector<Seen> seen;
        read_slots(g, {0}, seen);
        printf("tail: a raw texture with its last page not mapped yet: reads id %u (0: waits), zero-tail reads %llu, "
               "uploads %llu\n", seen[0].id, counter("tail_zero_reads") - tail0, counter("texture_uploads") - up0);
        EXPECT(counter("tail_zero_reads") == tail0);
        EXPECT(seen[0].id == 0);
        EXPECT(XMemMapPhysicalPages(V + 2 * 65536, 1, &pages[42]) == V + 2 * 65536);
        const size_t w = until_exact(g, {0}, {501}, 5000);
        printf("tail: after its last page was mapped: %s\n", w ? "WRONG" : "exact");
        EXPECT(w == 0);
        XMemMapPhysicalPages(V, 3, nullptr);
        VirtualFree(V, 0, MEM_RELEASE);
    }

    if (grace) {
        tiled(S, 901, buf.data());
        write(50, 0, buf.data(), S.bytes);
        view(g, S, W + 50 * 65536, 0);
        EXPECT(until_exact(g, {0}, {901}, 5000) == 0);
        null_view(g, 0);   // the title writes over its slot: no descriptor shows it
        const uint64_t ended0 = counter("orphans_at_write");
        Sleep(4500);       // no presents: 0 frames go by
        tiled(S, 902, buf.data());
        write(50, 0, buf.data(), S.bytes);   // its memory is written again (by the layer)
        wait_counter("orphans_at_write", ended0 + 1, 2000);
        printf("grace: a record no slot shows, 4.5 s and 0 frames after its last view, its bytes written: ended %llu\n",
               counter("orphans_at_write") - ended0);
        EXPECT(counter("orphans_at_write") - ended0 == 1);
    }
    log_counters();
    XMemMapPhysicalPages(W, kPages, nullptr);
    XMemFreePhysicalPages(kPages, pages);
    printf("x4fix %s: %d checks, %d failed\n", which, g_checks, g_failed);
    return g_failed ? 3 : 0;
}

// xstest --defer: host textures that went are not freed under a recording that may still name them, and nothing waits
// for the GPU for them (the device removal and the stall while the world loads, 2026-11-30; xs_texture.cpp
// deferred_run).
//   1. 4,300 textures (more than the old table of 4,096) are shown, one slot each. A list RECORDS a read of texture X
//      through a table beyond the host heap's own part (a copy in the bind ring) and is not executed yet. Then every
//      slot gets a null view and every texture's bytes are written: all end, with no present. None of the host
//      textures may be freed while that recording is pending (1.5 s); then the list is executed and reads X exactly.
//   2. With no recording pending every one is freed without a present (a point of the queues), by itself.
//   3. No wait under the texture lock: the title's queue is held by a wait of its own for 1.5 s; meanwhile 4,300 more
//      textures end; view calls of the title made during that time return at once (the drain kept the lock for 2 s).
// Control XL_TEXTURE_DEFER_DRAIN=1 (the old table: a drain and everything freed at 4,096): check 1 fails (freed under
// the recording; the list is then NOT executed: it would read released memory, which removes the host device on this
// driver; XL_TEST_DEFER_EXECUTE=1 executes it all the same, to see that) and check 3 fails.
int defer_tests() {
    char v[8] = {};
    const bool drain = GetEnvironmentVariableA("XL_TEXTURE_DEFER_DRAIN", v, sizeof v) && v[0] == '1';
    const bool execute_anyway = GetEnvironmentVariableA("XL_TEST_DEFER_EXECUTE", v, sizeof v) && v[0] == '1';
    printf("xstest --defer%s\n", drain ? " (control: XL_TEXTURE_DEFER_DRAIN=1, expected to FAIL)" : "");
    SetEnvironmentVariableW(L"XL_TEXTURE_ORPHAN_FRAMES", L"0");   // no presents here
    // Check 1 needs a table served by a copy (the bind ring's snapshot keeps naming X after its slot went null): the
    // single heap with its ring. With the heap windows (default) X's table is bound directly and, as on the console,
    // reads the null view written after the bind (xstest --windows case 6); the ring's lifetime rule is what this tests.
    if (!GetEnvironmentVariableA("XL_DESCRIPTOR_WINDOWS", nullptr, 0)) SetEnvironmentVariableA("XL_DESCRIPTOR_WINDOWS", "1");
    Gpu g{};
    const UINT kTitleEntries = 1245184, kX = 1200000, kN = 4300, kProbe = 8000;   // kX: beyond the host heap's own part
    if (gpu_make(g, kTitleEntries)) {
        return 2;
    }
    const Layout L = layout(64, 64);
    EXPECT(L.computer && L.bytes);
    if (!L.computer) {
        return 2;
    }
    const uint64_t step = (L.bytes + 65535) & ~65535ull;
    unsigned char* pool = (unsigned char*)XMemVirtualAlloc(nullptr, ((kN + 2) * step + M - 1) & ~(M - 1), 0x20003000, 0x183, 0x22004);
    EXPECT(pool != nullptr);
    if (!pool) {
        return 2;
    }
    Sleep(300);
    auto show_all = [&]() {   // textures 0..kN-1 in slots 0..kN-1, X (id 4999) in slot kX
        const uint64_t made0 = counter("textures_made");
        for (UINT k = 0; k < kN; k++) {
            tiled(L, k + 1, pool + k * step);
            view(g, L, pool + k * step, k);
        }
        tiled(L, 4999, pool + kN * step);
        view(g, L, pool + kN * step, kX);
        return wait_counter("textures_made", made0 + kN + 1, 60000) && wait_counter("textures_queued", 0, 60000, true);
    };
    auto end_all = [&]() {   // every slot written over, every texture's bytes written: they end (D24.5)
        for (UINT k = 0; k < kN; k++) {
            null_view(g, k);
            xl_mem_wrote(pool + k * step, L.bytes);
        }
        null_view(g, kX);
        xl_mem_wrote(pool + kN * step, L.bytes);
    };

    // 1.
    EXPECT(show_all());
    EXPECT(until_exact(g, {kX}, {4999}, 5000) == 0);   // (X is uploaded and shown; this list is executed)
    const uint64_t live0 = counter("textures_live"), drains0 = counter("texture_deferred_drains");
    memset(g.out, 0, 16);
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    ID3D12DescriptorHeap* heaps[1] = {g.heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(g.pipeline);
    g.list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)g.out);
    g.list->SetComputeRootDescriptorTable(1, {g.heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)kX * g.stride});
    g.list->Dispatch(64, 1, 1);
    // (recorded, not closed, not executed: the recording is pending)
    const uint64_t pending = counter("recordings_pending");
    end_all();
    const bool went = wait_counter("textures_live", live0 - (kN + 1), 20000, true);
    Sleep(1500);   // longer than the second after which entries go without a present
    const uint64_t waiting = counter("texture_deferred"), live1 = counter("textures_live");
    const bool kept = waiting >= kN + 1;
    printf("1. %u textures ended under a pending recording (pending %llu): live %llu -> %llu, host textures waiting to be "
           "freed %llu, drains %llu\n", kN + 1, pending, live0, live1, waiting, counter("texture_deferred_drains") - drains0);
    EXPECT(pending == 1);
    EXPECT(went);
    EXPECT(kept);
    EXPECT(counter("texture_deferred_drains") == drains0);
    if (kept || execute_anyway) {
        const bool ran = run(g);
        Seen seen{};
        memcpy(&seen, g.out, 16);
        printf("   the recording executed: %s; it read id %u (X is 4999), %u texels wrong, %u x %u\n", ran ? "done" : "NOT DONE",
               seen.id, seen.bad, seen.w, seen.h);
        EXPECT(ran);
        EXPECT(seen.id == 4999 && seen.bad == 0 && seen.w == 64);
    } else {
        printf("   the recording is NOT executed: the host texture it names was freed (XL_TEST_DEFER_EXECUTE=1 executes it)\n");
        g.list->Close();
    }

    // 2.
    const bool freed = wait_counter("texture_deferred", 0, 6000, true);
    printf("2. with no recording pending: %llu waiting after at most 6 s without a present (freed by a retired frame or a "
           "point: %llu)\n", counter("texture_deferred"), counter("texture_deferred_freed"));
    EXPECT(freed);

    // 3.
    EXPECT(show_all());
    ID3D12Fence* hold = nullptr;
    HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&hold)));
    g.queue->Wait(hold, 1);
    g.queue->Signal(g.fence, ++g.value);   // behind the wait
    HANDLE signaller = CreateThread(nullptr, 0, [](void* f) -> DWORD {
        Sleep(1500);
        ((ID3D12Fence*)f)->Signal(1);
        return 0;
    }, hold, 0, nullptr);
    end_all();
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    double longest = 0;
    UINT calls = 0;
    for (const ULONGLONG until = GetTickCount64() + 1300; GetTickCount64() < until; calls++) {
        QueryPerformanceCounter(&a);
        view(g, L, pool + (kN + 1) * step, kProbe + calls % 64);   // a view call of the title (takes the texture lock)
        QueryPerformanceCounter(&b);
        const double ms = (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
        longest = ms > longest ? ms : longest;
        Sleep(5);
    }
    WaitForSingleObject(signaller, 5000);
    CloseHandle(signaller);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    const bool freed3 = wait_counter("texture_deferred", 0, 8000, true);
    printf("3. %u textures ended while the title's queue waited 1.5 s: %u view calls meanwhile, the longest %.1f ms; waiting "
           "after the queue went on %llu\n", kN + 1, calls, longest, counter("texture_deferred"));
    EXPECT(longest < 250.0);
    EXPECT(freed3);
    hold->Release();

    log_counters();
    const size_t findings = audit();
    printf("audit %zu\n", findings);
    EXPECT(findings == 0);
    printf("defer: %d checks, %d failed%s\n", g_checks, g_failed, drain ? " (control)" : "");
    return g_failed ? 3 : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// xstest --release: the host object of a resource the title released lives until no list can name it any more (the
// device removal while the world loads, 2026-11-30; xs_texture.cpp host_object_gone).
//   1. A committed render target is cleared by a list that is RECORDED and not executed yet; the title releases the
//      target (on the console the object names memory and nothing else: this is what the game does while the world
//      loads). The host object must not go at the call: it waits in the deferred list while the recording is pending;
//      the list is then executed and the host device is still there.
//   2. With no recording pending the host object goes by itself.
// Control XL_RESOURCE_RELEASE_NOW=1 (released at the call, as it was): check 1 fails and the list is NOT executed (the
// host's list names a destroyed object; XL_TEST_RELEASE_EXECUTE=1 executes it all the same, to see what the driver does).
int release_tests() {
    char v[8] = {};
    const bool now = GetEnvironmentVariableA("XL_RESOURCE_RELEASE_NOW", v, sizeof v) && v[0] == '1';
    const bool execute_anyway = GetEnvironmentVariableA("XL_TEST_RELEASE_EXECUTE", v, sizeof v) && v[0] == '1';
    printf("xstest --release%s\n", now ? " (control: XL_RESOURCE_RELEASE_NOW=1, expected to FAIL)" : "");
    Gpu g{};
    if (gpu_make(g, 64)) {
        return 2;
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = 256;
    td.Height = 256;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = td.Format;
    cv.Color[0] = 0.25f;
    cv.Color[1] = 0.5f;
    cv.Color[2] = 0.75f;
    cv.Color[3] = 1.0f;
    ID3D12Resource* target = nullptr;
    HR(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                         IID_GRAPHICS_PPV_ARGS(&target)));
    D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap* rtvs = nullptr;
    HR(g.device->CreateDescriptorHeap(&rd, IID_GRAPHICS_PPV_ARGS(&rtvs)));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateRenderTargetView(target, nullptr, rtv);

    // 1.
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    g.list->ClearRenderTargetView(rtv, cv.Color, 0, nullptr);
    const uint64_t deferred0 = counter("objects_deferred"), waiting0 = counter("texture_deferred");
    const ULONG left = target->Release();   // the title lets it go while its use is only recorded
    Sleep(1500);                            // longer than the second after which entries go without a present
    const uint64_t deferred1 = counter("objects_deferred"), waiting1 = counter("texture_deferred");
    const bool kept = deferred1 == deferred0 + 1 && waiting1 >= waiting0 + 1;
    printf("1. a target released under a pending recording (references left %lu, recordings pending %llu): host objects "
           "deferred %llu -> %llu, waiting to be freed %llu -> %llu\n", left, counter("recordings_pending"), deferred0,
           deferred1, waiting0, waiting1);
    EXPECT(left == 0);
    EXPECT(kept);
    if (kept || execute_anyway) {
        const bool ran = run(g);
        const HRESULT reason = g.device->GetDeviceRemovedReason();
        printf("   the recording executed: %s; the host device's removed reason %#lx\n", ran ? "done" : "NOT DONE", reason);
        EXPECT(ran);
        EXPECT(reason == S_OK);
    } else {
        printf("   the recording is NOT executed: the host object it names was released (XL_TEST_RELEASE_EXECUTE=1 executes it)\n");
        g.list->Close();
    }

    // 2.
    const bool freed = wait_counter("texture_deferred", waiting0, 6000, true);
    printf("2. with no recording pending: %llu waiting after at most 6 s without a present\n", counter("texture_deferred"));
    EXPECT(freed);
    rtvs->Release();

    log_counters();
    const size_t findings = audit();
    printf("audit %zu\n", findings);
    EXPECT(findings == 0);
    printf("release: %d checks, %d failed%s\n", g_checks, g_failed, now ? " (control)" : "");
    return g_failed ? 3 : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// xstest --queues and --owner: what the device removal while the world loads is NOT (README, branch removal2). Probes of
// the host driver's behaviour with several queues; they pass on NVIDIA 32.0.16.2114 and are not part of build.cmd.
// --queues: a list executed on queue A (held by a wait), reset with another allocator and executed on queue B; then 200
//   rounds of four lists over three compute queues with one queue held: every dispatch runs, the device stays.
// --owner [clear-copy | uav | uavtex]: the direct queue held by a wait with work pending while a compute queue's list
//   copies the target the direct queue cleared / turns a texture back into a shader resource / writes a texture through
//   unordered access. With XL_D3D_PROBE=1 XL_D3D_PROBE_NV=<n> the driver's own check of each submission is logged.
int queues_tests() {
    char v[8] = {};
    const bool off = false;
    (void)v;
    printf("xstest --queues\n");
    Gpu g{};
    if (gpu_make(g, 64)) {
        return 2;
    }
    null_view(g, 0);
    ID3D12CommandQueue* q[3]{};
    ID3D12CommandAllocator* a[8]{};
    ID3D12GraphicsCommandList* l[4]{};
    ID3D12Fence* done[3]{};
    UINT64 done_value[3]{};
    for (int i = 0; i < 3; i++) {
        D3D12XBOX_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        qd.EngineOrPipeIndex = (UINT)(i + 1);
        HR(g.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&q[i])));
        HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&done[i])));
    }
    for (int i = 0; i < 8; i++) {
        HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_GRAPHICS_PPV_ARGS(&a[i])));
    }
    for (int i = 0; i < 4; i++) {
        D3D12XBOX_COMMAND_LIST_DESC ld{};
        ld.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        HR(g.device->CreateCommandListX(&ld, a[i], nullptr, IID_GRAPHICS_PPV_ARGS(&l[i])));
        l[i]->Close();
    }
    // One dispatch that writes [id 0 (a null view), bad, w, h] at g.out + 16 * slot: "0 0 0 0" where it ran (the bytes are
    // 0xEE before).
    auto record = [&](ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator, UINT slot) {
        list->Reset(allocator, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {g.heap};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(g.signature);
        list->SetPipelineState(g.pipeline);
        list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(g.out + 16 * slot));
        list->SetComputeRootDescriptorTable(1, g.heap->GetGPUDescriptorHandleForHeapStart());
        list->Dispatch(1, 1, 1);
        list->Close();
    };
    auto execute = [&](int queue, ID3D12GraphicsCommandList* list) {
        ID3D12CommandList* lists[1] = {list};
        q[queue]->ExecuteCommandLists(1, lists);
        q[queue]->Signal(done[queue], ++done_value[queue]);
    };
    auto finished = [&](int queue, DWORD ms) {
        if (done[queue]->GetCompletedValue() < done_value[queue]) {
            done[queue]->SetEventOnCompletion(done_value[queue], g.event);
            WaitForSingleObject(g.event, ms);
        }
        return done[queue]->GetCompletedValue() >= done_value[queue];
    };
    auto ran = [&](UINT slot) {
        const uint32_t* w = (const uint32_t*)(g.out + 16 * slot);
        return w[0] == 0 && w[2] == 0 && w[3] == 0;
    };

    // 1.
    memset(g.out, 0xEE, 64 * 16);
    ID3D12Fence* hold = nullptr;
    HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&hold)));
    q[0]->Wait(hold, 1);
    record(l[0], a[0], 0);
    execute(0, l[0]);            // pending behind the wait
    record(l[0], a[1], 1);       // the same list, another allocator
    execute(1, l[0]);            // on another queue while the first execution has not run
    const HRESULT reason1 = g.device->GetDeviceRemovedReason();
    const bool second = finished(1, 5000);
    hold->Signal(1);
    const bool first = finished(0, 5000);
    const HRESULT reason1b = g.device->GetDeviceRemovedReason();
    printf("1. a list executed on queue A (held by a wait), reset and executed on queue B: the host device's removed reason "
           "%#lx after the second execution, %#lx at the end; B's dispatch %s (mark %s), A's %s (mark %s)\n", reason1, reason1b,
           second ? "done" : "NOT DONE", ran(1) ? "there" : "MISSING", first ? "done" : "NOT DONE", ran(0) ? "there" : "MISSING");
    EXPECT(reason1 == S_OK && reason1b == S_OK);
    EXPECT(second && first);
    EXPECT(ran(0) && ran(1));
    hold->Release();
    if (reason1 != S_OK || reason1b != S_OK) {
        printf("queues: %d checks, %d failed%s (the host device is gone: the rest is left out)\n", g_checks, g_failed,
               off ? " (control)" : "");
        return 3;
    }

    // 2. 200 rounds: lists 0..3 in rotation over queues 0..2, queue (round % 3) held by a wait of its own during the round.
    UINT missing = 0, unfinished = 0;
    for (UINT round = 0; round < 200; round++) {
        memset(g.out, 0xEE, 4 * 16);
        ID3D12Fence* h = nullptr;
        HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&h)));
        const int held = (int)(round % 3);
        q[held]->Wait(h, 1);
        for (UINT k = 0; k < 4; k++) {
            record(l[(round + k) % 4], a[(round * 4 + k) % 8], k);
            execute((int)((round + k) % 3), l[(round + k) % 4]);
        }
        h->Signal(1);
        for (int i = 0; i < 3; i++) {
            unfinished += !finished(i, 5000);
        }
        for (UINT k = 0; k < 4; k++) {
            missing += !ran(k);
        }
        h->Release();
        if (g.device->GetDeviceRemovedReason() != S_OK) {
            break;
        }
    }
    const HRESULT reason2 = g.device->GetDeviceRemovedReason();
    printf("2. 200 rounds of four lists over three compute queues, one queue held in each round: dispatches missing %u, "
           "queues that did not finish %u, the host device's removed reason %#lx\n",
           missing, unfinished, reason2);
    EXPECT(missing == 0 && unfinished == 0);
    EXPECT(reason2 == S_OK);

    printf("queues: %d checks, %d failed%s\n", g_checks, g_failed, off ? " (control)" : "");
    return g_failed ? 3 : 0;
}

// ---------------------------------------------------------------------------------------------------------------
int owner_tests(const char* variant) {
    printf("xstest --owner %s\n", variant);
    Gpu g{};
    if (gpu_make(g, 64)) {
        return 2;
    }
    D3D12XBOX_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    qd.EngineOrPipeIndex = 1;
    ID3D12CommandQueue* cq = nullptr;
    HR(g.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&cq)));
    ID3D12CommandAllocator* ca = nullptr;
    HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_GRAPHICS_PPV_ARGS(&ca)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ID3D12GraphicsCommandList* cl = nullptr;
    HR(g.device->CreateCommandListX(&ld, ca, nullptr, IID_GRAPHICS_PPV_ARGS(&cl)));
    cl->Close();
    ID3D12Fence* cdone = nullptr;
    HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&cdone)));

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = 1024;
    td.Height = 1024;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = td.Format;
    cv.Color[0] = 0.25f;
    ID3D12Resource *t = nullptr, *t2 = nullptr;
    HR(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, &cv, IID_GRAPHICS_PPV_ARGS(&t)));
    td.Flags = D3D12_RESOURCE_FLAG_NONE;
    HR(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_GRAPHICS_PPV_ARGS(&t2)));
    D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap* rtvs = nullptr;
    HR(g.device->CreateDescriptorHeap(&rd, IID_GRAPHICS_PPV_ARGS(&rtvs)));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateRenderTargetView(t, nullptr, rtv);
    auto barrier = [](ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        list->ResourceBarrier(1, &b);
    };

    if (!strcmp(variant, "uavtex")) {
        // A compute queue's list writes a texture through unordered access (a table with one UAV) while the direct
        // queue is held by a wait with work of its own pending.
        td.Width = td.Height = 256;
        td.Format = DXGI_FORMAT_R32_UINT;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        ID3D12Resource* u = nullptr;
        HR(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, read, nullptr, IID_GRAPHICS_PPV_ARGS(&u)));
        D3D12_DESCRIPTOR_RANGE1 range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
        D3D12_ROOT_PARAMETER1 rp[1]{};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[0].DescriptorTable = {1, &range};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsd{};
        rsd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rsd.Desc_1_1.NumParameters = 1;
        rsd.Desc_1_1.pParameters = rp;
        ID3DBlob *blob = nullptr, *errors = nullptr;
        HR(D3D12SerializeVersionedRootSignature(&rsd, &blob, &errors));
        ID3D12RootSignature* rs = nullptr;
        HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = rs;
        cd.CS = {xstest_lost_tex, sizeof xstest_lost_tex};
        ID3D12PipelineState* kernel = nullptr;
        HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&kernel)));
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_UINT;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g.device->CreateUnorderedAccessView(u, nullptr, &ud, cpu_slot(g, 5));
        int n = 0;
        HRESULT r = S_OK;
        for (; n < 20 && r == S_OK; n++) {
            ID3D12Fence* hold = nullptr;
            HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&hold)));
            g.queue->Wait(hold, 1);
            g.allocator->Reset();
            g.list->Reset(g.allocator, nullptr);
            barrier(g.list, t, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
            g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            g.list->ClearRenderTargetView(rtv, cv.Color, 0, nullptr);
            barrier(g.list, t, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
            g.list->Close();
            ID3D12CommandList* lists[1] = {g.list};
            g.queue->ExecuteCommandLists(1, lists);
            g.queue->Signal(g.fence, ++g.value);
            ca->Reset();
            cl->Reset(ca, nullptr);
            barrier(cl, u, read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ID3D12DescriptorHeap* heaps[1] = {g.heap};
            cl->SetDescriptorHeaps(1, heaps);
            cl->SetComputeRootSignature(rs);
            cl->SetPipelineState(kernel);
            cl->SetComputeRootDescriptorTable(0, {g.heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)5 * g.stride});
            cl->Dispatch(8, 8, 1);
            barrier(cl, u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
            cl->Close();
            ID3D12CommandList* clists[1] = {cl};
            cq->ExecuteCommandLists(1, clists);
            cq->Signal(cdone, (UINT64)n + 1);
            r = g.device->GetDeviceRemovedReason();
            hold->Signal(1);
            if (cdone->GetCompletedValue() < (UINT64)n + 1) {
                cdone->SetEventOnCompletion((UINT64)n + 1, g.event);
                WaitForSingleObject(g.event, 5000);
            }
            if (g.fence->GetCompletedValue() < g.value) {
                g.fence->SetEventOnCompletion(g.value, g.event);
                WaitForSingleObject(g.event, 5000);
            }
            hold->Release();
            if (r == S_OK) {
                r = g.device->GetDeviceRemovedReason();
            }
        }
        printf("%d rounds of: the direct queue held by a wait with a clear pending, a compute queue's list writes a texture "
               "through unordered access: the host device's removed reason %#lx\n", n, r);
        EXPECT(r == S_OK);
        printf("owner: %d checks, %d failed\n", g_checks, g_failed);
        return g_failed ? 3 : 0;
    }
    if (!strcmp(variant, "uav")) {
        // The game's shape: a texture the direct queue turns into an unordered-access target (its work pending behind a
        // wait), and a compute queue's list whose only content is the barrier back to a shader resource.
        td.Width = td.Height = 2048;
        td.Format = DXGI_FORMAT_R32_UINT;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        ID3D12Resource* u = nullptr;
        HR(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, read, nullptr, IID_GRAPHICS_PPV_ARGS(&u)));
        int n = 0;
        HRESULT r = S_OK;
        for (; n < 50 && r == S_OK; n++) {
            ID3D12Fence* hold = nullptr;
            HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&hold)));
            g.queue->Wait(hold, 1);
            g.allocator->Reset();
            g.list->Reset(g.allocator, nullptr);
            barrier(g.list, u, read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            g.list->Close();
            ID3D12CommandList* lists[1] = {g.list};
            g.queue->ExecuteCommandLists(1, lists);
            g.queue->Signal(g.fence, ++g.value);
            ca->Reset();
            cl->Reset(ca, nullptr);
            barrier(cl, u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            cl->Close();
            cq->Wait(g.fence, g.value);
            ID3D12CommandList* clists[1] = {cl};
            cq->ExecuteCommandLists(1, clists);
            cq->Signal(cdone, (UINT64)n + 1);
            r = g.device->GetDeviceRemovedReason();
            hold->Signal(1);
            if (cdone->GetCompletedValue() < (UINT64)n + 1) {
                cdone->SetEventOnCompletion((UINT64)n + 1, g.event);
                WaitForSingleObject(g.event, 5000);
            }
            hold->Release();
            // back for the next round (on the direct queue, done before the next round begins)
            g.allocator->Reset();
            g.list->Reset(g.allocator, nullptr);
            barrier(g.list, u, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, read);
            if (r == S_OK && !run(g)) {
                printf("the direct queue did not finish\n");
            }
            if (r == S_OK) {
                r = g.device->GetDeviceRemovedReason();
            }
        }
        printf("%d rounds of: the direct queue makes a texture an unordered-access target behind a wait, a compute queue's "
               "list turns it back into a shader resource: the host device's removed reason %#lx\n", n, r);
        EXPECT(r == S_OK);
        printf("owner: %d checks, %d failed\n", g_checks, g_failed);
        return g_failed ? 3 : 0;
    }
    int rounds = 0;
    HRESULT reason = S_OK;
    for (; rounds < 50 && reason == S_OK; rounds++) {
        // The direct queue: held by a wait, then T is cleared (its work stays pending).
        ID3D12Fence* hold = nullptr;
        HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&hold)));
        g.queue->Wait(hold, 1);
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        barrier(g.list, t, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        g.list->ClearRenderTargetView(rtv, cv.Color, 0, nullptr);
        barrier(g.list, t, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
        g.list->Close();
        ID3D12CommandList* lists[1] = {g.list};
        g.queue->ExecuteCommandLists(1, lists);
        g.queue->Signal(g.fence, ++g.value);
        // The compute queue: waits (on the GPU) for the direct queue's work, then copies T.
        ca->Reset();
        cl->Reset(ca, nullptr);
        barrier(cl, t, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyResource(t2, t);
        barrier(cl, t, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        cl->Close();
        cq->Wait(g.fence, g.value);
        ID3D12CommandList* clists[1] = {cl};
        cq->ExecuteCommandLists(1, clists);
        cq->Signal(cdone, (UINT64)rounds + 1);
        reason = g.device->GetDeviceRemovedReason();
        hold->Signal(1);
        if (cdone->GetCompletedValue() < (UINT64)rounds + 1) {
            cdone->SetEventOnCompletion((UINT64)rounds + 1, g.event);
            WaitForSingleObject(g.event, 5000);
        }
        hold->Release();
        if (reason == S_OK) {
            reason = g.device->GetDeviceRemovedReason();
        }
    }
    printf("%d rounds of: the direct queue clears a target behind a wait, a compute queue copies it: the host device's "
           "removed reason %#lx\n", rounds, reason);
    EXPECT(reason == S_OK);
    printf("owner: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 3 : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// xstest --records: texture record lifecycle, key canonicalisation, tombstone-free hash churn, live-following
// commit (interior and trailing 64 KiB chunk decommit), demotion/unmap/CPU-placed/remap reclamation, and bounded
// eviction. Control: XL_TEXTURE_RECORDS_OLD=1 must fail.
// ---------------------------------------------------------------------------------------------------------------
int records_tests() {
    wchar_t v[16]{};
    const bool old = GetEnvironmentVariableW(L"XL_TEXTURE_RECORDS_OLD", v, 16) && v[0] == L'1';
    if (!GetEnvironmentVariableW(L"XL_VRAM_TARGET_MB", v, 16)) {
        SetEnvironmentVariableW(L"XL_VRAM_TARGET_MB", L"1");
    }
    if (!GetEnvironmentVariableW(L"XL_TEXTURE_ORPHAN_MS", v, 16)) {
        SetEnvironmentVariableW(L"XL_TEXTURE_ORPHAN_MS", L"80");
    }
    printf("xstest --records%s\n", old ? " (control: XL_TEXTURE_RECORDS_OLD=1, expected to FAIL)" : "");

    Gpu g{};
    if (gpu_make(g, 8192)) {
        printf("SETUP FAILED: gpu_make\n");
        return 2;
    }
    const Layout S = layout(64, 64), M1 = layout(1024, 1024), A = layout(128, 64), B = layout(64, 128);
    if (!S.computer || !M1.computer || !A.computer || !B.computer) {
        printf("SETUP FAILED: xg_xs.dll layout computer unavailable\n");
        return 2;
    }
    ULONG_PTR pages[8]{}, npages = 8;
    if (!XMemAllocatePhysicalPages(MEM_64K_PAGES, &npages, pages) || npages != 8) {
        printf("SETUP FAILED: XMemAllocatePhysicalPages\n");
        return 2;
    }
    unsigned char* W = (unsigned char*)XMemVirtualAlloc(nullptr, 8 * 65536, 0x20402000, 0x27, 0x2004);
    unsigned char* U = (unsigned char*)XMemVirtualAlloc(nullptr, 128 * M, 0x20402000, 0x27, 0x2004);
    unsigned char* pool = (unsigned char*)XMemVirtualAlloc(nullptr, 20 * M, 0x20003000, 0x183, 0x22004);
    if (!W || !U || !pool || XMemMapPhysicalPages(W, 8, pages) != W) {
        printf("SETUP FAILED: XMemVirtualAlloc / XMemMapPhysicalPages\n");
        return 2;
    }

    // 1. Key canonicalisation: stack padding garbage, Alignment/non-layout Flags, and same-family
    //    resource->Format (R8_UNORM vs R8_UINT) on the same bytes take ONE record and ONE host texture.
    const uint64_t rec0 = counter("texture_records"), made0 = counter("textures_made");
    tiled(S, 101, W);
    for (UINT k = 0; k < 256; ++k) {
        D3D12_RESOURCE_DESC noisy;
        memset(&noisy, (int)(k ^ 0xA5u), sizeof noisy);   // distinct stack padding in [4..7] and [52..55] every call
        noisy.Dimension = S.desc.Dimension;
        noisy.Alignment = (k & 4) ? 65536ull : 0ull;
        noisy.Width = S.desc.Width;
        noisy.Height = S.desc.Height;
        noisy.DepthOrArraySize = S.desc.DepthOrArraySize;
        noisy.MipLevels = S.desc.MipLevels;
        noisy.Format = (k & 1) ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8_UINT;
        noisy.SampleDesc.Count = 1;
        noisy.SampleDesc.Quality = 0;
        noisy.Layout = S.desc.Layout;
        noisy.Flags = (k & 2) ? D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        D3D12XBOX_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = (k & 1) ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8_UINT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        sv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)W;
        g.device->CreatePlacedRawShaderResourceViewX(&noisy, &sv, cpu_slot(g, (k & 1) ? 0u : 1u));
    }
    EXPECT(until_exact(g, {0}, {101}, 5000, false) == 0);
    EXPECT(until_exact(g, {1}, {101}, 5000, true) == 0);
    const uint64_t rec1 = counter("texture_records"), made1 = counter("textures_made");
    printf("1. 256 views with noisy padding/flags/family formats: records +%llu, host textures made +%llu\n",
           rec1 - rec0, made1 - made0);
    EXPECT(rec1 - rec0 == 1);
    EXPECT(made1 - made0 == 1);

    // 2. 300,000 transient waiting views (> 2 * kMax = 262,144 distinct keys) across 16 rotating slots, followed
    //    by a real mapped texture and an unmap while its ring descriptor is still present: zero hash exhaustion,
    //    new texture renders exact, records return to the 1 live texture from check 1.
    for (UINT k = 0; k < 300000; ++k) {
        view(g, S, U + (size_t)k * 256, 16 + (k & 15));
    }
    for (UINT s = 16; s < 32; ++s) {
        null_view(g, s);
    }
    unsigned char* U_real = U + 80 * M;
    if (XMemMapPhysicalPages(U_real, 1, &pages[1]) != U_real) {
        printf("SETUP FAILED: XMemMapPhysicalPages(U_real)\n");
        return 2;
    }
    tiled(S, 202, U_real);
    view(g, S, U_real, 16);
    const size_t w2 = until_exact(g, {16}, {202}, 3000);
    EXPECT(w2 == 0);
    EXPECT(counter("texture_hash_exhausted") == 0);
    XMemMapPhysicalPages(U_real, 1, nullptr);   // XL_MEM_UNMAPPED drops host texture, nulls slot 16, and frees record
    EXPECT(wait_counter("texture_records", 1, 2000, true));
    null_view(g, 16);
    printf("2. 300,000 transient waiting views + mapped/unmapped texture: real view %s, hash exhausted %llu, "
           "records back to %llu\n",
           w2 ? "WRONG" : "exact", counter("texture_hash_exhausted"), counter("texture_records"));

    // 3. Peak-to-live committed memory (including interior chunk decommit while high-index records stay live) and
    //    demotion record reclamation with restore telemetry intact.
    const uint64_t rmax = counter("texture_records_max");
    for (UINT k = 0; k < 7500; ++k) {
        view(g, S, U + (size_t)k * 4096, 200 + k);
    }
    const uint64_t peak_bytes = counter("texture_records_committed_bytes");
    if (rmax >= 8192) {
        EXPECT(peak_bytes >= 2 * M);
    } else {
        EXPECT(counter("texture_records_evicted") >= 5000);
    }
    std::vector<UINT> up_slots;
    std::vector<uint32_t> up_ids;
    for (UINT i = 0; i < 16; ++i) {
        tiled(M1, 300 + i, pool + (size_t)i * M1.bytes);
        view(g, M1, pool + (size_t)i * M1.bytes, 32 + i);
        up_slots.push_back(32 + i);
        up_ids.push_back(300 + i);
    }
    EXPECT(until_exact(g, up_slots, up_ids, 15000) == 0);

    // Overwrite 7,490 lower waiting slots [200..7689], keeping 10 high-index records [7690..7699] live, and drop 12
    // of the 16 1 MiB textures so proactive VRAM trimming demotes them.
    for (UINT k = 0; k < 7490; ++k) {
        null_view(g, 200 + k);
    }
    for (UINT i = 0; i < 12; ++i) {
        null_view(g, 32 + i);
    }
    const uint64_t dem0 = counter("vram_target_demotions");
    for (const ULONGLONG until = GetTickCount64() + 5000;
         counter("vram_target_demotions") < dem0 + 8 && GetTickCount64() < until;) {
        g.queue->PresentX(0, nullptr, nullptr);
        Sleep(25);
    }
    EXPECT(counter("vram_target_demotions") >= dem0 + 8);

    // Restore one demoted texture and check restore telemetry still increments without retaining demoted records.
    const uint64_t rest0 = counter("texture_restored");
    tiled(M1, 399, pool);
    xl_mem_wrote(pool, M1.bytes);
    view(g, M1, pool, 32);
    EXPECT(until_exact(g, {32, 44, 45, 46, 47}, {399, 312, 313, 314, 315}, 5000) == 0);
    EXPECT(counter("texture_restored") >= rest0 + 1);

    // Wait briefly for gc_slice to trim any hysteresis chunk: live records = 1 (check 1) + 5 (1 MiB) + 10 (high) = 16.
    for (int step = 0; step < 20; ++step) {
        g.queue->PresentX(0, nullptr, nullptr);
        Sleep(25);
    }
    const uint64_t live_after_3 = counter("texture_records");
    const uint64_t bytes_after_3 = counter("texture_records_committed_bytes");
    printf("3. peak -> live: records %llu (demoted %llu, restored +%llu), committed %llu KiB -> %llu KiB\n",
           live_after_3, counter("vram_target_demotions") - dem0, counter("texture_restored") - rest0,
           peak_bytes >> 10, bytes_after_3 >> 10);
    EXPECT(live_after_3 <= 24);
    EXPECT(bytes_after_3 <= 256 * 1024);
    for (UINT k = 7490; k < 7500; ++k) {
        null_view(g, 200 + k);
    }
    wait_counter("texture_records", 6, 500, true);

    // 4. Placed CPU-filled textures (kClsCpu) in a persistent pool: created, viewed, overwritten, Released -> swept.
    const uint64_t base_rec4 = counter("texture_records"), base_live4 = counter("textures_live");
    unsigned char* cpu_base = pool + 17 * M;
    std::vector<UINT> cpu_slots;
    std::vector<uint32_t> cpu_ids;
    for (UINT i = 0; i < 64; ++i) {
        unsigned char* at = cpu_base + (size_t)i * 4096;
        tiled(S, 500 + i, at);
        ID3D12Resource* r = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)at, &S.desc,
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                           IID_GRAPHICS_PPV_ARGS(&r)));
        g.device->CreateShaderResourceView(r, nullptr, cpu_slot(g, 100 + i));
        r->Release();   // console titles release placed resource wrappers once descriptors are written
        cpu_slots.push_back(100 + i);
        cpu_ids.push_back(500 + i);
    }
    EXPECT(until_exact(g, cpu_slots, cpu_ids, 5000) == 0);
    for (UINT i = 0; i < 64; ++i) {
        null_view(g, 100 + i);
    }
    EXPECT(wait_counter("texture_records", base_rec4, 3000, true));
    EXPECT(wait_counter("textures_live", base_live4, 3000, true));
    printf("4. 64 placed CPU textures released in a live pool: records %llu (was %llu), host live %llu (was %llu)\n",
           counter("texture_records"), base_rec4, counter("textures_live"), base_live4);

    // 5. Supersede on unnoded pool writes (XL_MEM_WRITTEN) and virtual-page remaps (XMemMapPhysicalPages) when the
    //    old layout's descriptor slot stays untouched in the ring.
    const uint64_t sup0 = counter("texture_superseded");
    unsigned char* pool_sup = pool + 18 * M;
    tiled(A, 701, pool_sup);
    view(g, A, pool_sup, 70);
    EXPECT(until_exact(g, {70}, {701}, 5000) == 0);
    tiled(B, 702, pool_sup);
    xl_mem_wrote(pool_sup, B.bytes);
    view(g, B, pool_sup, 71);   // slot 70 intentionally left as a stale ring descriptor!
    EXPECT(until_exact(g, {71}, {702}, 5000) == 0);

    unsigned char* V_remap = U + 96 * M;
    if (XMemMapPhysicalPages(V_remap, 1, &pages[2]) != V_remap) {
        printf("SETUP FAILED: XMemMapPhysicalPages(V_remap, pages[2])\n");
        return 2;
    }
    tiled(A, 703, V_remap);
    view(g, A, V_remap, 72);
    EXPECT(until_exact(g, {72}, {703}, 5000) == 0);
    tiled(B, 704, W + 3 * 65536);   // physical page pages[3]
    if (XMemMapPhysicalPages(V_remap, 1, &pages[3]) != V_remap) {
        printf("SETUP FAILED: XMemMapPhysicalPages(V_remap, pages[3])\n");
        return 2;
    }
    view(g, B, V_remap, 73);   // slot 72 left untouched; remap replaced V_remap's virtual bytes!
    EXPECT(until_exact(g, {73}, {704}, 5000) == 0);
    EXPECT(wait_counter("texture_superseded", sup0 + 2, 2000));
    printf("5. pool-write + page-remap supersede: superseded +%llu\n", counter("texture_superseded") - sup0);

    // 6. Clean all remaining views and ranges -> 0 live records, 0 live host textures, 0 committed record bytes, audit 0.
    for (UINT s = 0; s < 80; ++s) {
        null_view(g, s);
    }
    XMemMapPhysicalPages(V_remap, 1, nullptr);
    XMemMapPhysicalPages(W, 8, nullptr);
    XMemFreePhysicalPages(8, pages);
    VirtualFree(W, 0, MEM_RELEASE);
    VirtualFree(U, 0, MEM_RELEASE);
    VirtualFree(pool, 0, MEM_RELEASE);
    for (int step = 0; step < 15; ++step) {
        g.queue->PresentX(0, nullptr, nullptr);
        Sleep(25);
    }
    if (auto settle = (void (*)())GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsMemSettle")) {
        settle();
    }
    EXPECT(wait_counter("texture_records", 0, 2000, true));
    EXPECT(wait_counter("textures_live", 0, 2000, true));
    EXPECT(wait_counter("texture_records_committed_bytes", 0, 2000, true));
    EXPECT(audit() == 0 && xl_mem_audit() == 0);
    printf("6. end state: records %llu, host live %llu, committed %llu bytes, audit %zu / %zu\n",
           counter("texture_records"), counter("textures_live"), counter("texture_records_committed_bytes"),
           audit(), xl_mem_audit());

    S.computer->Release();
    M1.computer->Release();
    A.computer->Release();
    B.computer->Release();
    log_counters();
    printf("xstest --records: %d checks, %d failed%s\n", g_checks, g_failed, old ? " (control)" : "");
    return g_failed ? 1 : 0;
}
