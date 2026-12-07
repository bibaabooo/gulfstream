// xstest --depth-twin: twins of depth resources (xs_twin.cpp; src\d3d12_xs\README.md "Depth twins and the stencil
// home"), with the host's debug layer on. The title's way: depth textures with unordered access, written through UAVs
// between enhanced barriers into and out of UAV layouts, read as depth. Checks:
//   A. every 16-bit code: a D16_UNORM_S8_UINT (118) texture of 256 x 256 written through an R16_UINT UAV with texel i =
//      code i, out of the UAV layout into depth write: (1) a copy of its depth plane reads every code back; (2) 65,536
//      one-texel quads, quad i at z = i * asfloat(0x37800080) with the depth test EQUAL, each light their own texel
//      (the GPU's float -> D16 conversion of i * 65537 / 2^32 gives i for every i), and the same at i + 1 lights none;
//   B. the 1024-class fixture (the title's class rectangles): classes 0..1023 written through an R16_UNORM UAV as
//      class / 65535 after a DISCARD into the UAV layout, then 1024 full-target rectangles at class * asfloat(0x37800080)
//      with EQUAL, in rising and in falling order: every texel is lit by its own class alone;
//   C. the stencil home: a stencil clear (0x5A) of a 118 depth view and R8_UINT UAV writes of plane 1 read back through
//      a stencil view (X16_TYPELESS_G8_UINT, 120): G is the stencil, R and B zero, A one; all 256 values;
//   D. per-slice copies (the shadow maps: D16 arrays written by UAVs): a 3-slice R16_TYPELESS depth array cleared to
//      three values, slice 1 alone into and out of a UAV layout around a checkerboard write: slices 0 and 2 keep their
//      clear, slice 1's other texels too (the copy depth -> twin at the way in), one copy each way;
//   E. counters, and no host debug-layer message;
//   F. aliases: two placed 118 textures of the same shape over the same title memory (as the title makes its depth
//      targets) share one twin: UAV writes through a view of one, the barriers into and out of the UAV layout on the
//      other, its depth reads back every write. Control XL_DEPTH_TWIN_SHARE=0 (a twin per record) fails it.
//   G. (audit S6.2) a depth twin made by its view holds no memory until the first barrier into a UAV layout binds one
//      tile and copies the depth in; control XL_DEPTH_TWIN_LAZY=0 fails it. H. (S6.3) copies of every mip and slice are
//      one CopyResource; control XL_DEPTH_TWIN_WHOLE=0 fails it. I. (S6.3) out of a UAV layout with DISCARD: no copy.
//   J. (S1) a queue's common layout on a twinned depth is counted. K. (S2) a compute queue's UAV layout on a direct list
//      is counted as not direct and left as before. L. a UAV without a description on a twinned depth is a view of the
//      twin. M. a depth view with ArraySize -1: its stencil clear covers the slices there are (read back).
//   O. a D32_FLOAT_S8X24_UINT (19) depth (the world's 2560 x 1440 targets) through an R32_FLOAT UAV of its depth twin:
//      half the texels written, the clear copied in and back elsewhere, the stencil plane untouched; the R8 view of plane
//      1 is a null view by name (no stencil twin for D32S8 yet). The control XL_DEPTH_TWIN=0 fails it. The D32S8 twins
//      are opt-in (XL_DEPTH_TWIN_D32S8=1, set here when unset); the control XL_DEPTH_TWIN_D32S8=0 (the default of the
//      module: null views, as before depthfix) fails O alone. With XL_D3D_DRED=1 the twin's UAV view carries the DRED
//      twin mark (one view counted); the control =0 under DRED fails that too.
// xstest --depth-twin redo (AUDIT-merge-fable S1/N1/N2/N3; XL_TEST_BIND_BEGIN_STALL_US=20 set here):
//   N. a title thread writes an R16_UINT UAV of a D16S8 depth into entry D while this thread stores a guest copy into D
//      and binds D's table: the writes the bind meets are made again under D's stripe (plain_redone >= 1); the twin is
//      made once, before the begins, never under a stripe (twin_under_stripe 0); each title view counts once; D then
//      writes every code through the twin (read back). Control XL_TEST_TWIN_MAKE_IN_BODY=1 (the twin asked for in the
//      body, again in the redo under the stripe, counted per pass) fails by under_stripe and by the count.
// Controls (build.cmd): XL_DEPTH_TWIN=0 (no twins: the module before) and XL_DEPTH_TWIN_COPY=0 (twins, no copies) FAIL.
#include <d3d12_xs.h>
#include <xmem.h>

#include <intrin.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

#include "xs_test.h"
#include "xstest_twin_codes_cs.h"
#include "xstest_twin_checker_cs.h"
#include "xstest_twin_classes_cs.h"
#include "xstest_twin_stencil_write_cs.h"
#include "xstest_twin_stencil_read_cs.h"
#include "xstest_twin_depth32_cs.h"
#include "xstest_twin_quad_vs.h"
#include "xstest_twin_quad_ps.h"

namespace {

int g_failed, g_checks;
bool g_redo_mode;   // xstest --depth-twin redo: check N alone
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

decltype(&XsTestCounter) g_counter;
decltype(&XsTestMessageCount) g_message_count;
decltype(&XsTestMessage) g_message;
uint64_t counter(const char* name) { return g_counter ? g_counter(name) : ~0ull; }

constexpr UINT N = 256;            // the 118 textures: N x N, every 16-bit code once
constexpr UINT SN = 64;            // the depth array: SN x SN x 3
constexpr DXGI_FORMAT kD16S8 = (DXGI_FORMAT)118, kR16X8 = (DXGI_FORMAT)119, kX16G8 = (DXGI_FORMAT)120;

uint32_t class_of(uint32_t x, uint32_t y) { return (x + y * 256u) * 263u & 1023u; }   // as xstest_twin.hlsl

struct Ctx {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12GraphicsCommandList7* l7 = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 value = 0;
    HANDLE event = nullptr;
    std::vector<std::function<void()>> owned;   // releases, last first
    template <class T> T* own(T* p) {
        owned.push_back([p] { p->Release(); });
        return p;
    }
    ~Ctx() {
        for (auto it = owned.rbegin(); it != owned.rend(); ++it) (*it)();
        if (l7) l7->Release();
        if (list) list->Release();
        if (allocator) allocator->Release();
        if (fence) fence->Release();
        if (queue) queue->Release();
        if (event) CloseHandle(event);
        if (device) device->Release();
    }
    // Records, executes and waits for one list.
    bool run(const std::function<void(ID3D12GraphicsCommandList7*)>& record) {
        allocator->Reset();
        list->Reset(allocator, nullptr);
        record(l7);
        if (FAILED(list->Close())) {
            printf("  FAILED: Close\n");
            return false;
        }
        ID3D12CommandList* lists[1] = {list};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, ++value);
        if (fence->GetCompletedValue() < value) {
            fence->SetEventOnCompletion(value, event);
            WaitForSingleObject(event, 30000);
        }
        if (fence->GetCompletedValue() < value) {
            printf("  FAILED: the list did not finish\n");
            return false;
        }
        return true;
    }
};

void texture_barrier(ID3D12GraphicsCommandList7* l, ID3D12Resource* r, D3D12_BARRIER_SYNC sb, D3D12_BARRIER_SYNC sa,
                     D3D12_BARRIER_ACCESS ab, D3D12_BARRIER_ACCESS aa, D3D12_BARRIER_LAYOUT lb, D3D12_BARRIER_LAYOUT la,
                     D3D12_BARRIER_SUBRESOURCE_RANGE range = {0xFFFFFFFFu, 0, 0, 0, 0, 0},
                     D3D12_TEXTURE_BARRIER_FLAGS flags = D3D12_TEXTURE_BARRIER_FLAG_NONE) {
    D3D12_TEXTURE_BARRIER b{};
    b.SyncBefore = sb;
    b.SyncAfter = sa;
    b.AccessBefore = ab;
    b.AccessAfter = aa;
    b.LayoutBefore = lb;
    b.LayoutAfter = la;
    b.pResource = r;
    b.Subresources = range;
    b.Flags = flags;
    D3D12_BARRIER_GROUP g{};
    g.Type = D3D12_BARRIER_TYPE_TEXTURE;
    g.NumBarriers = 1;
    g.pTextureBarriers = &b;
    l->Barrier(1, &g);
}
void buffer_barrier(ID3D12GraphicsCommandList7* l, ID3D12Resource* r, D3D12_BARRIER_SYNC sb, D3D12_BARRIER_SYNC sa,
                    D3D12_BARRIER_ACCESS ab, D3D12_BARRIER_ACCESS aa) {
    D3D12_BUFFER_BARRIER b{sb, sa, ab, aa, r, 0, UINT64_MAX};
    D3D12_BARRIER_GROUP g{};
    g.Type = D3D12_BARRIER_TYPE_BUFFER;
    g.NumBarriers = 1;
    g.pBufferBarriers = &b;
    l->Barrier(1, &g);
}

const D3D12_BARRIER_SYNC S_ALL = D3D12_BARRIER_SYNC_ALL, S_DS = D3D12_BARRIER_SYNC_DEPTH_STENCIL,
                         S_CS = D3D12_BARRIER_SYNC_COMPUTE_SHADING, S_COPY = D3D12_BARRIER_SYNC_COPY,
                         S_RT = D3D12_BARRIER_SYNC_RENDER_TARGET, S_NONE = D3D12_BARRIER_SYNC_NONE;
const D3D12_BARRIER_ACCESS A_DSW = D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, A_UAV = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
                           A_SR = D3D12_BARRIER_ACCESS_SHADER_RESOURCE, A_CS = D3D12_BARRIER_ACCESS_COPY_SOURCE,
                           A_RT = D3D12_BARRIER_ACCESS_RENDER_TARGET, A_NONE = D3D12_BARRIER_ACCESS_NO_ACCESS;
const D3D12_BARRIER_LAYOUT L_DSW = D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, L_UAV = D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                           L_SR = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, L_CS = D3D12_BARRIER_LAYOUT_COPY_SOURCE,
                           L_RT = D3D12_BARRIER_LAYOUT_RENDER_TARGET, L_UNDEF = D3D12_BARRIER_LAYOUT_UNDEFINED;

struct Readback {
    ID3D12Resource* buffer = nullptr;
    UINT64 size = 0;
    std::vector<uint8_t> bytes;
    bool fetch() {
        void* p = nullptr;
        const D3D12_RANGE all{0, (SIZE_T)size}, none{0, 0};
        if (FAILED(buffer->Map(0, &all, &p))) return false;
        bytes.assign((const uint8_t*)p, (const uint8_t*)p + size);
        buffer->Unmap(0, &none);
        return true;
    }
    uint16_t u16(UINT64 at) const { return *(const uint16_t*)&bytes[at]; }
    uint32_t u32(UINT64 at) const { return *(const uint32_t*)&bytes[at]; }
};

int run_tests() {
    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    D3D12ConfigureVirtualMemoryX(&memory);
    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    Ctx c;
    HR(D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&c.device)));
    HMODULE m = GetModuleHandleW(L"d3d12_xs.dll");
    g_counter = (decltype(g_counter))GetProcAddress(m, "XsTestCounter");
    g_message_count = (decltype(g_message_count))GetProcAddress(m, "XsTestMessageCount");
    g_message = (decltype(g_message))GetProcAddress(m, "XsTestMessage");
    if (!g_counter || !g_message_count || !g_message) {
        printf("FAILED: d3d12_xs.dll has no test exports\n");
        return 1;
    }
    ID3D12Device* device = c.device;
    D3D12XBOX_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HR(device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&c.queue)));
    HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&c.allocator)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HR(device->CreateCommandListX(&ld, c.allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&c.list)));
    HR(c.list->QueryInterface(IID_GRAPHICS_PPV_ARGS(&c.l7)));
    c.list->Close();
    HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&c.fence)));
    c.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const uint32_t messages0 = g_message_count();
    const char* const names[] = {"twin_depth_twins", "twin_stencil_homes", "twin_uav_views", "twin_stencil_uav_views",
                                 "twin_stencil_srvs", "twin_copies_to_twin", "twin_copies_to_depth", "twin_discards",
                                 "twin_stencil_clears", "twin_stencil_syncs", "twin_not_direct", "twin_legacy",
                                 "twin_make_failed", "twin_copy_bytes", "twin_entered", "twin_uav_unseen",
                                 "twin_whole_copies", "twin_out_unbound", "twin_placed"};
    constexpr int kNames = sizeof names / sizeof names[0];
    uint64_t base[kNames];
    for (int i = 0; i < kNames; i++) base[i] = counter(names[i]);
    auto delta = [&](const char* name) {
        for (int i = 0; i < kNames; i++)
            if (!strcmp(names[i], name)) return counter(name) - base[i];
        return ~0ull;
    };

    // Resources.
    D3D12_HEAP_PROPERTIES gpu{}, readback_heap{};
    gpu.Type = D3D12_HEAP_TYPE_DEFAULT;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    ID3D12Device10* device10 = nullptr;   // textures in enhanced-barrier layouts (the title's way): no legacy interop
    HR(device->QueryInterface(IID_GRAPHICS_PPV_ARGS(&device10)));
    c.own(device10);
    auto texture = [&](DXGI_FORMAT f, UINT w, UINT slices, D3D12_RESOURCE_FLAGS flags, D3D12_BARRIER_LAYOUT layout) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = w;
        d.DepthOrArraySize = (UINT16)slices;
        d.MipLevels = 1;
        d.Format = f;
        d.SampleDesc.Count = 1;
        d.Flags = flags;
        ID3D12Resource* r = nullptr;
        D3D12_RESOURCE_DESC1 d1{};
        memcpy(&d1, &d, sizeof d);
        const HRESULT hr = device10->CreateCommittedResource3(&gpu, D3D12_HEAP_FLAG_NONE, &d1, layout, nullptr, nullptr, 0,
                                                              nullptr, IID_GRAPHICS_PPV_ARGS(&r));
        if (FAILED(hr)) printf("FAILED %#lx: a texture of format %u\n", hr, (unsigned)f);
        return r ? c.own(r) : nullptr;
    };
    auto buffer = [&](UINT64 size, bool readback, D3D12_RESOURCE_STATES state) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = readback ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ID3D12Resource* r = nullptr;
        device->CreateCommittedResource(readback ? &readback_heap : &gpu, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                        IID_GRAPHICS_PPV_ARGS(&r));
        return r ? c.own(r) : nullptr;
    };
    const auto depth_uav = (D3D12_RESOURCE_FLAGS)(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource* d1 = texture(kD16S8, N, 1, depth_uav, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE);   // A and C
    ID3D12Resource* d2 = texture(kD16S8, N, 1, depth_uav, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE);   // B
    ID3D12Resource* shadow = texture(DXGI_FORMAT_R16_TYPELESS, SN, 3, depth_uav, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE);   // D
    ID3D12Resource* target = texture(DXGI_FORMAT_R32_UINT, N, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                     D3D12_BARRIER_LAYOUT_RENDER_TARGET);
    ID3D12Resource* result = buffer(2 * N * N * 4, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!d1 || !d2 || !shadow || !target || !result) return 1;
    Readback depth_a{buffer(N * N * 2, true, D3D12_RESOURCE_STATE_COPY_DEST), N * N * 2};
    Readback lit_a{buffer(N * N * 4, true, D3D12_RESOURCE_STATE_COPY_DEST), N * N * 4};
    Readback lit_up{buffer(N * N * 4, true, D3D12_RESOURCE_STATE_COPY_DEST), N * N * 4};
    Readback lit_down{buffer(N * N * 4, true, D3D12_RESOURCE_STATE_COPY_DEST), N * N * 4};
    Readback stencil_r{buffer(2 * N * N * 4, true, D3D12_RESOURCE_STATE_COPY_DEST), 2 * N * N * 4};
    Readback slices{buffer(3 * SN * 256, true, D3D12_RESOURCE_STATE_COPY_DEST), 3 * SN * 256};
    for (const Readback* r : {&depth_a, &lit_a, &lit_up, &lit_down, &stencil_r, &slices}) {
        if (!r->buffer) return 1;
    }

    // Views. Shader-visible: 0 R16_UINT UAV of d1, 1 R16_UNORM UAV of d2, 2 R8_UINT UAV of d1's plane 1, 3 the stencil
    // view (120) of d1, 4 R16_UINT UAV of the depth array. DSVs: 0 d1, 1 d2, 2-4 the array's slices. RTV 0 the target.
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* views = nullptr;
    HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&views)));
    c.own(views);
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap* dsvs = nullptr;
    HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&dsvs)));
    c.own(dsvs);
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap* rtvs = nullptr;
    HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&rtvs)));
    c.own(rtvs);
    const UINT vs = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT ds = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    auto cpu = [&](UINT i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = views->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)i * vs;
        return h;
    };
    auto gpu_view = [&](UINT i) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = views->GetGPUDescriptorHandleForHeapStart();
        h.ptr += (UINT64)i * vs;
        return h;
    };
    auto dsv = [&](UINT i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = dsvs->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)i * ds;
        return h;
    };
    auto uav = [&](ID3D12Resource* r, DXGI_FORMAT f, UINT slices, UINT plane, UINT at) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = f;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        u.Texture2DArray.ArraySize = slices;
        u.Texture2DArray.PlaneSlice = plane;
        device->CreateUnorderedAccessView(r, nullptr, &u, cpu(at));
    };
    uav(d1, DXGI_FORMAT_R16_UINT, 1, 0, 0);
    uav(d2, DXGI_FORMAT_R16_UNORM, 1, 0, 1);
    uav(d1, DXGI_FORMAT_R8_UINT, 1, 1, 2);
    uav(shadow, DXGI_FORMAT_R16_UINT, 3, 0, 4);
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = kX16G8;
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Texture2DArray.MipLevels = 1;
        s.Texture2DArray.ArraySize = 1;
        s.Texture2DArray.PlaneSlice = 1;
        device->CreateShaderResourceView(d1, &s, cpu(3));
    }
    {
        D3D12_DEPTH_STENCIL_VIEW_DESC d{};
        d.Format = kD16S8;
        d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(d1, &d, dsv(0));
        device->CreateDepthStencilView(d2, &d, dsv(1));
        d.Format = DXGI_FORMAT_D16_UNORM;
        d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.ArraySize = 1;
        for (UINT s = 0; s < 3; s++) {
            d.Texture2DArray.FirstArraySlice = s;
            device->CreateDepthStencilView(shadow, &d, dsv(2 + s));
        }
        D3D12_RENDER_TARGET_VIEW_DESC r{};
        r.Format = DXGI_FORMAT_R32_UINT;
        r.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(target, &r, rtvs->GetCPUDescriptorHandleForHeapStart());
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();

    // Root signatures and pipelines.
    auto root_signature = [&](const D3D12_ROOT_PARAMETER1* params, UINT n) -> ID3D12RootSignature* {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
        rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd.Desc_1_1.NumParameters = n;
        rd.Desc_1_1.pParameters = params;
        ID3DBlob* blob = nullptr;
        if (FAILED(D3D12SerializeVersionedRootSignature(&rd, &blob, nullptr))) return nullptr;
        ID3D12RootSignature* rs = nullptr;
        device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs));
        blob->Release();
        return rs ? c.own(rs) : nullptr;
    };
    const D3D12_DESCRIPTOR_RANGE1 uav_range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
    const D3D12_DESCRIPTOR_RANGE1 srv_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
    D3D12_ROOT_PARAMETER1 pa[4]{};
    pa[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    pa[0].DescriptorTable = {1, &uav_range};
    pa[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    pa[1].DescriptorTable = {1, &srv_range};
    pa[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    pa[2].Descriptor.ShaderRegister = 1;   // (the title's registers must not overlap; the host's follow the rule)
    pa[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    pa[3].Constants.Num32BitValues = 4;
    ID3D12RootSignature* rs_compute = root_signature(pa, 4);
    D3D12_ROOT_PARAMETER1 pb[1]{};
    pb[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    pb[0].Constants.Num32BitValues = 4;
    ID3D12RootSignature* rs_draw = root_signature(pb, 1);
    if (!rs_compute || !rs_draw) {
        printf("FAILED: root signatures\n");
        return 1;
    }
    const uint64_t real0 = counter("real_pipelines");
    auto compute = [&](const void* code, size_t size) -> ID3D12PipelineState* {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = rs_compute;
        d.CS = {code, size};
        ID3D12PipelineState* p = nullptr;
        device->CreateComputePipelineState(&d, IID_GRAPHICS_PPV_ARGS(&p));
        return p ? c.own(p) : nullptr;
    };
    ID3D12PipelineState* p_codes = compute(xstest_twin_codes_cs, sizeof xstest_twin_codes_cs);
    ID3D12PipelineState* p_checker = compute(xstest_twin_checker_cs, sizeof xstest_twin_checker_cs);
    ID3D12PipelineState* p_classes = compute(xstest_twin_classes_cs, sizeof xstest_twin_classes_cs);
    ID3D12PipelineState* p_swrite = compute(xstest_twin_stencil_write_cs, sizeof xstest_twin_stencil_write_cs);
    ID3D12PipelineState* p_sread = compute(xstest_twin_stencil_read_cs, sizeof xstest_twin_stencil_read_cs);
    ID3D12PipelineState* p_depth32 = compute(xstest_twin_depth32_cs, sizeof xstest_twin_depth32_cs);
    ID3D12PipelineState* p_quad = nullptr;
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = rs_draw;
        d.VS = {xstest_twin_quad_vs, sizeof xstest_twin_quad_vs};
        d.PS = {xstest_twin_quad_ps, sizeof xstest_twin_quad_ps};
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = ~0u;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.DepthStencilState.DepthEnable = TRUE;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
        d.DSVFormat = kD16S8;
        d.SampleDesc.Count = 1;
        device->CreateGraphicsPipelineState(&d, IID_GRAPHICS_PPV_ARGS(&p_quad));
        if (p_quad) c.own(p_quad);
    }
    if (!p_codes || !p_checker || !p_classes || !p_swrite || !p_sread || !p_depth32 || !p_quad) {
        printf("FAILED: pipelines\n");
        return 1;
    }
    const ULONGLONG deadline = GetTickCount64() + 30000;
    while (counter("real_pipelines") < real0 + 7 && GetTickCount64() < deadline) Sleep(10);
    printf("pipelines: %llu of 7 real\n", counter("real_pipelines") - real0);
    if (counter("real_pipelines") < real0 + 7) return 1;

    auto dispatch = [&](ID3D12GraphicsCommandList7* l, ID3D12PipelineState* p, UINT view, UINT32 slice, UINT32 size,
                        UINT32 pattern, UINT32 offset, UINT groups) {
        l->SetComputeRootSignature(rs_compute);
        l->SetPipelineState(p);
        l->SetComputeRootDescriptorTable(0, gpu_view(view));
        l->SetComputeRootDescriptorTable(1, gpu_view(3));
        l->SetComputeRootUnorderedAccessView(2, result->GetGPUVirtualAddress());
        const UINT32 k[4] = {slice, size, pattern, offset};
        l->SetComputeRoot32BitConstants(3, 4, k, 0);
        l->Dispatch(groups, groups, 1);
    };
    const D3D12_VIEWPORT viewport{0, 0, (float)N, (float)N, 0, 1};
    const D3D12_RECT scissor{0, 0, (LONG)N, (LONG)N};
    auto draw_setup = [&](ID3D12GraphicsCommandList7* l, UINT depth_view) {
        const D3D12_CPU_DESCRIPTOR_HANDLE d = dsv(depth_view);
        l->OMSetRenderTargets(1, &rtv, FALSE, &d);
        l->RSSetViewports(1, &viewport);
        l->RSSetScissorRects(1, &scissor);
        l->SetGraphicsRootSignature(rs_draw);
        l->SetPipelineState(p_quad);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    };
    auto draw_args = [&](ID3D12GraphicsCommandList7* l, UINT32 mode, UINT32 first, UINT32 bias) {
        const UINT32 k[4] = {mode, first, N, bias};
        l->SetGraphicsRoot32BitConstants(0, 4, k, 0);
    };
    auto copy_texture = [&](ID3D12GraphicsCommandList7* l, ID3D12Resource* from, UINT sub, DXGI_FORMAT f, UINT w,
                            UINT bpp, ID3D12Resource* to, UINT64 offset) {
        D3D12_TEXTURE_COPY_LOCATION t{}, s{};
        t.pResource = to;
        t.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        t.PlacedFootprint.Offset = offset;
        t.PlacedFootprint.Footprint = {f, w, w, 1, (w * bpp + 255) & ~255u};
        s.pResource = from;
        s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        s.SubresourceIndex = sub;
        l->CopyTextureRegion(&t, 0, 0, 0, &s, nullptr);
    };
    auto target_to_copy = [&](ID3D12GraphicsCommandList7* l, Readback& to) {
        texture_barrier(l, target, S_RT, S_COPY, A_RT, A_CS, L_RT, L_CS);
        copy_texture(l, target, 0, DXGI_FORMAT_R32_UINT, N, 4, to.buffer, 0);
        texture_barrier(l, target, S_COPY, S_RT, A_CS, A_RT, L_CS, L_RT);
    };
    const UINT32 zero[4] = {0, 0, 0, 0};
    // Host debug-layer warnings and errors since `from` (notes on clear values and the like not counted), the first said.
    auto messages_said = [&](uint32_t from, uint32_t skip_from, uint32_t skip, uint32_t* notes) {
        uint32_t said = 0;
        for (uint32_t i = from; i < g_message_count(); i++) {
            if (i >= skip_from && i < skip_from + skip) continue;
            char text[300];
            const int id = g_message(i, text, sizeof text);
            if (id == 820 || id == 821 || id == 989 || id == 1328) {
                (*notes)++;
                continue;
            }
            if (said++ < 12) printf("  host #%d: %.280s\n", id, text);
        }
        return said;
    };

    // N. (xstest --depth-twin redo) A twinned UAV written by a title thread against a bind's guest copy into its entry.
    if (g_redo_mode) {
        ID3D12Resource* dr = texture(kD16S8, N, 1, depth_uav, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE);
        Readback depth_n{buffer(N * N * 2, true, D3D12_RESOURCE_STATE_COPY_DEST), N * N * 2};
        if (!dr || !depth_n.buffer) return 1;
        // W: a buffer UAV in a CPU-only heap; its 16 native bytes are what the title copies into D itself (a guest copy,
        // resolved by the bind of D's table: the bind's write into D under D's stripe).
        hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ID3D12DescriptorHeap* sources = nullptr;
        HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&sources)));
        c.own(sources);
        const D3D12_CPU_DESCRIPTOR_HANDLE w = sources->GetCPUDescriptorHandleForHeapStart();
        D3D12_UNORDERED_ACCESS_VIEW_DESC bu{};
        bu.Format = DXGI_FORMAT_R32_UINT;
        bu.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        bu.Buffer.NumElements = 64;
        device->CreateUnorderedAccessView(result, nullptr, &bu, w);
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = kD16S8;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(dr, &dv, dsv(6));
        const UINT D = 10;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R16_UINT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        u.Texture2DArray.ArraySize = 1;
        const uint64_t redone0 = counter("plain_redone"), views0 = counter("twin_uav_views"),
                       twins0 = counter("twin_depth_twins"), under0 = counter("twin_under_stripe");
        const uint32_t messages_n0 = g_message_count();
        std::atomic<uint32_t> go{0}, done{0};
        std::atomic<bool> stop{false};
        std::thread title([&] {
            uint32_t seen = 0, seed = 991;
            while (!stop.load(std::memory_order_relaxed)) {
                const uint32_t k = go.load(std::memory_order_acquire);
                if (k == seen) {
                    YieldProcessor();
                    continue;
                }
                seen = k;
                seed = seed * 1664525u + 1013904223u;
                const uint64_t until = __rdtsc() + uint64_t(seed >> 24) * 300;   // (0..~20 us: across the bind's write)
                while (__rdtsc() < until) YieldProcessor();
                device->CreateUnorderedAccessView(dr, nullptr, &u, cpu(D));
                done.store(k, std::memory_order_release);
            }
        });
        uint64_t rounds = 0;
        const ULONGLONG end = GetTickCount64() + 3000;
        while (GetTickCount64() < end && rounds < 5000 && !(rounds >= 200 && counter("plain_redone") - redone0 >= 4)) {
            const uint32_t k = uint32_t(++rounds);
            memcpy(D3D12XboxGetWritePointer(cpu(D)), D3D12XboxGetCachedReadPointer(w), 16);
            go.store(k, std::memory_order_release);
            c.allocator->Reset();
            c.list->Reset(c.allocator, nullptr);
            ID3D12DescriptorHeap* heaps[1] = {views};
            c.list->SetDescriptorHeaps(1, heaps);
            c.list->SetComputeRootSignature(rs_compute);
            c.list->SetComputeRootDescriptorTable(0, gpu_view(D));
            c.list->Close();
            while (done.load(std::memory_order_acquire) != k) YieldProcessor();
        }
        stop = true;
        title.join();
        const uint64_t redone = counter("plain_redone") - redone0, views_n = counter("twin_uav_views") - views0,
                       twins = counter("twin_depth_twins") - twins0, under_stripe = counter("twin_under_stripe") - under0;
        bool ran_n = c.run([&](ID3D12GraphicsCommandList7* l) {
            ID3D12DescriptorHeap* heaps[1] = {views};
            l->SetDescriptorHeaps(1, heaps);
            l->ClearDepthStencilView(dsv(6), D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            texture_barrier(l, dr, S_DS, S_CS, A_DSW, A_UAV, L_DSW, L_UAV);
            dispatch(l, p_codes, D, 0, N, 0x5A5A, 0, N / 8);
            texture_barrier(l, dr, S_CS, S_COPY, A_UAV, A_CS, L_UAV, L_CS);
            copy_texture(l, dr, 0, kR16X8, N, 2, depth_n.buffer, 0);
            texture_barrier(l, dr, S_COPY, S_DS, A_CS, A_DSW, L_CS, L_DSW);
        });
        EXPECT(ran_n);
        uint32_t right = 0;
        if (ran_n && depth_n.fetch()) {
            for (uint32_t i = 0; i < N * N; i++) right += depth_n.u16((i / N) * 512 + (i % N) * 2) == ((i ^ 0x5A5Au) & 0xFFFFu);
        }
        uint32_t notes = 0;
        const uint32_t said = messages_said(messages_n0, 0, 0, &notes);
        printf("N. a twinned R16_UINT UAV of a D16S8 depth written by a title thread against a bind's guest copy into its "
               "entry: %llu rounds, title writes made again under the stripe %llu; depth twins made %llu (once), UAV views "
               "on twins %llu (one per title view), twins asked for under a stripe %llu; every code through D's view %u of "
               "65536; host messages %u (notes %u)\n",
               rounds, redone, twins, views_n, under_stripe, right, said, notes);
        EXPECT(rounds >= 100);
        EXPECT(redone >= 1);
        EXPECT(twins == 1);
        EXPECT(views_n == rounds);
        EXPECT(under_stripe == 0);
        EXPECT(right == N * N);
        EXPECT(said == 0);
        return 0;
    }

    // A. Every code; the stencil clear of C is here too (a depth view's clear of both planes).
    const uint64_t to_twin_a0 = counter("twin_copies_to_twin"), to_depth_a0 = counter("twin_copies_to_depth");
    bool ran = c.run([&](ID3D12GraphicsCommandList7* l) {
        ID3D12DescriptorHeap* heaps[1] = {views};
        l->SetDescriptorHeaps(1, heaps);
        l->ClearDepthStencilView(dsv(0), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0x5A, 0, nullptr);
        texture_barrier(l, d1, S_DS, S_CS, A_DSW, A_UAV, L_DSW, L_UAV);
        dispatch(l, p_codes, 0, 0, N, 0, 0, N / 8);
        texture_barrier(l, d1, S_CS, S_DS, A_UAV, A_DSW, L_UAV, L_DSW);
        l->ClearRenderTargetView(rtv, (const float*)zero, 0, nullptr);
        draw_setup(l, 0);
        draw_args(l, 0, 0, 0);
        l->DrawInstanced(4, N * N, 0, 0);
        draw_args(l, 0, 0, 1);   // one code higher: EQUAL must fail everywhere (writes would carry bit 20)
        l->DrawInstanced(4, N * N, 0, 0);
        texture_barrier(l, d1, S_DS, S_COPY, A_DSW, A_CS, L_DSW, L_CS);
        copy_texture(l, d1, 0, kR16X8, N, 2, depth_a.buffer, 0);
        texture_barrier(l, d1, S_COPY, S_DS, A_CS, A_DSW, L_CS, L_DSW);
        target_to_copy(l, lit_a);
    });
    EXPECT(ran);
    if (ran && depth_a.fetch() && lit_a.fetch()) {
        uint32_t codes_ok = 0, lit_ok = 0, first_bad = ~0u;
        for (uint32_t i = 0; i < N * N; i++) {
            codes_ok += depth_a.u16((i / N) * 512 + (i % N) * 2) == i;
            const bool lit = lit_a.u32((i / N) * 1024 + (i % N) * 4) == i + 1;
            lit_ok += lit;
            if (!lit && first_bad == ~0u) first_bad = i;
        }
        printf("A. every code: depth readback %u of 65536 codes exact; EQUAL at i * asfloat(0x37800080): %u of 65536 texels "
               "lit by their own code alone (first other: %d, holding %#x); copies depth->twin %llu, twin->depth %llu\n",
               codes_ok, lit_ok, first_bad == ~0u ? -1 : (int)first_bad,
               first_bad == ~0u ? 0u : lit_a.u32((first_bad / N) * 1024 + (first_bad % N) * 4),
               counter("twin_copies_to_twin") - to_twin_a0, counter("twin_copies_to_depth") - to_depth_a0);
        EXPECT(codes_ok == N * N);
        EXPECT(lit_ok == N * N);
    }

    // B. The 1024-class fixture.
    ran = c.run([&](ID3D12GraphicsCommandList7* l) {
        ID3D12DescriptorHeap* heaps[1] = {views};
        l->SetDescriptorHeaps(1, heaps);
        texture_barrier(l, d2, S_NONE, S_CS, A_NONE, A_UAV, L_UNDEF, L_UAV, {0xFFFFFFFFu, 0, 0, 0, 0, 0},
                        D3D12_TEXTURE_BARRIER_FLAG_DISCARD);
        dispatch(l, p_classes, 1, 0, N, 0, 0, N / 8);
        texture_barrier(l, d2, S_CS, S_DS, A_UAV, A_DSW, L_UAV, L_DSW);
        l->ClearRenderTargetView(rtv, (const float*)zero, 0, nullptr);
        draw_setup(l, 1);
        for (UINT32 k = 0; k < 1024; k++) {
            draw_args(l, 1, k, 0);
            l->DrawInstanced(4, 1, 0, 0);
        }
        target_to_copy(l, lit_up);
        l->ClearRenderTargetView(rtv, (const float*)zero, 0, nullptr);
        draw_setup(l, 1);
        for (UINT32 k = 1024; k-- > 0;) {
            draw_args(l, 1, k, 0);
            l->DrawInstanced(4, 1, 0, 0);
        }
        target_to_copy(l, lit_down);
    });
    EXPECT(ran);
    if (ran && lit_up.fetch() && lit_down.fetch()) {
        uint32_t up = 0, down = 0;
        std::vector<uint32_t> per_class(1024);
        for (uint32_t y = 0; y < N; y++) {
            for (uint32_t x = 0; x < N; x++) {
                const uint32_t want = class_of(x, y) + 1;
                const bool u = lit_up.u32(y * 1024 + x * 4) == want, d = lit_down.u32(y * 1024 + x * 4) == want;
                up += u;
                down += d;
                per_class[want - 1] += u && d;
            }
        }
        uint32_t classes = 0;
        for (uint32_t k = 0; k < 1024; k++) classes += per_class[k] == 64;
        printf("B. 1024 classes: texels lit by their own class, draws rising %u of 65536, falling %u of 65536; classes "
               "with all 64 texels right %u of 1024\n", up, down, classes);
        EXPECT(up == N * N);
        EXPECT(down == N * N);
        EXPECT(classes == 1024);
    }

    // C. The stencil home: the clear (A), then UAV writes of plane 1, both read through the stencil view.
    const D3D12_BARRIER_SUBRESOURCE_RANGE plane1{0, 1, 0, 1, 1, 1};
    ran = c.run([&](ID3D12GraphicsCommandList7* l) {
        ID3D12DescriptorHeap* heaps[1] = {views};
        l->SetDescriptorHeaps(1, heaps);
        texture_barrier(l, d1, S_DS, S_CS, A_DSW, A_SR, L_DSW, L_SR, plane1);
        dispatch(l, p_sread, 0, 0, N, 0, 0, N / 8);
        texture_barrier(l, d1, S_CS, S_CS, A_SR, A_UAV, L_SR, L_UAV, plane1);
        dispatch(l, p_swrite, 2, 0, N, 0x33, 0, N / 8);
        texture_barrier(l, d1, S_CS, S_CS, A_UAV, A_SR, L_UAV, L_SR, plane1);
        dispatch(l, p_sread, 0, 0, N, 0, N * N * 4, N / 8);
        texture_barrier(l, d1, S_CS, S_DS, A_SR, A_DSW, L_SR, L_DSW, plane1);
        buffer_barrier(l, result, S_CS, S_COPY, A_UAV, A_CS);
        l->CopyBufferRegion(stencil_r.buffer, 0, result, 0, stencil_r.size);
        buffer_barrier(l, result, S_COPY, S_CS, A_CS, A_UAV);
    });
    EXPECT(ran);
    if (ran && stencil_r.fetch()) {
        uint32_t cleared = 0, written = 0, first_bad = ~0u;
        bool seen[256] = {};
        for (uint32_t y = 0; y < N; y++) {
            for (uint32_t x = 0; x < N; x++) {
                const uint32_t i = x + y * N;
                cleared += stencil_r.u32(i * 4) == (0x5Au | 1u << 24);
                const uint32_t v = (x ^ (y * 3u) ^ 0x33u) & 0xFFu;
                const uint32_t got = stencil_r.u32(N * N * 4 + i * 4);
                written += got == (v | 1u << 24);
                if (got == (v | 1u << 24)) seen[v] = true;
                if (got != (v | 1u << 24) && first_bad == ~0u) first_bad = i;
            }
        }
        uint32_t values = 0;
        for (bool s : seen) values += s;
        printf("C. stencil view (120) of the stencil home: after the clear (0x5A) %u of 65536 texels (G 0x5A, R 0, B 0, A 1), "
               "after R8_UINT UAV writes %u of 65536 (all of %u stencil values; first other %d: %#x)\n",
               cleared, written, values, first_bad == ~0u ? -1 : (int)first_bad,
               first_bad == ~0u ? 0u : stencil_r.u32(N * N * 4 + first_bad * 4));
        EXPECT(cleared == N * N);
        EXPECT(written == N * N);
        EXPECT(values == 256);
    }

    // D. One slice of a depth array, alone.
    const uint64_t to_twin_d0 = counter("twin_copies_to_twin"), to_depth_d0 = counter("twin_copies_to_depth");
    const uint16_t clear_codes[3] = {0x1111, 0x2222, 0x3333};
    const D3D12_BARRIER_SUBRESOURCE_RANGE slice1{0, 1, 1, 1, 0, 1};
    ran = c.run([&](ID3D12GraphicsCommandList7* l) {
        ID3D12DescriptorHeap* heaps[1] = {views};
        l->SetDescriptorHeaps(1, heaps);
        for (UINT s = 0; s < 3; s++) {
            l->ClearDepthStencilView(dsv(2 + s), D3D12_CLEAR_FLAG_DEPTH, clear_codes[s] / 65535.0f, 0, 0, nullptr);
        }
        texture_barrier(l, shadow, S_DS, S_CS, A_DSW, A_UAV, L_DSW, L_UAV, slice1);
        dispatch(l, p_checker, 4, 1, SN, 7, 0, SN / 8);
        texture_barrier(l, shadow, S_CS, S_DS, A_UAV, A_DSW, L_UAV, L_DSW, slice1);
        texture_barrier(l, shadow, S_DS, S_COPY, A_DSW, A_CS, L_DSW, L_CS);
        for (UINT s = 0; s < 3; s++) {
            copy_texture(l, shadow, s, DXGI_FORMAT_R16_TYPELESS, SN, 2, slices.buffer, (UINT64)s * SN * 256);
        }
        texture_barrier(l, shadow, S_COPY, S_DS, A_CS, A_DSW, L_CS, L_DSW);
    });
    EXPECT(ran);
    if (ran && slices.fetch()) {
        uint32_t right[3] = {}, kept = 0, written = 0;
        for (uint32_t s = 0; s < 3; s++) {
            for (uint32_t y = 0; y < SN; y++) {
                for (uint32_t x = 0; x < SN; x++) {
                    const uint16_t got = slices.u16(s * SN * 256 + y * 256 + x * 2);
                    uint16_t want = clear_codes[s];
                    const bool even = ((x ^ y) & 1) == 0;
                    if (s == 1 && even) want = (uint16_t)((x * 3 + y * 5 + 7) & 0xFFFF);
                    right[s] += got == want;
                    if (s == 1) (even ? written : kept) += got == want;
                }
            }
        }
        const uint64_t to_twin = counter("twin_copies_to_twin") - to_twin_d0, to_depth = counter("twin_copies_to_depth") - to_depth_d0;
        printf("D. depth array, slice 1 alone through a UAV: slice 0 %u, slice 1 %u (written %u of 2048, kept %u of 2048), "
               "slice 2 %u of 4096 texels right; copies depth->twin %llu, twin->depth %llu (one subresource each)\n",
               right[0], right[1], written, kept, right[2], to_twin, to_depth);
        EXPECT(right[0] == SN * SN);
        EXPECT(right[1] == SN * SN);
        EXPECT(right[2] == SN * SN);
        EXPECT(to_twin == 1);
        EXPECT(to_depth == 1);
    }

    // F. Aliases: the UAV view on alias 2, the barriers on alias 1, alias 1's depth read back.
    {
        constexpr UINT AN = 64;
        void* memory = XMemVirtualAlloc(nullptr, 2u << 20, 0x20003000, 0x183, 0x22004);
        ID3D12Device11* device11 = nullptr;
        HR(device->QueryInterface(IID_GRAPHICS_PPV_ARGS(&device11)));
        c.own(device11);
        D3D12_RESOURCE_DESC1 ad{};
        ad.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        ad.Width = ad.Height = AN;
        ad.DepthOrArraySize = 1;
        ad.MipLevels = 1;
        ad.Format = kD16S8;
        ad.SampleDesc.Count = 1;
        ad.Flags = depth_uav;
        ID3D12Resource *alias1 = nullptr, *alias2 = nullptr;
        EXPECT(memory != nullptr);
        if (!memory) return 1;
        HR(device11->CreatePlacedResourceX1((D3D12_GPU_VIRTUAL_ADDRESS)memory, &ad, L_DSW, nullptr, IID_GRAPHICS_PPV_ARGS(&alias1)));
        c.own(alias1);
        HR(device11->CreatePlacedResourceX1((D3D12_GPU_VIRTUAL_ADDRESS)memory, &ad, L_DSW, nullptr, IID_GRAPHICS_PPV_ARGS(&alias2)));
        c.own(alias2);
        Readback alias_r{buffer(AN * 256, true, D3D12_RESOURCE_STATE_COPY_DEST), AN * 256};
        if (!alias_r.buffer) return 1;
        const uint64_t shared0 = counter("twin_shared_records");
        uav(alias2, DXGI_FORMAT_R16_UINT, 1, 0, 5);
        D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = kD16S8;
        dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(alias1, &dd, dsv(5));
        ran = c.run([&](ID3D12GraphicsCommandList7* l) {
            ID3D12DescriptorHeap* heaps[1] = {views};
            l->SetDescriptorHeaps(1, heaps);
            l->ClearDepthStencilView(dsv(5), D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            texture_barrier(l, alias1, S_DS, S_CS, A_DSW, A_UAV, L_DSW, L_UAV);
            dispatch(l, p_codes, 5, 0, AN, 0x1234, 0, AN / 8);
            texture_barrier(l, alias1, S_CS, S_COPY, A_UAV, A_CS, L_UAV, L_CS);
            copy_texture(l, alias1, 0, kR16X8, AN, 2, alias_r.buffer, 0);
            texture_barrier(l, alias1, S_COPY, S_DS, A_CS, A_DSW, L_CS, L_DSW);
        });
        EXPECT(ran);
        if (ran && alias_r.fetch()) {
            uint32_t right = 0;
            for (uint32_t y = 0; y < AN; y++)
                for (uint32_t x = 0; x < AN; x++) right += alias_r.u16(y * 256 + x * 2) == (((x + y * AN) ^ 0x1234u) & 0xFFFFu);
            const uint64_t shared = counter("twin_shared_records") - shared0;
            printf("F. aliases (same memory and shape): UAV writes through alias 2, barriers on alias 1: %u of %u texels of "
                   "alias 1's depth right; records that found an alias's twin %llu\n", right, AN * AN, shared);
            EXPECT(right == AN * AN);
            EXPECT(shared == 1);
        }
    }

    // G. Memory at the first barrier into a UAV layout (audit S6.2): a depth twin made by its UAV view holds no memory;
    // the barrier into the UAV layout binds one 64 KiB tile and copies the depth in (the clear survives where the UAV does
    // not write). H. Whole-resource copies (S6.3): both copies of G are one CopyResource each. Controls (build.cmd):
    // XL_DEPTH_TWIN_LAZY=0 fails G, XL_DEPTH_TWIN_WHOLE=0 fails H.
    ID3D12Resource* lazy = texture(DXGI_FORMAT_R16_TYPELESS, SN, 1, depth_uav, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE);
    Readback lazy_r{buffer(SN * 256, true, D3D12_RESOURCE_STATE_COPY_DEST), SN * 256};
    if (!lazy || !lazy_r.buffer) return 1;
    {
        const uint64_t bytes0 = counter("twin_bytes"), entered0 = counter("twin_entered"), twins0 = counter("twin_depth_twins");
        const uint64_t placed0 = counter("twin_placed"), whole0 = counter("twin_whole_copies");
        uav(lazy, DXGI_FORMAT_R16_UINT, 1, 0, 6);
        D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = DXGI_FORMAT_D16_UNORM;
        dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(lazy, &dd, dsv(6));
        const uint64_t bytes_at_view = counter("twin_bytes") - bytes0, entered_at_view = counter("twin_entered") - entered0;
        const uint16_t lazy_clear = 0x4321;
        ran = c.run([&](ID3D12GraphicsCommandList7* l) {
            ID3D12DescriptorHeap* heaps[1] = {views};
            l->SetDescriptorHeaps(1, heaps);
            l->ClearDepthStencilView(dsv(6), D3D12_CLEAR_FLAG_DEPTH, lazy_clear / 65535.0f, 0, 0, nullptr);
            texture_barrier(l, lazy, S_DS, S_CS, A_DSW, A_UAV, L_DSW, L_UAV);
            dispatch(l, p_checker, 6, 0, SN, 9, 0, SN / 8);
            texture_barrier(l, lazy, S_CS, S_COPY, A_UAV, A_CS, L_UAV, L_CS);
            copy_texture(l, lazy, 0, DXGI_FORMAT_R16_TYPELESS, SN, 2, lazy_r.buffer, 0);
            texture_barrier(l, lazy, S_COPY, S_DS, A_CS, A_DSW, L_CS, L_DSW);
        });
        EXPECT(ran);
        if (ran && lazy_r.fetch()) {
            uint32_t written = 0, kept = 0;
            for (uint32_t y = 0; y < SN; y++) {
                for (uint32_t x = 0; x < SN; x++) {
                    const uint16_t got = lazy_r.u16(y * 256 + x * 2);
                    if (((x ^ y) & 1) == 0) {
                        written += got == (uint16_t)((x * 3 + y * 5 + 9) & 0xFFFF);
                    } else {
                        kept += got == lazy_clear;
                    }
                }
            }
            const uint64_t bytes = counter("twin_bytes") - bytes0, whole = counter("twin_whole_copies") - whole0;
            printf("G. memory at the first barrier into a UAV layout: twins made %llu; after the view: %llu bytes, entered %llu; "
                   "after the barrier: %llu bytes, entered %llu, placed %llu; texels written %u of 2048, kept (copied in) %u of "
                   "2048\nH. whole-resource copies (CopyResource) in G: %llu of 2\n",
                   counter("twin_depth_twins") - twins0, bytes_at_view, entered_at_view, bytes,
                   counter("twin_entered") - entered0, counter("twin_placed") - placed0, written, kept, whole);
            EXPECT(counter("twin_depth_twins") - twins0 == 1);
            EXPECT(bytes_at_view == 0);
            EXPECT(entered_at_view == 0);
            EXPECT(bytes == 65536);
            EXPECT(counter("twin_entered") - entered0 == 1);
            EXPECT(counter("twin_placed") - placed0 == 0);
            EXPECT(written == SN * SN / 2);
            EXPECT(kept == SN * SN / 2);
            EXPECT(whole == 2);
        }
    }

    // I. Out of the UAV layout with DISCARD (S6.3): no copy twin -> depth (the host depth's barrier discards from
    // UNDEFINED); J. a queue's common layout on a twinned depth (S1): counted (the twin cannot follow it), as before.
    {
        const uint64_t to_depth0 = counter("twin_copies_to_depth"), discards0 = counter("twin_discards");
        const uint64_t unseen0 = counter("twin_uav_unseen");
        ran = c.run([&](ID3D12GraphicsCommandList7* l) {
            ID3D12DescriptorHeap* heaps[1] = {views};
            l->SetDescriptorHeaps(1, heaps);
            texture_barrier(l, lazy, S_DS, S_CS, A_DSW, A_UAV, L_DSW, L_UAV);
            dispatch(l, p_checker, 6, 0, SN, 11, 0, SN / 8);
            texture_barrier(l, lazy, S_CS, S_DS, A_UAV, A_DSW, L_UAV, L_DSW, {0xFFFFFFFFu, 0, 0, 0, 0, 0},
                            D3D12_TEXTURE_BARRIER_FLAG_DISCARD);
            texture_barrier(l, lazy, S_DS, S_ALL, A_DSW, A_SR, L_DSW, D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON);
            texture_barrier(l, lazy, S_ALL, S_DS, A_SR, A_DSW, D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON, L_DSW);
        });
        EXPECT(ran);
        const uint64_t to_depth = counter("twin_copies_to_depth") - to_depth0, discards = counter("twin_discards") - discards0;
        const uint64_t unseen = counter("twin_uav_unseen") - unseen0;
        printf("I. out of the UAV layout with DISCARD: copies twin->depth %llu, discards %llu\nJ. DIRECT_QUEUE_COMMON on a "
               "twinned depth: counted %llu of 2\n", to_depth, discards, unseen);
        EXPECT(to_depth == 0);
        EXPECT(discards == 1);
        EXPECT(unseen == 2);
    }

    // L. A UAV without a description on a twinned depth: a view of the twin (before: the host depth's default view, refused
    // with a debug-layer error). M. A depth view with ArraySize -1 (every slice): its stencil clear covers the texture's
    // one slice (the stencil home's RTV and barriers with the count, not -1), read back through the stencil view.
    {
        ID3D12Resource* nd = texture(DXGI_FORMAT_D16_UNORM, SN, 1, depth_uav, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE);
        if (!nd) return 1;
        const uint64_t views0 = counter("twin_uav_views");
        device->CreateUnorderedAccessView(nd, nullptr, nullptr, cpu(7));
        const uint64_t redirected = counter("twin_uav_views") - views0;
        printf("L. a UAV without a description on a depth with UAV: views on its twin %llu of 1\n", redirected);
        EXPECT(redirected == 1);

        D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = kD16S8;
        dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        dd.Texture2DArray.ArraySize = UINT_MAX;
        device->CreateDepthStencilView(d1, &dd, dsv(7));
        const uint64_t clears0 = counter("twin_stencil_clears");
        ran = c.run([&](ID3D12GraphicsCommandList7* l) {
            ID3D12DescriptorHeap* heaps[1] = {views};
            l->SetDescriptorHeaps(1, heaps);
            l->ClearDepthStencilView(dsv(7), D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0x77, 0, nullptr);
            texture_barrier(l, d1, S_DS, S_CS, A_DSW, A_SR, L_DSW, L_SR, plane1);
            dispatch(l, p_sread, 0, 0, N, 0, 0, N / 8);
            texture_barrier(l, d1, S_CS, S_DS, A_SR, A_DSW, L_SR, L_DSW, plane1);
            buffer_barrier(l, result, S_CS, S_COPY, A_UAV, A_CS);
            l->CopyBufferRegion(stencil_r.buffer, 0, result, 0, stencil_r.size);
            buffer_barrier(l, result, S_COPY, S_CS, A_CS, A_UAV);
        });
        EXPECT(ran);
        if (ran && stencil_r.fetch()) {
            uint32_t right = 0;
            for (uint32_t i = 0; i < N * N; i++) right += stencil_r.u32(i * 4) == (0x77u | 1u << 24);
            printf("M. stencil clear (0x77) through a depth view with ArraySize -1: %u of 65536 texels; stencil clears %llu\n",
                   right, counter("twin_stencil_clears") - clears0);
            EXPECT(right == N * N);
            EXPECT(counter("twin_stencil_clears") - clears0 == 1);
        }
    }

    // O. D32_FLOAT_S8X24_UINT (19): an R32_FLOAT UAV of plane 0 is a view of its R32_TYPELESS twin (before: no twin, its
    // own initial E_INVALIDARG logged as the host's). Half the texels written; the clear (0.25) copied in and back.
    {
        ID3D12Resource* dd = texture((DXGI_FORMAT)19, N, 1, depth_uav, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE);
        Readback o_depth{buffer(N * 1024, true, D3D12_RESOURCE_STATE_COPY_DEST), N * 1024};
        Readback o_stencil{buffer(N * 256, true, D3D12_RESOURCE_STATE_COPY_DEST), N * 256};
        if (!dd || !o_depth.buffer || !o_stencil.buffer) return 1;
        const uint64_t views0 = counter("twin_uav_views"), twins0 = counter("twin_depth_twins"),
                       failed0 = counter("twin_make_failed"), copies0 = counter("twin_copies_to_depth"),
                       d32_twins0 = counter("twin_d32s8_twins"), d32_in0 = counter("twin_d32s8_copies_to_twin"),
                       d32_out0 = counter("twin_d32s8_copies_to_depth"), d32_bytes0 = counter("twin_d32s8_copy_bytes"),
                       dred0 = counter("twin_dred_views");
        uav(dd, DXGI_FORMAT_R32_FLOAT, 1, 0, 8);
        uav(dd, DXGI_FORMAT_R8_UINT, 1, 1, 9);   // plane 1: no stencil twin for D32S8, a null view by name
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(dd, &dv, dsv(6));
        const UINT32 pattern = 0x2468ACE;
        ran = c.run([&](ID3D12GraphicsCommandList7* l) {
            ID3D12DescriptorHeap* heaps[1] = {views};
            l->SetDescriptorHeaps(1, heaps);
            l->ClearDepthStencilView(dsv(6), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.25f, 0x33, 0, nullptr);
            texture_barrier(l, dd, S_DS, S_CS, A_DSW, A_UAV, L_DSW, L_UAV);
            dispatch(l, p_depth32, 8, 0, N, pattern, 0, N / 8);
            texture_barrier(l, dd, S_CS, S_DS, A_UAV, A_DSW, L_UAV, L_DSW);
            texture_barrier(l, dd, S_DS, S_COPY, A_DSW, A_CS, L_DSW, L_CS);
            copy_texture(l, dd, 0, DXGI_FORMAT_R32_TYPELESS, N, 4, o_depth.buffer, 0);
            copy_texture(l, dd, 1, DXGI_FORMAT_R8_TYPELESS, N, 1, o_stencil.buffer, 0);
            texture_barrier(l, dd, S_COPY, S_DS, A_CS, A_DSW, L_CS, L_DSW);
        });
        EXPECT(ran);
        if (ran && o_depth.fetch() && o_stencil.fetch()) {
            uint32_t o_written = 0, o_kept = 0, o_stencil_kept = 0;
            for (uint32_t y = 0; y < N; y++) {
                for (uint32_t x = 0; x < N; x++) {
                    const uint32_t got = o_depth.u32(y * 1024 + x * 4);
                    if (((x ^ y) & 1) == 0) o_written += got == (0x3F000000u | (((x + y * N) * 2654435761u ^ pattern) & 0x7FFFFFu));
                    else o_kept += got == 0x3E800000u;   // 0.25f
                    o_stencil_kept += o_stencil.bytes[y * 256 + x] == 0x33;
                }
            }
            const uint64_t views_o = counter("twin_uav_views") - views0, twins_o = counter("twin_depth_twins") - twins0,
                           failed_o = counter("twin_make_failed") - failed0, copies_o = counter("twin_copies_to_depth") - copies0;
            const uint64_t d32_twins_o = counter("twin_d32s8_twins") - d32_twins0,
                           d32_in_o = counter("twin_d32s8_copies_to_twin") - d32_in0,
                           d32_out_o = counter("twin_d32s8_copies_to_depth") - d32_out0,
                           d32_bytes_o = counter("twin_d32s8_copy_bytes") - d32_bytes0,
                           dred_views_o = counter("twin_dred_views") - dred0;
            printf("O. D32_FLOAT_S8X24_UINT (19) through an R32_FLOAT UAV of its depth twin: written %u of %u, kept (the clear, "
                   "copied in and back) %u of %u, stencil plane kept %u of %u; depth twins made %llu, UAV views on twins %llu "
                   "(plane 1's R8 view a null view by name), twins not made %llu, copies twin->depth %llu (per subresource)\n",
                   o_written, N * N / 2, o_kept, N * N / 2, o_stencil_kept, N * N, twins_o, views_o, failed_o, copies_o);
            EXPECT(o_written == N * N / 2);
            EXPECT(o_kept == N * N / 2);
            EXPECT(o_stencil_kept == N * N);
            EXPECT(twins_o == 1);
            EXPECT(views_o == 1);
            EXPECT(failed_o == 0);
            // the D32S8 counters apart (XL_DEPTH_TWIN_D32S8): one twin, one plane-0 copy each way of N x N x 4 bytes
            printf("O. D32S8 counters: twins made %llu, copies depth->twin %llu, twin->depth %llu, %llu bytes; with "
                   "XL_D3D_DRED: views of twins written %llu (the R32 UAV; plane 1's null view is none)\n",
                   d32_twins_o, d32_in_o, d32_out_o, d32_bytes_o, dred_views_o);
            EXPECT(d32_twins_o == 1);
            EXPECT(d32_in_o == 1);
            EXPECT(d32_out_o == 1);
            EXPECT(d32_bytes_o == 2ull * N * N * 4);
            if (GetEnvironmentVariableW(L"XL_D3D_DRED", nullptr, 0)) {
                EXPECT(dred_views_o == 1);   // the DRED twin mark (build.cmd: XL_D3D_DRED=1 run; control without twins)
            }
        }
    }

    // K. A compute queue's UAV layout on a direct list (S2): left as before and counted with the non-direct barriers. The
    // host refuses that layout on a direct list (one debug-layer error, excused below), so the list is recorded, not run.
    uint32_t excused = 0, excused_from = 0;
    {
        const uint64_t not_direct0 = counter("twin_not_direct");
        excused_from = g_message_count();
        c.allocator->Reset();
        c.list->Reset(c.allocator, nullptr);
        texture_barrier(c.l7, lazy, S_DS, S_CS, A_DSW, A_UAV, L_DSW, D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS);
        c.list->Close();
        excused = g_message_count() - excused_from;
        const uint64_t not_direct = counter("twin_not_direct") - not_direct0;
        printf("K. COMPUTE_QUEUE_UNORDERED_ACCESS on a direct list: counted as not direct %llu of 1 (host messages %u, "
               "excused)\n", not_direct, excused);
        EXPECT(not_direct == 1);
    }

    // E. Counters and messages.
    printf("E. counters (this run):");
    for (int i = 0; i < kNames; i++) printf(" %s %llu", names[i] + 5, delta(names[i]));
    printf("\n");
    EXPECT(delta("twin_depth_twins") == 7);   // d1, d2, the array, the aliases' one, G's, L's, O's
    EXPECT(delta("twin_entered") == 6);       // all but L's (never in a UAV layout: no memory)
    EXPECT(delta("twin_stencil_homes") == 1);
    EXPECT(delta("twin_uav_views") == 7);
    EXPECT(delta("twin_stencil_uav_views") == 1);
    EXPECT(delta("twin_stencil_srvs") == 1);
    EXPECT(delta("twin_stencil_clears") == 2);
    EXPECT(delta("twin_discards") == 2);      // B's way in, I's way out
    EXPECT(delta("twin_not_direct") == 1);    // K
    EXPECT(delta("twin_uav_unseen") == 2);    // J
    EXPECT(delta("twin_out_unbound") == 0);
    EXPECT(delta("twin_placed") == 0);
    EXPECT(delta("twin_make_failed") == 0);
    // Not counted: notes that say nothing about this mechanism (#820/#821 a clear without an optimised clear value,
    // #989 CheckFeatureSupport superseded, #1328 a buffer's initial state ignored); K's (the host refuses the layout it
    // is meant to see).
    uint32_t notes = 0;
    const uint32_t said = messages_said(messages0, excused_from, excused, &notes);
    printf("host debug-layer messages (warnings and errors): %u (and %u notes on clear values and the like)\n", said, notes);
    EXPECT(said == 0);
    return 0;
}

}  // namespace

int depth_twin_tests(const char* which) {
    g_redo_mode = which && !strcmp(which, "redo");
    printf("xstest --depth-twin%s\n", g_redo_mode ? " redo" : "");
    SetEnvironmentVariableW(L"XL_D3D_DEBUG", L"1");
    if (g_redo_mode) {
        wchar_t v[16];
        if (!GetEnvironmentVariableW(L"XL_TEST_BIND_BEGIN_STALL_US", v, 16)) {
            SetEnvironmentVariableW(L"XL_TEST_BIND_BEGIN_STALL_US", L"20");   // the bind's write held across the title's
        }
    }
    wchar_t d32s8[4];
    if (!GetEnvironmentVariableW(L"XL_DEPTH_TWIN_D32S8", d32s8, 4)) {
        SetEnvironmentVariableW(L"XL_DEPTH_TWIN_D32S8", L"1");   // check O is about the opt-in (control: =0)
    }
    wchar_t lazy[4];
    if (!GetEnvironmentVariableW(L"XL_DEPTH_TWIN_LAZY", lazy, 4)) {
        SetEnvironmentVariableW(L"XL_DEPTH_TWIN_LAZY", L"1");   // check G is about the opt-in (control: =0)
    }
    const int setup = run_tests();
    printf("depth-twin: %d checks, %d failed%s\n", g_checks, g_failed, setup ? " (set-up failed)" : "");
    return setup ? setup : g_failed ? 3 : 0;
}
