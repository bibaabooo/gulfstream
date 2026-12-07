// unormstore_test (vol32): is a binary32 -> R8G8B8A8_UNORM typed store bit-exact between the host and the console's GPU
// family? The world's 51f8dbc8ef1f6dbd stores raw register words into a backed RGBA8_UNORM Texture3D UAV (718 refused
// commands in claude-black107\b2): the translation's float arm hands asfloat(register) to the typed view, whose format
// converts. On the console that is IMAGE_STORE with the conversion of the resource descriptor (RDNA2, MIMG op 8; the
// manual does not state its rounding). The functional spec (D3D11.3 3.2.3.6) allows 0.6 ULP of tolerance for
// FLOAT -> UNORM, so two conforming GPUs may differ: only a measurement can admit the format. A typed UAV's format is not
// part of a D3D12 pipeline, so the PC Radeon's driver cannot convert in the shader: its typed store is the descriptor
// conversion of the console's GPU family (GFX10.3, 1002:13c0), the stand-in for the console (as for RGB10A2 and RGBA16F).
//
//   unormstore_test <host|radeon> [--all] [--mutate] [--emulated]
//
// Default: a listed set (both binary32 neighbours and the value itself of every k / 255 and of every midpoint
// (k + 0.5) / 255, every word in [0.5 / 255, 1.5 / 255], 0 / -0 / denormals / 1 / > 1 / +-inf / NaNs, 1,048,576
// pseudo-random words), each through every channel. --all: every one of the 2^32 words once (256 batches of 2^24).
// Reference: NaN -> 0, clamp to [0, 1], then the exact product x * 255 rounded to the nearest integer, ties to even
// (the spec's ideal conversion without its tolerance; x * 255 is exact in binary64). Also counted against two other
// rules: the spec's float32 procedure (c = x * 255.0f, c = c + 0.5f, truncated; each step rounded to nearest even in
// binary32) and round toward zero. --mutate: the reference rounds toward zero (a wrong rule must fail; build.cmd).
// --emulated: each word first goes through the translator's selection (xl_unorm_8888, src/shader/xl_unorm8.hlsli,
// included by the kernel: the emitted text), whose result the view converts; that must equal the reference on the RTX.
// The function is monotone on [0, 1], so it is fully described by the smallest word giving each of the 255 non-zero
// values: printed (as differences from the reference's thresholds) so that two GPUs can be compared, with a hash of
// every result for --all.
// Exit 0 when every result of both views equals the reference, 1 on a difference, 2 on a setup failure.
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

#include "unormstore_cs.h"

namespace {

#define CHECK(hr, what) do { if (FAILED(hr)) { fprintf(stderr, "unormstore_test: %s failed 0x%08lx\n", what, (unsigned long)(hr)); return false; } } while (0)

bool g_mutate = false;

float as_float(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
bool is_nan(uint32_t w) { return (w & 0x7fffffffu) > 0x7f800000u; }
// the exact product rounded to nearest even (toward zero with `zero`); NaN 0, clamped
uint8_t exact_rule(uint32_t w, bool zero) {
    if (is_nan(w)) return 0;
    const float x = as_float(w);
    if (!(x > 0.0f)) return 0;
    if (x >= 1.0f) return 255;
    const double c = double(x) * 255.0;  // exact: 24 + 8 significant bits
    return uint8_t(zero ? std::floor(c) : std::nearbyint(c));  // (default rounding mode: to nearest even)
}
uint8_t reference(uint32_t w) { return exact_rule(w, g_mutate); }
// the spec's procedure in binary32 arithmetic
uint8_t float_rule(uint32_t w) {
    if (is_nan(w)) return 0;
    float x = as_float(w);
    if (!(x > 0.0f)) return 0;
    if (x > 1.0f) x = 1.0f;
    volatile float c = x * 255.0f;
    volatile float d = c + 0.5f;
    return uint8_t(float(d));
}

enum Class { kNan, kLow, kInterior, kHigh, kClasses };
const char* kClassName[kClasses] = {"NaN", "<= 0 (and -0, -inf)", "(0, 1)", ">= 1 (and +inf)"};
Class classify(uint32_t w) {
    if (is_nan(w)) return kNan;
    const float x = as_float(w);
    return !(x > 0.0f) ? kLow : x >= 1.0f ? kHigh : kInterior;
}

struct Tally {
    uint64_t total[kClasses]{}, ref[kClasses]{}, flt[kClasses]{}, rtz[kClasses]{};
    uint32_t first[256];  // the smallest interior word giving each value (0xffffffff: none)
    std::vector<uint32_t> bad_word;
    std::vector<uint8_t> bad_got;
    Tally() { std::fill(std::begin(first), std::end(first), 0xffffffffu); }
    void add(uint32_t word, uint8_t got) {
        const Class c = classify(word);
        ++total[c];
        const uint8_t want = reference(word);
        ref[c] += got == want;
        flt[c] += got == float_rule(word);
        rtz[c] += got == exact_rule(word, true);
        if (c == kInterior && word < first[got]) first[got] = word;
        if (got != want && bad_word.size() < 24) bad_word.push_back(word), bad_got.push_back(got);
    }
    void merge(const Tally& o) {
        for (int c = 0; c < kClasses; ++c) total[c] += o.total[c], ref[c] += o.ref[c], flt[c] += o.flt[c], rtz[c] += o.rtz[c];
        for (int q = 0; q < 256; ++q) first[q] = std::min(first[q], o.first[q]);
        for (size_t i = 0; i < o.bad_word.size() && bad_word.size() < 24; ++i)
            bad_word.push_back(o.bad_word[i]), bad_got.push_back(o.bad_got[i]);
    }
    uint64_t wrong() const { uint64_t n = 0; for (int c = 0; c < kClasses; ++c) n += total[c] - ref[c]; return n; }
    void print(const char* view, bool all) const {
        uint64_t n = 0;
        for (auto t : total) n += t;
        printf("  %s view: %llu results, %llu differ from the reference%s\n", view, (unsigned long long)n,
               (unsigned long long)wrong(), g_mutate ? " (mutated: toward zero)" : "");
        printf("    %-22s %14s %14s %16s %14s\n", "class", "inputs", "= reference", "= f32 procedure", "= toward zero");
        for (int c = 0; c < kClasses; ++c)
            if (total[c]) printf("    %-22s %14llu %14llu %16llu %14llu\n", kClassName[c], (unsigned long long)total[c],
                                 (unsigned long long)ref[c], (unsigned long long)flt[c], (unsigned long long)rtz[c]);
        if (all) {
            // the thresholds against the exact rule's (the smallest word whose exact product reaches q - 0.5, ties even)
            unsigned shown = 0, differ = 0;
            for (int q = 1; q < 256; ++q) {
                uint32_t lo = 1, hi = 0x3f800000u;  // the smallest interior word with exact_rule >= q
                while (lo < hi) { const uint32_t mid = lo + (hi - lo) / 2; if (exact_rule(mid, false) >= q) hi = mid; else lo = mid + 1; }
                if (first[q] != lo) {
                    ++differ;
                    if (shown++ < 16) printf("    threshold of %3d: word %08x (%.9g), exact rule %08x\n", q, first[q],
                                             double(as_float(first[q])), lo);
                }
            }
            printf("    thresholds different from the exact rule's: %u of 255\n", differ);
        }
        for (size_t i = 0; i < bad_word.size(); ++i)
            printf("    differs: word %08x (%.9g, %s) gave %u, reference %u, f32 procedure %u, toward zero %u\n", bad_word[i],
                   double(as_float(bad_word[i])), kClassName[classify(bad_word[i])], bad_got[i], reference(bad_word[i]),
                   float_rule(bad_word[i]), exact_rule(bad_word[i], true));
    }
};

uint32_t bits_of(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
std::vector<uint32_t> listed_words() {
    std::vector<uint32_t> w;
    auto around = [&](uint32_t b) { for (int d = -3; d <= 3; ++d) w.push_back(b + d); };
    for (int k = 0; k <= 255; ++k) {
        around(bits_of(float(double(k) / 255.0)));
        if (k < 255) around(bits_of(float((double(k) + 0.5) / 255.0)));
    }
    for (uint32_t b = bits_of(0.5f / 255.0f) - 64; b <= bits_of(1.5f / 255.0f) + 64; ++b) w.push_back(b);
    for (uint32_t b : {0u, 1u, 0x7fffffu, 0x800000u, 0x3f800000u, 0x3f800001u, 0x3f7fffffu, 0x40000000u, 0x7f7fffffu,
                       0x7f800000u, 0x7f800001u, 0x7fc00000u, 0x7fffffffu, 0x3f000000u})
        w.push_back(b);
    uint64_t x = 0x9e3779b97f4a7c15ull;  // splitmix64, fixed seed
    for (int i = 0; i < 1048576; ++i) {
        x += 0x9e3779b97f4a7c15ull;
        uint64_t z = x;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull, z = (z ^ (z >> 27)) * 0x94d049bb133111ebull, z ^= z >> 31;
        // half of them in [0, 1] (the interesting range), half anywhere
        w.push_back(i & 1 ? uint32_t(z) : uint32_t(z % 0x3f800001u));
    }
    const size_t n = w.size();
    for (size_t i = 0; i < n; ++i) w.push_back(w[i] ^ 0x80000000u);  // the negative of each
    return w;
}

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
    ID3D12Resource *volume = nullptr, *flat = nullptr, *readback = nullptr;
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
        printf("unormstore_test: adapter \"%ls\" %04x:%04x, driver %u.%u.%u.%u\n", ad.Description, ad.VendorId, ad.DeviceId,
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
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {1, &range};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = {0, 0, 4};
        D3D12_ROOT_SIGNATURE_DESC rd{2, params};
        ID3DBlob *blob = nullptr, *errors = nullptr;
        hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors); CHECK(hr, "root signature");
        hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)); CHECK(hr, "root");
        blob->Release();
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root;
        pd.CS = {unormstore_cs, sizeof unormstore_cs};
        hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)); CHECK(hr, "pipeline");

        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        td.Width = 1024, td.Height = 1024, td.DepthOrArraySize = 4, td.MipLevels = 1, td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                          IID_PPV_ARGS(&volume)); CHECK(hr, "RGBA8_UNORM Texture3D");
        D3D12_RESOURCE_DESC fd = td;
        fd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        fd.Width = 2048, fd.Height = 2048, fd.DepthOrArraySize = 1;
        hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &fd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                          IID_PPV_ARGS(&flat)); CHECK(hr, "RGBA8_UNORM Texture2D");
        UINT64 bytes[2]{};
        dev->GetCopyableFootprints(&td, 0, 1, 0, &foot[0], nullptr, nullptr, &bytes[0]);
        flat_at = (bytes[0] + 511) & ~511ull;
        dev->GetCopyableFootprints(&fd, 0, 1, flat_at, &foot[1], nullptr, nullptr, &bytes[1]);
        if (foot[0].Footprint.RowPitch != 4096 || foot[1].Footprint.RowPitch != 8192) {
            fprintf(stderr, "unormstore_test: unexpected row pitches %u/%u\n", foot[0].Footprint.RowPitch, foot[1].Footprint.RowPitch);
            return false;
        }
        D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = flat_at + bytes[1], bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = dev->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&readback)); CHECK(hr, "readback");

        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)); CHECK(hr, "view heap");
        D3D12_CPU_DESCRIPTOR_HANDLE slot = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        ud.Texture3D.WSize = 4;
        dev->CreateUnorderedAccessView(volume, nullptr, &ud, slot);
        slot.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ud = {};
        ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(flat, nullptr, &ud, slot);
        return true;
    }
    // One submission: texel i of both views gets the words base + 4 i + 0..3; both copied to the readback buffer.
    uint32_t mode = 1;
    const uint8_t* run(uint32_t base, uint32_t texels) {
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc, pso))) return nullptr;
        list->SetDescriptorHeaps(1, &heap);
        list->SetComputeRootSignature(root);
        list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        const uint32_t args[4] = {base, 0, mode, texels};
        list->SetComputeRoot32BitConstants(1, 4, args, 0);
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
            fprintf(stderr, "unormstore_test: submission did not finish (device removed 0x%08lx)\n", (unsigned long)dev->GetDeviceRemovedReason());
            return nullptr;
        }
        void* p = nullptr;
        if (FAILED(readback->Map(0, nullptr, &p))) return nullptr;
        return static_cast<const uint8_t*>(p);
    }
    void unmap() { D3D12_RANGE none{0, 0}; readback->Unmap(0, &none); }
};

uint64_t mix(uint64_t h, uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); return h * 0xff51afd7ed558ccdull; }

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || (strcmp(argv[1], "host") && strcmp(argv[1], "radeon"))) {
        fprintf(stderr, "usage: unormstore_test <host|radeon> [--all] [--mutate] [--emulated]\n");
        return 2;
    }
    bool all = false, emulated = false;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--all")) all = true;
        else if (!strcmp(argv[i], "--mutate")) g_mutate = true;
        else if (!strcmp(argv[i], "--emulated")) emulated = true;
        else { fprintf(stderr, "unormstore_test: unknown argument %s\n", argv[i]); return 2; }
    }
    // Self-check of the reference against values worked out by hand.
    struct { uint32_t w; uint8_t rne, f32, rtz; } known[] = {
        {0x00000000, 0, 0, 0}, {0x80000000, 0, 0, 0}, {0x3f800000, 255, 255, 255}, {0x3f000000, 128, 128, 127},
        {0x7fc00000, 0, 0, 0}, {0xff800000, 0, 0, 0}, {0x7f800000, 255, 255, 255}, {0xbf800000, 0, 0, 0},
        {0x3b808081, 1, 1, 1},  // 1/255 rounded up in binary32: 1.0000000x
        {0x3b008081, 1, 1, 0},  // 0.5/255 (just above the exact midpoint): rounds up
    };
    for (auto& k : known)
        if (exact_rule(k.w, false) != k.rne || float_rule(k.w) != k.f32 || exact_rule(k.w, true) != k.rtz) {
            fprintf(stderr, "unormstore_test: reference self-check failed at %08x: %u/%u/%u, expected %u/%u/%u\n", k.w,
                    exact_rule(k.w, false), float_rule(k.w), exact_rule(k.w, true), k.rne, k.f32, k.rtz);
            return 2;
        }
    Gpu g;
    if (!g.init(!strcmp(argv[1], "radeon"))) return 2;
    if (emulated) g.mode = 2, printf("unormstore_test: --emulated: the translator's xl_unorm_8888 before the store\n");
    Tally vol, fl;
    const uint32_t texels = 1u << 22;  // 2^24 words per submission
    const unsigned workers = 8;
    if (!all) {
        // the listed words, in slices of the contiguous form: each slice of 2^24 words around them is too many; instead
        // run the batches that contain listed words and tally only those words (every listed word, every channel slot)
        std::vector<uint32_t> words = listed_words();
        std::sort(words.begin(), words.end());
        words.erase(std::unique(words.begin(), words.end()), words.end());
        size_t at = 0;
        while (at < words.size()) {
            const uint32_t base = words[at] & ~((1u << 24) - 1);
            const uint8_t* r = g.run(base, texels);
            if (!r) return 2;
            for (; at < words.size() && (words[at] & ~((1u << 24) - 1)) == base; ++at) {
                const uint32_t k = words[at] - base;  // word base + k is texel k / 4, channel k % 4
                vol.add(words[at], r[k]);
                fl.add(words[at], r[g.flat_at + k]);
            }
            g.unmap();
        }
        printf("unormstore_test: %zu listed words (distinct), through both views\n", words.size());
    } else {
        uint64_t hv = 0, hf = 0;
        for (uint32_t batch = 0; batch < 256; ++batch) {
            const uint32_t base = batch << 24;
            const uint8_t* r = g.run(base, texels);
            if (!r) return 2;
            std::vector<Tally> tv(workers), tf(workers);
            std::vector<std::thread> pool;
            for (unsigned t = 0; t < workers; ++t)
                pool.emplace_back([&, t] {
                    const uint32_t per = (texels * 4) / workers;
                    for (uint32_t k = t * per; k < (t + 1) * per; ++k) tv[t].add(base + k, r[k]), tf[t].add(base + k, r[g.flat_at + k]);
                });
            for (auto& th : pool) th.join();
            for (unsigned t = 0; t < workers; ++t) vol.merge(tv[t]), fl.merge(tf[t]);
            const uint64_t* v64 = reinterpret_cast<const uint64_t*>(r);
            const uint64_t* f64 = reinterpret_cast<const uint64_t*>(r + g.flat_at);
            for (uint32_t i = 0; i < texels / 2; ++i) hv = mix(hv, v64[i]), hf = mix(hf, f64[i]);
            g.unmap();
            if ((batch & 31) == 31) printf("  ... %u of 256 batches\n", batch + 1), fflush(stdout);
        }
        printf("unormstore_test: all 2^32 words; result hash Texture3D %016llx, Texture2D %016llx\n",
               (unsigned long long)hv, (unsigned long long)hf);
    }
    vol.print("Texture3D", all);
    fl.print("Texture2D", all);
    const bool ok = vol.wrong() == 0 && fl.wrong() == 0;
    printf("unormstore_test: %s\n", ok ? "every result equals the reference" : "RESULTS DIFFER from the reference");
    return ok ? 0 : 1;
}
