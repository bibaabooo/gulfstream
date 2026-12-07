// xstest --lost: the calls that were "not written yet" when the user's 4-minute run lost the host device after the
// legal screens (2026-11-30), and the texture lifetime that filled the card in that run (src\d3d12_xs\README.md,
// "The device loss after the legal screens"). Checks:
//   1. AllocateFromCommandAllocatorX: the pointer is aligned, the CPU's bytes there are what a shader reads at the
//      same address bound as a GPU virtual address (root SRV), also for an allocation larger than a page; after the
//      allocator's reset the same memory is handed out again (no growth per frame);
//   2. DispatchX: with D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS the counts are threads (256 threads of a 64-thread
//      group = 4 groups), without it groups;
//   3. CreatePlacedRawUnorderedAccessViewX of a buffer in title memory: a shader writes through it into the title's
//      bytes (and only into the viewed range);
//   4. the texture sweep (section 16 D24.5 since branch onehome2): a host texture whose only descriptor the title wrote
//      over keeps its texture while its bytes are unchanged, and ends at the first write over them (made again at the
//      next view);
//   5. the VRAM budget (XL_TEXTURE_BUDGET_MB=64 for this test): 20 textures of 4 MiB that are all shown do not all get
//      a host texture; those refused show null views, nothing is placed beyond the budget (heap bytes, D25.1).
//   6. the descriptor slot pool (branch gates): 100,000 views of one texture all get a slot, and give it back with
//      their heap.
// The controls: XL_TEXTURE_SWEEP=0 must FAIL check 4, XL_TEXTURE_EVICT=0 check 5, XL_TEXTURE_SLOTS=65536 check 6
// (build.cmd runs all three); 1-3 carry their own: the bytes
// compared are filled with a different pattern beforehand, so a call that does nothing fails them (main's module, which
// answered these calls with E_NOTIMPL, fails 1-3).
#include <d3d12_xs.h>
#include <xmem.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "xl_mem.h"
#include "xs_test.h"
#include "xstest_lost_copy.h"
#include "xstest_lost_count.h"
#include "xstest_lost_uav.h"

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

struct Gpu {
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    ID3D12CommandAllocator* allocator;
    ID3D12GraphicsCommandList8* list;
    ID3D12Fence* fence;
    UINT64 value;
    HANDLE event;
};
void begin(Gpu& g) { g.list->Reset(g.allocator, nullptr); }
bool finish(Gpu& g) {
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

ID3D12RootSignature* signature(ID3D12Device* device, const D3D12_ROOT_PARAMETER1* p, UINT n) {
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.NumParameters = n;
    rs.Desc_1_1.pParameters = p;
    ID3DBlob *blob = nullptr, *errors = nullptr;
    ID3D12RootSignature* s = nullptr;
    if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&rs, &blob, &errors))) {
        device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&s));
    }
    return s;
}
ID3D12PipelineState* pipeline(ID3D12Device* device, ID3D12RootSignature* s, const void* code, size_t size) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = s;
    cd.CS = {code, size};
    ID3D12PipelineState* p = nullptr;
    device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&p));
    return p;
}
// Waits (bounded) until the counter has grown by `by` from `from`.
bool counter_reaches(const char* name, uint64_t from, uint64_t by, DWORD ms) {
    for (const ULONGLONG until = GetTickCount64() + ms; counter(name) - from < by;) {
        if (GetTickCount64() >= until) {
            return false;
        }
        Sleep(10);
    }
    return true;
}

}  // namespace

int lost_tests() {
    char control[4] = {};
    const bool no_sweep = GetEnvironmentVariableA("XL_TEXTURE_SWEEP", control, sizeof control) && control[0] == '0';
    printf("xstest --lost%s\n", no_sweep ? " (control: XL_TEXTURE_SWEEP=0, expected to FAIL)" : "");
    // No presents in this test: the sweep's grace in frames is 0 (the game's is 120).
    SetEnvironmentVariableW(L"XL_TEXTURE_ORPHAN_FRAMES", L"0");
    SetEnvironmentVariableW(L"XL_TEXTURE_BUDGET_MB", L"64");   // check 5

    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    D3D12ConfigureVirtualMemoryX(&memory);
    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    Gpu g{};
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

    D3D12_ROOT_PARAMETER1 p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    ID3D12RootSignature* rs_copy = signature(g.device, p, 2);
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    ID3D12RootSignature* rs_count = signature(g.device, p, 1);
    D3D12_DESCRIPTOR_RANGE1 uav_range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {1, &uav_range};
    ID3D12RootSignature* rs_uav = signature(g.device, p, 1);
    EXPECT(rs_copy && rs_count && rs_uav);
    ID3D12PipelineState* k_copy = pipeline(g.device, rs_copy, xstest_lost_copy, sizeof xstest_lost_copy);
    ID3D12PipelineState* k_count = pipeline(g.device, rs_count, xstest_lost_count, sizeof xstest_lost_count);
    ID3D12PipelineState* k_uav = pipeline(g.device, rs_uav, xstest_lost_uav, sizeof xstest_lost_uav);
    EXPECT(k_copy && k_count && k_uav);
    if (!rs_copy || !rs_count || !rs_uav || !k_copy || !k_count || !k_uav) {
        return 2;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 32, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* heap = nullptr;
    HR(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&heap)));
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto slot = [&](UINT k) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)k * stride}; };
    auto gpu_slot = [&](UINT k) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)k * stride}; };

    // Title memory: a SHARED_CACHED pool (the CPU reads it back): results at 0, counts at 1 MiB, the UAV's bytes at
    // 2 MiB, texels at 3 MiB. The budget case also needs 20 * 4 MiB after
    // offset 4 MiB, so every one of those views has backing title memory.
    unsigned char* out = (unsigned char*)XMemVirtualAlloc(nullptr, 96 * M, 0x20003000, 0x183, 0x22004);
    EXPECT(out != nullptr);
    if (!out) {
        return 2;
    }
    Sleep(300);   // the pool's heap is opened on the module's worker

    // 1. AllocateFromCommandAllocatorX, as the title calls it (0x280 bytes on 16), and one larger than a page.
    memset(out, 0xEE, 2 * M);
    begin(g);
    uint32_t* a = (uint32_t*)g.list->AllocateFromCommandAllocatorX(0x280, 0x10);
    uint32_t* big = (uint32_t*)g.list->AllocateFromCommandAllocatorX(200 << 10, 256);
    const bool got = a && big && !((uintptr_t)a & 15) && !((uintptr_t)big & 255) &&
                     ((uintptr_t)big >= (uintptr_t)a + 0x280 || (uintptr_t)big + (200 << 10) <= (uintptr_t)a);
    printf("1. AllocateFromCommandAllocatorX: %p (0x280 on 16), %p (200 KiB on 256)\n", (void*)a, (void*)big);
    EXPECT(got);
    if (got) {
        for (uint32_t i = 0; i < 160; i++) {
            a[i] = 0xA0000000u + i * 7;
            big[(200 << 8) - 160 + i] = 0xB0000000u + i * 5;   // the last 640 bytes of the large one
        }
        g.list->SetComputeRootSignature(rs_copy);
        g.list->SetPipelineState(k_copy);
        g.list->SetComputeRootShaderResourceView(0, (D3D12_GPU_VIRTUAL_ADDRESS)a);
        g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)out);
        g.list->Dispatch(3, 1, 1);
        g.list->SetComputeRootShaderResourceView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(big + (200 << 8) - 160));
        g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(out + 4096));
        g.list->Dispatch(3, 1, 1);
    }
    EXPECT(finish(g));
    size_t wrong = 0;
    for (uint32_t i = 0; i < 160; i++) {
        wrong += ((uint32_t*)out)[i] != 0xA0000000u + i * 7;
        wrong += ((uint32_t*)(out + 4096))[i] != 0xB0000000u + i * 5;
    }
    printf("   a shader read both at their addresses: %zu of 320 dwords differ\n", wrong);
    EXPECT(wrong == 0);
    g.allocator->Reset();
    begin(g);
    void* again = g.list->AllocateFromCommandAllocatorX(0x280, 0x10);
    g.list->Close();
    printf("   after the allocator's reset: %p (%s)\n", again, again == a ? "the same memory" : "OTHER memory");
    EXPECT(again == a);

    // 2. DispatchX: thread counts (USE_THREAD_DIMENSIONS) and group counts.
    memset(out + M, 0, 64 << 10);
    g.allocator->Reset();
    begin(g);
    g.list->SetComputeRootSignature(rs_count);
    g.list->SetPipelineState(k_count);
    g.list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(out + M));
    g.list->DispatchX(200, 1, 1, D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS);   // 200 threads: 4 groups of 64
    EXPECT(finish(g));
    const uint32_t threads_counted = *(uint32_t*)(out + M);
    memset(out + M, 0, 64 << 10);
    begin(g);
    g.list->SetComputeRootSignature(rs_count);
    g.list->SetPipelineState(k_count);
    g.list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(out + M));
    g.list->DispatchX(2, 1, 1, D3D12XBOX_DISPATCH_FLAG_NONE);   // 2 groups
    EXPECT(finish(g));
    const uint32_t groups_counted = *(uint32_t*)(out + M);
    printf("2. DispatchX: 200 threads with USE_THREAD_DIMENSIONS ran %u threads (4 groups of 64 = 256); 2 groups ran %u (128)\n",
           threads_counted, groups_counted);
    EXPECT(threads_counted == 256);
    EXPECT(groups_counted == 128);

    // 3. CreatePlacedRawUnorderedAccessViewX of a raw buffer at out + 2 MiB + 64 KiB (the view: 256 dwords).
    memset(out + 2 * M, 0xEE, 256 << 10);
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 1024;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_TYPELESS;
    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uv.Buffer.NumElements = 256;
    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + 2 * M + (64 << 10));
    g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, slot(0));
    g.allocator->Reset();
    begin(g);
    ID3D12DescriptorHeap* heaps[1] = {heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(rs_uav);
    g.list->SetPipelineState(k_uav);
    g.list->SetComputeRootDescriptorTable(0, gpu_slot(0));
    g.list->Dispatch(4, 1, 1);
    EXPECT(finish(g));
    const uint32_t* w = (const uint32_t*)(out + 2 * M + (64 << 10));
    size_t written = 0, outside = 0;
    for (uint32_t i = 0; i < 256; i++) {
        written += w[i] == i * 3 + 1;
    }
    for (size_t i = 0; i < (64 << 10); i++) {
        outside += out[2 * M + i] != 0xEE;   // before the view: untouched
    }
    printf("3. raw UAV over title memory: %zu of 256 dwords written by the shader, %zu bytes before the view touched\n",
           written, outside);
    EXPECT(written == 256);
    EXPECT(outside == 0);

    // 4. The sweep: a raw texture view (R8 512 x 512 at out + 3 MiB) makes a host texture; the title writes the slot
    // over; the host texture goes; a new view makes it again.
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = 256;
    td.Height = 256;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R8_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + 3 * M);
    const uint64_t made0 = counter("textures_made"), orphans0 = counter("texture_orphans_dropped");
    g.device->CreatePlacedRawShaderResourceViewX(&td, &sv, slot(1));
    const bool made = counter_reaches("textures_made", made0, 1, 5000);
    D3D12_SHADER_RESOURCE_VIEW_DESC null{};
    null.Format = DXGI_FORMAT_R8_UNORM;
    null.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    null.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null.Texture2D.MipLevels = 1;
    g.device->CreateShaderResourceView(nullptr, &null, slot(1));   // the title writes the slot over
    const bool kept = !counter_reaches("texture_orphans_dropped", orphans0, 1, 400);   // unwritten: it stays
    xl_mem_wrote(out + 3 * M, 64 << 10);   // its bytes are written (DirectStorage by address): it ends
    const bool dropped = kept && counter_reaches("texture_orphans_dropped", orphans0, 1, 3000);
    g.device->CreatePlacedRawShaderResourceViewX(&td, &sv, slot(2));   // viewed again
    const bool remade = counter_reaches("textures_made", made0, 2, 5000);
    printf("4. texture sweep: host texture made %s; kept while unwritten %s; dropped at the write over its bytes %s; "
           "made again at the next view %s\n", made ? "yes" : "NO", kept ? "yes" : "NO", dropped ? "yes" : "NO", remade ? "yes" : "NO");
    EXPECT(made);
    EXPECT(kept);
    EXPECT(dropped);
    EXPECT(remade);

    // 6. The descriptor slot pool: 100,000 descriptors of a heap show the same texture (the game had 63,825 live slots
    // at the end of a 4-minute run and 26,582 views that found the old pool of 65,536 full). Every one must get a slot;
    // the slots go back with the heap. Control: XL_TEXTURE_SLOTS=65536 (the old size) must fail.
    {
        const UINT kMany = 100000;
        D3D12_DESCRIPTOR_HEAP_DESC md{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kMany, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        ID3D12DescriptorHeap* many = nullptr;
        HR(g.device->CreateDescriptorHeap(&md, IID_GRAPHICS_PPV_ARGS(&many)));
        const uint64_t live0 = counter("texture_slots_live"), full0 = counter("texture_slots_full");
        const ULONGLONG t0 = GetTickCount64();
        for (UINT k = 0; k < kMany; k++) {
            g.device->CreatePlacedRawShaderResourceViewX(
                &td, &sv, {many->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)k * stride});
        }
        const ULONGLONG ms = GetTickCount64() - t0;
        const uint64_t live1 = counter("texture_slots_live"), full1 = counter("texture_slots_full");
        many->Release();
        const uint64_t live2 = counter("texture_slots_live");
        printf("6. slot pool (capacity %llu): %u views of one texture in one heap took %llu more slots (%llu ms), found "
               "the pool full %llu times; after the heap went %llu of them are left\n",
               counter("texture_slots_capacity"), kMany, live1 - live0, ms, full1 - full0, live2 - live0);
        EXPECT(live1 - live0 == kMany);
        EXPECT(full1 == full0);
        EXPECT(live2 == live0);
    }

    // 5. The budget: 20 views of R8 2048 x 2048 (4 MiB each, at out + 4 MiB + 4 MiB * k), every one in its own slot.
    td.Width = td.Height = 2048;
    const uint64_t made5 = counter("textures_made"), refused5 = counter("texture_budget_refused");
    for (UINT k = 0; k < 20; k++) {
        sv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + 4 * M + 4 * M * k);
        g.device->CreatePlacedRawShaderResourceViewX(&td, &sv, slot(3 + k));
    }
    for (const ULONGLONG until = GetTickCount64() + 10000;
         (counter("textures_made") - made5) + (counter("texture_budget_refused") - refused5) < 20 && GetTickCount64() < until;) {
        Sleep(10);
    }
    const uint64_t made_n = counter("textures_made") - made5, refused_n = counter("texture_budget_refused") - refused5;
    const uint64_t heaps5 = counter("vram_heap_bytes");
    printf("5. 20 textures of 4 MiB under a budget of 64 MiB (the VRAM owner's heaps): made %llu, refused for the "
           "budget %llu; the owner's heaps %.1f MiB\n", made_n, refused_n, heaps5 / 1048576.0);
    EXPECT(made_n + refused_n >= 20);
    EXPECT(refused_n >= 1);
    EXPECT(made_n * 4 <= 64 && heaps5 <= (64ull << 20));

    typedef void (*LogFn)();
    if (LogFn log = (LogFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsLogCounters")) {
        log();   // the module's counters into the log (GULFSTREAM_LOG), for the record of this run
    }
    typedef size_t (*CountFn)();
    CountFn audit = (CountFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsMemAudit");
    const size_t findings = audit ? audit() : ~(size_t)0;
    printf("ledger audit: %zu findings\n", findings);
    EXPECT(findings == 0);

    k_copy->Release();
    k_count->Release();
    k_uav->Release();
    rs_copy->Release();
    rs_count->Release();
    rs_uav->Release();
    heap->Release();
    g.list->Release();
    g.allocator->Release();   // its pages of AllocateFromCommandAllocatorX go back
    printf("lost: %d checks, %d failed%s\n", g_checks, g_failed, no_sweep ? " (control)" : "");
    return g_failed ? 3 : 0;
}
