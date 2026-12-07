// xshader_gfxtest: draws the same geometry twice on the host GPU, once with a translated vertex+pixel pair and
// once with the same HLSL compiled for the host, and compares the two pictures (every render target and depth).
//
//   xshader_gfxtest <vs translated.dxil> <ps translated.dxil> <vs reference.dxil> <ps reference.dxil>
//                   [--ulps N] [--srv kinds] [--samplers kinds] [--targets kinds] [--consts a,b,...] [--depth]
//
// The reference vertex shader carries the title's root signature ([RootSignature] attribute); the translated
// pair gets the signature derived by xs_rootsig.h and the same root arguments. Bench:
//   b-ranges / root CBVs: {offset_scale, tint} (8 floats); root constants: --consts, else 0x1000 + index;
//   t-ranges: textures by --srv, one kind per descriptor of a table in order: 2d (RGBA8 64x64 with 7 mip levels,
//     each level a different pattern), 2darray (RGBA8 32x32, 4 slices, 6 levels), r32 (R32_FLOAT 64x64, a
//     ramp, for comparisons), 3d (RGBA8 16x16x16), 1d (RGBA8 100 texels, 7 levels), 1dv (the same, a view of
//     levels 2..5), null1d (a null 1D view), cube (RGBA8 32x32 cube, 6 levels, each texel of a face and level its
//     own value), cubea (the same texture: a cube view for the translated pair, a 6-slice 2D-array view of it for the
//     reference, which then samples the faces at coordinates it computes itself);
//   sampler ranges and SamplerDescriptorHeap[i]: sampler i of --samplers: lin (trilinear, wrap), point (point,
//     clamp), cmp (linear comparison LESS, clamp), aniso (4x, mirror), pml (point in a
//     level, linear between levels, clamp); static samplers as the root signature says;
//   targets by --targets (f = R32G32B32A32_FLOAT, u = R32G32B32A32_UINT, or a DXGI format number), cleared to a
//     marker so that pixels a shader discards show; --depth: a D32 depth buffer (test ALWAYS, written), cleared
//     to 1, compared too;
//   input layout POSITION float3, COLOR float4, TEXCOORD float2, or --layout / --layout0 (reference / translated
//     pair: NAME:index:format:slot:offset[:step rate] separated by ';'); the one vertex buffer (9 vertices of 36
//     bytes) is bound to slots 0, 1 and 2; three triangles (two facing one way, one the other) into 256x256
//     targets, so the comparison is of the shaders' own values.
// Constant buffer views of tables: the reference reads a CBV of the constants; the translated pair a dword view (stride 4) of the
// same 256 bytes at 256 + --cboff (default 16), as the device module writes them (src\shader\README.md section 0).
// Exit 0 when every target and the depth are equal bit for bit (or within --ulps) and the picture is not empty.
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "result_cache.h"
#include "xs_rootsig.h"
#include "../d3d12_xs/xs_immediate.h"
#include "../d3d12_xs/xs_sampler_state.h"

using Microsoft::WRL::ComPtr;

static const UINT kSize = 256;
static const UINT kMaxTargets = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
static constexpr uint8_t kStencilRef = 7;
static constexpr float kColorClear[] = {0.125f, 0.25f, 0.375f, 0.5f};

static bool read_file(const char* path, std::vector<uint8_t>& out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") || !f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize((size_t)n);
    bool ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

static std::vector<std::string> split(const char* s, char sep = ',') {
    std::vector<std::string> v;
    std::string cur;
    for (; *s; s++) {
        if (*s == sep) v.push_back(cur), cur.clear();
        else cur += *s;
    }
    if (!cur.empty()) v.push_back(cur);
    return v;
}

#define CHECK(hr, what)                                                \
    if (FAILED(hr)) {                                                  \
        fprintf(stderr, "gfxtest: %s failed: %#lx\n", what, (long)hr); \
        return false;                                                  \
    }

struct Vertex {
    float pos[3], color[4], uv[2];
};

struct Layout {
    std::vector<std::string> names;
    std::vector<D3D12_INPUT_ELEMENT_DESC> el;
};
static bool parse_layout(const char* spec, Layout& l) {
    for (auto& e : split(spec, ';')) {
        auto f = split(e.c_str(), ':');
        if (f.size() < 5) return false;
        l.names.push_back(f[0]);
    }
    size_t k = 0;
    for (auto& e : split(spec, ';')) {
        auto f = split(e.c_str(), ':');
        D3D12_INPUT_ELEMENT_DESC d{};
        d.SemanticName = l.names[k++].c_str();
        d.SemanticIndex = (UINT)atoi(f[1].c_str()), d.Format = (DXGI_FORMAT)atoi(f[2].c_str()), d.InputSlot = (UINT)atoi(f[3].c_str());
        d.AlignedByteOffset = (UINT)atoi(f[4].c_str());
        if (f.size() > 5) d.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, d.InstanceDataStepRate = (UINT)atoi(f[5].c_str());
        l.el.push_back(d);
    }
    return true;
}

struct Options {
    std::vector<std::string> srv, samplers, targets{"f"};
    Layout layout[2];  // 0 the translated pair's, 1 the reference's (empty: the bench's own)
    std::vector<std::string> imm_hlsl;  // --imm a.hlsl,b.hlsl: translations whose space-98 samplers the derived signature gets
    std::vector<uint32_t> consts;
    bool depth = false;
    D3D12_COMPARISON_FUNC depth_func = D3D12_COMPARISON_FUNC_ALWAYS;
    bool depth_counter = false, depth_read_only = false, time_draw = false;
    DXGI_FORMAT d16_buffer = DXGI_FORMAT_UNKNOWN;  // graphics packed-half typed UAV fixture
    unsigned d16_bytes() const {return d16_buffer==DXGI_FORMAT_R16G16B16A16_UINT?8:d16_buffer==DXGI_FORMAT_R32_UINT?4:2;}
    bool stencil = false, broken_depth_promise = false;
    bool immediate_window = false, immediate_wrong_slot = false;
    UINT instance_count = 1, start_instance = 0;
    UINT cboff = 16;       // --cboff N: the translated pair's dword view of the constants starts at 256 + N (any 4 bytes)
    UINT mesh_groups = 0;  // --mesh N: the "vertex" shaders are mesh shaders, drawn with DispatchMesh(N, 1, 1)

    bool fullscreen() const { return depth_counter || broken_depth_promise || d16_buffer!=DXGI_FORMAT_UNKNOWN; }
    DXGI_FORMAT dsv_format() const { return stencil ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D32_FLOAT; }
    float depth_clear(bool left) const {
        if (broken_depth_promise) {
            if (left) return .625f;
            return depth_func == D3D12_COMPARISON_FUNC_GREATER_EQUAL ? .375f : .875f;
        }
        if (depth_counter) return left ? 0.0f : 1.0f;
        return depth_func == D3D12_COMPARISON_FUNC_ALWAYS ? 1.0f : .5f;
    }
};

struct Bench {
    Options opt;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12RootSignature> rs[2];  // 0 derived, 1 the title's
    ComPtr<ID3D12VersionedRootSignatureDeserializer> title;
    ComPtr<ID3D12DescriptorHeap> heap[2], sheap, rtv, dsv;  // heap: as rs (0 the translated pair's views, 1 the reference's)
    ComPtr<ID3D12Resource> cb, vb, target[kMaxTargets], depth, readback[kMaxTargets + 1];
    ComPtr<ID3D12Resource> stencil_readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT stencil_footprint{};
    std::vector<uint8_t> stencil_pixels[2];
    ComPtr<ID3D12Resource> counter, counter_zero, counter_readback, timestamp_readback;
    ComPtr<ID3D12QueryHeap> timestamps;
    UINT64 timestamp_hz = 0;
    double draw_us[2]{};
    uint32_t invocations[2][kSize]{};
    std::vector<uint8_t> d16_pixels[2];
    UINT64 counter_size() const {return opt.d16_buffer?UINT64(kSize)*kSize*opt.d16_bytes():sizeof invocations[0];}
    std::vector<ComPtr<ID3D12Resource>> textures, uploads;
    std::vector<UINT> table_base;
    struct RefView { SIZE_T staged; ID3D12Resource* tex; };
    std::vector<RefView> ref_views;  // cubea: the reference's heap gets a 2D-array view of these
    UINT64 fence_value = 0;
    UINT ntargets = 1;
    xs::ImmediateSlots immediate;
    UINT immediate_param = UINT_MAX, immediate_first = 0;
    uint16_t immediate_base = 0;

    bool committed(const D3D12_RESOURCE_DESC& d, D3D12_HEAP_TYPE heap_type, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                   ComPtr<ID3D12Resource>& r) {
        D3D12_HEAP_PROPERTIES hp{heap_type};
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, clear, IID_PPV_ARGS(&r));
        CHECK(hr, "CreateCommittedResource");
        return true;
    }
    static D3D12_RESOURCE_DESC buffer_desc(UINT64 size) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = size, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1;
        d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return d;
    }
    bool wait() {
        queue->Signal(fence.Get(), ++fence_value);
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(fence_value, e);
        WaitForSingleObject(e, 20000);
        CloseHandle(e);
        return fence->GetCompletedValue() >= fence_value;
    }

    // A test texture of the given kind, filled level by level (each mip level and slice its own pattern), and its SRV.
    bool texture(const std::string& kind, D3D12_CPU_DESCRIPTOR_HANDLE h) {
        D3D12_RESOURCE_DESC d{};
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.SampleDesc.Count = 1, d.Format = DXGI_FORMAT_R8G8B8A8_UNORM, d.DepthOrArraySize = 1;
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        if (kind == "2d") {
            d.Width = d.Height = 64, d.MipLevels = 7;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, v.Texture2D.MipLevels = 7;
        } else if (kind == "2darray") {
            d.Width = d.Height = 32, d.MipLevels = 6, d.DepthOrArraySize = 4;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY, v.Texture2DArray.MipLevels = 6, v.Texture2DArray.ArraySize = 4;
        } else if (kind == "r32") {
            d.Width = d.Height = 64, d.MipLevels = 1, d.Format = DXGI_FORMAT_R32_FLOAT;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, v.Texture2D.MipLevels = 1;
        } else if (kind == "1d" || kind == "1dv") {
            // 1D, 100 texels (width-1 needs both of the descriptor's width fields), 7 levels; 1dv: a view of levels 2..5
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D, d.Width = 100, d.Height = 1, d.MipLevels = 7;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D, v.Texture1D.MipLevels = 7;
            if (kind == "1dv") v.Texture1D.MostDetailedMip = 2, v.Texture1D.MipLevels = 4;
        } else if (kind == "null1d") {
            // a null 1D view (descriptor words all 0 on the console)
            v.Format = DXGI_FORMAT_R8G8B8A8_UNORM, v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D, v.Texture1D.MipLevels = 1;
            dev->CreateShaderResourceView(nullptr, &v, h);
            return true;
        } else if (kind == "cube" || kind == "cubea") {
            d.Width = d.Height = 32, d.MipLevels = 6, d.DepthOrArraySize = 6;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE, v.TextureCube.MipLevels = 6;
        } else if (kind == "3d" || kind == "3dmips") {
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D, d.Width = d.Height = 16, d.DepthOrArraySize = 16;
            d.MipLevels = kind == "3dmips" ? 5 : 1;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D, v.Texture3D.MipLevels = d.MipLevels;
        } else {
            fprintf(stderr, "gfxtest: unknown texture kind %s\n", kind.c_str());
            return false;
        }
        v.Format = d.Format;
        ComPtr<ID3D12Resource> tex, up;
        if (!committed(d, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, tex)) return false;
        UINT subs = d.MipLevels * (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d.DepthOrArraySize);
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(subs);
        std::vector<UINT> rows(subs);
        std::vector<UINT64> row_bytes(subs);
        UINT64 total = 0;
        dev->GetCopyableFootprints(&d, 0, subs, 0, fp.data(), rows.data(), row_bytes.data(), &total);
        if (!committed(buffer_desc(total), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, up)) return false;
        uint8_t* p = nullptr;
        up->Map(0, nullptr, (void**)&p);
        for (UINT s = 0; s < subs; s++) {
            UINT mip = s % d.MipLevels, slice = s / d.MipLevels;
            for (UINT z = 0; z < fp[s].Footprint.Depth; z++)
                for (UINT y = 0; y < fp[s].Footprint.Height; y++)
                    for (UINT x = 0; x < fp[s].Footprint.Width; x++) {
                        uint8_t* t = p + fp[s].Offset + (UINT64)z * fp[s].Footprint.RowPitch * rows[s] + (UINT64)y * fp[s].Footprint.RowPitch;
                        if (d.Format == DXGI_FORMAT_R32_FLOAT) {
                            float f = (float)(x + y) / 126.0f;
                            memcpy(t + x * 4, &f, 4);
                        } else if (kind == "cube" || kind == "cubea") {
                            uint8_t* c = t + x * 4;  // x, y, face and level recoverable from every texel
                            c[0] = (uint8_t)(x * 8 + mip), c[1] = (uint8_t)(y * 8 + slice), c[2] = (uint8_t)(slice * 40 + mip * 6 + ((x ^ y) & 1) * 3);
                            c[3] = (uint8_t)(255 - mip * 20 - slice * 7);
                        } else {
                            uint8_t* c = t + x * 4;
                            c[0] = (uint8_t)(x * 16 + mip * 37 + slice * 11 + z * 5);
                            c[1] = (uint8_t)(y * 16 + mip * 53 + slice * 29 + z * 13);
                            c[2] = (uint8_t)(mip * 40 + slice * 60 + ((x ^ y) & 1) * 100);
                            c[3] = (uint8_t)(255 - mip * 20 - z * 7);
                        }
                    }
        }
        up->Unmap(0, nullptr);
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        for (UINT s = 0; s < subs; s++) {
            D3D12_TEXTURE_COPY_LOCATION dst{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            dst.SubresourceIndex = s;
            D3D12_TEXTURE_COPY_LOCATION src{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            src.PlacedFootprint = fp[s];
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = tex.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST, b.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
        list->ResourceBarrier(1, &b);
        list->Close();
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (!wait()) return false;
        dev->CreateShaderResourceView(tex.Get(), &v, h);
        if (kind == "cubea") ref_views.push_back({h.ptr, tex.Get()});
        textures.push_back(tex);
        uploads.push_back(up);
        return true;
    }

    static D3D12_SAMPLER_DESC sampler(const std::string& kind) {
        D3D12_SAMPLER_DESC s{};
        s.MaxLOD = D3D12_FLOAT32_MAX, s.MaxAnisotropy = 1;
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        if (kind == "point") {
            s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        } else if (kind == "cmp") {
            s.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT, s.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS;
            s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        } else if (kind == "pml") {  // point within a level, linear between levels: mip selection without edge filtering
            s.Filter = D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR;
            s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        } else if (kind == "aniso") {
            s.Filter = D3D12_FILTER_ANISOTROPIC, s.MaxAnisotropy = 4;
            s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        } else if (kind == "aniso-wrap" || kind == "volume-linear") {
            s.Filter = D3D12_FILTER_ANISOTROPIC, s.MaxAnisotropy = 4;
            s.MaxLOD = 12.0f;
            s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            if (kind == "volume-linear") {
                s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR, s.MaxAnisotropy = 1;
                s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            }
        } else if (kind == "borderblack" || kind == "borderwhite" || kind == "borderclear") {
            const bool white = kind == "borderwhite";
            s.Filter = white ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
            s.AddressU = s.AddressV = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
            s.BorderColor[0] = s.BorderColor[1] = s.BorderColor[2] = white ? 1.0f : 0.0f;
            s.BorderColor[3] = kind == "borderclear" ? 0.0f : 1.0f;
            s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            s.MaxLOD = 12.0f;
        } else {
            s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        }
        return s;
    }

    bool init(const std::vector<uint8_t>& reference_vs) {
        ComPtr<IDXGIFactory6> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        CHECK(hr, "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
        CHECK(hr, "EnumAdapterByGpuPreference");
        if (getenv("XS_D3D_DEBUG")) {  // XS_D3D_DEBUG=1: the D3D12 debug layer's messages on stderr (failed pipelines)
            ComPtr<ID3D12Debug> dbg;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
        }
        hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
        CHECK(hr, "D3D12CreateDevice");
        if (getenv("XS_D3D_DEBUG")) {
            ComPtr<ID3D12InfoQueue1> q;
            DWORD cookie = 0;
            if (SUCCEEDED(dev.As(&q)))
                q->RegisterMessageCallback([](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY, D3D12_MESSAGE_ID, LPCSTR d, void*) { fprintf(stderr, "d3d12: %s\n", d); },
                                           D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
        CHECK(hr, "CreateCommandQueue");
        hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
        CHECK(hr, "CreateCommandAllocator");
        hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
        CHECK(hr, "CreateCommandList");
        list->Close();
        hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        CHECK(hr, "CreateFence");

        // constants and vertices (upload heaps: small, read by the GPU directly)
        if (!committed(buffer_desc(1024), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, cb)) return false;
        const float consts[8] = {-0.1f, 0.05f, 0.9f, 0.8f, 1.0f, 0.8f, 0.6f, 1.0f};  // offset_scale, tint
        Vertex verts[9] = {
            {{-0.9f, -0.8f, 0.25f}, {1.0f, 0.1f, 0.2f, 1.0f}, {0.0f, 0.0f}},  {{0.1f, 0.9f, 0.5f}, {0.2f, 1.0f, 0.3f, 0.5f}, {0.5f, 1.0f}},
            {{0.95f, -0.7f, 0.75f}, {0.3f, 0.2f, 1.0f, 0.25f}, {1.0f, 0.0f}}, {{-0.7f, 0.9f, 0.1f}, {0.9f, 0.9f, 0.1f, 1.0f}, {0.0f, 2.0f}},
            {{-0.2f, 0.95f, 0.1f}, {0.1f, 0.9f, 0.9f, 1.0f}, {3.0f, 2.0f}},   {{-0.5f, 0.3f, 0.9f}, {0.9f, 0.1f, 0.9f, 0.75f}, {1.5f, 0.25f}},
            // the other winding: a back-facing triangle with cull mode none
            {{0.3f, -0.9f, 0.3f}, {0.5f, 0.6f, 0.7f, 0.05f}, {0.0f, 0.0f}},   {{0.9f, -0.95f, 0.6f}, {0.9f, 0.3f, 0.2f, 0.9f}, {4.0f, 0.5f}},
            {{0.6f, -0.3f, 0.45f}, {0.1f, 0.8f, 0.4f, 0.6f}, {2.0f, 3.0f}}};
        void* p = nullptr;
        cb->Map(0, nullptr, &p);
        memset(p, 0, 256);
        memcpy(p, consts, sizeof consts);
        for (int k = 8; k < 64; k++) ((float*)p)[k] = (float)k * 0.03125f - 1.0f;  // the rest: for indexed reads
        memcpy((uint8_t*)p + 256 + opt.cboff, p, 256);  // the translated pair's dword view of the same constants
        cb->Unmap(0, nullptr);
        if (!committed(buffer_desc(sizeof verts), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, vb)) return false;
        vb->Map(0, nullptr, &p);
        if (opt.fullscreen()) {
            const float fullscreen[3][3] = {{-1, -1, .5f}, {-1, 3, .5f}, {3, -1, .5f}};
            for (unsigned i = 0; i < 3; ++i) memcpy(verts[i].pos, fullscreen[i], sizeof fullscreen[i]);
        }
        memcpy(p, verts, sizeof verts);
        vb->Unmap(0, nullptr);

        // targets, depth, readback
        ntargets = (UINT)opt.targets.size();
        D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kMaxTargets};
        hr = dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtv));
        CHECK(hr, "CreateDescriptorHeap (rtv)");
        UINT rtv_step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for (UINT k = 0; k < ntargets; k++) {
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, td.Width = kSize, td.Height = kSize, td.DepthOrArraySize = 1, td.MipLevels = 1;
            td.Format = target_format(k), td.SampleDesc.Count = 1, td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            D3D12_CLEAR_VALUE cv{td.Format, {0, 0, 0, 0}};
            if (!committed(td, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, target[k])) return false;
            if (!committed(buffer_desc((UINT64)kSize * kSize * target_bytes(k)), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, readback[k]))
                return false;
            D3D12_CPU_DESCRIPTOR_HANDLE h = rtv->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)k * rtv_step;
            dev->CreateRenderTargetView(target[k].Get(), nullptr, h);
        }
        if (opt.depth) {
            D3D12_RESOURCE_DESC dd{};
            dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, dd.Width = kSize, dd.Height = kSize, dd.DepthOrArraySize = 1, dd.MipLevels = 1;
            dd.Format = opt.stencil ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R32_TYPELESS;
            dd.SampleDesc.Count = 1, dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            D3D12_CLEAR_VALUE cv{};
            cv.Format = opt.dsv_format(), cv.DepthStencil.Depth = opt.depth_clear(false);
            if (!committed(dd, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, depth)) return false;
            if (!committed(buffer_desc((UINT64)kSize * kSize * 4), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, readback[kMaxTargets]))
                return false;
            D3D12_DESCRIPTOR_HEAP_DESC dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
            hr = dev->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&dsv));
            CHECK(hr, "CreateDescriptorHeap (dsv)");
            D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = cv.Format, dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            dev->CreateDepthStencilView(depth.Get(), &dv, dsv->GetCPUDescriptorHandleForHeapStart());
            if (opt.stencil) {
                UINT64 size = 0;
                UINT64 row_bytes = 0;
                dev->GetCopyableFootprints(&dd, 1, 1, 0, &stencil_footprint, nullptr, &row_bytes, &size);
                if (row_bytes != kSize) {
                    fprintf(stderr, "gfxtest: expected one byte per stencil sample\n");
                    return false;
                }
                if (!committed(buffer_desc(size), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                               nullptr, stencil_readback)) return false;
            }
        }

        if (opt.depth_counter || opt.d16_buffer) {
            auto desc = buffer_desc(counter_size());
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (!committed(desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, counter) ||
                !committed(buffer_desc(desc.Width), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, counter_readback) ||
                !committed(buffer_desc(desc.Width), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, counter_zero)) return false;
            hr = counter_zero->Map(0, nullptr, &p);
            CHECK(hr, "Map zero counters");
            memset(p, 0, size_t(counter_size()));
            counter_zero->Unmap(0, nullptr);
        }
        if (opt.time_draw) {
            D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2};
            hr = dev->CreateQueryHeap(&desc, IID_PPV_ARGS(&timestamps));
            CHECK(hr, "timestamp heap");
            hr = queue->GetTimestampFrequency(&timestamp_hz);
            CHECK(hr, "timestamp frequency");
            if (!committed(buffer_desc(16), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, timestamp_readback)) return false;
        }

        // both root signatures from the reference vertex shader's embedded one
        hr = D3D12CreateVersionedRootSignatureDeserializer(reference_vs.data(), reference_vs.size(), IID_PPV_ARGS(&title));
        CHECK(hr, "reading the root signature of the reference vertex shader");
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
        hr = title->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v);
        CHECK(hr, "GetRootSignatureDescAtVersion");
        const D3D12_ROOT_SIGNATURE_DESC1& t = v->Desc_1_1;
        hr = dev->CreateRootSignature(0, reference_vs.data(), reference_vs.size(), IID_PPV_ARGS(&rs[1]));
        CHECK(hr, "CreateRootSignature (title)");
        xs::HostRootSignature host;
        xs::derive_host_root_signature(t, host);
        xs::ImmediateSlots::Table immediate_table{};
        std::vector<D3D12_SAMPLER_DESC> immediate_states;
        // samplers the translation builds from words (space 98): made from the words its HLSL declares
        for (auto& path : opt.imm_hlsl) {
            std::vector<uint8_t> text;
            if (!read_file(path.c_str(), text)) continue;
            std::string s(text.begin(), text.end());
            // The volume fixture uses a single sampler in its Texture3D stage.
            const bool volume = s.find("Texture3D<") != std::string::npos;
            for (size_t at = 0; (at = s.find("space98);", at)) != std::string::npos; at++) {
                size_t ls = s.rfind('\n', at) + 1, le = s.find('\n', at);
                std::string line = s.substr(ls, le - ls);
                unsigned k = 0, w[4] = {};
                size_t r = line.find("register(s");
                size_t hw = line.find("hardware words ");
                if (r == std::string::npos || hw == std::string::npos) continue;
                k = (unsigned)strtoul(line.c_str() + r + 10, nullptr, 10);
                if (sscanf_s(line.c_str() + hw + 15, "%x %x %x %x", &w[0], &w[1], &w[2], &w[3]) != 4) continue;
                const bool compare = line.rfind("SamplerComparisonState", 0) == 0;
                if (opt.immediate_window) {
                    if (k >= immediate_table.size() || immediate_table[k]) return false;
                    const auto check = xs::check_immediate_sampler(w, volume, compare);
                    if (check.refusal) {
                        fprintf(stderr, "gfxtest: %s\n", check.refusal);
                        return false;
                    }
                    immediate_states.push_back(xs::dynamic_sampler_from_words(w, compare));
                    immediate_table[k] = uint16_t(immediate_states.size() + 1);  // one decoy state first
                    continue;
                }
                bool dup = false;
                for (auto& x : host.samplers) dup = dup || (x.RegisterSpace == xs::kHostImmediateSamplerSpace && x.ShaderRegister == k);
                if (!dup) host.samplers.push_back(xs::static_sampler_from_words(w, k, compare));
            }
        }
        const D3D12_DESCRIPTOR_RANGE1 immediate_range{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, xs::kImmediateTableSamplers, 0,
            xs::kImmediateSamplerSpace, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
        if (opt.immediate_window) {
            if (immediate_states.empty()) return false;
            immediate_param = (UINT)host.params.size();
            D3D12_ROOT_PARAMETER1 p{};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.DescriptorTable = {1, &immediate_range};
            p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            host.params.push_back(p);
            host.desc.Desc_1_1.pParameters = host.params.data();
            host.desc.Desc_1_1.NumParameters = (UINT)host.params.size();
        }
        host.desc.Desc_1_1.NumStaticSamplers = (UINT)host.samplers.size();
        host.desc.Desc_1_1.pStaticSamplers = host.samplers.data();
        ComPtr<ID3DBlob> blob, err;
        hr = D3D12SerializeVersionedRootSignature(&host.desc, &blob, &err);
        if (FAILED(hr) && err) fprintf(stderr, "gfxtest: %s\n", (const char*)err->GetBufferPointer());
        CHECK(hr, "D3D12SerializeVersionedRootSignature (derived)");
        hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs[0]));
        CHECK(hr, "CreateRootSignature (derived)");

        // resource tables: one after the other in one heap; sampler tables all start at sampler 0 of the sampler
        // heap, which SamplerDescriptorHeap[i] indexes too
        UINT total = 0;
        table_base.assign(t.NumParameters, 0);
        for (UINT i = 0; i < t.NumParameters; i++) {
            bool samplers = t.pParameters[i].ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                            t.pParameters[i].DescriptorTable.NumDescriptorRanges &&
                            t.pParameters[i].DescriptorTable.pDescriptorRanges[0].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            if (samplers) continue;
            table_base[i] = total, total += host.table_size[i];
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, total ? total : 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        for (int w = 0; w < 2; w++) {
            hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap[w]));
            CHECK(hr, "CreateDescriptorHeap");
        }
        // the views are made in a CPU-only heap and copied into both shader-visible heaps; then the translated pair's
        // constant buffer views become raw views
        ComPtr<ID3D12DescriptorHeap> stage;
        D3D12_DESCRIPTOR_HEAP_DESC stage_desc = hd;
        stage_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        hr = dev->CreateDescriptorHeap(&stage_desc, IID_PPV_ARGS(&stage));
        CHECK(hr, "CreateDescriptorHeap (staging)");
        std::vector<UINT> cbv_entries, counter_entries;
        UINT nsamp = (UINT)opt.samplers.size();
        immediate_first = nsamp ? nsamp : 1;
        const UINT sampler_count = immediate_first + (opt.immediate_window ? xs::kImmediateHeapEntries : 0);
        D3D12_DESCRIPTOR_HEAP_DESC sd{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, sampler_count, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        hr = dev->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&sheap));
        CHECK(hr, "CreateDescriptorHeap (samplers)");
        UINT sstep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        for (UINT k = 0; k < nsamp; k++) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = sheap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)k * sstep;
            D3D12_SAMPLER_DESC s = sampler(opt.samplers[k]);
            dev->CreateSampler(&s, h);
        }
        if (opt.immediate_window) {
            const auto point = sampler("point");
            auto publish = [&](uint32_t slot, uint16_t state) {
                auto h = sheap->GetCPUDescriptorHandleForHeapStart();
                h.ptr += (SIZE_T)(immediate_first + slot) * sstep;
                dev->CreateSampler(state == 1 ? &point : &immediate_states[state - 2], h);
            };
            auto decoy = immediate_table;
            for (auto& state : decoy) if (state) state = 1;
            const uint16_t decoy_base = immediate.intern(decoy, publish);
            immediate_base = immediate.intern(immediate_table, publish);
            if (!decoy_base || !immediate_base || decoy_base == immediate_base) return false;
            if (opt.immediate_wrong_slot) immediate_base = decoy_base;
        }
        UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        size_t next_srv = 0;
        for (UINT i = 0; i < t.NumParameters; i++) {
            if (t.pParameters[i].ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
            auto& tab = t.pParameters[i].DescriptorTable;
            for (UINT r = 0; r < tab.NumDescriptorRanges; r++) {
                const D3D12_DESCRIPTOR_RANGE1& tr = tab.pDescriptorRanges[r];
                if (tr.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) continue;
                for (UINT k = 0; k < tr.NumDescriptors; k++) {
                    const UINT entry = table_base[i] + host.ranges[i][r].OffsetInDescriptorsFromTableStart + k;
                    D3D12_CPU_DESCRIPTOR_HANDLE h = stage->GetCPUDescriptorHandleForHeapStart();
                    h.ptr += (SIZE_T)entry * step;
                    if (tr.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
                        D3D12_CONSTANT_BUFFER_VIEW_DESC d{cb->GetGPUVirtualAddress(), 256};
                        dev->CreateConstantBufferView(&d, h);
                        cbv_entries.push_back(entry);
                    } else if (tr.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
                        if (next_srv >= opt.srv.size()) {
                            fprintf(stderr, "gfxtest: more texture descriptors than --srv kinds\n");
                            return false;
                        }
                        if (!texture(opt.srv[next_srv++], h)) return false;
                    } else {
                        if (opt.d16_buffer && tr.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && tr.NumDescriptors == 1) {
                            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
                            view.Format=opt.d16_buffer;view.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
                            view.Buffer.NumElements=kSize*kSize;
                            dev->CreateUnorderedAccessView(counter.Get(),nullptr,&view,h);
                            continue;
                        }
                        if (opt.depth_counter && tr.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && tr.NumDescriptors == 1) {
                            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
                            view.Format = DXGI_FORMAT_R32_TYPELESS;
                            view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                            view.Buffer.NumElements = kSize;
                            view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                            dev->CreateUnorderedAccessView(counter.Get(), nullptr, &view, h);   // (the reference's: raw)
                            counter_entries.push_back(entry);
                            continue;
                        }
                        fprintf(stderr, "gfxtest: the bench has no UAVs for descriptor tables\n");
                        return false;
                    }
                }
            }
        }
        for (int w = 0; w < 2; w++)
            dev->CopyDescriptorsSimple(total ? total : 1, heap[w]->GetCPUDescriptorHandleForHeapStart(), stage->GetCPUDescriptorHandleForHeapStart(),
                                       D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for (const RefView& rv : ref_views) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY, d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture2DArray.MipLevels = 6, d.Texture2DArray.ArraySize = 6;
            D3D12_CPU_DESCRIPTOR_HANDLE h = heap[1]->GetCPUDescriptorHandleForHeapStart();
            h.ptr += rv.staged - stage->GetCPUDescriptorHandleForHeapStart().ptr;
            dev->CreateShaderResourceView(rv.tex, &d, h);
        }
        for (UINT entry : counter_entries) {   // the translated pair's: a dword view of the same counters (translator 118)
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.Format = DXGI_FORMAT_UNKNOWN;
            view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            view.Buffer.NumElements = kSize, view.Buffer.StructureByteStride = 4;
            D3D12_CPU_DESCRIPTOR_HANDLE h = heap[0]->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)entry * step;
            dev->CreateUnorderedAccessView(counter.Get(), nullptr, &view, h);
        }
        for (UINT entry : cbv_entries) {   // the translated pair's: a dword view at 256 + --cboff (translator 118)
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Format = DXGI_FORMAT_UNKNOWN, d.Buffer.StructureByteStride = 4;
            d.Buffer.FirstElement = (256 + opt.cboff) / 4, d.Buffer.NumElements = 64;
            D3D12_CPU_DESCRIPTOR_HANDLE h = heap[0]->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)entry * step;
            dev->CreateShaderResourceView(cb.Get(), &d, h);
        }
        return true;
    }
    DXGI_FORMAT target_format(UINT k) const {
        if (opt.targets[k] == "u") return DXGI_FORMAT_R32G32B32A32_UINT;
        if (opt.targets[k] == "f") return DXGI_FORMAT_R32G32B32A32_FLOAT;
        return (DXGI_FORMAT)atoi(opt.targets[k].c_str());
    }
    bool target_uint(UINT k) const {
        DXGI_FORMAT f = target_format(k);
        return f == DXGI_FORMAT_R32G32B32A32_UINT || f == DXGI_FORMAT_R16G16B16A16_UINT || f == DXGI_FORMAT_R8G8B8A8_UINT || f == DXGI_FORMAT_R32_UINT ||
               f == DXGI_FORMAT_R16G16_UINT || f == DXGI_FORMAT_R32G32_UINT || f == DXGI_FORMAT_R10G10B10A2_UINT || f == DXGI_FORMAT_R16_UINT ||
               f == DXGI_FORMAT_R8_UINT;
    }
    UINT target_bytes(UINT k) const {
        switch (target_format(k)) {
            case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: return 16;
            case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM:
            case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: return 8;
            case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8G8_UNORM: return 2;
            case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: return 1;
            default: return 4;
        }
    }

    bool draw(int which, const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps, std::vector<uint32_t> pixels[kMaxTargets + 1]) {
        static const D3D12_INPUT_ELEMENT_DESC layout[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs[which].Get();
        pd.VS = {vs.data(), vs.size()};
        pd.PS = {ps.data(), ps.size()};
        for (UINT k = 0; k < ntargets; k++) pd.BlendState.RenderTarget[k].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.InputLayout = {layout, 3};
        if (!opt.layout[which].el.empty()) pd.InputLayout = {opt.layout[which].el.data(), (UINT)opt.layout[which].el.size()};
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = ntargets, pd.SampleDesc.Count = 1;
        for (UINT k = 0; k < ntargets; k++) pd.RTVFormats[k] = target_format(k);
        if (opt.depth) {
            pd.DSVFormat = opt.dsv_format();
            pd.DepthStencilState.DepthEnable = TRUE;
            pd.DepthStencilState.DepthWriteMask = opt.depth_read_only ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL;
            pd.DepthStencilState.DepthFunc = opt.depth_func;
            if (opt.stencil) {
                auto& ds = pd.DepthStencilState;
                ds.StencilEnable = TRUE;
                ds.StencilReadMask = ds.StencilWriteMask = 0xff;
                ds.FrontFace = ds.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                             D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
            }
        }
        ComPtr<ID3D12PipelineState> pso;
        HRESULT hr;
        if (opt.mesh_groups) {
            // the same state as a stream with a mesh shader instead of the vertex shader and the input layout
            struct alignas(void*) RS { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE; ID3D12RootSignature* v; };
            struct alignas(void*) MS { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS; D3D12_SHADER_BYTECODE v; };
            struct alignas(void*) PS { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS; D3D12_SHADER_BYTECODE v; };
            struct alignas(void*) BL { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND; D3D12_BLEND_DESC v; };
            struct alignas(void*) SM { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK; UINT v; };
            struct alignas(void*) RA { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER; D3D12_RASTERIZER_DESC v; };
            struct alignas(void*) DS { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL; D3D12_DEPTH_STENCIL_DESC v; };
            struct alignas(void*) RT { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS; D3D12_RT_FORMAT_ARRAY v; };
            struct alignas(void*) DF { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT; DXGI_FORMAT v; };
            struct alignas(void*) SD { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC; DXGI_SAMPLE_DESC v; };
            struct Stream { RS rs; MS ms; PS ps; BL bl; SM sm; RA ra; DS ds; RT rt; DF df; SD sd; } st;
            st.rs.v = pd.pRootSignature, st.ms.v = pd.VS, st.ps.v = pd.PS, st.bl.v = pd.BlendState, st.sm.v = pd.SampleMask;
            st.ra.v = pd.RasterizerState, st.ds.v = pd.DepthStencilState, st.df.v = pd.DSVFormat, st.sd.v = pd.SampleDesc;
            st.rt.v = {};
            st.rt.v.NumRenderTargets = pd.NumRenderTargets;
            for (UINT k = 0; k < 8; k++) st.rt.v.RTFormats[k] = pd.RTVFormats[k];
            D3D12_PIPELINE_STATE_STREAM_DESC sdesc{sizeof st, &st};
            ComPtr<ID3D12Device2> dev2;
            hr = dev.As(&dev2);
            if (SUCCEEDED(hr)) hr = dev2->CreatePipelineState(&sdesc, IID_PPV_ARGS(&pso));
        } else {
            hr = dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
        }
        CHECK(hr, which ? "CreateGraphicsPipelineState (reference pair)" : "CreateGraphicsPipelineState (translated pair)");

        alloc->Reset();
        list->Reset(alloc.Get(), pso.Get());
        UINT rtv_step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE rt = rtv->GetCPUDescriptorHandleForHeapStart();
        // a marker colour, so that pixels a shader discards show as such
        const float clear_u[4] = {1000000.0f, 1000000.0f, 1000000.0f, 1000000.0f};  // exact as a uint
        for (UINT k = 0; k < ntargets; k++) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = rt;
            h.ptr += (SIZE_T)k * rtv_step;
            list->ClearRenderTargetView(h, target_uint(k) ? clear_u : kColorClear, 0, nullptr);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE ds{};
        if (opt.depth) {
            ds = dsv->GetCPUDescriptorHandleForHeapStart();
            auto flags = opt.stencil ? D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAG_DEPTH;
            list->ClearDepthStencilView(ds, flags, opt.depth_clear(false), 0, 0, nullptr);
            if (opt.fullscreen()) {
                const D3D12_RECT left{0, 0, kSize / 2, kSize};
                list->ClearDepthStencilView(ds, D3D12_CLEAR_FLAG_DEPTH, opt.depth_clear(true), 0, 1, &left);
            }
            if (opt.stencil) list->OMSetStencilRef(kStencilRef);
        }
        D3D12_RESOURCE_BARRIER counter_barrier{};
        if (opt.depth_counter || opt.d16_buffer) {
            list->CopyBufferRegion(counter.Get(), 0, counter_zero.Get(), 0, counter_size());
            counter_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            counter_barrier.Transition = {counter.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            list->ResourceBarrier(1, &counter_barrier);
        }
        list->OMSetRenderTargets(ntargets, &rt, TRUE, opt.depth ? &ds : nullptr);
        D3D12_VIEWPORT vp{0, 0, (float)kSize, (float)kSize, 0, 1};
        D3D12_RECT sc{0, 0, (LONG)kSize, (LONG)kSize};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &sc);
        ID3D12DescriptorHeap* heaps[] = {heap[which].Get(), sheap.Get()};
        list->SetDescriptorHeaps(2, heaps);
        list->SetGraphicsRootSignature(rs[which].Get());
        if (!which && immediate_base) {
            auto h = sheap->GetGPUDescriptorHandleForHeapStart();
            h.ptr += (UINT64)(immediate_first + immediate_base - 1) *
                     dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            list->SetGraphicsRootDescriptorTable(immediate_param, h);
        }
        // the title's root arguments, the same for both signatures
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
        title->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v);
        const D3D12_ROOT_SIGNATURE_DESC1& t = v->Desc_1_1;
        UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for (UINT i = 0; i < t.NumParameters; i++) {
            const D3D12_ROOT_PARAMETER1& p = t.pParameters[i];
            if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                bool samplers = p.DescriptorTable.NumDescriptorRanges && p.DescriptorTable.pDescriptorRanges[0].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                D3D12_GPU_DESCRIPTOR_HANDLE h = samplers ? sheap->GetGPUDescriptorHandleForHeapStart() : heap[which]->GetGPUDescriptorHandleForHeapStart();
                if (!samplers) h.ptr += (UINT64)table_base[i] * step;
                list->SetGraphicsRootDescriptorTable(i, h);
            } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                list->SetGraphicsRootConstantBufferView(i, cb->GetGPUVirtualAddress());
            } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                for (UINT k = 0; k < p.Constants.Num32BitValues; k++)
                    list->SetGraphicsRoot32BitConstant(i, k < opt.consts.size() ? opt.consts[k] : 0x1000 + k, k);
            } else {
                fprintf(stderr, "gfxtest: the bench has no resource for root parameter %u\n", i);
                return false;
            }
        }
        D3D12_VERTEX_BUFFER_VIEW vbv[3];
        for (auto& v : vbv) v = {vb->GetGPUVirtualAddress(), 9 * sizeof(Vertex), sizeof(Vertex)};
        list->IASetVertexBuffers(0, 3, vbv);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (opt.mesh_groups) {
            ComPtr<ID3D12GraphicsCommandList6> l6;
            hr = list.As(&l6);
            CHECK(hr, "ID3D12GraphicsCommandList6");
            l6->DispatchMesh(opt.mesh_groups, 1, 1);
        } else {
            // Per-vertex input only in the relative-ID proof. Give the reference
            // a zero start so that adding the translated draw's start is visible.
            if (opt.time_draw) list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
            list->DrawInstanced(opt.fullscreen() ? 3 : 9, opt.instance_count, 0, which ? 0 : opt.start_instance);
            if (opt.time_draw) {
                list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
                list->ResolveQueryData(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, timestamp_readback.Get(), 0);
            }
        }
        if (opt.depth_counter || opt.d16_buffer) {
            counter_barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            counter_barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &counter_barrier);
            list->CopyBufferRegion(counter_readback.Get(), 0, counter.Get(), 0, counter_size());
            counter_barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            counter_barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            list->ResourceBarrier(1, &counter_barrier);
        }
        for (UINT k = 0; k <= kMaxTargets; k++) {
            bool is_depth = k == kMaxTargets;
            if (is_depth ? !opt.depth : k >= ntargets) continue;
            ID3D12Resource* r = is_depth ? depth.Get() : target[k].Get();
            D3D12_RESOURCE_STATES state = is_depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = r;
            b.Transition.Subresource = 0;
            b.Transition.StateBefore = state, b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION src{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            D3D12_TEXTURE_COPY_LOCATION dst{readback[k].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst.PlacedFootprint.Footprint = {is_depth ? DXGI_FORMAT_R32_TYPELESS : target_format(k), kSize, kSize, 1, kSize * (is_depth ? 4u : target_bytes(k))};
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE, b.Transition.StateAfter = state;
            list->ResourceBarrier(1, &b);
        }
        if (opt.stencil) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {depth.Get(), 1, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE};
            list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION src{depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            src.SubresourceIndex = 1;
            D3D12_TEXTURE_COPY_LOCATION dst{stencil_readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst.PlacedFootprint = stencil_footprint;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list->ResourceBarrier(1, &b);
        }
        hr = list->Close();
        CHECK(hr, "Close");
        if (!which && immediate_base) {
            // Publish an unused position after Close and before the recorded draw executes.
            xs::ImmediateSlots::Table extension{};
            const UINT entry = 31;
            const uint16_t existing = immediate.states[immediate_base - 1];
            if (existing) extension[0] = existing;
            extension[entry] = UINT16_MAX;
            const auto extra = sampler("lin");
            const auto extended = immediate.intern(extension, [&](uint32_t slot, uint16_t) {
                auto h = sheap->GetCPUDescriptorHandleForHeapStart();
                h.ptr += (SIZE_T)(immediate_first + slot) *
                         dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                dev->CreateSampler(&extra, h);
            });
            if (extended != immediate_base) return false;
        }
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (!wait()) {
            fprintf(stderr, "gfxtest: GPU did not finish (device removed: %#lx)\n", (long)dev->GetDeviceRemovedReason());
            return false;
        }
        for (UINT k = 0; k <= kMaxTargets; k++) {
            bool is_depth = k == kMaxTargets;
            if (is_depth ? !opt.depth : k >= ntargets) continue;
            uint32_t* px = nullptr;
            hr = readback[k]->Map(0, nullptr, (void**)&px);
            CHECK(hr, "Map readback");
            pixels[k].assign(px, px + kSize * kSize * (is_depth ? 1 : (target_bytes(k) < 4 ? 1u : target_bytes(k) / 4)));
            if (!is_depth && target_bytes(k) < 4) {  // 1 or 2 bytes a pixel: one word per pixel
                const uint8_t* b = (const uint8_t*)px;
                for (UINT q = 0; q < kSize * kSize; q++) {
                    uint32_t w = 0;
                    memcpy(&w, b + (size_t)q * target_bytes(k), target_bytes(k));
                    pixels[k][q] = w;
                }
            }
            readback[k]->Unmap(0, nullptr);
        }
        if (opt.stencil) {
            const uint8_t* src = nullptr;
            hr = stencil_readback->Map(0, nullptr, (void**)&src);
            CHECK(hr, "Map stencil readback");
            auto& samples = stencil_pixels[which];
            samples.resize(kSize * kSize);
            for (UINT y = 0; y < kSize; y++)
                memcpy(samples.data() + y * kSize, src + y * stencil_footprint.Footprint.RowPitch, kSize);
            stencil_readback->Unmap(0, nullptr);
        }
        if (opt.time_draw) {
            UINT64* ticks = nullptr;
            hr = timestamp_readback->Map(0, nullptr, (void**)&ticks);
            CHECK(hr, "Map timestamps");
            draw_us[which] = (ticks[1] - ticks[0]) * 1e6 / timestamp_hz;
            timestamp_readback->Unmap(0, nullptr);
        }
        if (opt.depth_counter || opt.d16_buffer) {
            uint32_t* value = nullptr;
            hr = counter_readback->Map(0, nullptr, (void**)&value);
            CHECK(hr, "Map invocation counter");
            if(opt.d16_buffer){const auto* b=reinterpret_cast<const uint8_t*>(value);d16_pixels[which].assign(b,b+counter_size());}
            else memcpy(invocations[which], value, sizeof invocations[which]);
            counter_readback->Unmap(0, nullptr);
        }
        return true;
    }
};

static int64_t ulp_key(uint32_t bits) { return bits & 0x80000000u ? -(int64_t)(bits & 0x7fffffffu) : (int64_t)bits; }

static int bench_main(int argc, char** argv) {
    const char* files[4] = {};
    long ulps = 0;
    int nf = 0;
    Options opt;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--ulps") && i + 1 < argc) ulps = atol(argv[++i]);
        else if (!strcmp(argv[i], "--srv") && i + 1 < argc) opt.srv = split(argv[++i]);
        else if (!strcmp(argv[i], "--samplers") && i + 1 < argc) opt.samplers = split(argv[++i]);
        else if (!strcmp(argv[i], "--targets") && i + 1 < argc) opt.targets = split(argv[++i]);
        else if (!strcmp(argv[i], "--layout0") && i + 1 < argc) {
            if (!parse_layout(argv[++i], opt.layout[0])) return fprintf(stderr, "gfxtest: bad --layout0\n"), 64;
        } else if (!strcmp(argv[i], "--layout") && i + 1 < argc) {
            if (!parse_layout(argv[++i], opt.layout[1])) return fprintf(stderr, "gfxtest: bad --layout\n"), 64;
        }
        else if (!strcmp(argv[i], "--consts") && i + 1 < argc) {
            for (auto& c : split(argv[++i])) opt.consts.push_back((uint32_t)strtoul(c.c_str(), nullptr, 0));
        } else if (!strcmp(argv[i], "--instances") && i + 1 < argc) {
            char trailing = 0;
            if (sscanf_s(argv[++i], "%u,%u%c", &opt.instance_count, &opt.start_instance, &trailing, 1u) != 2 ||
                !opt.instance_count || opt.instance_count > 16)
                return fprintf(stderr, "gfxtest: expected --instances count,start (1..16 instances)\n"), 64;
        } else if (!strcmp(argv[i], "--d16-buffer") && i + 1 < argc) {
            const std::string fmt=argv[++i];
            if(fmt=="rgba16")opt.d16_buffer=DXGI_FORMAT_R16G16B16A16_UINT;
            else if(fmt=="r16")opt.d16_buffer=DXGI_FORMAT_R16_UINT;
            else if(fmt=="r32")opt.d16_buffer=DXGI_FORMAT_R32_UINT;
            else return 64;
        } else if (!strcmp(argv[i], "--depth-counter") && i + 1 < argc) {
            std::string mode = argv[++i];
            if (mode != "read" && mode != "write" && mode != "stencil") return 64;
            opt.stencil = mode == "stencil";
            opt.depth_read_only = mode == "read";
            opt.depth_func = D3D12_COMPARISON_FUNC_LESS;
            opt.depth_counter = opt.depth = opt.time_draw = true;
        } else if (!strcmp(argv[i], "--depth-promise") && i + 1 < argc) {
            std::string mode = argv[++i];
            if (mode != "greater-equal" && mode != "less-equal") return 64;
            opt.depth_func = mode == "greater-equal" ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS_EQUAL;
            opt.depth = opt.stencil = opt.broken_depth_promise = opt.time_draw = true;
        } else if (!strcmp(argv[i], "--depth-compare") && i + 1 < argc) {
            std::string mode = argv[++i];
            if (mode != "less" && mode != "greater") return 64;
            opt.depth_func = mode == "less" ? D3D12_COMPARISON_FUNC_LESS : D3D12_COMPARISON_FUNC_GREATER;
            opt.depth = opt.time_draw = true;
        }
        else if (!strcmp(argv[i], "--depth")) opt.depth = true;
        else if (!strcmp(argv[i], "--mesh") && i + 1 < argc) opt.mesh_groups = (UINT)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--imm") && i + 1 < argc) opt.imm_hlsl = split(argv[++i]);
        else if (!strcmp(argv[i], "--imm-window")) opt.immediate_window = true;
        else if (!strcmp(argv[i], "--imm-wrong-slot")) opt.immediate_window = opt.immediate_wrong_slot = true;
        else if (!strcmp(argv[i], "--cboff") && i + 1 < argc) {
            opt.cboff = (UINT)atoi(argv[++i]);
            if (opt.cboff % 4 || opt.cboff > 512) return fprintf(stderr, "gfxtest: --cboff must be a multiple of 4 up to 512\n"), 64;
        }
        else if (nf < 4) files[nf++] = argv[i];
    }
    if (nf != 4 || opt.targets.empty() || opt.targets.size() > kMaxTargets) {
        fprintf(stderr, "usage: xshader_gfxtest <vs translated.dxil> <ps translated.dxil> <vs reference.dxil> <ps reference.dxil> [--ulps N] "
                        "[--srv 2d,2darray,r32,3d] [--samplers lin,point,cmp,aniso] [--targets f,u] [--consts a,b] [--depth] [--d16-buffer rgba16|r16|r32]\n");
        return 64;
    }
    if (opt.broken_depth_promise && opt.targets != std::vector<std::string>{"f", "f", "f"}) return 64;
    if(opt.d16_buffer&&(opt.depth||opt.mesh_groups||opt.instance_count!=1||opt.targets!=std::vector<std::string>{"f"}))return 64;
    std::vector<uint8_t> dxil[4];
    for (int i = 0; i < 4; i++)
        if (!read_file(files[i], dxil[i])) {
            fprintf(stderr, "gfxtest: cannot read %s\n", files[i]);
            return 1;
        }
    Bench bench;
    bench.opt = opt;
    // a container's translated vertex program keeps the title's semantics: it takes the reference's layout
    if (bench.opt.layout[0].el.empty() && !bench.opt.layout[1].el.empty()) {
        bench.opt.layout[0].names = bench.opt.layout[1].names;
        bench.opt.layout[0].el = bench.opt.layout[1].el;
        for (size_t k = 0; k < bench.opt.layout[0].el.size(); k++) bench.opt.layout[0].el[k].SemanticName = bench.opt.layout[0].names[k].c_str();
    }
    if (!bench.init(dxil[2])) return 1;
    std::vector<uint32_t> px[2][kMaxTargets + 1];
    if (!bench.draw(0, dxil[0], dxil[1], px[0]) || !bench.draw(1, dxil[2], dxil[3], px[1])) return 1;
    if (opt.time_draw) {
        // First pair warms both PSOs. Each timed draw starts with fresh clears and counters.
        double samples[2][5]{};
        for (unsigned i = 0; i < 5; ++i) {
            for (int w = 0; w < 2; ++w) {
                const int which = (i + w) % 2;
                if (!bench.draw(which, dxil[2 * which], dxil[2 * which + 1], px[which])) return 1;
                samples[which][i] = bench.draw_us[which];
            }
        }
        for (int which = 0; which < 2; ++which) {
            auto& t = samples[which];
            std::sort(t, t + 5);
            printf("gfxtest: %s draw %.3f GPU us (median of 5, %.3f to %.3f)\n",
                   which ? "reference" : "translated", t[2], t[0], t[4]);
        }
    }
    bool pass = true;
    if(opt.d16_buffer){
        const uint16_t expected[4]={0xf180,0xa596,0x7531,0x1234};
        const uint32_t scalar=expected[0];
        const void* oracle=opt.d16_buffer==DXGI_FORMAT_R32_UINT?static_cast<const void*>(&scalar):expected;
        size_t bad[2]{};const auto bytes=opt.d16_bytes();
        for(unsigned w=0;w<2;++w){
            const auto& b=bench.d16_pixels[w];
            if(b.size()!=size_t(kSize)*kSize*bytes)return 1;
            for(size_t q=0;q<size_t(kSize)*kSize;++q)bad[w]+=memcmp(b.data()+q*bytes,oracle,bytes)!=0;
        }
        printf("gfxtest: d16 typed UAV format %u, %u pixels, %zu translated / %zu reference differ from exact packed-half oracle\n",
            unsigned(opt.d16_buffer),kSize*kSize,bad[0],bad[1]);
        pass&=!bad[0]&&!bad[1];
    }
    if (opt.depth_counter) {
        UINT wrong = 0, translated = 0, reference = 0;
        for (UINT x = 0; x < kSize; ++x) {
            const UINT expected = x < kSize / 2 ? 0 : kSize;
            translated += bench.invocations[0][x];
            reference += bench.invocations[1][x];
            wrong += bench.invocations[0][x] != expected || bench.invocations[1][x] != expected;
        }
        printf("gfxtest: UAV invocations %u vs %u, %u counter columns differ from oracle\n", translated, reference, wrong);
        pass = wrong == 0;
        size_t wrong_depth = 0;
        for (UINT y = 0; y < kSize; ++y) for (UINT x = 0; x < kSize; ++x) {
            const uint32_t want = x < kSize / 2 ? 0 : opt.depth_read_only ? 0x3f800000 : 0x3f000000;
            const size_t pixel = y * kSize + x;
            if (px[0][kMaxTargets][pixel] != want || px[1][kMaxTargets][pixel] != want) ++wrong_depth;
        }
        printf("gfxtest: %zu depth pixels differ from the split-depth oracle\n", wrong_depth);
        pass &= wrong_depth == 0;
    }
    if (opt.stencil) {
        size_t wrong_stencil = 0, wrong_depth = 0, wrong_color = 0;
        // In the broken-promise test, raster Z=.5. This driver rejects the
        // left half with GE and accepts both halves with LE. Both comparisons
        // commit the raw .75 export when the pixel passes and does not discard.
        const bool reject_left = opt.depth_func != D3D12_COMPARISON_FUNC_LESS_EQUAL;
        for (UINT y = 0; y < kSize; y++) for (UINT x = 0; x < kSize; x++) {
            const bool left = x < kSize / 2;
            const bool survives = !(reject_left && left) && !(y & 1);
            const uint8_t stencil = (opt.depth_counter ? !left : survives) ? kStencilRef : 0;
            const size_t q = y * kSize + x;
            for (int w = 0; w < 2; w++) {
                wrong_stencil += bench.stencil_pixels[w][q] != stencil;
                if (opt.broken_depth_promise) {
                    const float z = survives ? .75f : opt.depth_clear(left);
                    wrong_depth += px[w][kMaxTargets][q] != std::bit_cast<uint32_t>(z);
                    for (UINT k = 0; k < 3; k++) for (UINT c = 0; c < 4; c++) {
                        const float color = survives ? float(c == k || c == 3) : kColorClear[c];
                        wrong_color += px[w][k][4 * q + c] != std::bit_cast<uint32_t>(color);
                    }
                }
            }
        }
        printf("gfxtest: %zu stencil samples differ from oracle (both draws)\n", wrong_stencil);
        if (opt.broken_depth_promise)
            printf("gfxtest: %zu depth samples and %zu color channels differ from broken-promise oracle (both draws)\n",
                   wrong_depth, wrong_color);
        pass &= wrong_stencil == 0 && wrong_depth == 0 && wrong_color == 0;
    }
    for (UINT k = 0; k <= kMaxTargets; k++) {
        if (px[0][k].empty()) continue;
        bool is_depth = k == kMaxTargets;
        size_t written = 0, differ = 0, first = 0, discarded = 0;
        int64_t worst = 0;
        const size_t ch = px[0][k].size() / ((size_t)kSize * kSize);  // words per pixel
        bool f32 = is_depth || bench.target_bytes(k) == 16 || bench.target_format(k) == DXGI_FORMAT_R32_FLOAT;
        for (size_t q = 0; q < px[0][k].size(); q += ch) {
            // a pixel the reference left at the clear value: as the top left pixel, which no triangle covers
            bool ref_clear = true;
            if(opt.d16_buffer){
                // This fixture is full-screen; the top-left pixel is written
                // too. Use its independent known color, not a clear marker.
                ref_clear=false;
                for(size_t c=0;c<ch;++c)if(px[0][k][q+c]!=0x3f000000u||px[1][k][q+c]!=0x3f000000u)pass=false;
            }else for (size_t c = 0; c < ch; c++) ref_clear = ref_clear && px[1][k][q + c] == px[1][k][c];
            if (ref_clear) discarded++;
            else written++;
            for (size_t c = 0; c < ch; c++) {
                uint32_t a = px[0][k][q + c], b = px[1][k][q + c];
                if (a == b) continue;
                if (!differ) first = q + c;
                differ++;
                static const int show = getenv("XL_GFX_DIFFS") ? atoi(getenv("XL_GFX_DIFFS")) : 0;  // development: list differences
                if ((int)differ <= show)
                    printf("gfxtest:   target %u pixel %zu,%zu channel %zu: %.9g vs %.9g\n", k, q / ch % kSize, q / ch / kSize, c, *(float*)&a, *(float*)&b);
                int64_t d = f32 ? ulp_key(a) - ulp_key(b) : 1 << 30;
                if (d < 0) d = -d;
                if (d > worst) worst = d;
            }
        }
        if (is_depth) printf("gfxtest: depth: ");
        else printf("gfxtest: target %u (format %d): ", k, (int)bench.target_format(k));
        printf("%ux%u pixels, %zu written, %zu left at the clear value, %zu channel values differ", kSize, kSize, written, discarded, differ);
        if (differ)
            printf(" (first at pixel %zu,%zu channel %zu: %#x vs %#x; largest distance %lld ulp)", first / ch % kSize, first / ch / kSize, first % ch,
                   px[0][k][first], px[1][k][first], (long long)worst);
        printf("\n");
        if (written < 1000 || (differ && worst > ulps)) pass = false;
    }
    printf("gfxtest: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

// XS_RESULT_CACHE=<folder>: the verdict of an identical earlier run is replayed (result_cache.h, README.md
// "Incremental benches"); unset: every run on the GPU.
int main(int argc, char** argv) { return xs_result_cache::run(argc, argv, "gfxtest", bench_main); }
