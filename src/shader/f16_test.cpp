// xshader_f16test: the exhaustive measurement of the translator's one documented approximation (CONTRIBUTING.md: f16
// transcendentals through the host's functions; lower.cpp half_transcendental, emit_hlsl.cpp xl_f16_transcendental).
//
//   xshader_f16test <program.dxil> [--pre neg|abs] [--split] [--exact rcp,sqrt,rsq,log,exp] [--quiet]
//
// The program (a translation of tests\f16\*.hlsl, or a candidate written for the host) runs 65,536 threads (1024 groups
// of 64) and writes, for thread i, five dwords at byte 20 i + 4 fn (fn 0 rcp, 1 sqrt, 2 rsq, 3 log2, 4 exp2): the low
// half is f(half bits i), the high half f(half bits i ^ 0xffff), so every one of the 65,536 inputs goes through both
// halves of the register (the second through the console's SDWA / op_sel high-half forms). It sees a raw UAV at u0,
// space 100 as root parameter 0 (the translator's binding of the test's root UAV, xs_rootsig.h).
// --pre: the program applies neg or abs to the input first (the console's source modifiers). --split: ten dwords per
// thread instead (byte 40 i + 8 fn + 4 half), each half zero-extended; a non-zero high word fails (SDWA UNUSED_PAD).
//
// Reference, computed here: the instruction set's special values (RDNA2 ISA, V_RCP_F16 .. V_EXP_F16: +-0, +-inf,
// negative inputs, log(0), exp(-inf); a NaN input gives the same NaN, quiet; an invalid operation 0xfe00) bit for bit,
// and for every other input the exact function computed in double and rounded once to the nearest half, ties to even.
// The double is ~2^-41 half ulps from the true value; an input whose double lies closer than 2^-30 half ulps to a
// rounding midpoint is counted as "reference unsure" (none expected).
// Result per function and half: special values checked / differing; the others by distance in halves (ulp) from the
// correctly rounded one. Exit 0 when every special value is identical, every other result is within 1 ulp, and the
// functions named by --exact are within 0.
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kThreads = 65536, kFns = 5;
uint32_t g_split = 1;  // --split: dwords per result pair (2: each half zero-extended in a dword of its own)
uint32_t bytes() { return kThreads * kFns * 4 * g_split; }
const char* kName[kFns] = {"rcp", "sqrt", "rsq", "log", "exp"};

// ---- the reference ----
// x rounded once to a half, to nearest even (overflow to infinity); *unsure when x is within 2^-30 half ulps of a tie
uint16_t to_half(double x, bool* unsure) {
    uint16_t s = std::signbit(x) ? 0x8000 : 0;
    double a = std::fabs(x);
    if (std::isnan(x)) return 0x7e00;
    if (std::isinf(a)) return s | 0x7c00;
    // the scale of the half's last place: 2^-24 below 2^-14, else 2^(e - 10) for a in [2^e, 2^(e+1))
    int e;
    std::frexp(a, &e);  // a = f 2^e, f in [0.5, 1)
    int q = (e - 1) < -14 ? -24 : (e - 1) - 10;
    double units = std::ldexp(a, -q);  // exact
    double fl = std::floor(units), frac = units - fl;
    // an exact tie is certain (exp2 of an integer and the like are exact in double: exp2(-25) is the tie between +0 and
    // the smallest half, rounded to even +0); a double merely close to one is not
    if (unsure && frac != 0.5 && std::fabs(frac - 0.5) < std::ldexp(1.0, -30)) *unsure = true;
    double r = frac > 0.5 || (frac == 0.5 && std::fmod(fl, 2.0) != 0.0) ? fl + 1.0 : fl;
    double v = std::ldexp(r, q);
    if (v > 65504.0) return s | 0x7c00;  // 65520 and above round to 65536: infinity
    // encode v (a half value now)
    if (v < std::ldexp(1.0, -14)) return s | (uint16_t)std::ldexp(v, 24);
    int ve;
    double vf = std::frexp(v, &ve);  // v = vf 2^ve, vf in [0.5, 1)
    uint32_t exp = (uint32_t)(ve - 1 + 15), mant = (uint32_t)(std::ldexp(vf, 11)) - 1024u;
    return (uint16_t)(s | exp << 10 | mant);
}
double half_value(uint16_t h) {
    uint32_t m = h & 0x7fff;
    double v = m < 0x400 ? std::ldexp((double)m, -24) : std::ldexp((double)((m & 0x3ff) | 0x400), (int)(m >> 10) - 25);
    return h & 0x8000 ? -v : v;
}
// the instruction set's value: special = an input whose result the ISA fixes (or a NaN input)
uint16_t reference(uint32_t fn, uint16_t h, bool& special, bool& unsure, bool& exact_value) {
    uint16_t s = h & 0x8000, m = h & 0x7fff;
    special = true;
    exact_value = false;
    if (m > 0x7c00) return h | 0x0200;  // NaN in: the same NaN, quiet
    bool zero = m == 0, inf = m == 0x7c00, neg = s != 0;
    switch (fn) {
        case 0:  // rcp: rcp(+-0) = +-inf, rcp(+-inf) = +-0
            if (zero) return s | 0x7c00;
            if (inf) return s;
            break;
        case 1:  // sqrt: sqrt(+-0) = +-0, sqrt(+inf) = +inf, sqrt(negative) = NaN
            if (zero) return h;
            if (neg) return 0xfe00;
            if (inf) return 0x7c00;
            break;
        case 2:  // rsq: rsq(+-0) = +-inf, rsq(+inf) = +0, rsq(negative) = NaN
            if (zero) return s | 0x7c00;
            if (neg) return 0xfe00;
            if (inf) return 0;
            break;
        case 3:  // log: log(+-0) = -inf, log(+inf) = +inf, log(negative) = NaN
            if (zero) return 0xfc00;
            if (neg) return 0xfe00;
            if (inf) return 0x7c00;
            break;
        case 4:  // exp: exp(+-0) = 1, exp(+inf) = +inf, exp(-inf) = +0
            if (zero) return 0x3c00;
            if (inf) return neg ? 0 : 0x7c00;
            break;
    }
    special = false;
    double x = half_value(h), y = 0;
    switch (fn) {
        case 0: y = 1.0 / x; break;
        case 1: y = std::sqrt(x); break;
        case 2: y = 1.0 / std::sqrt(x); break;
        case 3: y = std::log2(x); break;
        case 4: y = std::exp2(x); break;
    }
    uint16_t r = to_half(y, &unsure);
    exact_value = (r & 0x7fff) != 0x7c00 && half_value(r) == y;
    return r;
}
// distance in halves; -1 when the results cannot be compared that way (a NaN, or zeros of different signs)
int ulps(uint16_t a, uint16_t b) {
    if (a == b) return 0;
    if ((a & 0x7fff) > 0x7c00 || (b & 0x7fff) > 0x7c00) return -1;
    auto ord = [](uint16_t h) { return h & 0x8000 ? -(int)(h & 0x7fff) : (int)h; };
    int d = std::abs(ord(a) - ord(b));
    return d ? d : -1;
}

#define CHECK(hr, what) \
    if (FAILED(hr)) { fprintf(stderr, "f16test: %s failed (0x%08lx)\n", what, (unsigned long)(hr)); return false; }

struct Gpu {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> out, readback;

    bool run(const std::vector<uint8_t>& dxil, std::vector<uint32_t>& result) {
        ComPtr<IDXGIFactory6> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        CHECK(hr, "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
        CHECK(hr, "EnumAdapterByGpuPreference");
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);
        printf("f16test: adapter \"%ls\"\n", ad.Description);
        hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
        CHECK(hr, "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd{};
        hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
        CHECK(hr, "CreateCommandQueue");
        hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
        CHECK(hr, "CreateCommandAllocator");
        hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        CHECK(hr, "CreateFence");
        // root parameter 0: a root UAV at u0, space 100 (the translator's binding of the test's UAV(u0))
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p.Descriptor = {0, 100, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
        rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd.Desc_1_1.NumParameters = 1, rd.Desc_1_1.pParameters = &p;
        ComPtr<ID3DBlob> blob, err;
        hr = D3D12SerializeVersionedRootSignature(&rd, &blob, &err);
        CHECK(hr, "D3D12SerializeVersionedRootSignature");
        hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs));
        CHECK(hr, "CreateRootSignature");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs.Get();
        pd.CS = {dxil.data(), dxil.size()};
        hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
        CHECK(hr, "CreateComputePipelineState");
        auto buffer = [&](D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& r) {
            D3D12_HEAP_PROPERTIES hp{heap};
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = bytes(), d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1;
            d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, d.Flags = flags;
            return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
        };
        hr = buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, out);
        CHECK(hr, "CreateCommittedResource (output)");
        hr = buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, readback);
        CHECK(hr, "CreateCommittedResource (readback)");
        hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso.Get(), IID_PPV_ARGS(&list));
        CHECK(hr, "CreateCommandList");
        list->SetComputeRootSignature(rs.Get());
        list->SetComputeRootUnorderedAccessView(0, out->GetGPUVirtualAddress());
        list->Dispatch(kThreads / 64, 1, 1);  // one submission of about a millisecond (CONTRIBUTING.md: well under 250 ms)
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {out.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &b);
        list->CopyResource(readback.Get(), out.Get());
        hr = list->Close();
        CHECK(hr, "Close");
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        hr = queue->Signal(fence.Get(), 1);
        CHECK(hr, "Signal");
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(1, e);
        WaitForSingleObject(e, 20000);  // bounded: a lost device must not hang the test
        CloseHandle(e);
        if (fence->GetCompletedValue() < 1) {
            fprintf(stderr, "f16test: the GPU did not finish (device removed: 0x%08lx)\n", (unsigned long)dev->GetDeviceRemovedReason());
            return false;
        }
        void* mapped = nullptr;
        D3D12_RANGE all{0, bytes()};
        hr = readback->Map(0, &all, &mapped);
        CHECK(hr, "Map");
        result.assign((const uint32_t*)mapped, (const uint32_t*)mapped + bytes() / 4);
        D3D12_RANGE none{0, 0};
        readback->Unmap(0, &none);
        return true;
    }
};

}  // namespace

int main(int argc, char** argv) {
    const char* path = nullptr;
    int pre = 0;  // 1 neg, 2 abs
    bool quiet = false;
    bool exact[kFns] = {};
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--pre") && i + 1 < argc) {
            ++i;
            pre = !strcmp(argv[i], "neg") ? 1 : !strcmp(argv[i], "abs") ? 2 : 0;
        } else if (!strcmp(argv[i], "--quiet")) quiet = true;
        else if (!strcmp(argv[i], "--split")) g_split = 2;
        else if (!strcmp(argv[i], "--exact") && i + 1 < argc) {
            ++i;
            for (uint32_t f = 0; f < kFns; f++)
                if (strstr(argv[i], kName[f])) exact[f] = true;
        } else path = argv[i];
    }
    if (!path) {
        fprintf(stderr, "usage: xshader_f16test <program.dxil> [--pre neg|abs] [--split] [--exact rcp,sqrt,rsq,log,exp] [--quiet]\n");
        return 64;
    }
    std::vector<uint8_t> dxil;
    if (FILE* f = fopen(path, "rb")) {
        uint8_t buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) dxil.insert(dxil.end(), buf, buf + n);
        fclose(f);
    }
    if (dxil.empty()) {
        fprintf(stderr, "f16test: cannot read %s\n", path);
        return 1;
    }
    std::vector<uint32_t> got;
    Gpu gpu;
    if (!gpu.run(dxil, got)) return 1;

    bool pass = true;
    printf("f16test: %s%s, all 65,536 inputs per function and half\n", path, pre == 1 ? ", input negated" : pre == 2 ? ", input absolute" : "");
    printf("  fn   half  special (differ)   0 ulp   1 ulp  >1 ulp  max  exact-valued off  ref unsure\n");
    for (uint32_t fn = 0; fn < kFns; fn++) {
        for (uint32_t half = 0; half < 2; half++) {
            uint32_t nspecial = 0, special_bad = 0, hist[3] = {}, maxd = 0, exact_off = 0, unsure_n = 0, shown = 0;
            for (uint32_t i = 0; i < kThreads; i++) {
                uint16_t in = (uint16_t)(half ? i ^ 0xffff : i);
                uint16_t x = pre == 1 ? in ^ 0x8000 : pre == 2 ? in & 0x7fff : in;
                bool special, unsure = false, exact_value;
                uint16_t want = reference(fn, x, special, unsure, exact_value);
                uint32_t word = g_split == 2 ? got[(i * kFns + fn) * 2 + half] : got[i * kFns + fn] >> (half ? 16 : 0);
                uint16_t have = (uint16_t)word;
                if (g_split == 2 && (word >> 16)) {  // the high word of a zero-extended half (SDWA UNUSED_PAD)
                    if (!quiet && shown < 4) printf("    %s(%04x) %s half: high word %04x, not zero\n", kName[fn], x, half ? "high" : "low", word >> 16), shown++;
                    pass = false;
                }
                if (unsure) unsure_n++;
                int d = ulps(want, have);
                if (special) {
                    nspecial++;
                    if (have != want) special_bad++;
                } else {
                    uint32_t dd = d < 0 ? 1000 : (uint32_t)d;
                    hist[dd > 1 ? 2 : dd]++;
                    if (dd > maxd) maxd = dd;
                    if (exact_value && dd) exact_off++;
                }
                bool bad = special ? have != want : (d < 0 || d > (exact[fn] ? 0 : 1));
                // every deviation (also an allowed one ulp) of the low half is listed, up to four per function
                if ((bad || (have != want && !half)) && shown < 4 && !quiet) {
                    printf("    %s(%04x) %s half: %04x, the reference %04x%s\n", kName[fn], x, half ? "high" : "low", have, want,
                           special ? " (special value)" : bad ? "" : " (one ulp, allowed)");
                    shown++;
                }
                if (bad) pass = false;
            }
            printf("  %-4s %-4s  %7u (%5u)  %6u  %6u  %6u  %3s  %16u  %10u\n", kName[fn], half ? "high" : "low", nspecial, special_bad,
                   hist[0], hist[1], hist[2], maxd >= 1000 ? "bad" : std::to_string(maxd).c_str(), exact_off, unsure_n);
            if (unsure_n) pass = false;
        }
    }
    printf("f16test: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
