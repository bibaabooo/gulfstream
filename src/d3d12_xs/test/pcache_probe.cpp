// pcache_probe: host-only experiments for the persistent caches of the pipeline path (README "Persistent caches").
//
//   pcache_probe sampler <dir>   static samplers: pipelines compiled now vs loaded from an ID3D12PipelineLibrary vs
//                                created from a cached blob (GetCachedBlob), in this process and in a second one that
//                                makes its root signatures in another order (with decoys first); bit-for-bit compare.
//                                Optional 3rd argument, words for the second process (default "reverse before"):
//                                reverse, before / after (6 decoy root signatures), heap (16 heap samplers made first),
//                                debug (the host's debug layer); a refused blob prints its HRESULT
//   pcache_probe sampler-release <dir> [decoys]   one process: blobs created again after their pipelines were
//                                released (and other static samplers used meanwhile): refused / different / same
//   pcache_probe fs <dir>        can a library file be replaced while a view of it is mapped (MoveFileEx, POSIX rename)
//   pcache_probe session <dir> <folder of translator cache files>
//                                ID3D12ShaderCacheSession as a key/value store of DXIL blobs vs one file per key
//   pcache_probe features        the device's shader cache support flags; ShaderCacheControl
//
// Runs from run\ (the Agility SDK's runtime in run\D3D12). Writes only into <dir> (outside the tree).
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "pcache_probe_vs.h"
#include "pcache_probe_ps.h"
#include "pcache_probe_cs.h"

extern "C" {
__declspec(dllexport) extern const UINT D3D12SDKVersion = D3D12_SDK_VERSION;
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}

using Microsoft::WRL::ComPtr;

#define CHECK(x)                                                                                    \
    do {                                                                                            \
        HRESULT hr_ = (x);                                                                          \
        if (FAILED(hr_)) {                                                                          \
            printf("FAILED %#lx: %s (line %d)\n", hr_, #x, __LINE__);                               \
            exit(2);                                                                                \
        }                                                                                           \
    } while (0)

static double now_ms() {
    static LARGE_INTEGER f = [] {
        LARGE_INTEGER v;
        QueryPerformanceFrequency(&v);
        return v;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

static bool write_file(const std::wstring& path, const void* data, size_t size) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(f, data, (DWORD)size, &put, nullptr) && put == size;
    CloseHandle(f);
    return ok;
}
static std::vector<uint8_t> read_file(const std::wstring& path) {
    std::vector<uint8_t> out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    out.resize((size_t)size.QuadPart);
    DWORD got = 0;
    if (!ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr) || got != out.size()) out.clear();
    CloseHandle(f);
    return out;
}

// ---- device ------------------------------------------------------------------------------------------------------
static bool g_debug_layer;   // sampler-load "debug": the second process runs with the host's debug layer (#887)

struct Gpu {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device10> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t fence_value = 0;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    void start() {
        if (g_debug_layer) {
            ComPtr<ID3D12Debug> debug;
            CHECK(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
            debug->EnableDebugLayer();
        }
        CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
        CHECK(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)));
        CHECK(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&device)));
        D3D12_COMMAND_QUEUE_DESC q{};
        CHECK(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)));
        CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
        CHECK(list->Close());
        CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }
    void begin() {
        CHECK(allocator->Reset());
        CHECK(list->Reset(allocator.Get(), nullptr));
    }
    void submit_and_wait() {
        CHECK(list->Close());
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        CHECK(queue->Signal(fence.Get(), ++fence_value));
        CHECK(fence->SetEventOnCompletion(fence_value, event));
        WaitForSingleObject(event, 10000);
    }
    ComPtr<ID3D12Resource> buffer(size_t size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES heap{type};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> r;
        CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)));
        return r;
    }
};

// ---- the scene: three textures, a target, a UAV image, and the descriptor heap ------------------------------------
constexpr UINT kSize = 128;
constexpr UINT kVariants = 8;
struct Scene {
    ComPtr<ID3D12Resource> lut, mips, depth, target, image, readback;
    ComPtr<ID3D12DescriptorHeap> heap, rtv;
    UINT inc = 0;

    void upload(Gpu& g, ID3D12Resource* dst, UINT subresources, const std::vector<std::vector<uint8_t>>& data) {
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(subresources);
        std::vector<UINT> rows(subresources);
        std::vector<UINT64> row_bytes(subresources);
        UINT64 total = 0;
        D3D12_RESOURCE_DESC d = dst->GetDesc();
        g.device->GetCopyableFootprints(&d, 0, subresources, 0, fp.data(), rows.data(), row_bytes.data(), &total);
        auto up = g.buffer((size_t)total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        uint8_t* p = nullptr;
        CHECK(up->Map(0, nullptr, (void**)&p));
        for (UINT s = 0; s < subresources; s++) {
            const uint8_t* src = data[s].data();
            UINT depth = fp[s].Footprint.Depth;
            for (UINT z = 0; z < depth; z++) {
                for (UINT y = 0; y < rows[s]; y++) {
                    memcpy(p + fp[s].Offset + (size_t)z * fp[s].Footprint.RowPitch * rows[s] + (size_t)y * fp[s].Footprint.RowPitch,
                           src + ((size_t)z * rows[s] + y) * row_bytes[s], (size_t)row_bytes[s]);
                }
            }
        }
        up->Unmap(0, nullptr);
        g.begin();
        for (UINT s = 0; s < subresources; s++) {
            D3D12_TEXTURE_COPY_LOCATION to{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            to.SubresourceIndex = s;
            D3D12_TEXTURE_COPY_LOCATION from{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            from.PlacedFootprint = fp[s];
            g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Transition.pResource = dst;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
        g.list->ResourceBarrier(1, &b);
        g.submit_and_wait();
    }

    ComPtr<ID3D12Resource> texture(Gpu& g, D3D12_RESOURCE_DIMENSION dim, UINT w, UINT h, UINT d, UINT mips_count,
                                   DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES heap_props{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = dim;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = (UINT16)d;
        desc.MipLevels = (UINT16)mips_count;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = flags;
        ComPtr<ID3D12Resource> r;
        D3D12_CLEAR_VALUE clear{format};
        CHECK(g.device->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ? &clear : nullptr,
                                                IID_PPV_ARGS(&r)));
        return r;
    }

    void make(Gpu& g) {
        // a lookup table with steep, non-linear content (linear vs point filtering differ everywhere)
        const UINT L = 17;
        lut = texture(g, D3D12_RESOURCE_DIMENSION_TEXTURE3D, L, L, L, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE,
                      D3D12_RESOURCE_STATE_COPY_DEST);
        std::vector<std::vector<uint8_t>> lut_data(1, std::vector<uint8_t>(L * L * L * 4));
        for (UINT i = 0; i < L * L * L; i++) {
            uint32_t h = i * 2654435761u;
            h ^= h >> 13;
            lut_data[0][i * 4 + 0] = (uint8_t)(h);
            lut_data[0][i * 4 + 1] = (uint8_t)(h >> 8);
            lut_data[0][i * 4 + 2] = (uint8_t)(i * 255 / (L * L * L));
            lut_data[0][i * 4 + 3] = (uint8_t)(h >> 16);
        }
        upload(g, lut.Get(), 1, lut_data);
        // a 64x64 texture with 7 mips, each mip its own colour plus a checker
        mips = texture(g, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64, 64, 1, 7, DXGI_FORMAT_R8G8B8A8_UNORM,
                       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        std::vector<std::vector<uint8_t>> mip_data(7);
        for (UINT m = 0; m < 7; m++) {
            UINT s = 64 >> m;
            mip_data[m].resize(s * s * 4);
            for (UINT y = 0; y < s; y++)
                for (UINT x = 0; x < s; x++) {
                    uint8_t* p = &mip_data[m][(y * s + x) * 4];
                    bool on = ((x ^ y) & 1) != 0;
                    p[0] = (uint8_t)(m * 40 + (on ? 20 : 0));
                    p[1] = (uint8_t)(255 - m * 36);
                    p[2] = (uint8_t)(on ? 250 : 10);
                    p[3] = 255;
                }
        }
        upload(g, mips.Get(), 7, mip_data);
        depth = texture(g, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 32, 32, 1, 1, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_COPY_DEST);
        std::vector<std::vector<uint8_t>> depth_data(1, std::vector<uint8_t>(32 * 32 * 4));
        for (UINT i = 0; i < 32 * 32; i++) {
            float v = (float)((i * 7919) % 1024) / 1023.0f;
            memcpy(&depth_data[0][i * 4], &v, 4);
        }
        upload(g, depth.Get(), 1, depth_data);
        target = texture(g, D3D12_RESOURCE_DIMENSION_TEXTURE2D, kSize, kSize, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
                         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
        image = texture(g, D3D12_RESOURCE_DIMENSION_TEXTURE2D, kSize, kSize, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        readback = g.buffer(kSize * kSize * 8, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        CHECK(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
        inc = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE at = heap->GetCPUDescriptorHandleForHeapStart();
        g.device->CreateShaderResourceView(lut.Get(), nullptr, at);
        at.ptr += inc;
        g.device->CreateShaderResourceView(mips.Get(), nullptr, at);
        at.ptr += inc;
        g.device->CreateShaderResourceView(depth.Get(), nullptr, at);
        at.ptr += inc;
        g.device->CreateUnorderedAccessView(image.Get(), nullptr, nullptr, at);
        D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        CHECK(g.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtv)));
        g.device->CreateRenderTargetView(target.Get(), nullptr, rtv->GetCPUDescriptorHandleForHeapStart());
    }

    // Draws (or dispatches) with the pipeline and returns the picture's bytes.
    std::vector<uint8_t> render(Gpu& g, ID3D12RootSignature* root, ID3D12PipelineState* pso, bool compute) {
        g.begin();
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        g.list->SetDescriptorHeaps(1, heaps);
        D3D12_GPU_DESCRIPTOR_HANDLE base = heap->GetGPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE uav = base;
        uav.ptr += inc * 3;
        ID3D12Resource* src = compute ? image.Get() : target.Get();
        if (compute) {
            g.list->SetComputeRootSignature(root);
            g.list->SetComputeRootDescriptorTable(0, base);
            g.list->SetComputeRootDescriptorTable(1, uav);
            g.list->SetPipelineState(pso);
            g.list->Dispatch(kSize / 8, kSize / 8, 1);
        } else {
            g.list->SetGraphicsRootSignature(root);
            g.list->SetGraphicsRootDescriptorTable(0, base);
            g.list->SetGraphicsRootDescriptorTable(1, uav);
            g.list->SetPipelineState(pso);
            D3D12_CPU_DESCRIPTOR_HANDLE r = rtv->GetCPUDescriptorHandleForHeapStart();
            g.list->OMSetRenderTargets(1, &r, FALSE, nullptr);
            D3D12_VIEWPORT vp{0, 0, (float)kSize, (float)kSize, 0, 1};
            D3D12_RECT sc{0, 0, (LONG)kSize, (LONG)kSize};
            g.list->RSSetViewports(1, &vp);
            g.list->RSSetScissorRects(1, &sc);
            g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g.list->DrawInstanced(3, 1, 0, 0);
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Transition.pResource = src;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = compute ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g.list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, kSize, kSize, 1, kSize * 8};
        D3D12_TEXTURE_COPY_LOCATION from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        g.list->ResourceBarrier(1, &b);
        g.submit_and_wait();
        std::vector<uint8_t> out(kSize * kSize * 8);
        void* p = nullptr;
        CHECK(readback->Map(0, nullptr, &p));
        memcpy(out.data(), p, out.size());
        readback->Unmap(0, nullptr);
        return out;
    }
};

// ---- root signatures with static samplers, and the pipelines ------------------------------------------------------
static D3D12_STATIC_SAMPLER_DESC sampler_variant(UINT v, bool decoy) {
    D3D12_STATIC_SAMPLER_DESC s{};
    s.ShaderRegister = 0;
    s.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    s.MaxLOD = D3D12_FLOAT32_MAX;
    s.MaxAnisotropy = 1;
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    if (decoy) {   // samplers no real pipeline has: they take the driver's first slots in the second process
        s.Filter = (v & 1) ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_ANISOTROPIC;
        s.MaxAnisotropy = 2 + v;
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        s.MipLODBias = 3.0f - v;
        return s;
    }
    switch (v) {
    case 0: s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; break;   // the colour-grading case
    case 1: s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT; break;
    case 2:
        s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        break;
    case 3:
        s.Filter = D3D12_FILTER_ANISOTROPIC;
        s.MaxAnisotropy = 16;
        s.MipLODBias = -1.5f;
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        break;
    case 4:
        s.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        s.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
        s.MinLOD = 1;
        s.MaxLOD = 2;
        break;
    case 5:
        s.Filter = D3D12_FILTER_MINIMUM_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        break;
    case 6:
        s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        s.MipLODBias = 2.5f;
        break;
    default:
        s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
        s.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
        break;
    }
    return s;
}

static ComPtr<ID3D12RootSignature> make_root(Gpu& g, UINT v, bool decoy) {
    D3D12_DESCRIPTOR_RANGE1 srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, 0};
    D3D12_DESCRIPTOR_RANGE1 uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0};
    D3D12_ROOT_PARAMETER1 params[2]{};
    params[0].ParameterType = params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1, &srv};
    params[1].DescriptorTable = {1, &uav};
    D3D12_STATIC_SAMPLER_DESC samplers[2] = {sampler_variant(v, decoy), {}};
    samplers[1] = samplers[0];
    samplers[1].ShaderRegister = 1;
    samplers[1].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    samplers[1].ComparisonFunc = (v & 1) ? D3D12_COMPARISON_FUNC_GREATER : D3D12_COMPARISON_FUNC_LESS_EQUAL;
    samplers[1].AddressU = samplers[1].AddressV = samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[1].MaxAnisotropy = 1;
    samplers[1].MipLODBias = 0;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC d{D3D_ROOT_SIGNATURE_VERSION_1_1};
    d.Desc_1_1 = {2, params, 2, samplers, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, errors;
    CHECK(D3D12SerializeVersionedRootSignature(&d, &blob, &errors));
    ComPtr<ID3D12RootSignature> root;
    CHECK(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
    return root;
}

static D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics_desc(ID3D12RootSignature* root, const void* cached, size_t cached_size) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.VS = {pcache_probe_vs, sizeof pcache_probe_vs};
    d.PS = {pcache_probe_ps, sizeof pcache_probe_ps};
    for (auto& t : d.BlendState.RenderTarget) t.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = 0xFFFFFFFF;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.SampleDesc.Count = 1;
    d.CachedPSO = {cached, cached_size};
    return d;
}
static D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc(ID3D12RootSignature* root, const void* cached, size_t cached_size) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.CS = {pcache_probe_cs, sizeof pcache_probe_cs};
    d.CachedPSO = {cached, cached_size};
    return d;
}

static void name_of(wchar_t* out, UINT v, bool compute) { swprintf_s(out, 16, L"%s%u", compute ? L"cs" : L"gfx", v); }

struct Compare {
    UINT bad_images = 0, images = 0;
    uint64_t bad_pixels = 0;
};
static void compare(Compare& c, const std::vector<uint8_t>& want, const std::vector<uint8_t>& got, const char* what, UINT v,
                    bool compute) {
    c.images++;
    uint64_t bad = 0;
    for (size_t i = 0; i + 8 <= want.size() && i + 8 <= got.size(); i += 8) bad += memcmp(&want[i], &got[i], 8) != 0;
    if (bad || want.size() != got.size()) {
        c.bad_images++;
        c.bad_pixels += bad;
        auto half = [](uint16_t h) {
            uint32_t sign = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
            float f = e == 0 ? m / 1024.0f / 16384.0f : (1.0f + m / 1024.0f) * (float)ldexp(1.0, (int)e - 15);
            return sign ? -f : f;
        };
        float worst = 0;
        size_t at = 0;
        for (size_t i = 0; i + 2 <= want.size() && i + 2 <= got.size(); i += 2) {
            float d = fabsf(half(*(const uint16_t*)&want[i]) - half(*(const uint16_t*)&got[i]));
            if (d > worst) worst = d, at = i;
        }
        size_t px = at / 8;
        printf("  DIFFERENT: %s, %s variant %u: %llu of %u pixels, largest channel difference %.4f at pixel (%zu, %zu) "
               "channel %zu: %.4f instead of %.4f\n",
               what, compute ? "compute" : "graphics", v, bad, kSize * kSize, worst, px % kSize, px / kSize, (at % 8) / 2,
               half(*(const uint16_t*)&got[at]), half(*(const uint16_t*)&want[at]));
    }
}

static int sampler_store(const std::wstring& dir) {
    Gpu g;
    g.start();
    Scene scene;
    scene.make(g);
    ComPtr<ID3D12PipelineLibrary1> library;
    CHECK(g.device->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library)));
    std::vector<uint8_t> pictures;
    double compile_ms = 0;
    Compare same{};
    for (UINT v = 0; v < kVariants; v++) {
        auto root = make_root(g, v, false);
        for (int compute = 0; compute < 2; compute++) {
            ComPtr<ID3D12PipelineState> pso;
            double t = now_ms();
            if (compute) {
                auto d = compute_desc(root.Get(), nullptr, 0);
                CHECK(g.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso)));
            } else {
                auto d = graphics_desc(root.Get(), nullptr, 0);
                CHECK(g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)));
            }
            compile_ms += now_ms() - t;
            auto picture = scene.render(g, root.Get(), pso.Get(), compute);
            pictures.insert(pictures.end(), picture.begin(), picture.end());
            wchar_t name[16];
            name_of(name, v, compute);
            CHECK(library->StorePipeline(name, pso.Get()));
            ComPtr<ID3DBlob> cached;
            CHECK(pso->GetCachedBlob(&cached));
            write_file(dir + L"\\cached_" + name + L".bin", cached->GetBufferPointer(), cached->GetBufferSize());
            if (v == 0) printf("cached blob of %ls: %zu bytes\n", name, cached->GetBufferSize());
        }
    }
    std::vector<uint8_t> lib(library->GetSerializedSize());
    CHECK(library->Serialize(lib.data(), lib.size()));
    write_file(dir + L"\\library.bin", lib.data(), lib.size());
    write_file(dir + L"\\pictures.bin", pictures.data(), pictures.size());
    printf("process 1: %u pipelines compiled in %.1f ms, library %zu bytes\n", kVariants * 2, compile_ms, lib.size());
    // same process: a library re-created from its own bytes
    ComPtr<ID3D12PipelineLibrary1> again;
    CHECK(g.device->CreatePipelineLibrary(lib.data(), lib.size(), IID_PPV_ARGS(&again)));
    for (UINT v = 0; v < kVariants; v++) {
        auto root = make_root(g, v, false);
        for (int compute = 0; compute < 2; compute++) {
            wchar_t name[16];
            name_of(name, v, compute);
            ComPtr<ID3D12PipelineState> pso;
            if (compute) {
                auto d = compute_desc(root.Get(), nullptr, 0);
                CHECK(again->LoadComputePipeline(name, &d, IID_PPV_ARGS(&pso)));
            } else {
                auto d = graphics_desc(root.Get(), nullptr, 0);
                CHECK(again->LoadGraphicsPipeline(name, &d, IID_PPV_ARGS(&pso)));
            }
            auto picture = scene.render(g, root.Get(), pso.Get(), compute);
            std::vector<uint8_t> want(pictures.begin() + (v * 2 + compute) * picture.size(),
                                      pictures.begin() + (v * 2 + compute + 1) * picture.size());
            compare(same, want, picture, "library, same process", v, compute != 0);
        }
    }
    printf("process 1, library re-created from its bytes: %u of %u pictures differ\n", same.bad_images, same.images);
    return 0;
}

static int sampler_load(const std::wstring& dir, const std::wstring& how) {
    g_debug_layer = how.find(L"debug") != std::wstring::npos;
    Gpu g;
    g.start();
    Scene scene;
    scene.make(g);
    std::vector<uint8_t> pictures = read_file(dir + L"\\pictures.bin");
    const size_t picture_size = kSize * kSize * 8;
    if (pictures.size() != picture_size * kVariants * 2) {
        printf("no pictures of the first process\n");
        return 2;
    }
    // How the second process makes its root signatures: in the first one's order or reversed, with root signatures of
    // other static samplers ("decoys") before them, after them or none.
    const bool reverse = how.find(L"reverse") != std::wstring::npos;
    const bool before = how.find(L"before") != std::wstring::npos, after = how.find(L"after") != std::wstring::npos;
    // "heap": 16 samplers of their own written into a shader-visible sampler heap before the root signatures (the title
    // makes sampler heaps before or while the journal's root signatures are made; README "#887")
    const bool heap = how.find(L"heap") != std::wstring::npos;
    printf("process 2: root signatures in %s order, decoys %s%s%s\n", reverse ? "reverse" : "the same",
           before ? "before them" : after ? "after them" : "none", heap ? ", 16 heap samplers first" : "",
           g_debug_layer ? ", debug layer" : "");
    ComPtr<ID3D12DescriptorHeap> sampler_heap;
    if (heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        CHECK(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&sampler_heap)));
        const UINT step = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        for (UINT i = 0; i < 16; i++) {
            const D3D12_STATIC_SAMPLER_DESC st = sampler_variant(i, true);
            // (MaxAnisotropy at most 16: the first run of this probe wrote 17 and lost its device, 0x887a0005)
            D3D12_SAMPLER_DESC sd{st.Filter, st.AddressU, st.AddressV, st.AddressW, st.MipLODBias + 0.25f * i,
                                  st.MaxAnisotropy > 16 ? 16u : st.MaxAnisotropy, st.ComparisonFunc, {0, 0, 0, 0},
                                  st.MinLOD, st.MaxLOD};
            D3D12_CPU_DESCRIPTOR_HANDLE h = sampler_heap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)i * step;
            g.device->CreateSampler(&sd, h);
        }
    }
    std::vector<ComPtr<ID3D12RootSignature>> decoys, roots(kVariants);
    if (before)
        for (UINT d = 0; d < 6; d++) decoys.push_back(make_root(g, d, true));
    for (UINT i = 0; i < kVariants; i++) {
        UINT v = reverse ? kVariants - 1 - i : i;
        roots[v] = make_root(g, v, false);
    }
    if (after)
        for (UINT d = 0; d < 6; d++) decoys.push_back(make_root(g, d, true));
    // the library, read through a mapped view of its file (no copy)
    std::wstring lib_path = dir + L"\\library.bin";
    HANDLE f = CreateFileW(lib_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    HANDLE mapping = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    double t = now_ms();
    ComPtr<ID3D12PipelineLibrary1> library;
    HRESULT hr = g.device->CreatePipelineLibrary(view, (SIZE_T)size.QuadPart, IID_PPV_ARGS(&library));
    printf("process 2: library of %lld bytes from a mapped view: %#lx in %.2f ms\n", size.QuadPart, hr, now_ms() - t);
    if (FAILED(hr)) return 2;
    Compare from_library{}, from_blob{}, fresh{};
    double load_ms = 0, blob_ms = 0, compile_ms = 0;
    for (UINT v = 0; v < kVariants; v++) {
        for (int compute = 0; compute < 2; compute++) {
            wchar_t name[16];
            name_of(name, v, compute);
            const std::vector<uint8_t> want(pictures.begin() + (v * 2 + compute) * picture_size,
                                            pictures.begin() + (v * 2 + compute + 1) * picture_size);
            ID3D12RootSignature* root = roots[v].Get();
            // 1. compiled (first: nothing of this pipeline in the process yet; the driver's own disk cache may answer)
            ComPtr<ID3D12PipelineState> pso;
            t = now_ms();
            if (compute) {
                auto d = compute_desc(root, nullptr, 0);
                CHECK(g.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso)));
            } else {
                auto d = graphics_desc(root, nullptr, 0);
                CHECK(g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)));
            }
            compile_ms += now_ms() - t;
            compare(fresh, want, scene.render(g, root, pso.Get(), compute), "compiled, second process", v, compute);
            // 2. from the library
            pso.Reset();
            t = now_ms();
            if (compute) {
                auto d = compute_desc(root, nullptr, 0);
                CHECK(library->LoadComputePipeline(name, &d, IID_PPV_ARGS(&pso)));
            } else {
                auto d = graphics_desc(root, nullptr, 0);
                CHECK(library->LoadGraphicsPipeline(name, &d, IID_PPV_ARGS(&pso)));
            }
            load_ms += now_ms() - t;
            compare(from_library, want, scene.render(g, root, pso.Get(), compute), "library, second process", v, compute);
            // 3. from the cached blob
            std::vector<uint8_t> blob = read_file(dir + L"\\cached_" + name + L".bin");
            pso.Reset();
            t = now_ms();
            if (compute) {
                auto d = compute_desc(root, blob.data(), blob.size());
                hr = g.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
            } else {
                auto d = graphics_desc(root, blob.data(), blob.size());
                hr = g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
            }
            blob_ms += now_ms() - t;
            if (FAILED(hr)) {
                printf("  cached blob of %ls refused: %#lx\n", name, hr);
            } else {
                compare(from_blob, want, scene.render(g, root, pso.Get(), compute), "cached blob, second process", v, compute);
            }
        }
    }
    printf("process 2 (%ls):\n", how.c_str());
    printf("  from the library:     %u of %u pictures differ (%llu pixels); %.2f ms for %u loads\n", from_library.bad_images,
           from_library.images, from_library.bad_pixels, load_ms, kVariants * 2);
    printf("  from cached blobs:    %u of %u pictures differ (%llu pixels); %.2f ms for %u creations\n", from_blob.bad_images,
           from_blob.images, from_blob.bad_pixels, blob_ms, kVariants * 2);
    printf("  compiled first:       %u of %u pictures differ (%llu pixels); %.2f ms for %u compiles\n",
           fresh.bad_images, fresh.images, fresh.bad_pixels, compile_ms, kVariants * 2);
    // Free-threaded loads: the same library from 8 threads at once (each thread loads every pipeline).
    library.Reset();
    CHECK(g.device->CreatePipelineLibrary(view, (SIZE_T)size.QuadPart, IID_PPV_ARGS(&library)));
    std::atomic<int> failures{0};
    t = now_ms();
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; i++) {
        threads.emplace_back([&, i] {
            for (UINT k = 0; k < kVariants * 2; k++) {
                UINT v = (k + i) % kVariants;
                int compute = (k / kVariants + i) & 1;
                wchar_t name[16];
                name_of(name, v, compute);
                ComPtr<ID3D12PipelineState> pso;
                HRESULT h;
                if (compute) {
                    auto d = compute_desc(roots[v].Get(), nullptr, 0);
                    h = library->LoadComputePipeline(name, &d, IID_PPV_ARGS(&pso));
                } else {
                    auto d = graphics_desc(roots[v].Get(), nullptr, 0);
                    h = library->LoadGraphicsPipeline(name, &d, IID_PPV_ARGS(&pso));
                }
                if (FAILED(h)) failures++;
            }
        });
    }
    for (auto& th : threads) th.join();
    printf("  8 threads loading at once: %d failures, %.2f ms for %u loads\n", failures.load(), now_ms() - t, 8 * kVariants * 2);
    library.Reset();
    UnmapViewOfFile(view);
    CloseHandle(mapping);
    CloseHandle(f);
    return (from_library.bad_images || from_blob.bad_images || fresh.bad_images) ? 1 : 0;
}

// ---- one process: a cached blob after its pipeline was released (README "#887") -------------------------------------
// The warm-up refused 3,151 blobs that it had made itself earlier in the same run (2026-12-03). Here: every root
// signature stays alive; each pipeline is compiled, its blob taken, the pipeline released. Then (with "decoys") other
// root signatures with other static samplers and pipelines on them are made and kept. Then every blob is created
// again on its own, unchanged root signature: refused, a different picture, or the same.
static int sampler_release(bool decoys) {
    Gpu g;
    g.start();
    Scene scene;
    scene.make(g);
    std::vector<ComPtr<ID3D12RootSignature>> roots(kVariants), others;
    for (UINT v = 0; v < kVariants; v++) roots[v] = make_root(g, v, false);
    std::vector<std::vector<uint8_t>> want(kVariants * 2), blobs(kVariants * 2);
    for (UINT v = 0; v < kVariants; v++) {
        for (int compute = 0; compute < 2; compute++) {
            ComPtr<ID3D12PipelineState> pso;
            if (compute) {
                auto d = compute_desc(roots[v].Get(), nullptr, 0);
                CHECK(g.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso)));
            } else {
                auto d = graphics_desc(roots[v].Get(), nullptr, 0);
                CHECK(g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)));
            }
            want[v * 2 + compute] = scene.render(g, roots[v].Get(), pso.Get(), compute);
            ComPtr<ID3DBlob> cached;
            CHECK(pso->GetCachedBlob(&cached));
            blobs[v * 2 + compute].assign((const uint8_t*)cached->GetBufferPointer(),
                                          (const uint8_t*)cached->GetBufferPointer() + cached->GetBufferSize());
        }   // the pipeline is released here
    }
    std::vector<ComPtr<ID3D12PipelineState>> kept;
    if (decoys) {
        for (UINT d = 0; d < 6; d++) {
            others.push_back(make_root(g, d, true));
            for (int compute = 0; compute < 2; compute++) {
                ComPtr<ID3D12PipelineState> pso;
                if (compute) {
                    auto desc = compute_desc(others.back().Get(), nullptr, 0);
                    CHECK(g.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)));
                } else {
                    auto desc = graphics_desc(others.back().Get(), nullptr, 0);
                    CHECK(g.device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
                }
                kept.push_back(pso);
            }
        }
    }
    UINT refused = 0;
    Compare from_blob{};
    for (UINT v = 0; v < kVariants; v++) {
        for (int compute = 0; compute < 2; compute++) {
            const auto& blob = blobs[v * 2 + compute];
            ComPtr<ID3D12PipelineState> pso;
            HRESULT hr;
            if (compute) {
                auto d = compute_desc(roots[v].Get(), blob.data(), blob.size());
                hr = g.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
            } else {
                auto d = graphics_desc(roots[v].Get(), blob.data(), blob.size());
                hr = g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
            }
            if (FAILED(hr)) {
                refused++;
                printf("  cached blob of %s variant %u refused: %#lx\n", compute ? "compute" : "graphics", v, hr);
                continue;
            }
            compare(from_blob, want[v * 2 + compute], scene.render(g, roots[v].Get(), pso.Get(), compute),
                    "cached blob after release", v, compute != 0);
        }
    }
    printf("one process, pipelines released before their blobs are used again%s: %u of %u blobs refused, %u of %u "
           "pictures differ\n", decoys ? ", other static samplers in use meanwhile" : "", refused, kVariants * 2,
           from_blob.bad_images, from_blob.images);
    return refused || from_blob.bad_images ? 1 : 0;
}

// ---- file replacement under a mapped view --------------------------------------------------------------------------
static int fs_probe(const std::wstring& dir) {
    std::wstring a = dir + L"\\mapped.bin", b = dir + L"\\new.bin";
    std::vector<uint8_t> one(1 << 20, 0x11), two(1 << 20, 0x22);
    write_file(a, one.data(), one.size());
    HANDLE f = CreateFileW(a.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    const uint8_t* view = (const uint8_t*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(f);   // the view keeps the section; the handle is not needed
    write_file(b, two.data(), two.size());
    BOOL moved = MoveFileExW(b.c_str(), a.c_str(), MOVEFILE_REPLACE_EXISTING);
    DWORD error = moved ? 0 : GetLastError();
    printf("MoveFileEx(REPLACE_EXISTING) over a mapped file: %s (error %lu); the view reads %#x\n", moved ? "done" : "refused",
           error, view[0]);
    if (!moved) {
        // POSIX semantics: the old file stays alive for its view, the name points to the new one
        HANDLE n = CreateFileW(b.c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        std::vector<uint8_t> info(sizeof(FILE_RENAME_INFO) + a.size() * 2 + 2);
        FILE_RENAME_INFO* r = (FILE_RENAME_INFO*)info.data();
        r->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
        r->FileNameLength = (DWORD)(a.size() * 2);
        memcpy(r->FileName, a.c_str(), a.size() * 2 + 2);
        BOOL renamed = SetFileInformationByHandle(n, FileRenameInfoEx, r, (DWORD)info.size());
        printf("rename with POSIX semantics over a mapped file: %s (error %lu); the view reads %#x\n",
               renamed ? "done" : "refused", renamed ? 0 : GetLastError(), view[0]);
        CloseHandle(n);
    }
    std::vector<uint8_t> now = read_file(a);
    printf("the name now holds %#x; deleting a mapped file: ", now.empty() ? 0 : now[0]);
    std::wstring c = dir + L"\\mapped2.bin";
    write_file(c, one.data(), one.size());
    HANDLE f2 = CreateFileW(c.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    HANDLE m2 = CreateFileMappingW(f2, nullptr, PAGE_READONLY, 0, 0, nullptr);
    const uint8_t* v2 = (const uint8_t*)MapViewOfFile(m2, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(f2);
    BOOL deleted = DeleteFileW(c.c_str());
    printf("%s (error %lu), the view reads %#x\n", deleted ? "done" : "refused", deleted ? 0 : GetLastError(), v2[0]);
    UnmapViewOfFile(view);
    UnmapViewOfFile(v2);
    CloseHandle(m);
    CloseHandle(m2);
    DeleteFileW(a.c_str());
    DeleteFileW(c.c_str());
    return 0;
}

// ---- ID3D12ShaderCacheSession vs files -----------------------------------------------------------------------------
static const GUID kSessionId = {0x6c1f3e52, 0x8d4b, 0x4a5e, {0x9b, 0x21, 0x3f, 0x77, 0x0a, 0x5c, 0xe1, 0x42}};

static std::vector<std::wstring> list_files(const std::wstring& folder, const wchar_t* pattern, size_t limit) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((folder + L"\\" + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(folder + L"\\" + fd.cFileName);
    } while (out.size() < limit && FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

static int session_probe(const std::wstring& dir, const std::wstring& folder, bool find_only) {
    Gpu g;
    g.start();
    D3D12_SHADER_CACHE_SESSION_DESC d{};
    d.Identifier = kSessionId;
    d.Mode = D3D12_SHADER_CACHE_MODE_DISK;
    d.MaximumValueFileSizeBytes = 512u << 20;
    d.Version = 1;
    ComPtr<ID3D12ShaderCacheSession> session;
    double t = now_ms();
    HRESULT hr = g.device->CreateShaderCacheSession(&d, IID_PPV_ARGS(&session));
    printf("%s: CreateShaderCacheSession(disk): %#lx in %.2f ms\n", find_only ? "process 2" : "process 1", hr, now_ms() - t);
    if (FAILED(hr)) return 2;
    auto files = list_files(folder, L"*_v5.xsc", 2000);
    std::vector<std::vector<uint8_t>> values;
    double file_ms = 0;
    size_t bytes = 0;
    t = now_ms();
    for (auto& f : files) {
        values.push_back(read_file(f));
        bytes += values.back().size();
    }
    file_ms = now_ms() - t;
    printf("  %zu translator cache files, %.1f MiB: read one file each in %.1f ms (%.1f us per file)\n", files.size(),
           bytes / 1048576.0, file_ms, files.empty() ? 0.0 : file_ms * 1000 / files.size());
    if (!find_only) {
        t = now_ms();
        int failed = 0;
        for (size_t i = 0; i < values.size(); i++) {
            uint8_t key[16] = {};
            memcpy(key, &i, sizeof i);
            failed += FAILED(session->StoreValue(key, 16, values[i].data(), (UINT)values[i].size()));
        }
        printf("  StoreValue x %zu: %.1f ms (%d failed)\n", values.size(), now_ms() - t, failed);
    }
    t = now_ms();
    int missing = 0, wrong = 0;
    std::vector<uint8_t> out(4 << 20);
    for (size_t i = 0; i < values.size(); i++) {
        uint8_t key[16] = {};
        memcpy(key, &i, sizeof i);
        UINT size = (UINT)out.size();
        if (FAILED(session->FindValue(key, 16, out.data(), &size))) {
            missing++;
            continue;
        }
        wrong += size != values[i].size() || memcmp(out.data(), values[i].data(), size) != 0;
    }
    double find_ms = now_ms() - t;
    printf("  FindValue x %zu: %.1f ms (%.1f us each), %d missing, %d wrong\n", values.size(), find_ms,
           values.empty() ? 0.0 : find_ms * 1000 / values.size(), missing, wrong);
    if (!find_only) {
        session.Reset();
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::wstring line = L"\"" + std::wstring(self) + L"\" session-find \"" + dir + L"\" \"" + folder + L"\"";
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 120000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    return 0;
}

static int features() {
    Gpu g;
    g.start();
    DXGI_ADAPTER_DESC1 a{};
    g.adapter->GetDesc1(&a);
    LARGE_INTEGER umd{};
    g.adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd);
    printf("adapter %ls (%04x:%04x), user-mode driver %u.%u.%u.%u\n", a.Description, a.VendorId, a.DeviceId,
           HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart), LOWORD(umd.LowPart));
    D3D12_FEATURE_DATA_SHADER_CACHE cache{};
    CHECK(g.device->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &cache, sizeof cache));
    static const char* const names[] = {"single PSO (cached blobs)", "library", "automatic in-process cache",
                                        "automatic disk cache", "driver-managed cache", "shader control clear",
                                        "session delete", "explicit driver cache", "trim when full", "reserve maximum size",
                                        "store overwrite", "delete by desc", "store do not evict", "session info", "trim to",
                                        "session desc1"};
    printf("shader cache support %#x:", (unsigned)cache.SupportFlags);
    for (int i = 0; i < 16; i++)
        if (cache.SupportFlags & (1u << i)) printf(" [%s]", names[i]);
    printf("\n");
    HRESULT hr = g.device->ShaderCacheControl(D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_DRIVER_MANAGED, D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE);
    printf("ShaderCacheControl(driver-managed, disable): %#lx%s\n", hr,
           hr == DXGI_ERROR_UNSUPPORTED ? " (unsupported: needs developer mode)" : "");
    if (SUCCEEDED(hr)) g.device->ShaderCacheControl(D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_DRIVER_MANAGED, D3D12_SHADER_CACHE_CONTROL_FLAG_ENABLE);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        printf("pcache_probe sampler|fs <dir> | session <dir> <folder> | features\n");
        return 2;
    }
    std::wstring mode = argv[1], dir = argc > 2 ? argv[2] : L".";
    if (mode == L"features") return features();
    CreateDirectoryW(dir.c_str(), nullptr);
    if (mode == L"fs") return fs_probe(dir);
    if (mode == L"session") return session_probe(dir, argc > 3 ? argv[3] : L".", false);
    if (mode == L"session-find") return session_probe(dir, argc > 3 ? argv[3] : L".", true);
    if (mode == L"sampler-load") return sampler_load(dir, argc > 3 ? argv[3] : L"reverse before");
    if (mode == L"sampler-release") return sampler_release(argc > 3 && !wcscmp(argv[3], L"decoys"));
    if (mode == L"sampler") {
        int r = sampler_store(dir);
        if (r) return r;
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::wstring line = L"\"" + std::wstring(self) + L"\" sampler-load \"" + dir + L"\" \"" +
                            (argc > 3 ? argv[3] : L"reverse before") + L"\"";
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 2;
        WaitForSingleObject(pi.hProcess, 120000);
        DWORD code = 2;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        printf("static samplers: %s\n", code == 0 ? "the same pictures every way" : "DIFFERENT pictures (see above)");
        return (int)code;
    }
    return 2;
}
