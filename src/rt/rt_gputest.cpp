// bvh_gputest.exe: the ray tracing bench on the host GPU (docs\raytracing-design.md, steps 1, 3 and 4).
//   1. xl_bvh_test (xl_bvh.hlsli) against the C++ mirror (xl_bvh.h), bit for bit, on random cases of every node
//      kind, every descriptor form and edge-case rays: compiled with -denorm preserve (mirror as is) and -denorm ftz
//      (mirror with flush-to-zero), the watertight default and the SDK model's box test; node tests per second.
//   2. host DXR: the bench scenes built as host acceleration structures from the same geometry, our ray query program
//      (tests\rq_trace.hlsl, -DXL_HOST) against the brute-force reference per trace mode; rays per second.
//   3. the exact path on the GPU: a traversal in HLSL that calls xl_bvh_test for every node of the console BVHs
//      (SDK-built bottom levels, our top levels; tests\walk.hlsl) against the reference; rays per second.
// Usage: rt_gputest [--nodes N] [--rays N] [--quick]
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <xmmintrin.h>

#include "dxcapi.h"
#include "rt_arena.h"
#include "rt_cases.h"
#include "rt_scene.h"
#include "rt_walk.h"
#include "xl_bvh.h"

using Microsoft::WRL::ComPtr;
using namespace xl::rt;
using detail::f2u;
using detail::u2f;

namespace {

int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL: " __VA_ARGS__); std::printf("\n"); ++g_fail; } } while (0)
#define HR(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { std::printf("FAIL: %s -> %#lx (line %d)\n", #x, hr_, __LINE__); std::exit(1); } } while (0)

std::wstring g_src;  // src\rt (sources of the kernels)

template <class F> void parallel(uint32_t n, F f) {
    unsigned nt = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));  // the user works on this PC: at most 8 threads
    std::atomic<uint32_t> next{0};
    std::vector<std::thread> th;
    for (unsigned t = 0; t < nt; ++t)
        th.emplace_back([&] {
            for (;;) {
                uint32_t i = next.fetch_add(256);
                if (i >= n) break;
                for (uint32_t j = i; j < std::min(n, i + 256); ++j) f(j);
            }
        });
    for (auto& t : th) t.join();
}

// ---------------------------------------------------------------------------------------------------------
// D3D12 plumbing
struct Gpu {
    ComPtr<ID3D12Device5> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList4> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12QueryHeap> ts;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT64 fv = 0, freq = 1;
    UINT inc = 0;
    std::vector<ComPtr<ID3D12Resource>> keep;  // resources alive until the next flush

    void init() {
        ComPtr<IDXGIFactory6> f;
        HR(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)));
        ComPtr<IDXGIAdapter1> ad;
        HR(f->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)));
        DXGI_ADAPTER_DESC1 d;
        ad->GetDesc1(&d);
        std::printf("adapter: %ls\n", d.Description);
        HR(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&dev)));
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
        dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof o5);
        if (o5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) { std::printf("FAIL: no DXR 1.1\n"); std::exit(1); }
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        HR(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
        HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
        HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)));
        HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 16, 0};
        HR(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&ts)));
        queue->GetTimestampFrequency(&freq);
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        HR(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
        inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    ComPtr<ID3D12Resource> buffer(uint64_t size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
        D3D12_HEAP_PROPERTIES hp{type};
        D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, std::max<uint64_t>(size, 256), 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        ComPtr<ID3D12Resource> r;
        HR(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)));
        return r;
    }
    // a default-heap buffer filled with `data` (copied in the open list)
    ComPtr<ID3D12Resource> upload(const void* data, uint64_t size, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
        auto up = buffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* p;
        HR(up->Map(0, nullptr, &p));
        std::memcpy(p, data, size_t(size));
        up->Unmap(0, nullptr);
        auto dst = buffer(size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, flags);
        list->CopyBufferRegion(dst.Get(), 0, up.Get(), 0, size);
        keep.push_back(up);
        return dst;
    }
    void barrier_all() {
        D3D12_RESOURCE_BARRIER b{D3D12_RESOURCE_BARRIER_TYPE_UAV};
        list->ResourceBarrier(1, &b);
    }
    void flush() {
        HR(list->Close());
        ID3D12CommandList* l = list.Get();
        queue->ExecuteCommandLists(1, &l);
        HR(queue->Signal(fence.Get(), ++fv));
        if (fence->GetCompletedValue() < fv) {
            HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(fv, e);
            if (WaitForSingleObject(e, 60000) != WAIT_OBJECT_0) { std::printf("FAIL: GPU did not finish in 60 s\n"); std::exit(1); }
            CloseHandle(e);
        }
        HR(dev->GetDeviceRemovedReason());
        HR(alloc->Reset());
        HR(list->Reset(alloc.Get(), nullptr));
        keep.clear();
    }
    std::vector<uint8_t> read(ID3D12Resource* r, uint64_t size) {
        auto rb = buffer(size, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(rb.Get(), 0, r, 0, size);
        flush();
        std::vector<uint8_t> out(static_cast<size_t>(size));
        void* p;
        HR(rb->Map(0, nullptr, &p));
        std::memcpy(out.data(), p, size_t(size));
        rb->Unmap(0, nullptr);
        return out;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(UINT i) { auto h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * inc; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu(UINT i) { auto h = heap->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64(i) * inc; return h; }
    void raw_srv(UINT slot, ID3D12Resource* r, uint64_t size) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{DXGI_FORMAT_R32_TYPELESS, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        d.Buffer.NumElements = UINT(size / 4);
        d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        dev->CreateShaderResourceView(r, &d, cpu(slot));
    }
    void raw_uav(UINT slot, ID3D12Resource* r, uint64_t size) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER};
        d.Buffer.NumElements = UINT(size / 4);
        d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        dev->CreateUnorderedAccessView(r, nullptr, &d, cpu(slot));
    }
    void structured_srv(UINT slot, ID3D12Resource* r, UINT count, UINT stride) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{DXGI_FORMAT_UNKNOWN, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        d.Buffer.NumElements = count;
        d.Buffer.StructureByteStride = stride;
        dev->CreateShaderResourceView(r, &d, cpu(slot));
    }
    void structured_uav(UINT slot, ID3D12Resource* r, UINT count, UINT stride) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{DXGI_FORMAT_UNKNOWN, D3D12_UAV_DIMENSION_BUFFER};
        d.Buffer.NumElements = count;
        d.Buffer.StructureByteStride = stride;
        dev->CreateUnorderedAccessView(r, nullptr, &d, cpu(slot));
    }
    // GPU time of what `record` puts into the list, in seconds
    template <class F> double timed(F record) {
        list->EndQuery(ts.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        record();
        list->EndQuery(ts.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        auto rb = buffer(16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResolveQueryData(ts.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, rb.Get(), 0);
        flush();
        UINT64* t;
        HR(rb->Map(0, nullptr, reinterpret_cast<void**>(&t)));
        double s = double(t[1] - t[0]) / double(freq);
        rb->Unmap(0, nullptr);
        return s;
    }
};

struct Program {
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
};

// HLSL -> DXIL with the public DXC (dxcompiler.dll beside this program)
std::vector<uint8_t> compile(const wchar_t* file, std::vector<std::wstring> args) {
    static ComPtr<IDxcCompiler3> dxc;
    static ComPtr<IDxcUtils> utils;
    if (!dxc) {
        HMODULE m = LoadLibraryW(L"dxcompiler.dll");
        if (!m) m = LoadLibraryW(L"C:\\gulfstream-work\\sdk\\dxc\\bin\\x64\\dxcompiler.dll");
        if (!m) { std::printf("FAIL: dxcompiler.dll\n"); std::exit(1); }
        auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(m, "DxcCreateInstance"));
        HR(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc)));
        HR(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)));
    }
    std::wstring path = g_src + L"\\tests\\" + file;
    ComPtr<IDxcBlobEncoding> src;
    HR(utils->LoadFile(path.c_str(), nullptr, &src));
    ComPtr<IDxcIncludeHandler> inc;
    HR(utils->CreateDefaultIncludeHandler(&inc));
    std::vector<std::wstring> all = {path, L"-T", L"cs_6_5", L"-E", L"main", L"-HV", L"2021", L"-I", g_src, L"-Qstrip_debug"};
    for (auto& a : args) all.push_back(a);
    std::vector<LPCWSTR> argv;
    for (auto& a : all) argv.push_back(a.c_str());
    DxcBuffer b{src->GetBufferPointer(), src->GetBufferSize(), DXC_CP_UTF8};
    ComPtr<IDxcResult> res;
    HR(dxc->Compile(&b, argv.data(), UINT32(argv.size()), inc.Get(), IID_PPV_ARGS(&res)));
    HRESULT st;
    res->GetStatus(&st);
    if (FAILED(st)) {
        ComPtr<IDxcBlobUtf8> err;
        res->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&err), nullptr);
        std::printf("FAIL: compiling %ls: %s\n", file, err ? err->GetStringPointer() : "?");
        std::exit(1);
    }
    ComPtr<IDxcBlob> obj;
    HR(res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr));
    const uint8_t* p = static_cast<const uint8_t*>(obj->GetBufferPointer());
    return std::vector<uint8_t>(p, p + obj->GetBufferSize());
}

Program program(Gpu& g, const wchar_t* file, std::vector<std::wstring> args) {
    auto dxil = compile(file, std::move(args));
    Program p;
    HR(g.dev->CreateRootSignature(0, dxil.data(), dxil.size(), IID_PPV_ARGS(&p.rs)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = p.rs.Get();
    d.CS = {dxil.data(), dxil.size()};
    HR(g.dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&p.pso)));
    return p;
}

// ---------------------------------------------------------------------------------------------------------
// 1. node test: HLSL vs mirror
constexpr uint64_t kBias = 0x0000004000000000ull;  // the high dword of every case address (0x40)
constexpr uint32_t kCase = 192;

struct Cases {
    std::vector<uint8_t> bytes;
    std::vector<BvhDescriptor> desc;
    std::vector<uint64_t> ptr;
    std::vector<BvhRay> ray;
};

Cases make_cases(uint32_t n, uint32_t seed) {
    Cases c;
    c.bytes.assign(size_t(n) * kCase, 0);
    Rng r(seed);
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t* at = c.bytes.data() + size_t(i) * kCase;
        uint32_t kind = r.u32() % 8;
        uint32_t node[32];
        make_node(r, kind >= 6 ? fmt::kBox32 : kind, node);
        std::memcpy(at, node, 128);
        BvhRay ray = make_ray(r, node, kind);
        uint64_t va = kBias + uint64_t(i) * kCase;  // node address (64-aligned: 192 = 3 * 64)
        BvhDescriptor d;
        uint64_t p;
        bool sort = (r.u32() & 3) != 0;
        if (r.u32() & 1) {  // 64-bit form, base 0
            d = BvhDescriptor::traversal_default(0, sort);
            p = (va >> 3) | kind;
        } else {            // 32-bit form, base in the descriptor
            d = BvhDescriptor::traversal_default(kBias, sort);
            p = (uint64_t(i) * kCase >> 3) | kind;
        }
        uint32_t v = r.u32() % 32;
        if (v == 0) d.w[1] |= (1 + r.u32() % 3) << 23;                       // box growing
        if (v == 1) d.w[3] &= ~(1u << 24);                                    // triangle return mode 0
        if (v == 2) { uint64_t s = (p >> 3) - 1; d.w[2] = uint32_t(s); d.w[3] = (d.w[3] & ~0x3FFu) | uint32_t((s >> 32) & 0x3FF); }  // out of bounds
        std::memcpy(at + 128, d.w, 16);
        uint32_t pp[2] = {uint32_t(p), uint32_t(p >> 32)};
        std::memcpy(at + 144, pp, 8);
        std::memcpy(at + 152, &ray.extent, 4);
        std::memcpy(at + 156, ray.origin, 12);
        std::memcpy(at + 168, ray.dir, 12);
        std::memcpy(at + 180, ray.inv_dir, 12);
        c.desc.push_back(d);
        c.ptr.push_back(p);
        c.ray.push_back(ray);
    }
    return c;
}

std::vector<uint32_t> mirror_cases(const Cases& c, bool watertight) {
    const uint32_t n = uint32_t(c.desc.size());
    std::vector<uint32_t> out(size_t(n) * 4);
    BvhMemory mem{[](void* ctx, uint64_t a, uint32_t bytes) -> const void* {
                      const auto* cs = static_cast<const Cases*>(ctx);
                      if (a < kBias || a - kBias + bytes > cs->bytes.size()) return nullptr;
                      return cs->bytes.data() + (a - kBias);
                  },
                  const_cast<Cases*>(&c)};
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t* o = &out[size_t(i) * 4];
        o[0] = 0xA5A5A5A5u; o[1] = i; o[2] = ~i; o[3] = 0x5A5A5A5Au;  // = the kernel's "previous value"
        bvh_test(c.desc[i], c.ptr[i], c.ray[i], mem, o, watertight);
    }
    return out;
}

void test_node_gpu(Gpu& g, uint32_t n) {
    std::printf("-- node test on the GPU: xl_bvh_test (HLSL) vs the C++ mirror, %u cases\n", n);
    Cases c = make_cases(n, 4321);
    auto cases = g.upload(c.bytes.data(), c.bytes.size());
    auto out = g.buffer(uint64_t(n) * 16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    D3D12_RESOURCE_BARRIER tb{};
    tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    tb.Transition = {cases.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    g.list->ResourceBarrier(1, &tb);
    g.flush();
    g.raw_srv(0, cases.Get(), c.bytes.size());
    g.raw_uav(1, out.Get(), uint64_t(n) * 16);
    struct Variant { const wchar_t* name; std::vector<std::wstring> args; bool ftz, watertight; };
    const Variant vars[] = {
        {L"denorm preserve", {L"-denorm", L"preserve"}, false, true},
        {L"denorm ftz", {L"-denorm", L"ftz"}, true, true},
        {L"denorm preserve, SDK model's box test", {L"-denorm", L"preserve", L"-DXL_BVH_WATERTIGHT=0"}, false, false},
        {L"default denorm mode (any)", {}, false, true},
    };
    for (const Variant& v : vars) {
        Program p = program(g, L"node_test.hlsl", v.args);
        g.list->SetComputeRootSignature(p.rs.Get());
        g.list->SetPipelineState(p.pso.Get());
        ID3D12DescriptorHeap* hs[] = {g.heap.Get()};
        g.list->SetDescriptorHeaps(1, hs);
        g.list->SetComputeRootDescriptorTable(0, g.gpu(0));
        uint32_t cb[4] = {n, uint32_t(kBias >> 32), 0, 0};
        g.list->SetComputeRoot32BitConstants(1, 4, cb, 0);
        g.list->Dispatch((n + 63) / 64, 1, 1);
        g.barrier_all();
        auto gpu = g.read(out.Get(), uint64_t(n) * 16);
        unsigned int mx = _mm_getcsr();
        if (v.ftz) _mm_setcsr(mx | 0x8040);  // FTZ | DAZ
        std::vector<uint32_t> ref = mirror_cases(c, v.watertight);
        _mm_setcsr(mx);
        std::vector<uint32_t> ref_other;
        uint64_t bad = 0, nan_payload = 0, per_kind[8] = {}, kinds[8] = {};
        const uint32_t* gp = reinterpret_cast<const uint32_t*>(gpu.data());
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t kind = uint32_t(c.ptr[i] & 7);
            kinds[kind]++;
            bool same = true, nanonly = true;
            for (int k = 0; k < 4; ++k) {
                uint32_t a = gp[i * 4 + k], b = ref[i * 4 + k];
                if (a == b) continue;
                same = false;
                bool an = (a & 0x7FFFFFFFu) > 0x7F800000u, bn = (b & 0x7FFFFFFFu) > 0x7F800000u;
                if (!(an && bn)) nanonly = false;
            }
            if (same) continue;
            if (nanonly) { ++nan_payload; continue; }
            if (bad < 3) {
                std::printf("   differs (case %u, kind %u): GPU %08x %08x %08x %08x, mirror %08x %08x %08x %08x\n", i, kind, gp[i * 4], gp[i * 4 + 1],
                            gp[i * 4 + 2], gp[i * 4 + 3], ref[i * 4], ref[i * 4 + 1], ref[i * 4 + 2], ref[i * 4 + 3]);
            }
            ++bad;
            per_kind[kind]++;
        }
        std::printf("   %-40ls %llu differ (%llu only in NaN payloads); by kind:", v.name, (unsigned long long)bad, (unsigned long long)nan_payload);
        for (int k = 0; k < 8; ++k) std::printf(" %llu/%llu", (unsigned long long)per_kind[k], (unsigned long long)kinds[k]);
        std::printf("\n");
        if (v.args.size()) CHECK(bad == 0, "HLSL node test (%ls) differs from the mirror in %llu of %u cases", v.name, (unsigned long long)bad, n);
    }
    // throughput: every thread runs `reps` tests over the case list (nodes in cache, mixed kinds)
    {
        Program p = program(g, L"node_test.hlsl", {L"-denorm", L"preserve"});
        auto sums = g.buffer(uint64_t(1) << 22, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        g.raw_uav(1, sums.Get(), uint64_t(1) << 22);
        const uint32_t threads = 1u << 20, reps = 64;
        double best = 1e9;
        for (int k = 0; k < 3; ++k) {
            double t = g.timed([&] {
                g.list->SetComputeRootSignature(p.rs.Get());
                g.list->SetPipelineState(p.pso.Get());
                ID3D12DescriptorHeap* hs[] = {g.heap.Get()};
                g.list->SetDescriptorHeaps(1, hs);
                g.list->SetComputeRootDescriptorTable(0, g.gpu(0));
                uint32_t cb[4] = {n, uint32_t(kBias >> 32), reps, 0};
                g.list->SetComputeRoot32BitConstants(1, 4, cb, 0);
                g.list->Dispatch(threads / 64, 1, 1);
            });
            best = std::min(best, t);
        }
        std::printf("-- node test speed, HLSL on the GPU: %.2f G tests/s (%u threads x %u tests in %.2f ms; mixed kinds, nodes from a %u-case list)\n",
                    double(threads) * reps / best / 1e9, threads, reps, best * 1e3, n);
        g.raw_uav(1, out.Get(), uint64_t(n) * 16);
    }
}

// ---------------------------------------------------------------------------------------------------------
// 2. host DXR on the bench scenes
struct HostScene {
    std::vector<ComPtr<ID3D12Resource>> blas;
    ComPtr<ID3D12Resource> tlas;
    uint64_t blas_bytes = 0, tlas_bytes = 0;
};

HostScene build_host(Gpu& g, const Scene& s) {
    HostScene h;
    std::vector<ComPtr<ID3D12Resource>> geo;
    auto as_buffer = [&](uint64_t size) {
        return g.buffer(size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    };
    std::vector<ComPtr<ID3D12Resource>> scratch;
    for (const Blas& b : s.blases) {
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> gd;
        for (const Geometry& gm : b.geoms) {
            auto vb = g.upload(gm.v.data(), gm.v.size() * 4);
            std::vector<uint16_t> i16;
            ComPtr<ID3D12Resource> ib;
            if (gm.idx16) {
                for (uint32_t x : gm.idx) i16.push_back(uint16_t(x));
                ib = g.upload(i16.data(), i16.size() * 2);
            } else {
                ib = g.upload(gm.idx.data(), gm.idx.size() * 4);
            }
            geo.push_back(vb);
            geo.push_back(ib);
            D3D12_RAYTRACING_GEOMETRY_DESC d{};
            d.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            d.Flags = gm.opaque ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE : D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
            d.Triangles.IndexBuffer = ib->GetGPUVirtualAddress();
            d.Triangles.IndexCount = UINT(gm.idx.size());
            d.Triangles.IndexFormat = gm.idx16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
            d.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            d.Triangles.VertexCount = UINT(gm.v.size() / 3);
            d.Triangles.VertexBuffer = {vb->GetGPUVirtualAddress(), 12};
            gd.push_back(d);
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd{};
        bd.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        bd.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        bd.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        bd.Inputs.NumDescs = UINT(gd.size());
        bd.Inputs.pGeometryDescs = gd.data();
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi{};
        g.dev->GetRaytracingAccelerationStructurePrebuildInfo(&bd.Inputs, &pi);
        auto dst = as_buffer(pi.ResultDataMaxSizeInBytes);
        auto scr = g.buffer(pi.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        D3D12_RESOURCE_BARRIER copied{};
        copied.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        g.list->ResourceBarrier(1, &copied);
        // geometry buffers were written by copies in this list: make them readable
        std::vector<D3D12_RESOURCE_BARRIER> tbs;
        for (auto& r : geo) {
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition = {r.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            tbs.push_back(t);
        }
        g.list->ResourceBarrier(UINT(tbs.size()), tbs.data());
        bd.DestAccelerationStructureData = dst->GetGPUVirtualAddress();
        bd.ScratchAccelerationStructureData = scr->GetGPUVirtualAddress();
        g.list->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
        g.barrier_all();
        g.flush();
        geo.clear();
        h.blas_bytes += pi.ResultDataMaxSizeInBytes;
        h.blas.push_back(dst);
        scratch.push_back(scr);
    }
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> ids(s.instances.size());
    for (size_t i = 0; i < s.instances.size(); ++i) {
        const Instance& in = s.instances[i];
        std::memcpy(ids[i].Transform, in.m, sizeof in.m);
        ids[i].InstanceID = in.id & 0xFFFFFF;
        ids[i].InstanceMask = in.mask & 0xFF;
        ids[i].InstanceContributionToHitGroupIndex = in.contrib & 0xFFFFFF;
        ids[i].Flags = in.flags & 0xFF;
        ids[i].AccelerationStructure = h.blas[in.blas]->GetGPUVirtualAddress();
    }
    auto ib = g.upload(ids.data(), ids.size() * sizeof ids[0]);
    D3D12_RESOURCE_BARRIER t{};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition = {ib.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    g.list->ResourceBarrier(1, &t);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC td{};
    td.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    td.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    td.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    td.Inputs.NumDescs = UINT(ids.size());
    td.Inputs.InstanceDescs = ib->GetGPUVirtualAddress();
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi{};
    g.dev->GetRaytracingAccelerationStructurePrebuildInfo(&td.Inputs, &pi);
    h.tlas = as_buffer(pi.ResultDataMaxSizeInBytes);
    auto scr = g.buffer(pi.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    td.DestAccelerationStructureData = h.tlas->GetGPUVirtualAddress();
    td.ScratchAccelerationStructureData = scr->GetGPUVirtualAddress();
    g.list->BuildRaytracingAccelerationStructure(&td, 0, nullptr);
    g.barrier_all();
    g.keep.push_back(ib);
    g.keep.push_back(scr);
    g.flush();
    h.tlas_bytes = pi.ResultDataMaxSizeInBytes;
    return h;
}

// runs rq_trace.hlsl (host) or walk.hlsl over `rays`; returns the hits and (optionally) the GPU time
struct Tracer {
    Program prog;
    bool walk;  // walk.hlsl: arena in t0 (raw), top-level address in the constants
};

std::vector<Hit> trace(Gpu& g, Tracer& tr, D3D12_GPU_VIRTUAL_ADDRESS tlas_or_arena, ID3D12Resource* arena_res, uint64_t arena_bytes,
                       uint64_t tlas_va, const std::vector<Ray>& rays, const TraceMode& m, double* seconds, uint32_t repeat = 1) {
    const uint32_t n = uint32_t(rays.size());
    auto rb = g.upload(rays.data(), rays.size() * sizeof(Ray));
    auto hb = g.buffer(uint64_t(n) * sizeof(Hit), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    D3D12_RESOURCE_BARRIER t{};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition = {rb.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    g.list->ResourceBarrier(1, &t);
    g.flush();
    g.structured_srv(2, rb.Get(), n, sizeof(Ray));
    g.structured_uav(3, hb.Get(), n, sizeof(Hit));
    if (tr.walk) g.raw_srv(4, arena_res, arena_bytes);
    auto record = [&] {
        g.list->SetComputeRootSignature(tr.prog.rs.Get());
        g.list->SetPipelineState(tr.prog.pso.Get());
        ID3D12DescriptorHeap* hs[] = {g.heap.Get()};
        g.list->SetDescriptorHeaps(1, hs);
        if (tr.walk) {
            g.list->SetComputeRootDescriptorTable(0, g.gpu(4));
            g.list->SetComputeRootDescriptorTable(1, g.gpu(2));
            g.list->SetComputeRootDescriptorTable(2, g.gpu(3));
            uint32_t cb[8] = {m.flags, m.mask, m.anyhit ? 1u : 0u, m.bary_rule ? 1u : 0u, n, uint32_t(tlas_va), uint32_t(tlas_va >> 32), 0};
            g.list->SetComputeRoot32BitConstants(3, 8, cb, 0);
        } else {
            g.list->SetComputeRootShaderResourceView(0, tlas_or_arena);
            g.list->SetComputeRootDescriptorTable(1, g.gpu(2));
            g.list->SetComputeRootDescriptorTable(2, g.gpu(3));
            uint32_t cb[5] = {m.flags, m.mask, m.anyhit ? 1u : 0u, m.bary_rule ? 1u : 0u, n};
            g.list->SetComputeRoot32BitConstants(3, 5, cb, 0);
        }
        for (uint32_t k = 0; k < repeat; ++k) {
            g.list->Dispatch((n + 31) / 32, 1, 1);
            g.barrier_all();
        }
    };
    double s = g.timed(record);
    if (seconds) *seconds = s;
    auto bytes = g.read(hb.Get(), uint64_t(n) * sizeof(Hit));
    std::vector<Hit> out(n);
    std::memcpy(out.data(), bytes.data(), bytes.size());
    return out;
}

struct Tally { uint32_t wrong = 0, amb = 0, hits = 0, n = 0; };

Tally check_hits(const Scene& s, const std::vector<Ray>& rays, const std::vector<RefHit>& ref, const std::vector<Hit>& got, const TraceMode& m,
                 const char* who) {
    Tally t;
    for (size_t i = 0; i < rays.size(); ++i) {
        ++t.n;
        if (ref[i].hit.status) ++t.hits;
        int c = compare_hit(ref[i], got[i], m, s, rays[i]);
        if (c == 1) {
            if (t.wrong < 3) std::printf("      %s differs (%s, ray %zu): got %s, reference %s\n", who, m.name, i, describe_hit(got[i]).c_str(), describe_hit(ref[i].hit).c_str());
            ++t.wrong;
        } else if (c == 2) {
            ++t.amb;
        }
    }
    return t;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);  // CONTRIBUTING.md: heavy test jobs at low priority
    uint32_t nnodes = 1u << 20, nrays = 20000;
    bool quick = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--nodes") && i + 1 < argc) nnodes = uint32_t(std::atol(argv[++i]));
        else if (!std::strcmp(argv[i], "--rays") && i + 1 < argc) nrays = uint32_t(std::atol(argv[++i]));
        else if (!std::strcmp(argv[i], "--quick")) quick = true;
    }
    if (quick) { nnodes = 1u << 17; nrays = 4000; }
    {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring p = exe;
        p = p.substr(0, p.find_last_of(L'\\'));  // run
        p = p.substr(0, p.find_last_of(L'\\'));  // tree
        g_src = p + L"\\src\\rt";
    }
    Gpu g;
    g.init();
    test_node_gpu(g, nnodes);

    uint8_t* base = arena_map();
    if (!base) { std::printf("FAIL: arena address taken\n"); return 1; }
    Tracer host{program(g, L"rq_trace.hlsl", {L"-DXL_HOST"}), false};
    Tracer walk{program(g, L"walk.hlsl", {L"-denorm", L"preserve"}), true};
    std::vector<TraceMode> modes = bench_modes();
    double host_t = 0, walk_t = 0;
    uint64_t host_rays = 0, walk_rays = 0;
    std::printf("-- host DXR (RayQuery) and the exact path on the GPU (walk.hlsl: xl_bvh_test on the console BVHs) vs the reference\n");
    for (const Scene& s : bench_scenes()) {
        HostScene hs = build_host(g, s);
        // the console structures: SDK-built bottom levels (fast-trace variant) and our top level, in the arena,
        // uploaded as one buffer; GPU addresses = arena offsets with the high dword of kArenaBase
        ArenaInfo info;
        if (!arena_load(arena_dir() + "\\" + s.name + ".trace.bvh", info, base)) { CHECK(false, "no arena for %s (run bvh_build.exe)", s.name.c_str()); continue; }
        uint64_t tlas = (kArenaBase + info.used + 255) & ~255ull;
        uint64_t tsize = build_tlas(base, tlas, s, info.blas);
        uint64_t used = tlas + tsize - kArenaBase;
        // reference pairs for the translator work (step 6): the console structures with our top level ...
        std::string pairs = arena_dir() + "/../pairs";
        CreateDirectoryA(pairs.c_str(), nullptr);
        {
            ArenaInfo full = info;
            full.tlas = tlas;
            full.tlas_size = tsize;
            full.used = used;
            arena_save(pairs + "\\" + s.name + ".arena.bvh", full, base);
        }
        auto ares = g.upload(base, used);
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition = {ares.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        g.list->ResourceBarrier(1, &t);
        g.flush();
        std::vector<Ray> rays = bench_rays(s, nrays, 1, true);
        for (const TraceMode& m : modes) {
            std::vector<RefHit> ref(rays.size());
            parallel(uint32_t(rays.size()), [&](uint32_t i) { ref[i] = reference_trace(s, rays[i], m); });
            double th = 0, tw = 0;
            std::vector<Hit> hh = trace(g, host, hs.tlas->GetGPUVirtualAddress(), nullptr, 0, 0, rays, m, &th);
            std::vector<Hit> wh = trace(g, walk, 0, ares.Get(), used, tlas, rays, m, &tw);
            Tally a = check_hits(s, rays, ref, hh, m, "host DXR");
            // ... and per trace mode: rays, the reference (with its ambiguity flag) and the host's answer
            if (FILE* f = nullptr; !fopen_s(&f, (pairs + "\\" + s.name + "." + m.name + ".pairs").c_str(), "wb") && f) {
                std::fprintf(f, "xl-rt-pairs 1 scene %s mode %s flags %#x mask %#x anyhit %d bary_rule %d rays %zu tlas %llx\n", s.name.c_str(), m.name,
                             m.flags, m.mask, m.anyhit, m.bary_rule, rays.size(), (unsigned long long)tlas);
                std::fwrite(rays.data(), sizeof(Ray), rays.size(), f);
                for (const RefHit& r : ref) std::fwrite(&r.hit, sizeof(Hit), 1, f);
                for (const RefHit& r : ref) { uint8_t amb = r.ambiguous; std::fwrite(&amb, 1, 1, f); }
                std::fwrite(hh.data(), sizeof(Hit), hh.size(), f);
                std::fclose(f);
            }
            Tally b = check_hits(s, rays, ref, wh, m, "GPU walk");
            // the GPU walk against the CPU walk: same node tests, same order: identical hits expected
            uint32_t same = 0;
            for (size_t i = 0; i < rays.size(); ++i) {
                Hit c = walk_trace(base, tlas, rays[i], m, nullptr);
                same += std::memcmp(&c, &wh[i], 36) == 0;
            }
            std::printf("   %-6s %-30s %6zu rays (%5u hit): host DXR %u wrong %u ambiguous-diff | GPU walk %u wrong %u ambiguous-diff, %5.1f%% identical to the CPU walk\n",
                        s.name.c_str(), m.name, rays.size(), a.hits, a.wrong, a.amb, b.wrong, b.amb, 100.0 * same / rays.size());
            CHECK(a.wrong == 0, "%s/%s: host DXR disagrees with the reference on %u rays", s.name.c_str(), m.name, a.wrong);
            CHECK(b.wrong == 0, "%s/%s: the GPU walk disagrees with the reference on %u rays", s.name.c_str(), m.name, b.wrong);
        }
        // speed: many rays, closest hit
        {
            std::vector<Ray> many = bench_rays(s, quick ? 100000 : 1000000, 7, false);
            double th = 0, tw = 0;
            TraceMode m = modes[0];
            trace(g, host, hs.tlas->GetGPUVirtualAddress(), nullptr, 0, 0, many, m, &th, 4);
            // the exact walk is slow: a tenth of the rays, once (keeps each GPU job short; the user works on this PC)
            std::vector<Ray> few(many.begin(), many.begin() + many.size() / 10);
            trace(g, walk, 0, ares.Get(), used, tlas, few, m, &tw, 1);
            std::printf("   %-6s speed: host DXR %.0f M rays/s, GPU walk (exact path) %.0f M rays/s; host structures %llu + %llu bytes, console %llu + %llu bytes\n",
                        s.name.c_str(), 4.0 * many.size() / th / 1e6, double(few.size()) / tw / 1e6, (unsigned long long)hs.blas_bytes,
                        (unsigned long long)hs.tlas_bytes, [&] { uint64_t b = 0; for (auto& x : info.blas) b += x.size; return (unsigned long long)b; }(),
                        (unsigned long long)tsize);
            host_t += th; walk_t += tw; host_rays += 4 * many.size(); walk_rays += few.size();
        }
    }
    std::printf("-- all scenes: host DXR %.0f M rays/s, GPU walk %.0f M rays/s (closest hit, %s rays)\n", host_rays / host_t / 1e6, walk_rays / walk_t / 1e6,
                quick ? "100k" : "1M");
    arena_unmap();
    std::printf("bvh_gputest: %s (%d failures)\n", g_fail ? "FAILED" : "passed", g_fail);
    return g_fail ? 1 : 0;
}
