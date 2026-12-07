// hybrid_step0: rollout step 0 of the hybrid model (src\shader\README.md 11.10). Runs the hand-written shapes of
// step0.hlsl (barrier hybrid, wave model, split wave, host-wave probe) and cost.hlsl (barrier cost) on WARP or the
// host GPU, compares every output word with a C++ reference of the console semantics, and times them.
// Host-GPU runs only under C:\gulfstream-work\gulfstream\run\gpurun.exe (CONTRIBUTING.md), one at a time.
//
//   hybrid_step0 suite warp|hw|neg-hw|time|repro [--quick]   runs the cases below as child processes, prints a table
//   hybrid_step0 case  --adapter warp|hw --model M --t T [--mut X] [--threads N] [--batch B] [--batches N] [--first F]
//                      [--submit S|auto] [--times] [--maxcount C] [--uniform U] [--groups G] [--timeout ms]
//   hybrid_step0 probe --adapter warp|hw --pt PT
//   hybrid_step0 cost  --adapter hw --t T --nv NV --site 0|1 [--rounds R] [--reps N]
//
// Every child: Idle priority, 8 of the 16 hardware threads (CONTRIBUTING.md), a watchdog that ends the process when it runs
// over its limit (a shader hung on WARP cannot be returned from), DRED on the host GPU, the device-removed reason in
// the output. Each command list between two fences holds at most kBudgetMs (200 ms) of GPU time by the measured
// dispatch times (--submit auto); fence waits end at kSoftMs (1 s, under the 2 s TDR), then a late list is reported
// as SLOW and waited for, bounded. Exit codes: 0 pass, 1 wrong results, 2 hang (neither finished nor removed after
// kHardMs), 3 device removed, 4 set-up error (compile, pipeline), 5 the compiler refused the shader, 6 slow (finished
// late, or one dispatch over kDispatchLimitMs).
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "dxcapi.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

enum Exit { kPass = 0, kWrong = 1, kHang = 2, kRemoved = 3, kSetup = 4, kRefused = 5, kSlow = 6 };

// GPU time budget per submission (CONTRIBUTING.md "GPU jobs only through gpurun", after the 20:49 bugcheck): every command
// list between two fences stays well under 250 ms of GPU time. Submissions are sized from the measured dispatch time:
// S = max(1, floor(kBudgetMs / slowest dispatch so far)); a single dispatch over kDispatchLimitMs ends the case (SLOW).
static constexpr double kBudgetMs = 200.0, kDispatchLimitMs = 250.0;
// Fence waits on the host GPU: the first wait ends well below the 2 s TDR; a submission still running then is
// reported as SLOW and waited for (bounded) while the device is polled: finished late = SLOW (exit 6), device removed =
// REMOVED, neither after kHardMs = HANG. The earlier code called anything over 2 s a hang (hw.log, 20:47: a 50-dispatch
// list of ~700 ms GPU time with three other agents' GPU jobs on the same card).
static constexpr DWORD kSoftMs = 1000, kHardMs = 20000;

static std::wstring g_dir;  // folder of this exe
static std::wstring hlsl_dir() { return g_dir + L"\\..\\src\\shader\\tests\\hybrid\\"; }

// ---------------------------------------------------------------- arguments
struct Args {
    std::vector<std::string> a;
    std::string get(const char* k, const char* def) const {
        for (size_t i = 0; i + 1 < a.size(); i++)
            if (a[i] == k) return a[i + 1];
        return def;
    }
    long num(const char* k, long def) const { return strtol(get(k, std::to_string(def).c_str()).c_str(), nullptr, 0); }
    bool has(const char* k) const { return std::find(a.begin(), a.end(), k) != a.end(); }
};

// ---------------------------------------------------------------- DXC
static bool compile(const wchar_t* file, const wchar_t* profile, const std::vector<std::wstring>& defines,
                    std::vector<uint8_t>& out, Exit& why) {
    why = kSetup;
    static HMODULE dll = LoadLibraryW((g_dir + L"\\dxcompiler.dll").c_str());
    if (!dll) { printf("step0: dxcompiler.dll not found beside the exe\n"); return false; }
    auto create = (DxcCreateInstanceProc)GetProcAddress(dll, "DxcCreateInstance");
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> dxc;
    if (FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc)))) {
        printf("step0: DxcCreateInstance failed\n");
        return false;
    }
    std::wstring path = hlsl_dir() + file;
    ComPtr<IDxcBlobEncoding> src;
    if (FAILED(utils->LoadFile(path.c_str(), nullptr, &src))) { printf("step0: cannot read %ls\n", path.c_str()); return false; }
    std::vector<std::wstring> args = {L"-E", L"main", L"-T", profile, L"-O3", L"-HV", L"2021"};
    for (auto& d : defines) args.push_back(L"-D" + d);
    std::vector<LPCWSTR> argv;
    for (auto& s : args) argv.push_back(s.c_str());
    DxcBuffer buf{src->GetBufferPointer(), src->GetBufferSize(), DXC_CP_ACP};
    ComPtr<IDxcResult> res;
    if (FAILED(dxc->Compile(&buf, argv.data(), (UINT32)argv.size(), nullptr, IID_PPV_ARGS(&res)))) return false;
    HRESULT st = S_OK;
    res->GetStatus(&st);
    ComPtr<IDxcBlobUtf8> err;
    res->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&err), nullptr);
    if (err && err->GetStringLength()) printf("step0: dxc says:\n%s\n", err->GetStringPointer());
    if (FAILED(st)) { why = kRefused; return false; }
    ComPtr<IDxcBlob> obj;
    res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr);
    out.assign((uint8_t*)obj->GetBufferPointer(), (uint8_t*)obj->GetBufferPointer() + obj->GetBufferSize());
    return true;
}

// ---------------------------------------------------------------- device
struct Gpu {
    bool warp = false;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 fv = 0;
    double tick_ns = 1;

    bool init(bool use_warp) {
        warp = use_warp;
        if (!warp) {
            ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
                dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            }
        }
        ComPtr<IDXGIFactory6> f;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
        ComPtr<IDXGIAdapter1> ad;
        if (warp) {
            if (FAILED(f->EnumWarpAdapter(IID_PPV_ARGS(&ad)))) return false;
        } else if (FAILED(f->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)))) {
            return false;
        }
        DXGI_ADAPTER_DESC1 d{};
        ad->GetDesc1(&d);
        if (FAILED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
            printf("step0: D3D12CreateDevice failed\n");
            return false;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1{};
        dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof o1);
        printf("step0: adapter \"%ls\", wave lanes %u..%u\n", d.Description, o1.WaveLaneCountMin, o1.WaveLaneCountMax);
        D3D12_COMMAND_QUEUE_DESC qd{};
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return false;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) return false;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)))) return false;
        list->Close();
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        UINT64 freq = 1;
        queue->GetTimestampFrequency(&freq);
        tick_ns = 1e9 / double(freq);
        return true;
    }
    ComPtr<ID3D12Resource> buffer(UINT64 bytes, D3D12_HEAP_TYPE heap, bool uav = false) {
        D3D12_HEAP_PROPERTIES hp{heap};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = std::max<UINT64>(bytes, 256), rd.Height = 1, rd.DepthOrArraySize = 1, rd.MipLevels = 1;
        rd.SampleDesc.Count = 1, rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        D3D12_RESOURCE_STATES st = heap == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ
                                   : heap == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST
                                   : D3D12_RESOURCE_STATE_COMMON;
        ComPtr<ID3D12Resource> r;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)))) {
            printf("step0: CreateCommittedResource(%llu) failed\n", (unsigned long long)bytes);
            return nullptr;
        }
        return r;
    }
    void dred_report() {
        ComPtr<ID3D12DeviceRemovedExtendedData> d;
        if (FAILED(dev.As(&d))) return;
        D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
        if (SUCCEEDED(d->GetPageFaultAllocationOutput(&pf)))
            printf("step0: DRED page fault VA %#llx\n", (unsigned long long)pf.PageFaultVA);
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc{};
        if (SUCCEEDED(d->GetAutoBreadcrumbsOutput(&bc))) {
            for (auto* n = bc.pHeadAutoBreadcrumbNode; n; n = n->pNext)
                printf("step0: DRED list breadcrumbs %u of %u done\n", n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0,
                       n->BreadcrumbCount);
        }
    }
    // Submits the recorded list and waits for it. First wait: `soft_ms` (host GPU: kSoftMs, well under the 2 s TDR).
    // A list not done by then is reported as slow and waited for in 250 ms steps up to `hard_ms`, polling for device
    // removal. Returns kPass (done within soft_ms), kSlow (done later: slow, not hung), kRemoved, or kHang (neither done
    // nor removed after hard_ms). `wall_ms` gets the host's wall time from submit to completion.
    Exit run(DWORD soft_ms, DWORD hard_ms, double* wall_ms = nullptr) {
        list->Close();
        ID3D12CommandList* l[] = {list.Get()};
        LARGE_INTEGER f0, t0, t1;
        QueryPerformanceFrequency(&f0);
        QueryPerformanceCounter(&t0);
        queue->ExecuteCommandLists(1, l);
        queue->Signal(fence.Get(), ++fv);
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(fv, e);
        auto elapsed = [&] {
            QueryPerformanceCounter(&t1);
            return double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f0.QuadPart);
        };
        DWORD w = WaitForSingleObject(e, soft_ms);
        HRESULT rr = dev->GetDeviceRemovedReason();
        bool slow = false;
        if (w != WAIT_OBJECT_0 && rr == S_OK) {
            slow = true;
            printf("step0: SLOW: submission %llu not finished after %lu ms; waiting (at most %lu ms) and polling the device\n",
                   (unsigned long long)fv, soft_ms, hard_ms);
            while (elapsed() < hard_ms) {
                w = WaitForSingleObject(e, 250);
                rr = dev->GetDeviceRemovedReason();
                if (w == WAIT_OBJECT_0 || rr != S_OK) break;
            }
        }
        const double ms = elapsed();
        if (wall_ms) *wall_ms = ms;
        CloseHandle(e);
        if (rr != S_OK) {
            printf("step0: DEVICE REMOVED after %.0f ms, reason %#lx\n", ms, (unsigned long)rr);
            dred_report();
            return kRemoved;
        }
        if (fence->GetCompletedValue() < fv) {
            printf("step0: HANG: submission %llu neither finished nor removed after %.0f ms\n", (unsigned long long)fv, ms);
            return kHang;
        }
        if (slow) {
            printf("step0: SLOW: submission %llu finished after %.0f ms (slow, not hung)\n", (unsigned long long)fv, ms);
            return kSlow;
        }
        return kPass;
    }
    void reset() {
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
    }
};

static void uav_barrier(ID3D12GraphicsCommandList* l) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    l->ResourceBarrier(1, &b);
}
static void transition(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER t{};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition.pResource = r, t.Transition.StateBefore = a, t.Transition.StateAfter = b;
    t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    l->ResourceBarrier(1, &t);
}

static bool pipeline(Gpu& g, const std::vector<uint8_t>& code, ComPtr<ID3D12RootSignature>& rs, ComPtr<ID3D12PipelineState>& pso) {
    if (FAILED(g.dev->CreateRootSignature(0, code.data(), code.size(), IID_PPV_ARGS(&rs)))) {
        printf("step0: CreateRootSignature failed\n");
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = rs.Get();
    pd.CS = {code.data(), code.size()};
    HRESULT hr = g.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        printf("step0: CreateComputePipelineState failed %#lx\n", (unsigned long)hr);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- data
static uint32_t hash32(uint32_t x) {
    x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
    return x;
}
static uint32_t rotl5(uint32_t x) { return (x << 5) | (x >> 27); }
static uint32_t popc(uint32_t x) { return (uint32_t)__popcnt(x); }
static uint32_t mbcnt64(uint32_t lo, uint32_t hi, uint32_t l) {
    return l < 32 ? popc(lo & ((1u << l) - 1u)) : popc(lo) + popc(hi & ((1u << (l - 32)) - 1u));
}
static bool bit64(uint64_t m, uint32_t l) { return (m >> l) & 1; }

struct Shape {
    uint32_t T, K, TPAD;
    explicit Shape(uint32_t t) : T(t), K((t + 63) / 64), TPAD(((t + 63) / 64) * 64) {}
};

// Trip counts per console wave: groups 0, 4, 8, ... give their waves 0, 1, 7, BIG in turn (BIG = 1000, or 2 with a
// small bound), the rest 0 .. 15 from a hash; --uniform U gives every wave U.
static uint32_t trip_count(uint32_t gg, uint32_t w, uint32_t salt, long maxcount, long uniform) {
    if (uniform >= 0) return (uint32_t)uniform;
    static const uint32_t pat[4] = {0, 1, 7, 1000};
    uint32_t n;
    if (gg % 4 == 0) {
        n = pat[(w + gg / 4) % 4];
        if (n == 1000 && maxcount < 1000) n = 2;
    } else {
        n = (hash32(salt * 0x9E3779B9u ^ gg * 0x85EBCA6Bu ^ w * 0xC2B2AE35u) >> 8) % 16;
    }
    return std::min<uint32_t>(n, (uint32_t)maxcount);
}

// The console program of step0.hlsl, one wave with its lanes in lock step (the wave model's semantics).
static void reference_wave(const Shape& s, uint32_t gg, uint32_t w, uint32_t salt, const uint32_t* in_x, const uint32_t* in_n,
                           uint32_t* out_v, uint32_t* out_s) {
    uint32_t v[64];
    uint64_t e = 0;
    for (uint32_t l = 0; l < 64; l++) {
        uint32_t flat = w * 64 + l;
        v[l] = (gg * s.TPAD + flat) * 0x9E3779B9u ^ salt;
        if (flat < s.T) v[l] ^= in_x[gg * s.TPAD + flat], e |= 1ull << l;
    }
    uint32_t n = in_n[gg * s.K + w], i = 0, acc = gg * s.K + w + salt, lo = 0, hi = 0, r = 0;
    if (n) do {
            for (uint32_t l = 0; l < 64; l++)
                if (bit64(e, l)) v[l] = v[l] * 1664525u + 1013904223u + i;
            r = v[(i * 7) & 63];
            uint64_t x = 0;
            for (uint32_t l = 0; l < 64; l++)
                if (bit64(e, l) && ((v[l] >> 3) & 3)) x |= 1ull << l;
            if (x) {
                uint32_t snap[64];
                memcpy(snap, v, sizeof v);
                for (uint32_t l = 0; l < 64; l++) {
                    if (!bit64(x, l)) continue;
                    uint32_t src = (l & ~15u) | ((l - 1) & 15u);
                    bool ok = (l & 15) != 0 && bit64(x, src);
                    v[l] ^= (ok ? snap[src] : 0) + r;
                }
                acc += 1;
            }
            uint64_t c = 0;
            for (uint32_t l = 0; l < 64; l++)
                if (bit64(e, l) && (v[l] & 0x80)) c |= 1ull << l;
            lo = (uint32_t)c, hi = (uint32_t)(c >> 32);
            acc = (acc ^ lo) + rotl5(hi) + popc(lo) + popc(hi) + r;
            for (uint32_t l = 0; l < 64; l++)
                if (bit64(e, l)) v[l] += acc + mbcnt64(lo, hi, l);
            i++;
        } while (i < n);
    memcpy(out_v + gg * s.TPAD + w * 64, v, sizeof v);
    uint32_t* o = out_s + (gg * s.K + w) * 8;
    o[0] = acc, o[1] = i, o[2] = lo, o[3] = hi, o[4] = r, o[5] = n, o[6] = 0, o[7] = 0;
}

template <class F> static void parallel(uint32_t n, F f) {
    std::atomic<uint32_t> next{0};
    std::vector<std::thread> th;
    for (int t = 0; t < 8; t++)
        th.emplace_back([&] {
            for (uint32_t k; (k = next++) < n;) f(k);
        });
    for (auto& t : th) t.join();
}

static double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// ---------------------------------------------------------------- case: one shape, many dispatches
static const char* kModelName[] = {"probe", "hybrid", "wave", "split"};

// Sizes submissions from measured dispatch times (kBudgetMs). `fixed` > 0 forces that many dispatches per submission.
struct Submitter {
    uint32_t fixed = 0, cap = 1;
    double slowest_us = 0;   // slowest single dispatch seen so far
    double max_sub_ms = 0;   // largest GPU time of one submission (first timestamp to last)
    uint32_t submissions = 0;
    uint32_t next_size(uint32_t left) const {
        uint32_t s = fixed ? fixed : slowest_us <= 0 ? 1u : (uint32_t)std::max(1.0, std::floor(kBudgetMs * 1000.0 / slowest_us));
        return std::min({s, cap, left});
    }
};

static int run_case(const Args& a) {
    const bool warp = a.get("--adapter", "hw") == "warp";
    const int model = (int)a.num("--model", 1), mut = (int)a.num("--mut", 0);
    const Shape s((uint32_t)a.num("--t", 64));
    const long maxcount = a.num("--maxcount", 1000), uniform = a.num("--uniform", -1);
    const uint32_t groups = (uint32_t)a.num("--groups", std::max<long>(1, a.num("--threads", 8192) / (long)s.TPAD));
    // --batch B: dispatches per data set (inputs, reference, readback); --batches N data sets, the first one --first;
    // --submit S|auto: dispatches per command list (auto: from the measured dispatch time, see kBudgetMs)
    const uint32_t B = (uint32_t)a.num("--batch", 50), NB = (uint32_t)a.num("--batches", 20), first = (uint32_t)a.num("--first", 0);
    const std::string submit = a.get("--submit", "auto");
    const bool verbose = a.has("--times");
    const DWORD soft = (DWORD)a.num("--timeout", warp ? 600000 : kSoftMs), hard = warp ? soft : kHardMs;
    printf("step0: case %s mut %d T %u (K %u, host threads %u) groups %u, batches %u..%u x %u dispatches, submit %s, "
           "maxcount %ld uniform %ld on %s\n",
           kModelName[model], mut, s.T, s.K, model == 1 ? s.TPAD : model == 2 ? s.K : s.K * 32, groups, first, first + NB - 1, B,
           submit.c_str(), maxcount, uniform, warp ? "WARP" : "host GPU");
    Gpu g;
    if (!g.init(warp)) return kSetup;
    std::vector<std::wstring> defs = {L"T=" + std::to_wstring(s.T), L"MODEL=" + std::to_wstring(model), L"MUT=" + std::to_wstring(mut)};
    std::vector<uint8_t> code;
    Exit why;
    if (!compile(L"step0.hlsl", model == 3 ? L"cs_6_6" : L"cs_6_0", defs, code, why)) return why;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    if (!pipeline(g, code, rs, pso)) return kSetup;

    const uint64_t nV = (uint64_t)B * groups * s.TPAD, nN = (uint64_t)B * groups * s.K, nS = nN * 8;
    auto up = g.buffer((nV + nN) * 4, D3D12_HEAP_TYPE_UPLOAD);
    auto in_x = g.buffer(nV * 4, D3D12_HEAP_TYPE_DEFAULT), in_n = g.buffer(nN * 4, D3D12_HEAP_TYPE_DEFAULT);
    auto ov = g.buffer(nV * 4, D3D12_HEAP_TYPE_DEFAULT, true), os = g.buffer(nS * 4, D3D12_HEAP_TYPE_DEFAULT, true),
         og = g.buffer(nV * 4, D3D12_HEAP_TYPE_DEFAULT, true);
    auto rb = g.buffer((nV * 2 + nS) * 4, D3D12_HEAP_TYPE_READBACK);
    ComPtr<ID3D12QueryHeap> qh;
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 * B, 0};
    if (!up || !in_x || !in_n || !ov || !os || !og || !rb || FAILED(g.dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&qh)))) return kSetup;
    auto ts = g.buffer(2 * B * 8, D3D12_HEAP_TYPE_READBACK);
    ID3D12Resource* outs[] = {ov.Get(), os.Get(), og.Get()};

    Submitter sub;
    sub.cap = B;
    if (submit != "auto") sub.fixed = (uint32_t)std::max(1L, strtol(submit.c_str(), nullptr, 0));
    std::vector<uint32_t> hx(nV), hn(nN), ev(nV), es(nS), eg(nV);
    std::vector<double> times;
    uint64_t bad_v = 0, bad_s = 0, bad_g = 0, shown = 0;
    std::vector<uint32_t> hist(5, 0);  // waves by trip count class 0, 1, 2..7, 8..999, 1000
    auto stop = [&](Exit e, uint32_t b, const char* what) {
        printf("step0: batch %u, %s: %s (slowest dispatch so far %.1f us, largest submission %.1f ms GPU)\n", b, what,
               e == kHang ? "HANG" : e == kRemoved ? "DEVICE REMOVED" : "SLOW", sub.slowest_us, sub.max_sub_ms);
        fflush(stdout);
        TerminateProcess(GetCurrentProcess(), e);  // a hung WARP device cannot be released
    };
    for (uint32_t b = first; b < first + NB; b++) {
        const uint32_t salt = hash32(0x1234u + b * 0x51u + (uint32_t)a.num("--salt", 0));
        uint32_t st = salt;
        for (auto& x : hx) x = st = hash32(st + 0x6D2B79F5u);
        for (uint32_t gg = 0; gg < B * groups; gg++)
            for (uint32_t w = 0; w < s.K; w++) {
                uint32_t n = hn[gg * s.K + w] = trip_count(gg, w, salt, maxcount, uniform);
                hist[n == 0 ? 0 : n == 1 ? 1 : n < 8 ? 2 : n < 1000 ? 3 : 4]++;
            }
        uint8_t* p = nullptr;
        up->Map(0, nullptr, (void**)&p);
        memcpy(p, hx.data(), nV * 4);
        memcpy(p + nV * 4, hn.data(), nN * 4);
        up->Unmap(0, nullptr);
        // reference, 8 threads
        parallel(B * groups, [&](uint32_t gg) {
            uint32_t maxn = 0;
            for (uint32_t w = 0; w < s.K; w++) {
                reference_wave(s, gg, w, salt, hx.data(), hn.data(), ev.data(), es.data());
                maxn = std::max(maxn, hn[gg * s.K + w]);
            }
            for (uint32_t t = 0; t < s.TPAD; t++) eg[gg * s.TPAD + t] = model == 1 ? 2 + 3 * maxn : 0;
        });

        // upload (a copy-only list; buffers in COMMON are promoted to COPY_DEST and decay back at its end)
        g.reset();
        auto* l = g.list.Get();
        l->CopyBufferRegion(in_x.Get(), 0, up.Get(), 0, nV * 4);
        l->CopyBufferRegion(in_n.Get(), 0, up.Get(), nV * 4, nN * 4);
        if (Exit e = g.run(soft, hard); e != kPass) stop(e, b, "upload");

        // the dispatches, in submissions sized by the budget; every list starts and ends with all buffers in COMMON
        std::vector<double> bt;  // this batch's dispatch times, us
        uint32_t nsub = 0;
        double bmax_sub = 0, bwall = 0;
        for (uint32_t d0 = 0; d0 < B;) {
            const uint32_t S = sub.next_size(B - d0);
            g.reset();
            l = g.list.Get();
            transition(l, in_x.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(l, in_n.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            for (auto* r : outs) transition(l, r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            l->SetComputeRootSignature(rs.Get());
            l->SetPipelineState(pso.Get());
            l->SetComputeRootShaderResourceView(1, in_x->GetGPUVirtualAddress());
            l->SetComputeRootShaderResourceView(2, in_n->GetGPUVirtualAddress());
            l->SetComputeRootUnorderedAccessView(3, ov->GetGPUVirtualAddress());
            l->SetComputeRootUnorderedAccessView(4, os->GetGPUVirtualAddress());
            l->SetComputeRootUnorderedAccessView(5, og->GetGPUVirtualAddress());
            for (uint32_t d = d0; d < d0 + S; d++) {
                uint32_t c[4] = {d, groups, salt, 0};
                l->SetComputeRoot32BitConstants(0, 4, c, 0);
                l->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * d);
                l->Dispatch(groups, 1, 1);
                l->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * d + 1);
                uav_barrier(l);
            }
            l->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * d0, 2 * S, ts.Get(), 2 * d0 * 8);
            transition(l, in_x.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            transition(l, in_n.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            for (auto* r : outs) transition(l, r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
            double wall = 0;
            Exit e = g.run(soft, hard, &wall);
            if (e == kSlow || e == kPass) {  // timestamps also after a slow one: they tell how long the GPU really worked
                uint64_t* t = nullptr;
                D3D12_RANGE rr{2 * d0 * 8, 2 * (d0 + S) * 8};
                ts->Map(0, &rr, (void**)&t);
                double sub_ms = double(t[2 * (d0 + S) - 1] - t[2 * d0]) * g.tick_ns / 1e6;
                for (uint32_t d = d0; d < d0 + S; d++) {
                    double us = double(t[2 * d + 1] - t[2 * d]) * g.tick_ns / 1000.0;
                    bt.push_back(us);
                    sub.slowest_us = std::max(sub.slowest_us, us);
                }
                ts->Unmap(0, nullptr);
                sub.max_sub_ms = std::max(sub.max_sub_ms, sub_ms);
                bmax_sub = std::max(bmax_sub, sub_ms);
                if (e == kSlow)
                    printf("step0: the slow submission held %u dispatches, %.1f ms of GPU time by its timestamps\n", S, sub_ms);
            }
            bwall = std::max(bwall, wall);
            sub.submissions++, nsub++;
            if (e != kPass) stop(e, b, "dispatch submission");
            if (sub.slowest_us > kDispatchLimitMs * 1000.0) stop(kSlow, b, "one dispatch over the per-submission limit");
            d0 += S;
        }
        times.insert(times.end(), bt.begin(), bt.end());
        if (verbose) {
            auto mm = std::minmax_element(bt.begin(), bt.end());
            printf("step0: batch %u: %u dispatches in %u submissions, dispatch min %.1f / median %.1f / max %.1f us, "
                   "largest submission %.2f ms GPU, %.2f ms wall\n",
                   b, B, nsub, *mm.first, median(bt), *mm.second, bmax_sub, bwall);
        }

        // readback
        g.reset();
        l = g.list.Get();
        for (auto* r : outs) transition(l, r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        l->CopyBufferRegion(rb.Get(), 0, ov.Get(), 0, nV * 4);
        l->CopyBufferRegion(rb.Get(), nV * 4, og.Get(), 0, nV * 4);
        l->CopyBufferRegion(rb.Get(), nV * 8, os.Get(), 0, nS * 4);
        for (auto* r : outs) transition(l, r, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (Exit e = g.run(soft, hard); e != kPass) stop(e, b, "readback");

        uint32_t* r = nullptr;
        rb->Map(0, nullptr, (void**)&r);
        const uint32_t *gv = r, *ggv = r + nV, *gs = r + nV * 2;
        for (uint64_t k = 0; k < nV; k++) {
            if (gv[k] != ev[k]) {
                if (shown++ < 6)
                    printf("  v  batch %u dispatch %llu group %llu thread %llu: %08x, expected %08x\n", b, k / (groups * s.TPAD),
                           (k / s.TPAD) % groups, k % s.TPAD, gv[k], ev[k]);
                bad_v++;
            }
            if (model != 2 && ggv[k] != eg[k]) {
                if (shown++ < 6)
                    printf("  g  batch %u group %llu thread %llu: %u, expected %u\n", b, k / s.TPAD, k % s.TPAD, ggv[k], eg[k]);
                bad_g++;
            }
        }
        for (uint64_t k = 0; k < nS; k++)
            if ((k & 7) < 6 && gs[k] != es[k]) {
                if (shown++ < 6)
                    printf("  s  batch %u wave %llu word %llu: %08x, expected %08x\n", b, k / 8, k & 7, gs[k], es[k]);
                bad_s++;
            }
        rb->Unmap(0, nullptr);
    }
    const uint64_t words = (uint64_t)NB * (nV * (model != 2 ? 2 : 1) + nN * 6);
    printf("step0: waves by trip count: 0: %u, 1: %u, 2..7: %u, 8..999: %u, 1000: %u\n", hist[0], hist[1], hist[2], hist[3], hist[4]);
    printf("step0: RESULT %s %s mut %d T %u: %llu words compared, wrong: v %llu, scalars %llu, %s %llu; %u dispatches in %u "
           "submissions; dispatch median %.1f us, max %.1f us; largest submission %.2f ms GPU\n",
           (bad_v + bad_s + bad_g) ? "FAIL" : "PASS", kModelName[model], mut, s.T, (unsigned long long)words,
           (unsigned long long)bad_v, (unsigned long long)bad_s, model == 3 ? "layout flags" : "xl_g", (unsigned long long)bad_g,
           NB * B, sub.submissions, median(times), sub.slowest_us, sub.max_sub_ms);
    return (bad_v + bad_s + bad_g) ? kWrong : kPass;
}

// ---------------------------------------------------------------- probe of the host's wave layout
static int run_probe(const Args& a) {
    const bool warp = a.get("--adapter", "hw") == "warp";
    const uint32_t PT = (uint32_t)a.num("--pt", 64), G = (uint32_t)a.num("--groups", 256);
    Gpu g;
    if (!g.init(warp)) return kSetup;
    std::vector<uint8_t> code;
    Exit why;
    if (!compile(L"step0.hlsl", L"cs_6_6", {L"MODEL=0", L"PT=" + std::to_wstring(PT)}, code, why)) return why;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    if (!pipeline(g, code, rs, pso)) return kSetup;
    const uint64_t n = (uint64_t)G * PT;
    auto up = g.buffer((n + G) * 4, D3D12_HEAP_TYPE_UPLOAD);
    auto ov = g.buffer(n * 4, D3D12_HEAP_TYPE_DEFAULT, true), og = g.buffer(n * 4, D3D12_HEAP_TYPE_DEFAULT, true);
    auto rb = g.buffer(n * 4, D3D12_HEAP_TYPE_READBACK);
    uint32_t* p = nullptr;
    up->Map(0, nullptr, (void**)&p);
    for (uint64_t k = 0; k < n + G; k++) p[k] = hash32((uint32_t)k * 7 + 1);
    up->Unmap(0, nullptr);
    g.reset();
    auto* l = g.list.Get();
    l->SetComputeRootSignature(rs.Get());
    l->SetPipelineState(pso.Get());
    l->SetComputeRootShaderResourceView(1, up->GetGPUVirtualAddress());
    l->SetComputeRootShaderResourceView(2, up->GetGPUVirtualAddress() + n * 4);
    l->SetComputeRootUnorderedAccessView(3, ov->GetGPUVirtualAddress());
    l->SetComputeRootUnorderedAccessView(4, ov->GetGPUVirtualAddress());
    l->SetComputeRootUnorderedAccessView(5, og->GetGPUVirtualAddress());
    transition(l, ov.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(l, og.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    uint32_t c[4] = {0, G, 0, 0};
    l->SetComputeRoot32BitConstants(0, 4, c, 0);
    for (int rep = 0; rep < 20; rep++) l->Dispatch(G, 1, 1);  // the last one is read; all write the same
    transition(l, og.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(rb.Get(), 0, og.Get(), 0, n * 4);
    Exit e = g.run(warp ? 120000 : kSoftMs, warp ? 120000 : kHardMs);
    if (e != kPass) TerminateProcess(GetCurrentProcess(), e);
    uint32_t* r = nullptr;
    rb->Map(0, nullptr, (void**)&r);
    uint32_t cnt[7] = {}, bad = 0;
    for (uint64_t k = 0; k < n; k++) {
        if (r[k]) bad++;
        for (int b = 0; b < 7; b++) cnt[b] += (r[k] >> b) & 1;
    }
    rb->Unmap(0, nullptr);
    printf("step0: RESULT %s probe numthreads(%u) x %u groups: threads violating: lane count %u, lane index %u, first lane %u, "
           "min/max %u, not whole %u, not whole in uniform loop %u, after it %u\n",
           bad ? "FAIL" : "PASS", PT, G, cnt[0], cnt[1], cnt[2], cnt[3], cnt[4], cnt[5], cnt[6]);
    return bad ? kWrong : kPass;
}

// ---------------------------------------------------------------- barrier cost
static int run_cost(const Args& a) {
    const uint32_t T = (uint32_t)a.num("--t", 64), NV = (uint32_t)a.num("--nv", 200), site = (uint32_t)a.num("--site", 1);
    uint32_t rounds = (uint32_t)a.num("--rounds", 256);
    const uint32_t G = (uint32_t)a.num("--threads", 65536) / T;
    const bool warp = a.get("--adapter", "hw") == "warp";
    Gpu g;
    if (!g.init(warp)) return kSetup;
    std::vector<uint8_t> code;
    Exit why;
    if (!compile(L"cost.hlsl", L"cs_6_0", {L"T=" + std::to_wstring(T), L"NV=" + std::to_wstring(NV), L"SITE=" + std::to_wstring(site)},
                 code, why))
        return why;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    if (!pipeline(g, code, rs, pso)) return kSetup;
    const uint64_t n = (uint64_t)G * T;
    auto up = g.buffer(65536 * 4, D3D12_HEAP_TYPE_UPLOAD);
    auto ov = g.buffer(n * 4, D3D12_HEAP_TYPE_DEFAULT, true);
    auto rb = g.buffer(n * 4, D3D12_HEAP_TYPE_READBACK);
    std::vector<uint32_t> hx(65536);
    for (uint32_t k = 0; k < 65536; k++) hx[k] = hash32(k + 99);
    uint32_t* p = nullptr;
    up->Map(0, nullptr, (void**)&p);
    memcpy(p, hx.data(), 65536 * 4);
    up->Unmap(0, nullptr);
    // Dispatches in submissions under the budget: a calibration dispatch with rounds / 16 first (so that even a
    // pathological spill cannot make the first measured dispatch long), then `rounds` scaled down if one dispatch would
    // pass kBudgetMs, then `reps` dispatches (the first one of them is a warm-up and not counted).
    const UINT reps = (UINT)a.num("--reps", 11);
    ComPtr<ID3D12QueryHeap> qh;
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 * reps, 0};
    g.dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&qh));
    auto ts = g.buffer(2 * reps * 8, D3D12_HEAP_TYPE_READBACK);
    auto submit = [&](uint32_t rnd, UINT k0, UINT cnt, bool readback) {
        g.reset();
        auto* l = g.list.Get();
        l->SetComputeRootSignature(rs.Get());
        l->SetPipelineState(pso.Get());
        l->SetComputeRootShaderResourceView(1, up->GetGPUVirtualAddress());
        l->SetComputeRootShaderResourceView(2, up->GetGPUVirtualAddress());
        l->SetComputeRootUnorderedAccessView(3, ov->GetGPUVirtualAddress());
        l->SetComputeRootUnorderedAccessView(4, ov->GetGPUVirtualAddress());
        l->SetComputeRootUnorderedAccessView(5, ov->GetGPUVirtualAddress());
        transition(l, ov.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        uint32_t c[4] = {rnd, G, 0x5eedu, 0};
        l->SetComputeRoot32BitConstants(0, 4, c, 0);
        for (UINT k = k0; k < k0 + cnt; k++) {
            l->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * k);
            l->Dispatch(G, 1, 1);
            l->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * k + 1);
            uav_barrier(l);
        }
        l->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * k0, 2 * cnt, ts.Get(), 2 * k0 * 8);
        if (readback) {
            transition(l, ov.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            l->CopyBufferRegion(rb.Get(), 0, ov.Get(), 0, n * 4);
            transition(l, ov.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        } else {
            transition(l, ov.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        }
        Exit e = g.run(warp ? 600000 : kSoftMs, warp ? 600000 : kHardMs);
        if (e != kPass) {
            printf("step0: cost submission (%u dispatches of %u rounds): %s\n", cnt, rnd, e == kSlow ? "SLOW" : e == kHang ? "HANG" : "DEVICE REMOVED");
            fflush(stdout);
            TerminateProcess(GetCurrentProcess(), e);
        }
        uint64_t* q = nullptr;
        ts->Map(0, nullptr, (void**)&q);
        std::vector<double> us;
        for (UINT k = k0; k < k0 + cnt; k++) us.push_back(double(q[2 * k + 1] - q[2 * k]) * g.tick_ns / 1000.0);
        ts->Unmap(0, nullptr);
        return us;
    };
    const uint32_t r16 = std::max(1u, rounds / 16);
    double cal_us = submit(r16, 0, 1, false)[0];
    double est_us = cal_us * double(rounds) / double(r16);
    if (est_us > kBudgetMs * 1000.0) {
        uint32_t fit = std::max(1u, (uint32_t)(double(rounds) * kBudgetMs * 1000.0 / est_us / 2));
        printf("step0: one dispatch of %u rounds would take ~%.0f ms: rounds reduced to %u\n", rounds, est_us / 1000.0, fit);
        rounds = fit;
        est_us = cal_us * double(rounds) / double(r16);
    }
    const UINT per = (UINT)std::max(1.0, std::floor(kBudgetMs * 1000.0 / std::max(est_us, 1.0) / 2));  // x2 margin on the estimate
    std::vector<double> t;
    double slowest = 0;
    for (UINT k0 = 0; k0 < reps;) {
        UINT cnt = std::min<UINT>(per, reps - k0);
        auto us = submit(rounds, k0, cnt, k0 + cnt == reps);
        for (UINT i = 0; i < cnt; i++) {
            slowest = std::max(slowest, us[i]);
            if (k0 + i > 0) t.push_back(us[i]);
        }
        if (slowest > kDispatchLimitMs * 1000.0) {
            printf("step0: a cost dispatch took %.1f ms: over the limit, stopping\n", slowest / 1000.0);
            TerminateProcess(GetCurrentProcess(), kSlow);
        }
        k0 += cnt;
    }
    // reference of the first and the last group
    uint32_t bad = 0;
    uint32_t* r = nullptr;
    rb->Map(0, nullptr, (void**)&r);
    for (uint32_t grp : {0u, G - 1}) {
        std::vector<uint32_t> R((size_t)T * NV), pub(T);
        for (uint32_t i = 0; i < T; i++)
            for (uint32_t k = 0; k < NV; k++) R[i * NV + k] = hx[((grp * T + i) * 7 + k) & 0xffff] ^ (k * 0x9E3779B9u) ^ 0x5eedu;
        for (uint32_t it = 0; it < rounds; it++) {
            for (uint32_t i = 0; i < T; i++) {
                uint32_t* x = &R[i * NV];
                for (uint32_t k = 0; k < NV; k++) x[k] = x[k] * 1664525u + x[(k + 1) % NV];
                pub[i] = x[0];
            }
            for (uint32_t i = 0; i < T; i++)
                R[i * NV + 1] += site ? pub[(i & ~63u) | ((i + 1) & 63)] : (R[i * NV] ^ (i & 63));
        }
        for (uint32_t i = 0; i < T; i++) {
            uint32_t acc = 0;
            for (uint32_t k = 0; k < NV; k++) acc = acc * 31 + R[i * NV + k];
            bad += acc != r[grp * T + i];
        }
    }
    rb->Unmap(0, nullptr);
    printf("step0: RESULT %s cost T %u NV %u site %u rounds %u threads %u: median %.2f us (min %.2f, max %.2f) of %zu "
           "dispatches, %.4f ns per thread-round\n",
           bad ? "FAIL" : "PASS", T, NV, site, rounds, G * T, median(t), *std::min_element(t.begin(), t.end()),
           *std::max_element(t.begin(), t.end()), t.size(), median(t) * 1000.0 / (double(rounds) * G * T));
    return bad ? kWrong : kPass;
}

// ---------------------------------------------------------------- suite: children with a time limit
static int child(const std::string& args, DWORD limit_ms, std::string& tail) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" " + std::wstring(args.begin(), args.end());
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd, wr;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES, si.hStdOutput = wr, si.hStdError = wr, si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, IDLE_PRIORITY_CLASS | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd), CloseHandle(wr);
        return kSetup;
    }
    SetProcessAffinityMask(pi.hProcess, 0xFF);  // 8 of the 16 hardware threads
    ResumeThread(pi.hThread);
    CloseHandle(wr);
    std::string out;
    std::thread reader([&] {
        char b[4096];
        DWORD n;
        while (ReadFile(rd, b, sizeof b, &n, nullptr) && n) {
            fwrite(b, 1, n, stdout);
            fflush(stdout);
            out.append(b, n);
        }
    });
    DWORD w = WaitForSingleObject(pi.hProcess, limit_ms);
    DWORD code = kHang;
    if (w != WAIT_OBJECT_0) {
        printf("step0: child over its limit of %lu s: killed (HANG)\n", limit_ms / 1000);
        TerminateProcess(pi.hProcess, kHang);
        WaitForSingleObject(pi.hProcess, 10000);
    } else {
        GetExitCodeProcess(pi.hProcess, &code);
    }
    reader.join();
    CloseHandle(rd), CloseHandle(pi.hProcess), CloseHandle(pi.hThread);
    size_t p = out.rfind("RESULT");
    tail = p == std::string::npos ? std::string("(no result line)") : out.substr(p, out.find('\n', p) - p);
    return (int)code;
}

static int run_suite(const std::string& which, bool quick) {
    // expect: 0 pass, 1 must fail with wrong results (and terminate), 2 pass or not applicable (WARP has 4-lane waves:
    // no WaveSize(32)), 3 must fail, wrong or hung (WARP only: a hung WARP child is killed by its limit)
    struct C { std::string args; DWORD limit_s; int expect; };
    std::vector<C> cs;
    const bool warp = which == "warp";
    const std::string ad = warp ? "--adapter warp" : "--adapter hw";
    const int sizes[] = {48, 64, 128, 200, 256, 1000, 1024};
    if (which == "warp" || which == "hw") {
        for (int pt : {32, 64, 96, 128, 256, 512, 1024}) cs.push_back({"probe " + ad + " --pt " + std::to_string(pt), 300, warp ? 2 : 0});
        for (int m : {1, 3, 2})
            for (int t : sizes) {
                if (warp)
                    cs.push_back({"case " + ad + " --model " + std::to_string(m) + " --t " + std::to_string(t) +
                                      " --threads 2048 --batch 4 --batches 2", 900, m == 3 ? 2 : 0});
                else {
                    // small trip counts first (README 11.10 step 0), then the full counts, 1000 dispatches
                    cs.push_back({"case " + ad + " --model " + std::to_string(m) + " --t " + std::to_string(t) +
                                      " --maxcount 7 --batch 10 --batches 2", 120, 0});
                    if (!quick)
                        cs.push_back({"case " + ad + " --model " + std::to_string(m) + " --t " + std::to_string(t) +
                                          " --threads 8192 --batch 50 --batches 20", 900, 0});
                }
            }
    }
    if (which == "warp" || which == "neg-hw") {
        const std::string base = " --batch 4 --batches 2 --threads 2048 --maxcount 7";
        // MUT_WAVE0 only with several waves (with one it changes nothing); MUT_PARITY is not a control for this program:
        // its value slot is rewritten three barriers after it is read, so one copy is enough here (README 11.9 asks for
        // back-to-back sites to catch it)
        for (int mut : {2, 3, 4, 5, 6})
            for (int t : {64, 256})
                if (mut != 6 || t > 64)
                    cs.push_back({"case " + ad + " --model 1 --mut " + std::to_string(mut) + " --t " + std::to_string(t) + base, 300, 1});
        // (d) at full trip counts too: a wave taking one extra round of a 1000-round loop
        cs.push_back({"case " + ad + " --model 1 --mut 4 --t 256 --batch 2 --batches 1 --threads 2048", 300, 1});
        if (!warp) {
            cs.push_back({"case " + ad + " --model 3 --mut 9 --t 256" + base, 300, 1});
            cs.push_back({"case " + ad + " --model 3 --mut 9 --t 64" + base, 300, 1});
        }
        if (warp) {  // may hang: WARP only, killed after its limit
            for (int t : {64, 256})
                cs.push_back({"case " + ad + " --model 1 --mut 1 --t " + std::to_string(t) + " --batch 2 --batches 1 --threads 512 --maxcount 7 --timeout 60000", 120, 3});
            cs.push_back({"case " + ad + " --model 1 --mut 8 --t 256 --batch 2 --batches 1 --threads 512 --maxcount 7 --timeout 60000", 120, 3});
        }
    }
    if (which == "time") {
        for (int t : {64, 256})
            for (const char* cnt : {"--uniform 64", "--maxcount 1000"})
                for (int m : {1, 3, 2})
                    cs.push_back({"case --adapter hw --model " + std::to_string(m) + " --t " + std::to_string(t) + " --groups 256 " + cnt +
                                      " --batch 9 --batches 3 --times",
                                  300, 0});
        for (int t : {64, 256, 1024})
            for (int nv : {32, 200})
                for (int site : {0, 1})
                    cs.push_back({"cost --adapter hw --t " + std::to_string(t) + " --nv " + std::to_string(nv) + " --site " + std::to_string(site), 300, 0});
    }
    if (which == "repro") {  // hw.log 20:47 "HANG" at batch 17: the same data, one dispatch per submission, then budgeted
        cs.push_back({"case --adapter hw --model 2 --t 256 --threads 8192 --batch 50 --batches 1 --first 0 --submit 1 --times", 300, 0});
        cs.push_back({"case --adapter hw --model 2 --t 256 --threads 8192 --batch 50 --batches 20 --submit 1 --times", 900, 0});
        cs.push_back({"case --adapter hw --model 2 --t 256 --threads 8192 --batch 50 --batches 20 --submit auto --times", 900, 0});
    }
    if (cs.empty()) {
        printf("step0: unknown suite %s\n", which.c_str());
        return kSetup;
    }
    std::vector<std::string> table;
    int bad = 0;
    for (auto& c : cs) {
        printf("\n=== %s\n", c.args.c_str());
        fflush(stdout);
        std::string tail;
        int code = child(c.args, c.limit_s * 1000, tail);
        static const char* names[] = {"pass", "WRONG", "HANG", "REMOVED", "SETUP", "REFUSED", "SLOW"};
        const char* nm = code >= 0 && code <= 6 ? names[code] : "?";
        bool ok = c.expect == 0 ? code == kPass
                : c.expect == 1 ? code == kWrong
                : c.expect == 2 ? (code == kPass || code == kSetup)
                                : (code == kWrong || code == kHang);
        bad += !ok;
        char line[1024];
        snprintf(line, sizeof line, "%-7s %-8s %s | %s", ok ? "ok" : "UNEXPECTED", nm, c.args.c_str(), tail.c_str());
        table.push_back(line);
        if (!warp && (code == kHang || code == kRemoved)) {  // CONTRIBUTING.md: stop GPU work at the first hang or reset
            printf("step0: %s on the host GPU: suite stopped, analyse offline\n", nm);
            table.push_back("STOPPED after this case");
            bad++;
            break;
        }
    }
    printf("\n=== summary (%s): %d unexpected\n", which.c_str(), bad);
    for (auto& t : table) printf("%s\n", t.c_str());
    return bad ? 1 : 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_dir = exe;
    g_dir.resize(g_dir.rfind(L'\\'));
    Args a;
    for (int i = 2; i < argc; i++) a.a.push_back(argv[i]);
    std::string cmd = argc > 1 ? argv[1] : "";
    if (cmd == "suite") return run_suite(argc > 2 ? argv[2] : "warp", a.has("--quick"));
    // a child: Idle, 8 hardware threads, and a watchdog for shaders that never return
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    SetProcessAffinityMask(GetCurrentProcess(), 0xFF);
    const DWORD limit = (DWORD)a.num("--limit", 1800) * 1000;
    std::thread([limit] {
        Sleep(limit);
        printf("step0: watchdog: over %lu s, ending (HANG)\n", limit / 1000);
        TerminateProcess(GetCurrentProcess(), kHang);
    }).detach();
    int r;
    if (cmd == "case") r = run_case(a);
    else if (cmd == "probe") r = run_probe(a);
    else if (cmd == "cost") r = run_cost(a);
    else {
        printf("usage: hybrid_step0 suite warp|hw|neg-hw|time|repro [--quick] | case ... | probe ... | cost ...\n");
        return kSetup;
    }
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), r);  // no orderly release: a WARP device with a hung shader would block it
    return r;
}
