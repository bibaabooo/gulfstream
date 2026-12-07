// xstest --cpu-texture: placed textures the GPU does not write (docs\unified-memory-design.md 15.2 "Step 1 of the green
// finding", 15.6 step A; xs.h placed_cpu_texture). As the title's intro video does it: physical pages, a CPU view of
// them, the GPU's page-mapping copy into an ALIAS-class reservation (no CPU access), an R8 texture PLACED there without
// render-target / UAV flags, filled by the CPU BEFORE its first view, viewed by CreateShaderResourceView, read by a
// shader texel by texel. Checks:
//   1. the first view uploads the title's bytes once (exact), and the journal's event (pages written by number, as
//      DirectStorage reports them) uploads them again;
//   2. a render-target twin at the same address: a view of the CPU texture there shows the target (its clear colour),
//      and nothing is uploaded;
//   3. the copy-destination conversion: a GPU copy into a viewed CPU texture; the view made BEFORE the copy shows what
//      the GPU wrote (the record's host texture moved to the resource), a new view too, and a later CPU write with its
//      journal event uploads nothing any more;
//   4. as a copy SOURCE the CPU texture lends its record's host texture;
//   and the module's ledger audit is 0.
// The control: XL_PLACED_CPU_TEXTURES=0 (the empty host texture of before) must FAIL this test (build.cmd runs both).
#include <d3d12_xs.h>
#include <xmem.h>
#include <xg_xs.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "xl_mem.h"
#include "xs_test.h"
#include "xstest_cpu_cs.h"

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

const UINT kSide = 512;                       // R8_UNORM, 512 x 512: 256 KiB, four 64 KiB pages
const size_t kBytes = (size_t)kSide * kSide;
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
    ID3D12GraphicsCommandList* list;
    ID3D12Fence* fence;
    UINT64 value;
    HANDLE event;
    ID3D12RootSignature* signature;
    ID3D12PipelineState* pipeline;
    ID3D12DescriptorHeap* heap;
    UINT stride;
    unsigned char* out;   // a SHARED_CACHED pool: the kernel's result (0 .. 1 MiB), copies (1 MiB ..)
};

void begin(Gpu& g) {
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
}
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
// Records the kernel over descriptor `slot` into the open list.
void read_into_list(Gpu& g, UINT slot) {
    ID3D12DescriptorHeap* heaps[1] = {g.heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(g.pipeline);
    g.list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)g.out);
    g.list->SetComputeRootDescriptorTable(1, {g.heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)slot * g.stride});
    g.list->Dispatch((UINT)(kBytes / 4 / 64), 1, 1);
}
size_t differ(const unsigned char* got, const std::vector<unsigned char>& want, int slack = 0) {
    size_t n = 0;
    for (size_t i = 0; i < kBytes; i++) {
        const int d = (int)got[i] - (int)want[i];
        n += d < -slack || d > slack;
    }
    return n;
}
// Reads slot `slot` until it shows `want` (the upload worker makes, de-tiles and copies the texture; until then the
// slot is a null view), bounded: `ms`. Returns the texels that still differ.
size_t read_until(Gpu& g, UINT slot, const std::vector<unsigned char>& want, DWORD ms, int slack = 0) {
    size_t wrong = kBytes;
    for (const ULONGLONG until = GetTickCount64() + ms;;) {
        memset(g.out, 0xEE, kBytes);
        begin(g);
        read_into_list(g, slot);
        if (!finish(g)) {
            printf("the queue did not finish a read in 10 s\n");
            return kBytes;
        }
        wrong = differ(g.out, want, slack);
        if (!wrong || GetTickCount64() >= until) {
            return wrong;
        }
        Sleep(20);
    }
}

std::vector<unsigned char> pattern(unsigned seed) {
    std::vector<unsigned char> p(kBytes);
    for (size_t i = 0; i < kBytes; i++) {
        p[i] = (unsigned char)(((i * 2654435761u) >> 13) ^ seed ^ (i >> 9));
    }
    return p;
}

}  // namespace

int cpu_texture_tests() {
    char control[4] = {};
    const bool old_path = GetEnvironmentVariableA("XL_PLACED_CPU_TEXTURES", control, sizeof control) && control[0] == '0';
    const DWORD bound = old_path ? 1000 : 10000;   // the control is expected to fail: no need to wait long for it
    printf("xstest --cpu-texture%s\n", old_path ? " (control: XL_PLACED_CPU_TEXTURES=0, expected to FAIL)" : "");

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
    cd.CS = {xstest_cpu_cs, sizeof xstest_cpu_cs};
    HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&g.pipeline)));
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    HR(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&g.heap)));
    g.stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = g.heap->GetCPUDescriptorHandleForHeapStart();
    auto slot = [&](UINT k) { return D3D12_CPU_DESCRIPTOR_HANDLE{cpu0.ptr + (SIZE_T)k * g.stride}; };

    // Title memory: the result pool (SHARED_CACHED, the CPU reads it), 16 physical pages shown at W (PAGED_SHARED: the
    // CPU's view, where the "decoder" writes) and at A (ALIAS: no CPU access; the GPU's page-mapping copy shows them).
    g.out = (unsigned char*)XMemVirtualAlloc(nullptr, 4 * M, 0x20003000, 0x183, 0x22004);
    ULONG_PTR pages[16], got = 16;
    EXPECT(XMemAllocatePhysicalPages(MEM_64K_PAGES, &got, pages) && got == 16);
    unsigned char* W = (unsigned char*)XMemVirtualAlloc(nullptr, 16 * M, 0x20402000, 0x27, 0x2004);
    unsigned char* A = (unsigned char*)XMemVirtualAlloc(nullptr, 64 * M, 0x20402000, 0x3, 0x801);
    xl_mem_info info{};
    EXPECT(g.out && W && A);
    if (!g.out || !W || !A || got != 16) {
        return 2;
    }
    EXPECT(XMemMapPhysicalPages(W, 16, pages) == W);
    EXPECT(xl_mem_query(W, &info) && info.cls == XL_MEM_CLASS_PAGED_SHARED);
    EXPECT(xl_mem_query(A, &info) && info.cls == XL_MEM_CLASS_ALIAS);
    Sleep(300);   // the result pool's heap is opened on the module's worker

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
    EXPECT(create && SUCCEEDED(create(&xd, &computer)));
    if (!computer) {
        return 2;
    }
    const UINT64 tiled = computer->GetResourceSizeBytes();
    printf("R8 %u x %u in the console's layout: %llu bytes (%llu pages)\n", kSide, kSide, tiled, (tiled + 65535) >> 16);
    EXPECT(tiled <= 4 * 65536);
    // The "decoder": the title's bytes of plane `which` (its 4 pages at W + which * 256 KiB) in the console's layout.
    auto fill = [&](int which, const std::vector<unsigned char>& linear) {
        computer->CopyIntoSubresource(W + (size_t)which * 4 * 65536, 0, 0, linear.data(), kSide, (UINT)kBytes);
    };
    auto pages_wrote = [&](int which) {   // as DirectStorage reports its writes: the title's page numbers
        uintptr_t numbers[4];
        for (int k = 0; k < 4; k++) {
            numbers[k] = pages[which * 4 + k];
        }
        xl_mem_pages_wrote(numbers, 4);
    };
    // Plane k (0..2): W's pages 4k..4k+3, shown at A + k MiB by the GPU's page-mapping copy.
    for (UINT k = 0; k < 3; k++) {
        D3D12XBOX_PAGE_MAPPING_RANGE range{D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, 4 * k, 4};
        EXPECT(SUCCEEDED(g.queue->CopyPageMappingsX((D3D12_GPU_VIRTUAL_ADDRESS)(A + k * M), 1, &range,
                                                    (D3D12_GPU_VIRTUAL_ADDRESS)W, 16, D3D12XBOX_PAGE_MAPPING_FLAG_NONE)));
    }

    // 1. A CPU-filled texture: filled before its first view, then viewed and read; then written again (journal).
    const std::vector<unsigned char> p1 = pattern(0x11), p2 = pattern(0x5A), p3 = pattern(0xC3), p4 = pattern(0x27),
                                     p5 = pattern(0x99);
    fill(0, p1);
    const uint64_t uploads0 = counter("texture_uploads");
    ID3D12Resource* t1 = nullptr;
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)A, &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&t1)));
    g.device->CreateShaderResourceView(t1, nullptr, slot(0));
    size_t wrong = read_until(g, 0, p1, bound);
    const uint64_t uploads1 = counter("texture_uploads");
    printf("1. placed CPU texture over aliased pages, first view: %zu of %zu texels differ; uploads %llu\n", wrong, kBytes,
           uploads1 - uploads0);
    EXPECT(wrong == 0);
    EXPECT(uploads1 - uploads0 == 1);
    // Written as DirectStorage writes (through xmem's window, never a title view: no CPU write watch is involved; X4's
    // watch has its own test, xstest --cpu-watch), then reported by page number.
    {
        std::vector<unsigned char> tiled(4 * 65536);
        computer->CopyIntoSubresource(tiled.data(), 0, 0, p2.data(), kSide, (UINT)kBytes);
        for (int k = 0; k < 4; k++) {
            xl_mem_info pi{};
            if (xl_mem_hold(W + (size_t)k * 65536, &pi)) {
                memcpy(pi.here, tiled.data() + (size_t)k * 65536, 65536);
                xl_mem_unhold(pi.page);
            }
        }
    }
    pages_wrote(0);
    wrong = read_until(g, 0, p2, bound);
    const uint64_t uploads2 = counter("texture_uploads");
    printf("   after the CPU wrote its pages again (journal: pages written): %zu differ; uploads %llu\n", wrong,
           uploads2 - uploads1);
    EXPECT(wrong == 0);
    EXPECT(uploads2 - uploads1 == 1);

    // 2. A render-target twin at A + 2 MiB (pages of junk under it): a view of the CPU texture there shows the target.
    std::vector<unsigned char> junk = pattern(0xF0), half(kBytes, 128);
    fill(2, junk);
    D3D12_RESOURCE_DESC rd = td;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource *target = nullptr, *t2 = nullptr;
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 2 * M), &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&target)));
    ID3D12DescriptorHeap* rtv = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    HR(g.device->CreateDescriptorHeap(&rhd, IID_GRAPHICS_PPV_ARGS(&rtv)));
    g.device->CreateRenderTargetView(target, nullptr, rtv->GetCPUDescriptorHandleForHeapStart());
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 2 * M), &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&t2)));
    const uint64_t uploads_before_twin = counter("texture_uploads"), made_before_twin = counter("textures_made");
    g.device->CreateShaderResourceView(t2, nullptr, slot(1));
    begin(g);
    const FLOAT grey[4] = {128.0f / 255.0f, 0, 0, 1};
    g.list->ClearRenderTargetView(rtv->GetCPUDescriptorHandleForHeapStart(), grey, 0, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = target;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    g.list->ResourceBarrier(1, &b);
    read_into_list(g, 1);
    EXPECT(finish(g));
    wrong = differ(g.out, half, 1);
    Sleep(200);   // an upload, if one had been asked for, would have been made by now
    const uint64_t twin_uploads = counter("texture_uploads") - uploads_before_twin;
    const uint64_t twin_made = counter("textures_made") - made_before_twin;
    printf("2. CPU texture with a render-target twin at its address: %zu texels differ from the target's clear; uploads "
           "%llu, host textures made %llu\n", wrong, twin_uploads, twin_made);
    EXPECT(wrong == 0);
    EXPECT(twin_uploads == 0 && twin_made == 0);

    // 3. The copy-destination conversion: plane 1 viewed (uploaded), then written by a GPU copy from a buffer.
    fill(1, p3);
    ID3D12Resource* t3 = nullptr;
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + M), &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&t3)));
    g.device->CreateShaderResourceView(t3, nullptr, slot(2));
    wrong = read_until(g, 2, p3, bound);
    printf("3. a second CPU texture, first view: %zu differ\n", wrong);
    EXPECT(wrong == 0);
    memcpy(g.out + M, p4.data(), kBytes);   // the copy's source: rows of 512 bytes in a placed buffer of the pool
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kBytes;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *upload = nullptr, *readback = nullptr;
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(g.out + M), &bd, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&upload)));
    HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(g.out + 2 * M), &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&readback)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    footprint.Footprint = {DXGI_FORMAT_R8_UNORM, kSide, kSide, 1, kSide};
    const uint64_t then_gpu0 = counter("placed_cpu_then_gpu"), moved0 = counter("placed_cpu_moved");
    begin(g);
    b.Transition.pResource = t3;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = t3;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.pResource = upload;
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = footprint;
    g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = (D3D12_RESOURCE_STATES)(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);   // (the kernel is a compute read)
    g.list->ResourceBarrier(1, &b);
    read_into_list(g, 2);   // the view made BEFORE the copy
    EXPECT(finish(g));
    wrong = differ(g.out, p4);
    const uint64_t then_gpu = counter("placed_cpu_then_gpu") - then_gpu0, moved = counter("placed_cpu_moved") - moved0;
    printf("   after a GPU copy into it, the view made before the copy: %zu differ; turned GPU-written %llu (its record's "
           "host texture moved %llu)\n", wrong, then_gpu, moved);
    EXPECT(wrong == 0);
    EXPECT(then_gpu == 1 && moved == 1);
    g.device->CreateShaderResourceView(t3, nullptr, slot(3));
    wrong = read_until(g, 3, p4, bound);
    printf("   a view made after the copy: %zu differ\n", wrong);
    EXPECT(wrong == 0);
    const uint64_t uploads3 = counter("texture_uploads");
    fill(1, p5);
    pages_wrote(1);
    Sleep(300);   // an upload, if one were asked for, would have been made by now
    begin(g);
    read_into_list(g, 2);
    EXPECT(finish(g));
    const size_t wrong_old = differ(g.out, p4);
    wrong = read_until(g, 3, p4, 0);
    printf("   after the CPU wrote its pages again (journal): views show the GPU's bytes: %zu / %zu differ; uploads %llu\n",
           wrong_old, wrong, counter("texture_uploads") - uploads3);
    EXPECT(wrong_old == 0 && wrong == 0);
    EXPECT(counter("texture_uploads") == uploads3);

    // 4. The CPU texture of 1 (current: p2) as a copy source into a buffer.
    const uint64_t lent0 = counter("placed_cpu_lent");
    memset(g.out + 2 * M, 0, kBytes);
    begin(g);
    to = {};
    to.pResource = readback;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = footprint;
    from = {};
    from.pResource = t1;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    EXPECT(finish(g));
    wrong = differ(g.out + 2 * M, p2);
    printf("4. the CPU texture as a copy source: %zu differ; lent %llu\n", wrong, counter("placed_cpu_lent") - lent0);
    EXPECT(wrong == 0);
    EXPECT(counter("placed_cpu_lent") - lent0 == 1);

    // 5. A texture whose console size ends INSIDE its last page, that page never mapped (the intro video's luma planes:
    //    127.5 pages, the title maps 127): uploaded, the missing half read as zeros; the texels in mapped pages exact.
    //    Negative controls: a missing page in the middle, and the last page of a texture that ends on a page boundary,
    //    still make the record wait (no upload), and mapping the middle page then uploads it.
    D3D12_RESOURCE_DESC zd = td;
    XGTextureAddressComputer* zc = nullptr;
    UINT64 zsize = 0;
    for (UINT h = 8; h <= kSide && !zc; h += 8) {
        zd.Height = h;
        XG_RESOURCE_DESC zx;
        memcpy(&zx, &zd, sizeof zx);
        XGTextureAddressComputer* c = nullptr;
        if (SUCCEEDED(create(&zx, &c))) {
            zsize = c->GetResourceSizeBytes();
            if ((zsize & 0xFFFF) && zsize > 2 * 65536 && zsize <= 4 * 65536) {
                zc = c;
            } else {
                c->Release();
            }
        }
    }
    EXPECT(zc != nullptr);
    if (zc) {
        const UINT zh = zd.Height;
        const UINT64 mapped = zsize & ~0xFFFFull;   // whole pages only
        const std::vector<unsigned char> zp = pattern(0x3C);
        zc->CopyIntoSubresource(W + 12 * 65536, 0, 0, zp.data(), kSide, kSide * zh);   // plane 3: pages 12..15
        std::vector<unsigned char> want(kBytes, 0);
        size_t zeros = 0;
        for (UINT y = 0; y < zh; y++) {
            for (UINT x = 0; x < kSide; x++) {
                const UINT64 at = zc->GetTexelElementOffsetBytes(0, 0, x, y, 0, 0, nullptr);
                const bool here = at < mapped;
                want[(size_t)y * kSide + x] = here ? zp[(size_t)y * kSide + x] : 0;
                zeros += !here;
            }
        }
        printf("5. R8 %u x %u: %llu bytes in the console's layout (%.2f pages); %llu whole pages mapped, %zu texels lie in "
               "the missing part\n", kSide, zh, zsize, zsize / 65536.0, mapped >> 16, zeros);
        const UINT whole = (UINT)(mapped >> 16);
        D3D12XBOX_PAGE_MAPPING_RANGE zr{D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, 12, whole};
        EXPECT(SUCCEEDED(g.queue->CopyPageMappingsX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 3 * M), 1, &zr,
                                                    (D3D12_GPU_VIRTUAL_ADDRESS)W, 16, D3D12XBOX_PAGE_MAPPING_FLAG_NONE)));
        const uint64_t zeros0 = counter("tail_zero_reads"), uploads5 = counter("texture_uploads");
        ID3D12Resource* t5 = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 3 * M), &zd,
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_GRAPHICS_PPV_ARGS(&t5)));
        g.device->CreateShaderResourceView(t5, nullptr, slot(4));
        wrong = read_until(g, 4, want, bound);
        printf("   viewed: %zu of %zu texels differ (zeros where the page is missing); uploads %llu, reads with a zero tail "
               "%llu\n", wrong, kBytes, counter("texture_uploads") - uploads5, counter("tail_zero_reads") - zeros0);
        EXPECT(wrong == 0);
        EXPECT(counter("texture_uploads") - uploads5 == 1);
        EXPECT(counter("tail_zero_reads") - zeros0 >= 1);
        // Negative 1: the same texture at A + 5 MiB with its SECOND page missing: it waits; the page mapped: uploaded.
        D3D12XBOX_PAGE_MAPPING_RANGE first{D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, 12, 1};
        D3D12XBOX_PAGE_MAPPING_RANGE rest{D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, 14, whole - 2};
        EXPECT(SUCCEEDED(g.queue->CopyPageMappingsX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 5 * M), 1, &first,
                                                    (D3D12_GPU_VIRTUAL_ADDRESS)W, 16, D3D12XBOX_PAGE_MAPPING_FLAG_NONE)));
        EXPECT(SUCCEEDED(g.queue->CopyPageMappingsX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 5 * M + 2 * 65536), 1, &rest,
                                                    (D3D12_GPU_VIRTUAL_ADDRESS)W, 16, D3D12XBOX_PAGE_MAPPING_FLAG_NONE)));
        const uint64_t uploads6 = counter("texture_uploads");
        ID3D12Resource* t6 = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 5 * M), &zd,
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_GRAPHICS_PPV_ARGS(&t6)));
        g.device->CreateShaderResourceView(t6, nullptr, slot(5));
        Sleep(400);   // an upload, if one were made, would be done by now
        const uint64_t waited_uploads = counter("texture_uploads") - uploads6;
        const std::vector<unsigned char> nothing(kBytes, 0);
        const size_t null_wrong = read_until(g, 5, nothing, 0);
        printf("   negative: its second page missing: uploads %llu, the view reads %zu non-zero texels (a null view: 0)\n",
               waited_uploads, null_wrong);
        EXPECT(waited_uploads == 0 && null_wrong == 0);
        D3D12XBOX_PAGE_MAPPING_RANGE second{D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, 13, 1};
        EXPECT(SUCCEEDED(g.queue->CopyPageMappingsX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 5 * M + 65536), 1, &second,
                                                    (D3D12_GPU_VIRTUAL_ADDRESS)W, 16, D3D12XBOX_PAGE_MAPPING_FLAG_NONE)));
        wrong = read_until(g, 5, want, bound);
        printf("   the page mapped: %zu texels differ, uploads %llu\n", wrong, counter("texture_uploads") - uploads6);
        EXPECT(wrong == 0 && counter("texture_uploads") - uploads6 == 1);
        // Negative 2: a texture that ends ON a page boundary (512 x 512: 4 pages) with its last page missing waits.
        D3D12XBOX_PAGE_MAPPING_RANGE three{D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES, 0, 3};
        EXPECT(SUCCEEDED(g.queue->CopyPageMappingsX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 6 * M), 1, &three,
                                                    (D3D12_GPU_VIRTUAL_ADDRESS)W, 16, D3D12XBOX_PAGE_MAPPING_FLAG_NONE)));
        const uint64_t uploads7 = counter("texture_uploads");
        ID3D12Resource* t7 = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 6 * M), &td,
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_GRAPHICS_PPV_ARGS(&t7)));
        g.device->CreateShaderResourceView(t7, nullptr, slot(6));
        Sleep(400);
        const size_t null7 = read_until(g, 6, nothing, 0);
        printf("   negative: a 4-page texture without its last page: uploads %llu, non-zero texels %zu\n",
               counter("texture_uploads") - uploads7, null7);
        EXPECT(counter("texture_uploads") == uploads7 && null7 == 0);
        for (ID3D12Resource* r : {t5, t6, t7}) {
            r->Release();
        }
        zc->Release();
    }

    // The module's books: the texture table against its ledger row (a moved host texture left the row).
    typedef size_t (*CountFn)();
    CountFn audit = (CountFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsMemAudit");
    const size_t findings = audit ? audit() : ~(size_t)0;
    printf("ledger audit: %zu findings\n", findings);
    EXPECT(findings == 0);

    for (ID3D12Resource* r : {t1, t2, t3, target, upload, readback}) {
        if (r) {
            r->Release();
        }
    }
    rtv->Release();
    XMemMapPhysicalPages(W, 16, nullptr);
    XMemFreePhysicalPages(16, pages);
    printf("cpu-texture: %d checks, %d failed%s\n", g_checks, g_failed, old_path ? " (control)" : "");
    return g_failed ? 3 : 0;
}
