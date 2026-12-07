// xstest --cpu-watch and xstest --cpu-video: X4 steps C1 and C2 (docs\unified-memory-design.md 15.6): textures the
// title's CPU writes after their upload.
//
// --cpu-watch (C1: chains, arm before every read, end on drop / release; checks by counters and read-back):
//   1. a CPU write through the title's view after the upload: exactly one re-upload, bytes exact;
//   2. two records over one page (the same pages at two GPU addresses): both re-uploaded;
//   3. a record in a pinned pool (private memory, no pages): counted unwatchable, no protect call;
//   4. the sweep (a record no descriptor shows any more) and a range release (RELEASING) end the nodes: page nodes and
//      xmem's counted pages back at their baseline;
//   5. 10,000 cycles of create / view / CPU write / slot reuse (records swept), a read every 100: every row back, the
//      ledger audit 0, page nodes 0, xmem's counted pages 0.
// --cpu-video [frames] [double|single|straddle|stall|target] (C2: the sync thread, tickets, ordering, D21's bound):
//   three placed R8 planes x 2 sets as the title makes them (pages, a CPU view, CopyPageMappingsBatchX into an ALIAS
//   reservation; the luma plane 3840 x 2160 over 127 pages as the title maps it: 127.5 pages of console layout, the
//   rest read as zeros), a writer thread fills the set of frame f with its value before each submission, a YCbCr pass
//   samples 64 x 64 points of every plane, the result is read back and every sample must be the value of ITS frame
//   (0 stale, 0 torn). Reports faults, entries, tickets, GPU waits, bytes synced and the sync latency per frame.
//   double: the default (set f & 1); single: one set rewritten each frame; straddle: the writer is still writing while
//   the frame is submitted (only convergence is checked: exact once it stops; dirty_during_read > 0); stall:
//   XL_SYNC_TEST_STALL_MS=160 (1.6 x XL_SYNC_WAIT_MS): the first round sleeps, the ticket is forced from the CPU once, no hang, the frames after
//   it exact; target: CPU writes under a render target's pages: no fault, no arm.
//   The control: XL_TEXTURE_WATCH=0 must FAIL the double variant (build.cmd runs it).
#include <d3d12_xs.h>
#include <xmem.h>
#include <xg_xs.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "xl_mem.h"
#include "xs_test.h"
#include "xstest_cpu_cs.h"
#include "xstest_video_cs.h"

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
const size_t P = 65536;

uint64_t counter(const char* name) {
    static decltype(&XsTestCounter) fn =
        (decltype(fn))GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    return fn ? fn(name) : ~0ull;
}
size_t ledger_audit() {
    typedef size_t (*CountFn)();
    CountFn audit = (CountFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsMemAudit");
    return audit ? audit() : ~(size_t)0;
}
xl_mem_watch_stats wstats() {
    xl_mem_watch_stats s{};
    xl_mem_get_watch_stats(&s);
    return s;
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
    ID3D12PipelineState* one;     // one R8 plane, 512 x 512 texels (xstest_cpu.hlsl)
    ID3D12PipelineState* three;   // three planes, 64 x 64 samples each (xstest_video.hlsl)
    ID3D12DescriptorHeap* heap;
    UINT stride;
    unsigned char* out;           // a SHARED_CACHED pool: the kernels' results
    D3D12_CPU_DESCRIPTOR_HANDLE slot(UINT k) const {
        return {heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)k * stride};
    }
};

int make_gpu(Gpu& g) {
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
    D3D12_DESCRIPTOR_RANGE1 srv_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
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
    cd.CS = {xstest_cpu_cs, sizeof xstest_cpu_cs};
    HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&g.one)));
    cd.CS = {xstest_video_cs, sizeof xstest_video_cs};
    HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&g.three)));
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    HR(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&g.heap)));
    g.stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g.out = (unsigned char*)XMemVirtualAlloc(nullptr, 4 * M, 0x20003000, 0x183, 0x22004);
    if (!g.out) {
        return 2;
    }
    Sleep(300);   // the result pool's heap is opened on the module's worker
    return 0;
}
bool run(Gpu& g, ID3D12PipelineState* pso, UINT slot, UINT groups) {
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    ID3D12DescriptorHeap* heaps[1] = {g.heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(pso);
    g.list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)g.out);
    g.list->SetComputeRootDescriptorTable(1, {g.heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)slot * g.stride});
    g.list->Dispatch(groups, 1, 1);
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    return g.fence->GetCompletedValue() >= g.value;
}

// --- --cpu-watch -------------------------------------------------------------------------------------------------
const UINT kSide = 512;
const size_t kBytes = (size_t)kSide * kSide;
std::vector<unsigned char> pattern(unsigned seed) {
    std::vector<unsigned char> p(kBytes);
    for (size_t i = 0; i < kBytes; i++) {
        p[i] = (unsigned char)(((i * 2654435761u) >> 13) ^ seed ^ (i >> 9));
    }
    return p;
}
size_t read_until(Gpu& g, UINT slot, const std::vector<unsigned char>& want, DWORD ms) {
    size_t wrong = kBytes;
    for (const ULONGLONG until = GetTickCount64() + ms;;) {
        memset(g.out, 0xEE, kBytes);
        if (!run(g, g.one, slot, (UINT)(kBytes / 4 / 64))) {
            return kBytes;
        }
        wrong = 0;
        for (size_t i = 0; i < kBytes; i++) {
            wrong += g.out[i] != want[i];
        }
        if (!wrong || GetTickCount64() >= until) {
            return wrong;
        }
        Sleep(10);
    }
}

}  // namespace

int cpu_pool_unmap_test() {
    SetEnvironmentVariableW(L"XL_WC_POOL_MIN_MB", L"1");
    Gpu g{};
    if (const int result = make_gpu(g)) {
        return result;
    }
    auto* pool = static_cast<unsigned char*>(XMemVirtualAlloc(nullptr, 4 * M, 0x20003000, 0x283, 0x2404));
    if (!pool) {
        puts("FAILED: no write-combined pool");
        return 2;
    }
    xl_mem_info info{};
    EXPECT(xl_mem_query(pool, &info) && info.cls == XL_MEM_CLASS_SHARED_WC && info.state == XL_MEM_AT_PRIVATE);
    printf("xstest --cpu-pool-unmap: pool in %s\n", (info.kind & XL_MEM_BAR) ? "VRAM" : "RAM");

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = desc.Height = kSide;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12XBOX_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR;
    ID3D12Resource* atlas = nullptr;
    HR(g.device->CreatePlacedResourceX(reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(pool), &desc,
                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_GRAPHICS_PPV_ARGS(&atlas)));
    const std::vector<unsigned char> initial(kBytes, 0x11);
    std::vector<unsigned char> updated = initial;
    constexpr size_t offset = 64 * kSide;
    constexpr size_t extent = 48 * kSide;
    memset(updated.data() + offset, 0xe3, extent);
    memcpy(pool, initial.data(), initial.size());
    g.device->CreateShaderResourceView(atlas, nullptr, g.slot(0));
    EXPECT(read_until(g, 0, initial, 10000) == 0);

    const uint64_t notifications = counter("placed_cpu_unmaps");
    const uint64_t copies = counter("sync_records");
    void* data = nullptr;
    const D3D12_RANGE no_read{};
    HR(atlas->Map(0, &no_read, &data));
    EXPECT(data == pool);
    memcpy(static_cast<unsigned char*>(data) + offset, updated.data() + offset, extent);
    const D3D12_RANGE written{offset, offset + extent};
    atlas->Unmap(0, &written);

    const bool complete = run(g, g.one, 0, (UINT)(kBytes / 4 / 64));
    size_t wrong = 0;
    for (size_t i = 0; i < kBytes; ++i) {
        wrong += g.out[i] != updated[i];
    }
    printf("first submission after Unmap: %zu of %zu texels differ, %llu writes seen, %llu ordered copies\n",
           wrong, kBytes, counter("placed_cpu_unmaps") - notifications, counter("sync_records") - copies);
    EXPECT(complete && wrong == 0);
    EXPECT(counter("placed_cpu_unmaps") - notifications == 1);
    EXPECT(counter("sync_records") - copies == 1);
    HR(atlas->Map(0, &no_read, &data));
    atlas->Unmap(0, &no_read);
    EXPECT(run(g, g.one, 0, (UINT)(kBytes / 4 / 64)));
    EXPECT(counter("placed_cpu_unmaps") - notifications == 1);
    EXPECT(counter("sync_records") - copies == 1);
    atlas->Release();
    EXPECT(VirtualFree(pool, 0, MEM_RELEASE));
    EXPECT(VirtualFree(g.out, 0, MEM_RELEASE));
    CloseHandle(g.event);
    printf("xstest --cpu-pool-unmap: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}

int cpu_watch_tests() {
    SetEnvironmentVariableW(L"XL_TEXTURE_ORPHAN_FRAMES", L"0");   // the sweep ends a record at once when no slot shows it
    printf("xstest --cpu-watch (X4 C1)\n");
    Gpu g{};
    if (int r = make_gpu(g)) {
        return r;
    }
    // 16 physical pages: a CPU view W (PAGED_SHARED: where the title's CPU writes) and the GPU's page-mapping copies at A.
    ULONG_PTR pages[16], got = 16;
    EXPECT(XMemAllocatePhysicalPages(MEM_64K_PAGES, &got, pages) && got == 16);
    unsigned char* W = (unsigned char*)XMemVirtualAlloc(nullptr, 16 * M, 0x20402000, 0x27, 0x2004);
    unsigned char* A = (unsigned char*)XMemVirtualAlloc(nullptr, 64 * M, 0x20402000, 0x3, 0x801);
    if (!W || !A || got != 16) {
        return 2;
    }
    EXPECT(XMemMapPhysicalPages(W, 16, pages) == W);
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = kSide;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    typedef HRESULT(__cdecl * CreateFn)(const XG_RESOURCE_DESC*, XGTextureAddressComputer**);
    HMODULE xg = LoadLibraryW(L"xg_xs.dll");
    CreateFn create = xg ? (CreateFn)GetProcAddress(xg, "XGCreateTextureComputer") : nullptr;
    XGTextureAddressComputer* computer = nullptr;
    XG_RESOURCE_DESC xd;
    memcpy(&xd, &td, sizeof xd);
    if (!create || FAILED(create(&xd, &computer))) {
        printf("no layout library\n");
        return 2;
    }
    auto fill = [&](int first_page, const std::vector<unsigned char>& linear) {   // through the title's CPU view
        computer->CopyIntoSubresource(W + (size_t)first_page * P, 0, 0, linear.data(), kSide, (UINT)kBytes);
    };
    auto alias = [&](unsigned char* at, UINT first, UINT count) {
        D3D12XBOX_PAGE_MAPPING_RANGE range{D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, first, count};
        D3D12XBOX_PAGE_MAPPING_BATCH batch{(D3D12_GPU_VIRTUAL_ADDRESS)at, 1, &range};
        return SUCCEEDED(g.queue->CopyPageMappingsBatchX(1, &batch, (D3D12_GPU_VIRTUAL_ADDRESS)W, 16,
                                                         D3D12XBOX_PAGE_MAPPING_FLAG_NONE));
    };
    const uint64_t nodes0 = counter("page_nodes_live"), counted0 = wstats().pages_counted;

    // 1. Write after the upload.
    const std::vector<unsigned char> p1 = pattern(0x11), p2 = pattern(0x5A), p3 = pattern(0xC3), p4 = pattern(0x27);
    EXPECT(alias(A, 0, 4));
    fill(0, p1);
    ID3D12Resource* t1 = nullptr;
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)A, &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                       IID_GRAPHICS_PPV_ARGS(&t1)));
    g.device->CreateShaderResourceView(t1, nullptr, g.slot(0));
    size_t wrong = read_until(g, 0, p1, 10000);
    EXPECT(wrong == 0);
    Sleep(50);
    const xl_mem_watch_stats w0 = wstats();
    const uint64_t re0 = counter("cpu_reuploads"), up0 = counter("texture_uploads");
    fill(0, p2);   // the title's CPU: 4 pages, armed since the read: 4 faults, 4 entries
    wrong = read_until(g, 0, p2, 10000);
    Sleep(100);
    const xl_mem_watch_stats w1 = wstats();
    printf("1. CPU write after the upload: %zu of %zu texels differ; faults (hits) %llu, re-uploads for CPU writes %llu "
           "(worker uploads %llu); sync %s\n", wrong, kBytes, w1.hits - w0.hits, counter("cpu_reuploads") - re0,
           counter("texture_uploads") - up0, counter("sync_on") ? "on" : "off");
    EXPECT(wrong == 0);
    EXPECT(w1.hits - w0.hits == 4);
    EXPECT(counter("cpu_reuploads") - re0 == 1);

    // 2. Two records over one page: the same 4 pages also at A + 1 MiB.
    EXPECT(alias(A + M, 0, 4));
    ID3D12Resource* t2 = nullptr;
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + M), &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&t2)));
    g.device->CreateShaderResourceView(t2, nullptr, g.slot(1));
    wrong = read_until(g, 1, p2, 10000);
    EXPECT(wrong == 0);
    Sleep(50);
    const uint64_t re1 = counter("cpu_reuploads");
    fill(0, p3);
    const size_t wrong_a = read_until(g, 0, p3, 10000), wrong_b = read_until(g, 1, p3, 10000);
    printf("2. two records over the same pages: %zu / %zu texels differ; re-uploads %llu\n", wrong_a, wrong_b,
           counter("cpu_reuploads") - re1);
    EXPECT(wrong_a == 0 && wrong_b == 0);
    EXPECT(counter("cpu_reuploads") - re1 == 2);

    // 3. A record in a pinned pool (private memory): not watchable, no protect call.
    const uint64_t unw0 = counter("textures_unwatchable"), arms0 = wstats().arms;
    unsigned char* pool = (unsigned char*)XMemVirtualAlloc(nullptr, 4 * M, 0x20003000, 0x183, 0x22004);
    EXPECT(pool != nullptr);
    Sleep(300);
    computer->CopyIntoSubresource(pool, 0, 0, p4.data(), kSide, (UINT)kBytes);
    ID3D12Resource* t3 = nullptr;
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)pool, &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&t3)));
    g.device->CreateShaderResourceView(t3, nullptr, g.slot(2));
    wrong = read_until(g, 2, p4, 10000);
    printf("3. a texture in a pinned pool: %zu differ; unwatchable %llu, arms %llu\n", wrong,
           counter("textures_unwatchable") - unw0, wstats().arms - arms0);
    EXPECT(wrong == 0);
    EXPECT(counter("textures_unwatchable") - unw0 == 1);
    EXPECT(wstats().arms == arms0);

    // 4. The sweep and a range release end the nodes. The slots of 1 and 2 are written over (the title reuses them):
    //    a write over their pages ends both records (D24.5); the pool's range released ends 3 (it has none).
    const std::vector<unsigned char> none(kBytes, 0);
    g.device->CreateShaderResourceView(t3, nullptr, g.slot(0));
    g.device->CreateShaderResourceView(t3, nullptr, g.slot(1));
    // Section 16 D24.5 (branch onehome2): a record no slot shows keeps its texture until its bytes are written; the
    // title's streaming writes the pages under 1 and 2 (by number, as DirectStorage reports it): both end.
    {
        uintptr_t numbers[4] = {pages[0], pages[1], pages[2], pages[3]};
        xl_mem_pages_wrote(numbers, 4);
    }
    for (int i = 0; i < 40 && counter("page_nodes_live") != nodes0; i++) {
        Sleep(50);
    }
    const uint64_t nodes_after_sweep = counter("page_nodes_live");
    for (int i = 0; i < 40 && wstats().pages_counted != counted0; i++) {
        Sleep(50);
    }
    printf("4. after the sweep: page nodes %llu (baseline %llu), xmem's counted pages %llu (baseline %llu)\n",
           nodes_after_sweep, nodes0, wstats().pages_counted, counted0);
    EXPECT(nodes_after_sweep == nodes0);
    EXPECT(wstats().pages_counted == counted0);
    //    RELEASING: a record viewed and armed over A + 2 MiB, then the whole ALIAS range released.
    EXPECT(alias(A + 2 * M, 4, 4));
    fill(4, p1);
    ID3D12Resource* t4 = nullptr;
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 2 * M), &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&t4)));
    g.device->CreateShaderResourceView(t4, nullptr, g.slot(3));
    wrong = read_until(g, 3, p1, 10000);
    EXPECT(wrong == 0);
    const uint64_t nodes_viewed = counter("page_nodes_live");
    t1->Release();
    t2->Release();
    t4->Release();
    EXPECT(VirtualFree(A, 0, MEM_RELEASE));
    for (int i = 0; i < 40 && (counter("page_nodes_live") != nodes0 || wstats().pages_counted != counted0); i++) {
        Sleep(50);
    }
    printf("   a record armed (%llu nodes), then its range released: page nodes %llu, counted pages %llu\n", nodes_viewed,
           counter("page_nodes_live"), wstats().pages_counted);
    EXPECT(nodes_viewed == nodes0 + 4);
    EXPECT(counter("page_nodes_live") == nodes0 && wstats().pages_counted == counted0);

    // 5. 10,000 cycles: a texture of a new description over 4 of the pages, viewed in one of 8 slots (the slot's last
    //    record is swept), its pages written by the CPU; every 100th cycle the slot is read (uploads, tickets, rounds).
    A = (unsigned char*)XMemVirtualAlloc(nullptr, 64 * M, 0x20402000, 0x3, 0x801);
    EXPECT(A != nullptr);
    const uint64_t cycles_from = GetTickCount64();
    std::vector<ID3D12Resource*> made;
    for (int k = 0; A && k < 10000; k++) {
        const int at = k % 8;
        if (k < 8) {
            EXPECT(alias(A + at * M, 8 + (at & 1) * 4, 4));
        }
        D3D12_RESOURCE_DESC d = td;
        d.Height = 64 + 8 * (k % 56);   // distinct descriptions: a new record most cycles
        ID3D12Resource* r = nullptr;
        if (FAILED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + at * M), &d,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                   IID_GRAPHICS_PPV_ARGS(&r)))) {
            EXPECT(false);
            break;
        }
        g.device->CreateShaderResourceView(r, nullptr, g.slot(8 + at));
        memset(W + (size_t)(8 + (at & 1) * 4) * P + (k % 4) * P, k & 0xFF, 4096);   // the title's CPU writes a page
        if (k % 100 == 99) {
            run(g, g.one, 8 + at, (UINT)(kBytes / 4 / 64));
        }
        r->Release();
    }
    // Every slot written over by a view of the pinned pool's texture: the sweep ends the records; then the range goes.
    for (UINT s = 8; s < 16; s++) {
        g.device->CreateShaderResourceView(t3, nullptr, g.slot(s));
    }
    run(g, g.one, 8, (UINT)(kBytes / 4 / 64));
    for (int i = 0; i < 100 && counter("page_nodes_live") != nodes0; i++) {
        Sleep(50);
    }
    if (A) {
        EXPECT(VirtualFree(A, 0, MEM_RELEASE));
    }
    for (int i = 0; i < 60 && (counter("page_nodes_live") != nodes0 || wstats().pages_counted != counted0); i++) {
        Sleep(50);
    }
    const size_t findings = ledger_audit();
    printf("5. 10,000 create / view / write / reuse cycles in %.1f s: page nodes %llu (baseline %llu), counted pages %llu "
           "(baseline %llu), re-uploads for CPU writes %llu, sync rounds %llu, ledger audit %zu findings\n",
           (GetTickCount64() - cycles_from) / 1000.0, counter("page_nodes_live"), nodes0, wstats().pages_counted, counted0,
           counter("cpu_reuploads"), counter("sync_rounds"), findings);
    EXPECT(counter("page_nodes_live") == nodes0);
    EXPECT(wstats().pages_counted == counted0);
    EXPECT(findings == 0);
    t3->Release();
    VirtualFree(pool, 0, MEM_RELEASE);
    XMemMapPhysicalPages(W, 16, nullptr);
    XMemFreePhysicalPages(16, pages);
    computer->Release();
    printf("cpu-watch: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 3 : 0;
}

// --- --cpu-video -------------------------------------------------------------------------------------------------
namespace {
struct Plane {
    UINT w, h;
    UINT pages;           // mapped (the title's count)
    size_t offset;        // in a set's GPU addresses (A + set * 16 MiB + offset)
    UINT first_page;      // index of its first page in the set's pages
    XGTextureAddressComputer* computer;
    std::vector<unsigned char> missing;   // per 64 x 64 sample: 1 if the texel lies beyond the mapped pages (reads 0)
};
unsigned char value_of(int frame, int plane) { return (unsigned char)((frame * 37 + plane * 85 + 11) & 0xFF); }
}  // namespace

int cpu_video_tests(int frames, const char* mode) {
    const bool single = !strcmp(mode, "single"), straddle = !strcmp(mode, "straddle"), stall = !strcmp(mode, "stall"),
               target_mode = !strcmp(mode, "target"), pattern_mode = !strcmp(mode, "pattern");
    if (stall) {
        SetEnvironmentVariableW(L"XL_SYNC_TEST_STALL_MS", L"160");
    }
    char control[4] = {};
    const bool no_watch = GetEnvironmentVariableA("XL_TEXTURE_WATCH", control, sizeof control) && control[0] == '0';
    printf("xstest --cpu-video %d %s%s\n", frames, mode, no_watch ? " (control: XL_TEXTURE_WATCH=0, expected to FAIL)" : "");
    Gpu g{};
    if (int r = make_gpu(g)) {
        return r;
    }
    typedef HRESULT(__cdecl * CreateFn)(const XG_RESOURCE_DESC*, XGTextureAddressComputer**);
    HMODULE xg = LoadLibraryW(L"xg_xs.dll");
    CreateFn create = xg ? (CreateFn)GetProcAddress(xg, "XGCreateTextureComputer") : nullptr;
    if (!create) {
        return 2;
    }
    // The planes as the title makes them: Y 3840 x 2160 (the title maps 127 pages of its 127.5), Cb and Cr 1920 x 1080.
    Plane planes[3] = {{3840, 2160, 127, 0, 0, nullptr, {}}, {1920, 1080, 0, 9 * M, 0, nullptr, {}},
                       {1920, 1080, 0, 12 * M, 0, nullptr, {}}};
    UINT per_set = 0;
    for (Plane& p : planes) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = p.w;
        d.Height = p.h;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8_UNORM;
        d.SampleDesc.Count = 1;
        XG_RESOURCE_DESC x;
        memcpy(&x, &d, sizeof x);
        if (FAILED(create(&x, &p.computer))) {
            return 2;
        }
        const UINT64 size = p.computer->GetResourceSizeBytes();
        if (!p.pages) {
            p.pages = (UINT)((size + P - 1) / P);
        }
        p.first_page = per_set;
        per_set += p.pages;
        p.missing.assign(4096, 0);
        size_t n = 0;
        for (UINT gi = 0; gi < 4096; gi++) {
            const UINT x0 = (gi % 64) * (p.w - 1) / 63, y0 = (gi / 64) * (p.h - 1) / 63;
            p.missing[gi] = p.computer->GetTexelElementOffsetBytes(0, 0, x0, y0, 0, 0, nullptr) >= (UINT64)p.pages * P;
            n += p.missing[gi];
        }
        printf("plane %u x %u: %llu bytes in the console's layout (%.2f pages), %u pages mapped, %zu of 4096 samples beyond "
               "them (read as zeros)\n", p.w, p.h, size, size / (double)P, p.pages, n);
    }
    const UINT sets = single ? 1 : 2;
    const UINT total = per_set * sets;
    std::vector<ULONG_PTR> pages(total);
    ULONG_PTR got = total;
    EXPECT(XMemAllocatePhysicalPages(MEM_64K_PAGES, &got, pages.data()) && got == total);
    unsigned char* W = (unsigned char*)XMemVirtualAlloc(nullptr, 32 * M, 0x20402000, 0x27, 0x2004);
    unsigned char* A = (unsigned char*)XMemVirtualAlloc(nullptr, 32 * M, 0x20402000, 0x3, 0x801);
    if (!W || !A || got != total) {
        return 2;
    }
    EXPECT(XMemMapPhysicalPages(W, total, pages.data()) == W);   // the decoder's CPU view of every page
    // The GPU's view: one batch per set (three ranges), as the title's CopyPageMappingsBatchX.
    for (UINT s = 0; s < sets; s++) {
        D3D12XBOX_PAGE_MAPPING_RANGE ranges[3];
        D3D12XBOX_PAGE_MAPPING_BATCH batches[3];
        for (int p = 0; p < 3; p++) {
            ranges[p] = {D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, s * per_set + planes[p].first_page,
                         planes[p].pages};
            batches[p] = {(D3D12_GPU_VIRTUAL_ADDRESS)(A + s * 16 * M + planes[p].offset), 1, &ranges[p]};
        }
        EXPECT(SUCCEEDED(g.queue->CopyPageMappingsBatchX(3, batches, (D3D12_GPU_VIRTUAL_ADDRESS)W, total,
                                                         D3D12XBOX_PAGE_MAPPING_FLAG_NONE)));
    }
    auto plane_cpu = [&](UINT s, int p) { return W + ((size_t)s * per_set + planes[p].first_page) * P; };
    // pattern: every texel its own value, written in the console's layout by the layout library (the de-tiling of the
    // title's plane sizes is checked, not only the order); else one value per plane and frame.
    std::vector<unsigned char> linear(pattern_mode ? (size_t)3840 * 2160 : 0);
    auto texel_value = [&](int frame, int p, UINT x, UINT y) {
        return pattern_mode ? (unsigned char)((x * 3 + y * 5 + frame * 37 + p * 85) & 0xFF) : value_of(frame, p);
    };
    auto write_set = [&](UINT s, int frame) {   // the decoder: every byte of the three planes (their mapped pages)
        for (int p = 0; p < 3; p++) {
            if (!pattern_mode) {
                memset(plane_cpu(s, p), value_of(frame, p), (size_t)planes[p].pages * P);
                continue;
            }
            for (UINT y = 0; y < planes[p].h; y++) {
                for (UINT x = 0; x < planes[p].w; x++) {
                    linear[(size_t)y * planes[p].w + x] = texel_value(frame, p, x, y);
                }
            }
            // The layout library writes the whole console size: the luma's half page beyond its 127 lands in the first
            // page of Cb, which is written after it (the chroma planes fit their 32 pages).
            planes[p].computer->CopyIntoSubresource(plane_cpu(s, p), 0, 0, linear.data(), planes[p].w,
                                                    planes[p].w * planes[p].h);
        }
    };
    ID3D12Resource* res[2][3] = {};
    for (UINT s = 0; s < sets; s++) {
        write_set(s, s == 0 ? -2 : -1);
        for (int p = 0; p < 3; p++) {
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = planes[p].w;
            d.Height = planes[p].h;
            d.DepthOrArraySize = d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R8_UNORM;
            d.SampleDesc.Count = 1;
            HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + s * 16 * M + planes[p].offset), &d,
                                               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                               IID_GRAPHICS_PPV_ARGS(&res[s][p])));
            g.device->CreateShaderResourceView(res[s][p], nullptr, g.slot(s * 3 + p));
        }
    }
    const unsigned* got_words = (const unsigned*)g.out;
    auto check = [&](int frame, size_t* stale, size_t* torn) {
        size_t bad = 0, mixed = 0;
        for (int p = 0; p < 3; p++) {
            size_t here_bad = 0;
            for (UINT gi = 0; gi < 4096; gi++) {
                const UINT x0 = (gi % 64) * (planes[p].w - 1) / 63, y0 = (gi / 64) * (planes[p].h - 1) / 63;
                const unsigned want = planes[p].missing[gi] ? 0 : texel_value(frame, p, x0, y0);
                here_bad += got_words[p * 4096 + gi] != want;
            }
            bad += here_bad;
            mixed += here_bad && here_bad < 4096 - 64;   // some right, some wrong: torn
        }
        *stale = bad;
        *torn = mixed;
        return bad == 0;
    };
    // The first upload of each set (the worker's, unordered): wait until both show their first values.
    for (UINT s = 0; s < sets; s++) {
        bool ok = false;
        for (const ULONGLONG until = GetTickCount64() + 15000; !ok && GetTickCount64() < until;) {
            run(g, g.three, s * 3, 3 * 4096 / 64);
            size_t stale = 0, torn = 0;
            ok = check(s == 0 ? -2 : -1, &stale, &torn);
            if (!ok) {
                Sleep(20);
            }
        }
        EXPECT(ok);
    }
    // Render-target variant: a GPU-written texture over pages the CPU writes: nothing is armed, nothing faults.
    if (target_mode) {
        ULONG_PTR tp[4], tg = 4;
        EXPECT(XMemAllocatePhysicalPages(MEM_64K_PAGES, &tg, tp) && tg == 4);
        unsigned char* TW = (unsigned char*)XMemVirtualAlloc(nullptr, 4 * M, 0x20402000, 0x27, 0x2004);
        EXPECT(TW && XMemMapPhysicalPages(TW, 4, tp) == TW);
        D3D12XBOX_PAGE_MAPPING_RANGE range{D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, 0, 4};
        D3D12XBOX_PAGE_MAPPING_BATCH batch{(D3D12_GPU_VIRTUAL_ADDRESS)(A + 30 * M), 1, &range};
        EXPECT(SUCCEEDED(g.queue->CopyPageMappingsBatchX(1, &batch, (D3D12_GPU_VIRTUAL_ADDRESS)TW, 4,
                                                         D3D12XBOX_PAGE_MAPPING_FLAG_NONE)));
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = rd.Height = 512;
        rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ID3D12Resource* rt = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 30 * M), &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                           nullptr, IID_GRAPHICS_PPV_ARGS(&rt)));
        ID3D12DescriptorHeap* rtv = nullptr;
        D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        HR(g.device->CreateDescriptorHeap(&rhd, IID_GRAPHICS_PPV_ARGS(&rtv)));
        g.device->CreateRenderTargetView(rt, nullptr, rtv->GetCPUDescriptorHandleForHeapStart());
        const xl_mem_watch_stats before = wstats();
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        ID3D12Resource* view_of_rt = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 30 * M), &rd,
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                           IID_GRAPHICS_PPV_ARGS(&view_of_rt)));
        g.device->CreateShaderResourceView(view_of_rt, nullptr, g.slot(20));
        for (int i = 0; i < 20; i++) {
            memset(TW, i, 4 * P);
            run(g, g.one, 20, 1);
        }
        Sleep(200);
        const xl_mem_watch_stats after = wstats();
        printf("target: CPU writes under a render target's pages: faults %llu, arms %llu\n", after.hits - before.hits,
               after.arms - before.arms);
        EXPECT(after.hits == before.hits && after.arms == before.arms);
        view_of_rt->Release();
        rt->Release();
        rtv->Release();
        XMemMapPhysicalPages(TW, 4, nullptr);
        XMemFreePhysicalPages(4, tp);
        VirtualFree(TW, 0, MEM_RELEASE);
    }
    // The frames.
    std::atomic<int> writer_frame{-100};
    std::atomic<bool> writer_stop{false};
    std::thread writer;
    if (straddle) {
        // The decoder never stops while the frames are submitted: it rewrites the frame's set over and over.
        writer = std::thread([&] {
            while (!writer_stop.load()) {
                const int f = writer_frame.load();
                if (f >= 0) {
                    write_set(single ? 0 : (UINT)(f & 1), f);
                }
                Sleep(0);
            }
        });
    }
    const xl_mem_watch_stats w0 = wstats();
    const uint64_t dirty0 = counter("cpu_dirty_entries"), tickets0 = counter("sync_tickets"),
                   waits0 = counter("sync_gpu_waits"), bytes0 = counter("sync_bytes"), rounds0 = counter("sync_rounds"),
                   during0 = counter("dirty_during_read"), fallback0 = counter("sync_fallback"), forced0 = counter("sync_forced");
    size_t stale_frames = 0, torn_frames = 0, late_stall = 0;
    const ULONGLONG from = GetTickCount64();
    std::vector<double> frame_ms;
    for (int f = 0; f < frames; f++) {
        const UINT s = single ? 0 : (UINT)(f & 1);
        const uint64_t forced_before_frame = stall ? counter("sync_forced") : 0;
        LARGE_INTEGER t0, t1, fq;
        QueryPerformanceCounter(&t0);
        if (straddle) {
            writer_frame.store(f);
            Sleep(1);   // the writer is somewhere in the set when the frame is submitted
        } else {
            std::thread w([&] { write_set(s, f); });   // the decoder thread, done before the submission
            w.join();
        }
        if (!run(g, g.three, s * 3, 3 * 4096 / 64)) {
            printf("frame %d: the queue did not finish in 10 s\n", f);
            EXPECT(false);
            break;
        }
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&fq);
        frame_ms.push_back((t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart);
        if (straddle) {
            continue;
        }
        size_t stale = 0, torn = 0;
        if (!check(f, &stale, &torn)) {
            if (stall && counter("sync_forced") > forced_before_frame) {
                late_stall++;   // the watchdog released this frame before its upload
                continue;
            }
            stale_frames++;
            torn_frames += torn != 0;
            if (stale_frames <= 5) {
                printf("frame %d: %zu of %d samples wrong (%zu planes torn)\n", f, stale, 3 * 4096, torn);
            }
        }
    }
    if (straddle) {
        // Convergence: the writer stops after a last complete write of the last frame's set; the next frame is exact.
        writer_stop.store(true);
        writer.join();
        const int last = frames - 1;
        write_set(single ? 0 : (UINT)(last & 1), last);
        run(g, g.three, (single ? 0 : (UINT)(last & 1)) * 3, 3 * 4096 / 64);
        size_t stale = 0, torn = 0;
        bool ok = check(last, &stale, &torn);
        int after = 1;
        for (; !ok && after < 3; after++) {   // the round of a write that straddled the submission before repairs it
            run(g, g.three, (single ? 0 : (UINT)(last & 1)) * 3, 3 * 4096 / 64);
            ok = check(last, &stale, &torn);
        }
        printf("straddle: after the writer stopped: %s at submission %d (%zu samples wrong); written during their read "
               "%llu\n", ok ? "exact" : "NOT exact", after, stale, counter("dirty_during_read") - during0);
        EXPECT(ok);
        EXPECT(counter("dirty_during_read") - during0 > 0);
    }
    const double seconds = (GetTickCount64() - from) / 1000.0;
    const xl_mem_watch_stats w1 = wstats();
    const double n = frames ? (double)frames : 1.0;
    std::sort(frame_ms.begin(), frame_ms.end());
    const double p50 = frame_ms.empty() ? 0 : frame_ms[frame_ms.size() / 2],
                 p99 = frame_ms.empty() ? 0 : frame_ms[(frame_ms.size() - 1) * 99 / 100];
    printf("%d frames in %.1f s (%s): stale %zu, torn %zu%s; per frame: faults %.1f, CPU_DIRTY entries %.1f, arms %.1f, "
           "tickets %.2f, GPU waits %.2f, rounds %.2f, synced %.2f MiB; written during their read %llu, to the worker %llu, "
           "forced %llu; frame (write + submit + wait) p50 %.2f ms, p99 %.2f ms; sync latency p50 %.3f ms, p99 %.3f ms\n",
           frames, seconds, mode, stale_frames, torn_frames, stall ? " (watchdog-forced frames counted separately)" : "",
           (w1.hits - w0.hits) / n, (counter("cpu_dirty_entries") - dirty0) / n, (w1.arms - w0.arms) / n,
           (counter("sync_tickets") - tickets0) / n, (counter("sync_gpu_waits") - waits0) / n,
           (counter("sync_rounds") - rounds0) / n, (counter("sync_bytes") - bytes0) / 1048576.0 / n,
           counter("dirty_during_read") - during0, counter("sync_fallback") - fallback0, counter("sync_forced") - forced0, p50,
           p99, counter("sync_latency_p50_us") / 1000.0, counter("sync_latency_p99_us") / 1000.0);
    if (!straddle) {
        EXPECT(stale_frames == 0);
        EXPECT(torn_frames == 0);
    }
    if (stall) {
        printf("stall: stale frames with a forced ticket %zu, tickets forced from the CPU %llu\n", late_stall,
               counter("sync_forced") - forced0);
        // (at least the stalled ticket; since the watchdog thread (audit X4C #5) bounds every outstanding ticket from its
        // own ask, the frame submitted right after the force can be forced too when the round after the stall is slow
        // (an Idle-priority build): a few at most)
        EXPECT(counter("sync_forced") - forced0 >= 1 && counter("sync_forced") - forced0 <= 3);
    }
    for (UINT s = 0; s < sets; s++) {
        for (int p = 0; p < 3; p++) {
            res[s][p]->Release();
        }
    }
    for (Plane& p : planes) {
        p.computer->Release();
    }
    const size_t findings = ledger_audit();
    printf("ledger audit: %zu findings\n", findings);
    EXPECT(findings == 0);
    XMemMapPhysicalPages(W, total, nullptr);
    XMemFreePhysicalPages(total, pages.data());
    printf("cpu-video: %d checks, %d failed%s\n", g_checks, g_failed, no_watch ? " (control)" : "");
    return g_failed ? 3 : 0;
}

// --- --audit-x4c -------------------------------------------------------------------------------------------------
// Repro test of the audit of X4 C1/C2 (xl-scratch\audit-x4c\FINDINGS.md, findings 1 and 2). Every check states the
// CORRECT behaviour, so it fails until the findings are fixed; not part of build.cmd's runs. The window is a race: a
// run shows it in some of its trials (run it a few times; one failing trial is the finding).
//
// The upload worker records a texture's copy into its open list, executes that list only when its whole batch is
// filled, and publishes the batch's records after the GPU has run it. The sync thread shares the copy queue and
// executes its own list at once. A texture whose FIRST upload is in the worker's open batch and that the title's CPU
// writes before that batch is published is taken by a sync round (kDirty -> kSyncing):
//   finding 1: the worker's flush finds the record kSyncing and does not publish it, and the round never publishes:
//              the record's slots show a null view for good (texels read 0), whatever the title writes later;
//   finding 2: the round's copy (newer bytes) is executed before the worker's list (older bytes): the record ends
//              kCurrent with the older bytes and its pages armed; nothing repairs it until the next CPU write.
// The scene: a blocker texture keeps the worker busy while X (512 x 512 R8 over 4 mapped pages) and three 16 MiB
// ballast textures are viewed (one batch: X first). As soon as X's read was armed and done, the CPU rewrites X and the
// title submits a list (a ticket, a sync round). Afterwards X must show the bytes written LAST.
// Runs on main 35e6a01: the even trials show finding 2 every time (older bytes for good). Finding 1 needs the worker
// to publish while the round holds the record: with XL_SYNC_TEST_STALL_MS=300 in the environment (the first round
// sleeps before its signal) trial 0 ends with a null view for good; without it the odd trials hit it now and then.
int audit_x4c_tests() {
    printf("xstest --audit-x4c (audit of X4 C1/C2; every check states the correct behaviour)\n");
    Gpu g{};
    if (int r = make_gpu(g)) {
        return r;
    }
    const UINT kBig = 4096, kBigPages = 320, kBallast = 4;   // ballast 0 is the blocker
    const UINT total = 4 + kBallast * kBigPages;
    std::vector<ULONG_PTR> pages(total);
    ULONG_PTR got = total;
    EXPECT(XMemAllocatePhysicalPages(MEM_64K_PAGES, &got, pages.data()) && got == total);
    unsigned char* W = (unsigned char*)XMemVirtualAlloc(nullptr, 128 * M, 0x20402000, 0x27, 0x2004);
    if (!W || got != total) {
        return 2;
    }
    EXPECT(XMemMapPhysicalPages(W, total, pages.data()) == W);
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = kSide;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    D3D12_RESOURCE_DESC bd = td;
    bd.Width = bd.Height = kBig;
    typedef HRESULT(__cdecl * CreateFn)(const XG_RESOURCE_DESC*, XGTextureAddressComputer**);
    HMODULE xg = LoadLibraryW(L"xg_xs.dll");
    CreateFn create = xg ? (CreateFn)GetProcAddress(xg, "XGCreateTextureComputer") : nullptr;
    XGTextureAddressComputer* computer = nullptr;
    XG_RESOURCE_DESC xd;
    memcpy(&xd, &td, sizeof xd);
    if (!create || FAILED(create(&xd, &computer))) {
        printf("no layout library\n");
        return 2;
    }
    const std::vector<unsigned char> p1 = pattern(0x31), p2 = pattern(0x9C);
    // Both patterns in the console's layout, made once (the layout library needs ~16 ms for one: longer than the window).
    std::vector<unsigned char> tiled1(4 * P), tiled2(4 * P);
    computer->CopyIntoSubresource(tiled1.data(), 0, 0, p1.data(), kSide, (UINT)kBytes);
    computer->CopyIntoSubresource(tiled2.data(), 0, 0, p2.data(), kSide, (UINT)kBytes);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    int wrong_trials = 0, open_trials = 0, never_shown = 0, older = 0;
    const int kTrials = 8;
    for (int trial = 0; trial < kTrials; trial++) {
        unsigned char* A = (unsigned char*)XMemVirtualAlloc(nullptr, 256 * M, 0x20402000, 0x3, 0x801);
        if (!A) {
            EXPECT(A != nullptr);
            break;
        }
        auto alias = [&](unsigned char* at, UINT first, UINT count) {
            D3D12XBOX_PAGE_MAPPING_RANGE range{D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, first, count};
            D3D12XBOX_PAGE_MAPPING_BATCH batch{(D3D12_GPU_VIRTUAL_ADDRESS)at, 1, &range};
            return SUCCEEDED(g.queue->CopyPageMappingsBatchX(1, &batch, (D3D12_GPU_VIRTUAL_ADDRESS)W, total,
                                                             D3D12XBOX_PAGE_MAPPING_FLAG_NONE));
        };
        EXPECT(alias(A, 0, 4));
        memcpy(W, tiled1.data(), tiled1.size());   // X holds p1 before any view
        ID3D12Resource* x = nullptr;
        ID3D12Resource* ballast[kBallast] = {};
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)A, &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                           nullptr, IID_GRAPHICS_PPV_ARGS(&x)));
        for (UINT b = 0; b < kBallast; b++) {
            unsigned char* at = A + (size_t)(b + 1) * 32 * M;
            EXPECT(alias(at, 4 + b * kBigPages, kBigPages));
            HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)at, &bd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                               nullptr, IID_GRAPHICS_PPV_ARGS(&ballast[b])));
        }
        // The title's list, recorded now: the submission after the CPU write is one call.
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {g.heap};
        g.list->SetDescriptorHeaps(1, heaps);
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetPipelineState(g.one);
        g.list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)g.out);
        g.list->SetComputeRootDescriptorTable(1, {g.heap->GetGPUDescriptorHandleForHeapStart().ptr});
        g.list->Dispatch((UINT)(kBytes / 4 / 64), 1, 1);
        g.list->Close();
        ID3D12CommandList* lists[1] = {g.list};
        Sleep(20);   // the worker is asleep
        const xl_mem_watch_stats w0 = wstats();   // (outside the window: the statistics walk xmem's tables)
        const uint64_t reads0 = counter("watch_reads"), up0 = counter("texture_uploads"), re0 = counter("cpu_reuploads"),
                       rounds0 = counter("sync_rounds");
        // The blocker: once its read is armed the worker is inside its fill (16 MiB), then flushes it alone.
        g.device->CreateShaderResourceView(ballast[0], nullptr, g.slot(4));
        for (const ULONGLONG until = GetTickCount64() + 5000; counter("watch_reads") == reads0 && GetTickCount64() < until;) {
            YieldProcessor();
        }
        // One batch for the worker: X first, then 48 MiB of ballast (no flush before its end: 64 MiB of staging).
        g.device->CreateShaderResourceView(x, nullptr, g.slot(0));
        for (UINT b = 1; b < kBallast; b++) {
            g.device->CreateShaderResourceView(ballast[b], nullptr, g.slot(4 + b));
        }
        // Even trials (finding 2): right after X's fill (the second upload counted), the batch still open. Odd trials
        // (finding 1): after the batch's last fill (the fifth), while the worker executes it and waits for the GPU.
        const uint64_t after = trial & 1 ? 5 : 2;
        // X's upload is counted when its fill is done (the second of this trial): then the title's CPU writes X and
        // the title submits at once.
        for (const ULONGLONG until = GetTickCount64() + 5000; counter("texture_uploads") < up0 + after && GetTickCount64() < until;) {
            YieldProcessor();
        }
        LARGE_INTEGER t0, ts, tn;
        QueryPerformanceCounter(&t0);
        memcpy(W, tiled2.data(), tiled2.size());   // the title's CPU: the bytes that count (4 pages: 4 faults)
        g.queue->ExecuteCommandLists(1, lists);    // the title's submission: a ticket, a sync round
        g.queue->Signal(g.fence, ++g.value);
        QueryPerformanceCounter(&ts);
        // The worker's upload count at the moment the round has re-uploaded X: below 5, the worker's batch was open.
        uint64_t up_at_round = ~0ull;
        double ms_round = -1;
        for (const ULONGLONG until = GetTickCount64() + 3000; GetTickCount64() < until;) {
            const uint64_t up_now = counter("texture_uploads") - up0;
            if (counter("cpu_reuploads") != re0) {
                QueryPerformanceCounter(&tn);
                up_at_round = up_now;
                ms_round = (tn.QuadPart - ts.QuadPart) * 1000.0 / f.QuadPart;
                break;
            }
            YieldProcessor();
        }
        if (g.fence->GetCompletedValue() < g.value) {
            g.fence->SetEventOnCompletion(g.value, g.event);
            WaitForSingleObject(g.event, 10000);
        }
        // Settled: every upload done, no CPU write since. X must show p2.
        size_t wrong = read_until(g, 0, p2, 4000);
        Sleep(200);
        wrong = read_until(g, 0, p2, 1000);
        size_t like_p1 = 0, zeros = 0;
        for (size_t i = 0; i < kBytes; i++) {
            like_p1 += g.out[i] == p1[i];
            zeros += g.out[i] == 0;
        }
        const xl_mem_watch_stats w1 = wstats();
        printf("trial %d: write + submission %.3f ms, faults %llu; the sync round was done %.2f ms later, when the worker "
               "had filled %llu of its 5 textures; sync re-uploads %llu in %llu rounds; settled: %zu of %zu texels differ "
               "from the bytes written last (%zu equal the bytes before the write, %zu are zero)%s\n",
               trial, (ts.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart, w1.hits - w0.hits, ms_round, up_at_round,
               counter("cpu_reuploads") - re0, counter("sync_rounds") - rounds0, wrong, kBytes, like_p1, zeros,
               !wrong ? "" : zeros == kBytes ? ": A NULL VIEW FOR GOOD (never published)"
                      : like_p1 == kBytes ? ": THE OLDER UPLOAD LANDED LAST" : ": WRONG");
        wrong_trials += wrong != 0;
        open_trials += up_at_round < 5;
        never_shown += wrong && zeros == kBytes;   // finding 1
        older += wrong && like_p1 == kBytes;       // finding 2
        x->Release();
        for (UINT b = 0; b < kBallast; b++) {
            ballast[b]->Release();
        }
        EXPECT(VirtualFree(A, 0, MEM_RELEASE));
        Sleep(300);
    }
    printf("%d of %d trials ended with wrong texels (in %d the sync round was done while the worker's batch was still "
           "being filled): %d show a null view for good (the worker's flush found the record kSyncing and did not publish "
           "it; the sync round never publishes), %d show the bytes from before the write (the worker's list was executed "
           "after the sync thread's)\n", wrong_trials, kTrials, open_trials, never_shown, older);
    EXPECT(never_shown == 0);
    EXPECT(older == 0);
    EXPECT(wrong_trials == 0);
    computer->Release();
    XMemMapPhysicalPages(W, total, nullptr);
    XMemFreePhysicalPages(total, pages.data());
    printf("audit-x4c: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 3 : 0;
}

// --- --x4fix <case>: the fixes after the audit of X4 C1/C2 (docs\unified-memory-design.md 15.9, "After the audit") ---
// Placed CPU-filled textures (the harness above). Each case states the fixed behaviour; the note says what fails
// without the fix (its control switch, or main's modules).
//   drain    (#3)  a ticket outstanding for 2.5 s (the sync round stalled), a released texture waiting for retirement
//                  without presents: views on the title's thread never wait for a queue drain (max < 100 ms; main: the
//                  upload worker drained under the texture lock and every view waited up to 2 s); the release is freed
//                  after the ticket (drained then).
//   points   (#4)  two tickets of one queue in one round, the second's point taken after the first was asked: the
//                  point is not waited for (late 0, skipped >= 1); control XL_SYNC_POINT_ALL=1 waits 50 ms (late >= 1).
//   watchdog (#5)  the upload worker busy for 1.5 s (XL_TEXTURE_TEST_BUSY_MS) while the round stalls 1 s: the ticket
//                  is forced after ~XL_SYNC_WAIT_MS by the watchdog thread (the queue waits < 400 ms); a monitor samples
//                  the ticket fence all along: it never goes back. Control XL_SYNC_WATCHDOG=0 (the check on the worker,
//                  as before): the queue waits >= 1 s.
//   lend     (#12) a CPU-filled texture that no view shows, read only as a copy source, written by the CPU: the copy
//                  after the write carries the new bytes (main: the round left the record, the copy kept the old ones).
//   budget   (#16) under a texture limit of 0 (XL_VRAM_TEST_BUDGET_MB): a placed CPU-filled texture is still made and
//                  shown (counted past the limit; main: refused, a null view).
namespace {
struct Placed {
    std::vector<ULONG_PTR> pages;
    unsigned char *W = nullptr, *A = nullptr;
    XGTextureAddressComputer* computer = nullptr;
    D3D12_RESOURCE_DESC td{};
};
bool placed_setup(Gpu& g, Placed& s, UINT n_pages) {
    s.pages.resize(n_pages);
    ULONG_PTR got = n_pages;
    if (!XMemAllocatePhysicalPages(MEM_64K_PAGES, &got, s.pages.data()) || got != n_pages) {
        return false;
    }
    s.W = (unsigned char*)XMemVirtualAlloc(nullptr, (size_t)n_pages * P, 0x20402000, 0x27, 0x2004);
    s.A = (unsigned char*)XMemVirtualAlloc(nullptr, 64 * M, 0x20402000, 0x3, 0x801);
    if (!s.W || !s.A || XMemMapPhysicalPages(s.W, n_pages, s.pages.data()) != s.W) {
        return false;
    }
    s.td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    s.td.Width = s.td.Height = kSide;
    s.td.DepthOrArraySize = s.td.MipLevels = 1;
    s.td.Format = DXGI_FORMAT_R8_UNORM;
    s.td.SampleDesc.Count = 1;
    typedef HRESULT(__cdecl * CreateFn)(const XG_RESOURCE_DESC*, XGTextureAddressComputer**);
    HMODULE xg = LoadLibraryW(L"xg_xs.dll");
    CreateFn create = xg ? (CreateFn)GetProcAddress(xg, "XGCreateTextureComputer") : nullptr;
    XG_RESOURCE_DESC xd;
    memcpy(&xd, &s.td, sizeof xd);
    return create && SUCCEEDED(create(&xd, &s.computer));
}
bool placed_alias(Gpu& g, Placed& s, unsigned char* at, UINT first, UINT count) {
    D3D12XBOX_PAGE_MAPPING_RANGE range{D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, first, count};
    D3D12XBOX_PAGE_MAPPING_BATCH batch{(D3D12_GPU_VIRTUAL_ADDRESS)at, 1, &range};
    return SUCCEEDED(g.queue->CopyPageMappingsBatchX(1, &batch, (D3D12_GPU_VIRTUAL_ADDRESS)s.W, (UINT)s.pages.size(),
                                                     D3D12XBOX_PAGE_MAPPING_FLAG_NONE));
}
void placed_fill(Placed& s, UINT first_page, const std::vector<unsigned char>& linear) {   // the title's CPU
    s.computer->CopyIntoSubresource(s.W + (size_t)first_page * P, 0, 0, linear.data(), kSide, (UINT)kBytes);
}
// A dispatch that reads slot `slot` into g.out, submitted WITHOUT waiting (its fence value is returned).
UINT64 submit_read(Gpu& g, UINT slot) {
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    ID3D12DescriptorHeap* heaps[1] = {g.heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(g.one);
    g.list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)g.out);
    g.list->SetComputeRootDescriptorTable(1, {g.heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)slot * g.stride});
    g.list->Dispatch((UINT)(kBytes / 4 / 64), 1, 1);
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    return g.value;
}
bool wait_value(Gpu& g, UINT64 v, DWORD ms) {
    if (g.fence->GetCompletedValue() < v) {
        g.fence->SetEventOnCompletion(v, g.event);
        WaitForSingleObject(g.event, ms);
    }
    return g.fence->GetCompletedValue() >= v;
}
double ms_since(LARGE_INTEGER t0) {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (t.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
}
}  // namespace

int x4fix_tests(const char* which) {
    const bool drain = !strcmp(which, "drain"), points = !strcmp(which, "points"), watchdog = !strcmp(which, "watchdog"),
               lend = !strcmp(which, "lend"), budget = !strcmp(which, "budget");
    if (!drain && !points && !watchdog && !lend && !budget) {
        printf("xstest --x4fix drain|points|watchdog|lend|budget (placed); classes|tail|grace (raw views)\n");
        return 2;
    }
    char v[8] = {};
    const bool point_all = GetEnvironmentVariableA("XL_SYNC_POINT_ALL", v, sizeof v) && v[0] == '1';
    const bool no_watchdog = GetEnvironmentVariableA("XL_SYNC_WATCHDOG", v, sizeof v) && v[0] == '0';
    if (drain) {
        SetEnvironmentVariableW(L"XL_SYNC_TEST_STALL_MS", L"2500");
        SetEnvironmentVariableW(L"XL_SYNC_WAIT_MS", L"20000");
    } else if (points) {
        SetEnvironmentVariableW(L"XL_SYNC_TEST_HOLD_MS", L"300");
        SetEnvironmentVariableW(L"XL_SYNC_WAIT_MS", L"1000");   // (no force before the round: points are waited up to 500 ms)
    } else if (watchdog) {
        SetEnvironmentVariableW(L"XL_SYNC_TEST_STALL_MS", L"1000");
        SetEnvironmentVariableW(L"XL_SYNC_WAIT_MS", L"100");
        SetEnvironmentVariableW(L"XL_TEXTURE_TEST_BUSY_MS", L"1500");
    } else if (budget) {
        SetEnvironmentVariableW(L"XL_VRAM_TEST_BUDGET_MB", L"1536");   // limit = 1536 - 1024 - 512 = 0
    }
    printf("xstest --x4fix %s%s\n", which, point_all ? " (control: XL_SYNC_POINT_ALL=1, expected to FAIL)"
                                          : no_watchdog ? " (control: XL_SYNC_WATCHDOG=0, expected to FAIL)" : "");
    Gpu g{};
    if (int r = make_gpu(g)) {
        return r;
    }
    Placed s;
    if (!placed_setup(g, s, 16)) {
        printf("FAILED: set-up\n");
        return 2;
    }
    const std::vector<unsigned char> p1 = pattern(0x21), p2 = pattern(0x6B), p3 = pattern(0xB4);
    EXPECT(placed_alias(g, s, s.A, 0, 4));
    placed_fill(s, 0, p1);
    ID3D12Resource* x = nullptr;
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)s.A, &s.td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&x)));
    if (!lend) {
        g.device->CreateShaderResourceView(x, nullptr, g.slot(0));
        const size_t wrong = read_until(g, 0, p1, 10000);
        printf("placed CPU-filled texture X, first view: %zu of %zu texels differ\n", wrong, kBytes);
        EXPECT(wrong == 0);
    }
    Sleep(50);

    if (budget) {
        printf("budget: texture limit %llu MiB; placed past the limit %llu, refused %llu\n", counter("texture_limit") >> 20,
               counter("placed_over_limit"), counter("texture_budget_refused"));
        EXPECT(counter("texture_limit") == 0);
        EXPECT(counter("placed_over_limit") >= 1 && counter("placed_over_limit") != ~0ull);
        placed_fill(s, 0, p2);   // and it keeps working: a CPU write, re-uploaded in place
        const size_t wrong = read_until(g, 0, p2, 5000);
        printf("budget: after a CPU write %zu differ\n", wrong);
        EXPECT(wrong == 0);
    }

    if (drain) {
        // Y in a range of its own, viewed, then the range released: its host texture waits for retirement (no presents).
        unsigned char* A2 = (unsigned char*)XMemVirtualAlloc(nullptr, 64 * M, 0x20402000, 0x3, 0x801);
        EXPECT(A2 && placed_alias(g, s, A2, 4, 4));
        placed_fill(s, 4, p3);
        ID3D12Resource* y = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)A2, &s.td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                           nullptr, IID_GRAPHICS_PPV_ARGS(&y)));
        g.device->CreateShaderResourceView(y, nullptr, g.slot(1));
        EXPECT(read_until(g, 1, p3, 10000) == 0);
        const uint64_t deferred0 = counter("texture_deferred");
        y->Release();
        EXPECT(VirtualFree(A2, 0, MEM_RELEASE));
        printf("drain: deferred releases %llu -> %llu after the range went\n", deferred0, counter("texture_deferred"));
        // The ticket: the CPU writes X, the title submits (its queue waits on the GPU for the stalled round).
        placed_fill(s, 0, p2);
        const UINT64 waited = submit_read(g, 0);
        // Views on this thread (the title's): each takes the texture lock.
        double most = 0;
        LARGE_INTEGER t0;
        QueryPerformanceCounter(&t0);
        while (ms_since(t0) < 2200) {
            LARGE_INTEGER a;
            QueryPerformanceCounter(&a);
            g.device->CreateShaderResourceView(x, nullptr, g.slot(2));
            const double ms = ms_since(a);
            most = ms > most ? ms : most;
            Sleep(10);
        }
        EXPECT(wait_value(g, waited, 10000));
        for (int i = 0; i < 100 && counter("texture_deferred") > deferred0; i++) {
            Sleep(50);
        }
        printf("drain: the longest view while the ticket was outstanding %.2f ms; drains skipped %llu, drains %llu; "
               "deferred releases at the end %llu\n", most, counter("drains_skipped"), counter("deferred_drains"),
               counter("texture_deferred"));
        EXPECT(most < 100.0);
        EXPECT(counter("drains_skipped") >= 1 && counter("drains_skipped") != ~0ull);
        EXPECT(counter("texture_deferred") <= deferred0);
        EXPECT(read_until(g, 0, p2, 5000) == 0);
    }

    if (points) {
        // Ticket 1 (frame f: X written), a frame point after it, ticket 2 (frame f + 1: X2 written; X's pages are not
        // armed again before the held round re-reads it) with that point: one round takes both.
        EXPECT(placed_alias(g, s, s.A + M, 4, 4));
        placed_fill(s, 4, p1);
        ID3D12Resource* x2 = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(s.A + M), &s.td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                           nullptr, IID_GRAPHICS_PPV_ARGS(&x2)));
        g.device->CreateShaderResourceView(x2, nullptr, g.slot(1));
        EXPECT(read_until(g, 1, p1, 10000) == 0);
        Sleep(50);
        const uint64_t late0 = counter("sync_point_late"), skip0 = counter("sync_point_skipped");
        placed_fill(s, 0, p2);
        const UINT64 v1 = submit_read(g, 0);
        static auto frame_point = (void (*)())GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestFramePoint");
        EXPECT(frame_point != nullptr);
        if (frame_point) {
            frame_point();
        }
        Sleep(20);
        placed_fill(s, 4, p3);
        const UINT64 v2 = submit_read(g, 1);
        EXPECT(wait_value(g, v1, 10000) && wait_value(g, v2, 10000));
        Sleep(200);
        const size_t wrong = read_until(g, 0, p2, 5000) + read_until(g, 1, p3, 5000);
        x2->Release();
        printf("points: points waited %llu, late %llu, skipped %llu; X after both writes: %zu differ; latency p99 %llu us\n",
               counter("sync_point_waits"), counter("sync_point_late") - late0, counter("sync_point_skipped") - skip0,
               wrong, counter("sync_latency_p99_us"));
        EXPECT(counter("sync_point_late") == late0);
        EXPECT(counter("sync_latency_p99_us") < 450000);   // (the hold is 300 ms; a point waited for adds 500)
        EXPECT(counter("sync_point_skipped") - skip0 >= 1 && counter("sync_point_skipped") != ~0ull);
        EXPECT(wrong == 0);
    }

    if (watchdog) {
        // A monitor samples the ticket fence: it must never go back (#5 (a)).
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> backwards{0}, samples{0};
        std::thread monitor([&] {
            uint64_t last = 0;
            while (!stop.load()) {
                const uint64_t now = counter("sync_fence");
                if (now != ~0ull && now < last && now != 0) {
                    backwards++;
                }
                last = now > last ? now : last;
                samples++;
                YieldProcessor();
            }
        });
        const uint64_t forced0 = counter("sync_forced");
        placed_fill(s, 0, p2);
        LARGE_INTEGER t0;
        QueryPerformanceCounter(&t0);
        const UINT64 waited = submit_read(g, 0);
        EXPECT(wait_value(g, waited, 10000));
        const double ms = ms_since(t0);
        // More tickets while the late round signals: a forced value and a late GPU signal (the fence must hold).
        for (int k = 0; k < 20; k++) {
            placed_fill(s, 0, (k & 1) ? p3 : p2);
            wait_value(g, submit_read(g, 0), 10000);
        }
        Sleep(1600);
        stop = true;
        monitor.join();
        const size_t wrong3 = read_until(g, 0, p3, 5000);   // (k = 19 wrote p3 last)
        printf("watchdog: the title's queue waited %.1f ms for its ticket (upload worker busy 1.5 s, round stalled 1 s); "
               "forced %llu; the ticket fence went back %llu times in %llu samples; X shows the last write: %zu differ\n",
               ms, counter("sync_forced") - forced0, backwards.load(), samples.load(), wrong3);
        EXPECT(ms < 400.0);
        EXPECT(counter("sync_forced") - forced0 >= 1);
        EXPECT(backwards.load() == 0);
        EXPECT(wrong3 == 0);
    }

    if (lend) {
        // X is never viewed: only copied from, into a render target T (at A + 2 MiB) that is then read.
        D3D12_RESOURCE_DESC rd = s.td;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ID3D12Resource* t = nullptr;
        EXPECT(placed_alias(g, s, s.A + 2 * M, 8, 4));
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(s.A + 2 * M), &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                           nullptr, IID_GRAPHICS_PPV_ARGS(&t)));
        auto copy_and_read = [&](const std::vector<unsigned char>& want, DWORD ms) {
            size_t wrong = kBytes;
            for (const ULONGLONG until = GetTickCount64() + ms;;) {
                g.allocator->Reset();
                g.list->Reset(g.allocator, nullptr);
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = t;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                static bool first = true;
                if (!first) {
                    g.list->ResourceBarrier(1, &b);
                }
                first = false;
                g.list->CopyResource(t, x);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                g.list->ResourceBarrier(1, &b);
                g.list->Close();
                ID3D12CommandList* lists[1] = {g.list};
                g.queue->ExecuteCommandLists(1, lists);
                g.queue->Signal(g.fence, ++g.value);
                wait_value(g, g.value, 10000);
                g.device->CreateShaderResourceView(t, nullptr, g.slot(3));
                memset(g.out, 0xEE, kBytes);
                run(g, g.one, 3, (UINT)(kBytes / 4 / 64));
                wrong = 0;
                for (size_t i = 0; i < kBytes; i++) {
                    wrong += g.out[i] != want[i];
                }
                if (!wrong || GetTickCount64() >= until) {
                    return wrong;
                }
                Sleep(20);
            }
        };
        size_t wrong = copy_and_read(p1, 5000);   // the first copy only makes and queues the record (left out)
        printf("lend: copies of the never-viewed CPU texture: %zu differ from its first bytes (lent %llu)\n", wrong,
               counter("placed_cpu_lent"));
        EXPECT(wrong == 0);
        Sleep(50);
        placed_fill(s, 0, p2);   // the title's CPU writes it
        wrong = copy_and_read(p2, 2000);
        printf("lend: after a CPU write, the copy carries %s (%zu differ from the new bytes); sync records %llu\n",
               wrong ? "OLD BYTES" : "the new bytes", wrong, counter("sync_records"));
        EXPECT(wrong == 0);
        t->Release();
    }
    x->Release();
    printf("x4fix %s: %d checks, %d failed\n", which, g_checks, g_failed);
    return g_failed ? 3 : 0;
}
