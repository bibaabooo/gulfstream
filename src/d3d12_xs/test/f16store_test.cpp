// f16store_test: is a binary32 -> R16G16B16A16_FLOAT (R16G16_FLOAT, R16_FLOAT) typed store bit-exact between the host and
// the console's GPU family?
//
//   f16store_test <host|radeon> [--format rgba16f|rg16f|r16f] [--all] [--mutate] [--d16-f16tof32] [--dump <file>]
//
// --format: the views' format (default rgba16f, f16vol). r16f / rg16f (nullview fix, 2026-12-05): the same kernel (a
// float4 store, as the translator declares a volume UAV) through one- and two-channel views: the view keeps channel 0
// (and 1) and converts each like RGBA16F's; each texel then holds 1 or 2 inputs, so --all and the d16 check walk the
// words and halves with that stride (the kernel's `chans`).
//
// The translator stores a volume's float arm as asfloat(register) to a typed UAV; the bound view's format converts. On
// the console that is IMAGE_STORE with the conversion of the resource descriptor (RDNA2 ISA, MIMG op 8; the manual does
// not state its rounding). A typed UAV's format is not part of a D3D12 pipeline, so the PC Radeon's driver cannot convert
// in the shader either: its typed store is the same descriptor conversion of the same GPU family (GFX10.3, 1002:13c0),
// the stand-in for the console here, as for the RGB10A2 rule (src\shader\tests\volume_thresholds.inl).
//
// host: the high-performance adapter (the RTX); radeon: the PC Radeon 1002:13c0 (required, no fallback).
// Default: a listed set (both binary32 neighbours and the value itself of every finite half and of every midpoint between
// adjacent halves, both signs; the denormal halves; the ladder below the smallest half; values around 65504/65520/65536;
// +-inf; quiet and signalling NaNs with payloads; +-0; binary32 denormals; 131,072 pseudo-random words), every word
// through every channel. --all: every one of the 2^32 words once (256 batches of 2^24).
// Each result goes to a Texture3D and a Texture2D view and is compared with the reference rule:
//   D3D11.3 functional spec 3.2.2: round toward zero; a finite value beyond the range gives the signed maximum 0x7bff;
//   +-inf stays +-inf; a binary32 denormal gives the signed zero; a half denormal is kept.
//   NaN (the spec only says "a NaN"): the rule both GPUs follow (measured): sign | 0x7c00 | the top 10 fraction bits,
//   or | 1 when those are all zero (the payload truncated like a number; a signalling NaN stays signalling).
// --mutate: the reference rounds to nearest even instead (a wrong rule must fail; build.cmd checks it does).
// --dump: (listed set only) writes word, 3D half, 2D half per input for an offline comparison of two GPUs.
// Part of the verdict since vol32 (translator 114), in both modes: the float arm of a translated d16 store. Each of the
// 65,536 halves is widened by the translator's own text (src/shader/xl_half_widen.hlsli, included by the kernel) and
// stored through both views; every half must come back. --d16-f16tof32 (the control, build.cmd): the arm up to
// translator 113, f16tof32, must FAIL on the RTX 5080 (measured: every NaN half but 0x7fff comes back as 0x7fff, its
// f16tof32 returns the canonical NaN); the PC Radeon keeps every half with either form.
// Prints counts per input class (agree with the reference / with round-to-nearest-even / with neither) and the first
// differing inputs; for --all also a hash of every result so two GPUs can be compared bit for bit.
// Exit 0 when every result of both views equals the reference and every d16 half came back, 1 on a difference, 2 on a
// setup failure.
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "f16store_cs.h"

namespace {

#define CHECK(hr, what) do { if (FAILED(hr)) { fprintf(stderr, "f16store_test: %s failed 0x%08lx\n", what, (unsigned long)(hr)); return false; } } while (0)

bool g_mutate = false;
DXGI_FORMAT g_format = DXGI_FORMAT_R16G16B16A16_FLOAT;
uint32_t g_chans = 4;      // channels of g_format: 4, 2 or 1

// ---- the reference ----
uint16_t to_half(uint32_t f, bool nearest) {
    const uint32_t s = (f >> 16) & 0x8000, e = (f >> 23) & 0xff, m = f & 0x7fffff;
    if (e == 255) return m ? uint16_t(s | 0x7c00 | ((m >> 13) ? (m >> 13) : 1)) : uint16_t(s | 0x7c00);  // NaN: the rule in the header
    if (e == 0) return uint16_t(s);                                                      // binary32 denormal or zero
    const int ue = int(e) - 127;
    // magnitude in units of the half's last place for its binade (2^-24 below 2^-14), with 13 + extra fraction bits
    uint32_t units, rest, half_of;
    int shift;
    if (ue >= -14) shift = 13;
    else shift = 13 + (-14 - ue);
    if (shift > 25) return uint16_t(s);  // below 2^-25: zero in both rules
    const uint32_t sig = 0x800000 | m;
    units = sig >> shift;
    rest = sig & ((1u << shift) - 1);
    half_of = 1u << (shift - 1);
    uint32_t bits = ue >= -14 ? ((uint32_t(ue + 15) << 10) | (units & 0x3ff)) : units;
    if (nearest && (rest > half_of || (rest == half_of && (bits & 1)))) ++bits;  // a carry walks into the exponent
    if (ue >= -14 && ue > 15) bits = nearest ? 0x7c00 : 0x7bff;
    else if (bits >= 0x7c00) bits = nearest ? 0x7c00 : 0x7bff;
    return uint16_t(s | bits);
}
uint16_t reference(uint32_t f) { return to_half(f, g_mutate); }

enum Class { kZero, kF32Denorm, kTiny, kHalfDenorm, kHalfNormal, kNearMax, kBeyond, kInf, kQuietNan, kSignalNan, kClasses };
const char* kClassName[kClasses] = {"+-0", "binary32 denormal", "below 2^-24", "half denormal range",
    "half normal range", "(65504, 65536)", ">= 65536 finite", "+-inf", "quiet NaN", "signalling NaN"};
Class classify(uint32_t f) {
    const uint32_t a = f & 0x7fffffff, e = a >> 23;
    if (a == 0) return kZero;
    if (e == 0) return kF32Denorm;
    if (e == 255) return (a & 0x7fffff) == 0 ? kInf : (a & 0x400000) ? kQuietNan : kSignalNan;
    if (a < 0x33800000) return kTiny;       // 2^-24
    if (a < 0x38800000) return kHalfDenorm; // 2^-14
    if (a <= 0x477fe000) return kHalfNormal; // 65504
    if (a < 0x47800000) return kNearMax;    // 65536
    return kBeyond;
}

struct Tally {
    uint64_t total[kClasses]{}, ref[kClasses]{}, rtz[kClasses]{}, rne[kClasses]{};
    std::vector<uint32_t> bad_word;
    std::vector<uint16_t> bad_got;
    void add(uint32_t word, uint16_t got) {
        const Class c = classify(word);
        ++total[c];
        const uint16_t want = reference(word);
        ref[c] += got == want;
        rtz[c] += got == to_half(word, false);
        rne[c] += got == to_half(word, true);
        if (got != want && bad_word.size() < 24) bad_word.push_back(word), bad_got.push_back(got);
    }
    void merge(const Tally& o) {
        for (int c = 0; c < kClasses; ++c) total[c] += o.total[c], ref[c] += o.ref[c], rtz[c] += o.rtz[c], rne[c] += o.rne[c];
        for (size_t i = 0; i < o.bad_word.size() && bad_word.size() < 24; ++i)
            bad_word.push_back(o.bad_word[i]), bad_got.push_back(o.bad_got[i]);
    }
    uint64_t wrong() const { uint64_t n = 0; for (int c = 0; c < kClasses; ++c) n += total[c] - ref[c]; return n; }
    void print(const char* view) const {
        printf("  %s view: %llu results, %llu differ from the reference%s\n", view,
               (unsigned long long)[&] { uint64_t n = 0; for (auto t : total) n += t; return n; }(),
               (unsigned long long)wrong(), g_mutate ? " (mutated: round to nearest even)" : "");
        printf("    %-22s %14s %14s %14s %14s\n", "class", "inputs", "= reference", "= toward zero", "= nearest even");
        for (int c = 0; c < kClasses; ++c)
            if (total[c]) printf("    %-22s %14llu %14llu %14llu %14llu\n", kClassName[c], (unsigned long long)total[c],
                                 (unsigned long long)ref[c], (unsigned long long)rtz[c], (unsigned long long)rne[c]);
        for (size_t i = 0; i < bad_word.size(); ++i) {
            float v; memcpy(&v, &bad_word[i], 4);
            printf("    differs: word %08x (%.9g, %s) gave %04x, reference %04x, toward zero %04x, nearest even %04x\n",
                   bad_word[i], v, kClassName[classify(bad_word[i])], bad_got[i], reference(bad_word[i]),
                   to_half(bad_word[i], false), to_half(bad_word[i], true));
        }
    }
};

// ---- the listed set ----
uint32_t bits_of(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
float half_value(uint32_t h) {  // finite non-negative half -> float, exact
    const uint32_t e = h >> 10, m = h & 0x3ff;
    return e ? std::ldexp(float(1024 + m), int(e) - 25) : std::ldexp(float(m), -24);
}
std::vector<uint32_t> listed_words() {
    std::vector<uint32_t> w;
    auto around = [&](uint32_t b) { if (b) w.push_back(b - 1); w.push_back(b); w.push_back(b + 1); };
    for (uint32_t h = 0; h < 0x7c00; ++h) {
        const float v = half_value(h);
        const double next = h == 0x7bff ? 65536.0 : double(half_value(h + 1));
        const float mid = float((double(v) + next) / 2);  // 12 significant bits: exact in binary32
        if (double(mid) != (double(v) + next) / 2) { fprintf(stderr, "f16store_test: midpoint not exact at %04x\n", h); exit(2); }
        around(bits_of(v));
        around(bits_of(mid));
    }
    for (int k = 25; k <= 149; ++k) around(bits_of(std::ldexp(1.0f, -k)));        // below the smallest half to the last denormal
    for (uint32_t d : {1u, 2u, 3u, 0x1000u, 0x3fffffu, 0x400000u, 0x400001u, 0x7ffffeu, 0x7fffffu}) w.push_back(d);
    for (uint32_t b : {0x00800000u, 0x00800001u, 0x7f7fffffu, 0x7f7ffffeu, 0x47800000u, 0x47800001u, 0x477fffffu,
                       0x477ff000u, 0x477fefffu, 0x477ff001u, 0x48000000u, 0x49800000u, 0x501502f9u, 0x7f000000u})
        w.push_back(b);
    w.push_back(0x7f800000u);
    for (uint32_t q = 0; q < 2; ++q) {
        const uint32_t base = 0x7f800000u | (q << 22);
        for (int k = 0; k < 22; ++k) w.push_back(base | (1u << k));
        for (uint32_t j = 0; j < 512; ++j) w.push_back(base | (j << 13) | (q || j ? 0 : 1));  // every top-9 payload
        for (uint32_t j = 0; j < 512; ++j) w.push_back(base | (j << 13) | 0x1fff);           // with low bits set
        w.push_back(base | 0x3fffff);
    }
    uint64_t x = 0x9e3779b97f4a7c15ull;  // splitmix64, fixed seed
    for (int i = 0; i < 131072; ++i) {
        x += 0x9e3779b97f4a7c15ull;
        uint64_t z = x;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull, z = (z ^ (z >> 27)) * 0x94d049bb133111ebull, z ^= z >> 31;
        w.push_back(uint32_t(z));
    }
    const size_t n = w.size();
    for (size_t i = 0; i < n; ++i) w.push_back(w[i] | 0x80000000u);  // the negative of each
    for (size_t i = 0; i < n; ++i) w[i] &= 0x7fffffffu;               // (random words: both signs)
    return w;
}

// ---- the device ----
struct Gpu {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 value = 0;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    ID3D12Resource *volume = nullptr, *flat = nullptr, *input = nullptr, *readback = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT foot[2]{};
    UINT64 flat_at = 0;

    bool init(bool radeon) {
        IDXGIFactory6* factory = nullptr;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        CHECK(hr, "CreateDXGIFactory1");
        IDXGIAdapter1* adapter = nullptr;
        DXGI_ADAPTER_DESC1 ad{};
        if (radeon) {
            for (UINT i = 0;; ++i) {
                hr = factory->EnumAdapters1(i, &adapter);
                CHECK(hr, "find the PC Radeon 1002:13c0");
                adapter->GetDesc1(&ad);
                if (ad.VendorId == 0x1002 && ad.DeviceId == 0x13c0) break;
                adapter->Release();
            }
        } else {
            hr = factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
            CHECK(hr, "EnumAdapterByGpuPreference");
            adapter->GetDesc1(&ad);
        }
        LARGE_INTEGER umd{};
        adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd);
        printf("f16store_test: adapter \"%ls\" %04x:%04x, driver %u.%u.%u.%u\n", ad.Description, ad.VendorId, ad.DeviceId,
               HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart), LOWORD(umd.LowPart));
        hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
        CHECK(hr, "D3D12CreateDevice");
        adapter->Release(), factory->Release();
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_COMPUTE};
        hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)); CHECK(hr, "queue");
        hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&alloc)); CHECK(hr, "allocator");
        hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc, nullptr, IID_PPV_ARGS(&list)); CHECK(hr, "list");
        list->Close();
        hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)); CHECK(hr, "fence");

        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &range};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants = {0, 0, 5};
        D3D12_ROOT_SIGNATURE_DESC rd{3, params};
        ID3DBlob *blob = nullptr, *errors = nullptr;
        hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors); CHECK(hr, "root signature");
        hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)); CHECK(hr, "root");
        blob->Release();
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root;
        pd.CS = {f16store_cs, sizeof f16store_cs};
        hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)); CHECK(hr, "pipeline");

        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        // 2^24 words per --all batch: 2^24 / chans texels (depth 4 / 8 / 16 slices of 2^20, a 2048-wide 2D view)
        const UINT depth = 16 / g_chans;
        td.Width = 1024, td.Height = 1024, td.DepthOrArraySize = UINT16(depth), td.MipLevels = 1, td.SampleDesc.Count = 1;
        td.Format = g_format;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                          IID_PPV_ARGS(&volume)); CHECK(hr, "half-float Texture3D");
        D3D12_RESOURCE_DESC fd = td;
        fd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        fd.Width = 2048, fd.Height = 8192 / g_chans, fd.DepthOrArraySize = 1;
        hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &fd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                          IID_PPV_ARGS(&flat)); CHECK(hr, "half-float Texture2D");
        UINT64 bytes[2]{};
        dev->GetCopyableFootprints(&td, 0, 1, 0, &foot[0], nullptr, nullptr, &bytes[0]);
        flat_at = (bytes[0] + 511) & ~511ull;
        dev->GetCopyableFootprints(&fd, 0, 1, flat_at, &foot[1], nullptr, nullptr, &bytes[1]);
        if (foot[0].Footprint.RowPitch != 2048 * g_chans || foot[1].Footprint.RowPitch != 4096 * g_chans) {
            fprintf(stderr, "f16store_test: unexpected row pitches %u/%u\n", foot[0].Footprint.RowPitch, foot[1].Footprint.RowPitch);
            return false;
        }
        if (!buffer(flat_at + bytes[1], D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, &readback)) return false;

        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)); CHECK(hr, "view heap");
        D3D12_CPU_DESCRIPTOR_HANDLE slot = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = g_format;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        ud.Texture3D.WSize = depth;
        dev->CreateUnorderedAccessView(volume, nullptr, &ud, slot);
        slot.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ud = {};
        ud.Format = g_format;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(flat, nullptr, &ud, slot);
        return true;
    }
    bool buffer(UINT64 size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, ID3D12Resource** out) {
        D3D12_HEAP_PROPERTIES hp{type};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size, d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(out));
        CHECK(hr, "buffer");
        return true;
    }
    bool upload(const std::vector<uint32_t>& words) {
        if (!buffer(std::max<size_t>(words.size(), 1) * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, &input)) return false;
        void* p = nullptr;
        HRESULT hr = input->Map(0, nullptr, &p); CHECK(hr, "map input");
        if (!words.empty()) memcpy(p, words.data(), words.size() * 4);
        input->Unmap(0, nullptr);
        return true;
    }
    // One submission: `texels` stores into both views, both copied to the readback buffer. Returns the mapped results.
    const uint8_t* run(uint32_t base, uint32_t count, uint32_t mode, uint32_t texels) {
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc, pso))) return nullptr;
        list->SetDescriptorHeaps(1, &heap);
        list->SetComputeRootSignature(root);
        list->SetComputeRootShaderResourceView(0, input->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        const uint32_t args[5] = {base, count, mode, texels, g_chans};
        list->SetComputeRoot32BitConstants(2, 5, args, 0);
        list->Dispatch((texels + 255) / 256, 1, 1);
        D3D12_RESOURCE_BARRIER b[2]{};
        b[0].Transition = {volume, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        b[1].Transition = {flat, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(2, b);
        D3D12_TEXTURE_COPY_LOCATION from{volume}, to{readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = foot[0];
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        from.pResource = flat, to.PlacedFootprint = foot[1];
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        list->ResourceBarrier(2, b);
        if (FAILED(list->Close())) return nullptr;
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, ++value);
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, e);
        WaitForSingleObject(e, 20000);
        CloseHandle(e);
        if (fence->GetCompletedValue() < value || FAILED(dev->GetDeviceRemovedReason())) {
            fprintf(stderr, "f16store_test: submission did not finish (device removed 0x%08lx)\n", (unsigned long)dev->GetDeviceRemovedReason());
            return nullptr;
        }
        void* p = nullptr;
        if (FAILED(readback->Map(0, nullptr, &p))) return nullptr;
        return static_cast<const uint8_t*>(p);
    }
    void unmap() { D3D12_RANGE none{0, 0}; readback->Unmap(0, &none); }
};

// Results of texel i: both are linear in i (row pitch = width * 2 * chans for both views, slices adjacent).
inline const uint16_t* volume_texel(const uint8_t* r, uint32_t i) { return reinterpret_cast<const uint16_t*>(r) + uint64_t(g_chans) * i; }
inline const uint16_t* flat_texel(const uint8_t* r, UINT64 flat_at, uint32_t i) {
    return reinterpret_cast<const uint16_t*>(r + flat_at) + uint64_t(g_chans) * i;
}

uint64_t mix(uint64_t h, uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); return h * 0xff51afd7ed558ccdull; }

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || (strcmp(argv[1], "host") && strcmp(argv[1], "radeon"))) {
        fprintf(stderr, "usage: f16store_test <host|radeon> [--format rgba16f|rg16f|r16f] [--all] [--mutate] [--d16-f16tof32] [--dump <file>]\n");
        return 2;
    }
    bool all = false, d16_control = false;
    const char* dump = nullptr;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--all")) all = true;
        else if (!strcmp(argv[i], "--mutate")) g_mutate = true;
        else if (!strcmp(argv[i], "--d16-f16tof32")) d16_control = true;
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
        else if (!strcmp(argv[i], "--format") && i + 1 < argc) {
            const char* f = argv[++i];
            if (!strcmp(f, "rgba16f")) g_format = DXGI_FORMAT_R16G16B16A16_FLOAT, g_chans = 4;
            else if (!strcmp(f, "rg16f")) g_format = DXGI_FORMAT_R16G16_FLOAT, g_chans = 2;
            else if (!strcmp(f, "r16f")) g_format = DXGI_FORMAT_R16_FLOAT, g_chans = 1;
            else { fprintf(stderr, "f16store_test: unknown format %s\n", f); return 2; }
        }
        else { fprintf(stderr, "f16store_test: unknown argument %s\n", argv[i]); return 2; }
    }
    // Self-check of the reference against values worked out by hand (both rules).
    struct { uint32_t w; uint16_t rtz, rne; } known[] = {
        {0x3f800000, 0x3c00, 0x3c00}, {0x3f800fff, 0x3c00, 0x3c00}, {0x3f801000, 0x3c00, 0x3c00}, {0x3f801001, 0x3c00, 0x3c01},
        {0x3f803000, 0x3c01, 0x3c02}, {0x477fe000, 0x7bff, 0x7bff}, {0x477ff000, 0x7bff, 0x7c00}, {0x477fefff, 0x7bff, 0x7bff},
        {0x47800000, 0x7bff, 0x7c00}, {0xff7fffff, 0xfbff, 0xfc00}, {0x7f800000, 0x7c00, 0x7c00}, {0x33800000, 0x0001, 0x0001},
        {0x33000000, 0x0000, 0x0000}, {0x33000001, 0x0000, 0x0001}, {0x387fc000, 0x03ff, 0x03ff}, {0x387fe000, 0x03ff, 0x0400},
        {0x38800000, 0x0400, 0x0400}, {0x80000001, 0x8000, 0x8000}, {0x7fc00000, 0x7e00, 0x7e00}, {0xff802000, 0xfc01, 0xfc01}, {0x7f800001, 0x7c01, 0x7c01}, {0xffffffff, 0xffff, 0xffff},
        {0x33c00000, 0x0001, 0x0002}, {0xb3a00000, 0x8001, 0x8001}};
    for (auto& k : known)
        if (to_half(k.w, false) != k.rtz || to_half(k.w, true) != k.rne) {
            fprintf(stderr, "f16store_test: reference self-check failed at %08x: %04x/%04x, expected %04x/%04x\n", k.w,
                    to_half(k.w, false), to_half(k.w, true), k.rtz, k.rne);
            return 2;
        }
    Gpu g;
    printf("f16store_test: views %s (%u channel%s)\n", g_chans == 4 ? "R16G16B16A16_FLOAT" : g_chans == 2 ? "R16G16_FLOAT" : "R16_FLOAT",
           g_chans, g_chans == 1 ? "" : "s");
    if (!g.init(!strcmp(argv[1], "radeon"))) return 2;
    Tally vol, fl;
    uint64_t d16_changed = 0;  // halves the d16 float arm did not give back (part of the verdict since vol32)
    if (!all) {
        const std::vector<uint32_t> words = listed_words();
        if (words.size() > (16u / g_chans) << 20) return 2;
        if (!g.upload(words)) return 2;
        const uint32_t n = uint32_t(words.size());
        const uint8_t* r = g.run(0, n, 0, n);
        if (!r) return 2;
        FILE* out = dump ? fopen(dump, "wb") : nullptr;
        for (uint32_t i = 0; i < n; ++i) {
            const uint16_t *v = volume_texel(r, i), *f = flat_texel(r, g.flat_at, i);
            for (uint32_t c = 0; c < g_chans; ++c) {
                const uint32_t w = words[(i + c) % n];
                vol.add(w, v[c]);
                fl.add(w, f[c]);
                if (out && c == 0) { fwrite(&w, 4, 1, out); fwrite(&v[0], 2, 1, out); fwrite(&f[0], 2, 1, out); }
            }
        }
        if (out) fclose(out);
        g.unmap();
        printf("f16store_test: %u listed words, each through every channel of both views\n", n);
    } else {
        const uint32_t texels = (1u << 24) / g_chans;  // 2^24 words per submission
        uint64_t hv = 0, hf = 0;
        const unsigned workers = 8;
        for (uint32_t batch = 0; batch < 256; ++batch) {
            if (!g.input && !g.upload({})) return 2;
            const uint32_t base = batch << 24;
            const uint8_t* r = g.run(base, 0, 1, texels);
            if (!r) return 2;
            std::vector<Tally> tv(workers), tf(workers);
            std::vector<std::thread> pool;
            for (unsigned t = 0; t < workers; ++t)
                pool.emplace_back([&, t] {
                    for (uint32_t i = t * (texels / workers); i < (t + 1) * (texels / workers); ++i) {
                        const uint16_t *v = volume_texel(r, i), *f = flat_texel(r, g.flat_at, i);
                        for (uint32_t c = 0; c < g_chans; ++c)
                            tv[t].add(base + g_chans * i + c, v[c]), tf[t].add(base + g_chans * i + c, f[c]);
                    }
                });
            for (auto& th : pool) th.join();
            for (unsigned t = 0; t < workers; ++t) vol.merge(tv[t]), fl.merge(tf[t]);
            const uint64_t* v64 = reinterpret_cast<const uint64_t*>(r);
            const uint64_t* f64 = reinterpret_cast<const uint64_t*>(r + g.flat_at);
            for (uint32_t i = 0; i < (1u << 22); ++i) hv = mix(hv, v64[i]), hf = mix(hf, f64[i]);  // 2^24 halves
            g.unmap();
            if ((batch & 31) == 31) printf("  ... %u of 256 batches\n", batch + 1), fflush(stdout);
        }
        printf("f16store_test: all 2^32 words; result hash Texture3D %016llx, Texture2D %016llx\n",
               (unsigned long long)hv, (unsigned long long)hf);
    }
    {
        // The float arm of a translated d16 store (vol32, translator 114): each of the 65,536 halves widened by the
        // translator's text (xl_half_to_float, mode 3) and stored through both RGBA16F views must come back unchanged.
        // --d16-f16tof32 (the control): the arm up to translator 113 (f16tof32, mode 2), which the RTX 5080 fails on NaNs.
        const uint32_t mode = d16_control ? 2 : 3;
        const uint8_t* r = g.run(0, 0, mode, 65536 / g_chans);
        if (!r) return 2;
        uint64_t half_wrong[2][4]{}, half_total[4]{};
        unsigned shown = 0;
        for (uint32_t h = 0; h < 65536; ++h) {
            const uint32_t a = h & 0x7fff, c = a > 0x7c00 ? 3 : a == 0x7c00 ? 2 : a && a < 0x400 ? 1 : 0;
            ++half_total[c];
            const uint16_t gv = volume_texel(r, 0)[h], gf = flat_texel(r, g.flat_at, 0)[h];
            half_wrong[0][c] += gv != h, half_wrong[1][c] += gf != h;
            if ((gv != h || gf != h) && shown < 8)
                ++shown, printf("    d16 arm differs: half %04x gave %04x (3D) %04x (2D)\n", h, gv, gf);
        }
        g.unmap();
        const char* hc[4] = {"other", "denormal", "inf", "NaN"};
        for (int c = 0; c < 4; ++c)
            printf("  d16 arm (%s, then the view): %-8s halves %6llu, changed 3D %llu, 2D %llu\n",
                   d16_control ? "f16tof32" : "xl_half_to_float", hc[c], (unsigned long long)half_total[c],
                   (unsigned long long)half_wrong[0][c], (unsigned long long)half_wrong[1][c]);
        for (auto& row : half_wrong) for (uint64_t x : row) d16_changed += x;
        printf("  d16 arm: %llu of 65,536 halves changed%s\n", (unsigned long long)d16_changed,
               d16_control ? " (control: the f16tof32 form)" : "");
    }
    vol.print("Texture3D");
    fl.print("Texture2D");
    const bool ok = vol.wrong() == 0 && fl.wrong() == 0 && d16_changed == 0;
    printf("f16store_test: %s\n", ok ? "every result equals the reference, every d16 half came back"
                                     : "RESULTS DIFFER from the reference (or a d16 half changed)");
    return ok ? 0 : 1;
}
