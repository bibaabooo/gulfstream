// xshader_gputest: runs two compute shaders (DXIL files) on the host GPU with the same inputs and compares
// what they write. Used to check a translated console program against the same HLSL compiled for the host.
//
//   xshader_gputest <translated.dxil> <reference.dxil> --dispatch X Y Z [--ulps N] [--typed R F]
//                    [--typed-uav R F] [--raw ..] [--stride R S] [--tex2d | --tex2d64 | --tex1d | --tex3d16 | --tex3d16r | --tex2da16]
//                    [--sample-t1 | --cube-t1]
//
// The reference (the original HLSL compiled by the host DXC) carries the title's root signature (its
// [RootSignature] attribute); the translated shader gets the host signature DERIVED from it by the rule in
// xs_rootsig.h, and both receive the same root arguments. That is what the device module will do.
// Test bench both shaders see, by the title's registers (space 0): b0 = constants {bias, scale, limit, width,
// ...}, t0 and t1 = structured buffers of 4096 uints, u0 and u1 = structured buffers of 4096 uints; as root
// descriptors or in descriptor tables, whatever the root signature says; root constants get 0x1000 + index.
// The two shaders get descriptor heaps of the same layout: the reference's views as the title made them, the
// translation's as the device module makes them (README.md section 0, "Buffers are read as dwords", translator 118):
// every buffer view a dword view (stride 4; typed ones stay typed), at --view-offset bytes into its buffer, and a
// constant buffer view a dword view of the same 256 bytes copied --cboff bytes past 256 (default 16: the title's
// constant buffers sit on 16 or 32 bytes, which no host CBV can express; any multiple of 4 since 118).
// Result: per output buffer the number of elements that differ bit for bit and, read as floats, the largest
// distance in units of the last place. Exit 0 when u0 is identical and u1 is within --ulps.
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <algorithm>
#include <cmath>

#include "result_cache.h"
#include "xs_rootsig.h"
#include "xshader.h"
#include "xs_cast.h"
#include "runtime_sampler.h"
#include "../d3d12_xs/xs_range.h"

using Microsoft::WRL::ComPtr;

static const UINT kElems = 4096;
// --typed R F: SRV t<R> is a typed view of DXGI format F (4-byte formats) instead of a structured one, so that a
// program can be compared with the host's own format conversion; --same: t0 holds the same bits as t1
static bool g_require_single_wave_target;
static int g_typed_reg = -1;
static DXGI_FORMAT g_typed_fmt = DXGI_FORMAT_UNKNOWN;
static DXGI_FORMAT g_typed_uav[2] = {};
static bool g_same = false;
static bool g_min_waterfall_input = false;
// --stride R S: SRV t<R> is a structured buffer of S-byte elements (S a multiple of 4): the reference's view has stride S
// and the whole elements that fit the 16 KiB, the translation's raw view the same bytes (what the device module writes
// for a structured view: README.md 0 and 2c)
static int g_stride_reg = -1;
static UINT g_stride = 4;
// --raw t0,u0,...: these views are raw (ByteAddressBuffer) instead of structured, for programs that declare them so
static bool g_raw[2][2] = {};  // [0 SRV / 1 UAV][register]
// --tex2d: u1 is a 64 x 64 R32_UINT texture (RWTexture2D<uint>, 4096 texels, rows 256 bytes apart: compared like a
// buffer) instead of a buffer, for image stores and image atomics
static bool g_tex_u1 = false;
// --tex2d64: u1 is instead a 32 x 64 R32G32_UINT texture (RWTexture2D<uint64_t>, 64-bit image atomics; the same 16 KiB,
// rows 256 bytes apart: compared like the buffer of 4096 dwords, low dword of a texel first)
static bool g_tex64 = false;
// --tex1d: u1 is instead a 1024-texel R32G32B32A32_UINT 1D texture (RWTexture1D<uint4>; the same 16 KiB, compared like
// the buffer of 4096 dwords, texel by texel)
static bool g_tex1d = false;
static bool g_width_views = false;  // t0 null, t1 mip 2 of a 69-wide 1D SRV
// --tex3d16 / --tex2da16 (translator 54, d16 image stores): u1 is instead a 32 x 8 x 8 R16G16B16A16_FLOAT 3D texture /
// 2D array of 8 slices (RWTexture3D / RWTexture2DArray; the same 16 KiB, rows 256 bytes apart, slice after slice);
// --tex3d16r: a 128 x 8 x 8 R16_FLOAT 3D texture (one channel: the title's dmask 0x1 d16 stores)
static bool g_tex3d = false, g_texarr = false, g_tex16r = false;
// --tex2d-format F (translator 66): with --tex2d, u1 is a 64 x 64 texture of the 4-byte DXGI format F instead of R32_UINT
// (same layout: rows 256 bytes apart, compared like a buffer), for typed stores whose declaration the view's format decides
static DXGI_FORMAT g_tex2d_fmt = DXGI_FORMAT_UNKNOWN;
static DXGI_FORMAT tex_format() {
    if (g_tex2d_fmt != DXGI_FORMAT_UNKNOWN && !g_tex3d && !g_texarr && !g_tex1d && !g_tex64) return g_tex2d_fmt;
    return g_tex16r ? DXGI_FORMAT_R16_FLOAT : (g_tex3d || g_texarr) ? DXGI_FORMAT_R16G16B16A16_FLOAT
         : g_tex1d ? DXGI_FORMAT_R32G32B32A32_UINT : g_tex64 ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32_UINT;
}
static UINT tex_width() { return g_tex16r ? 128 : (g_tex3d || g_texarr) ? 32 : g_tex1d ? 1024 : g_tex64 ? 32 : 64; }
static UINT tex_height() { return (g_tex3d || g_texarr) ? 8 : g_tex1d ? 1 : 64; }
static UINT tex_depth() { return (g_tex3d || g_texarr) ? 8 : 1; }
static UINT tex_pitch() { return g_tex1d ? 16384 : 256; }
// --cube-t1 (translator 54, cube sampling in compute): t1 is a 16 x 16 R32_FLOAT cube with 5 levels (TextureCube),
// its texels distinct per face and level; the reference root signature names the samplers
static bool g_cube_t1 = false;
static const UINT kCubeLevels = 5, kCubeSize = 16;
static UINT cube_sub_offset(UINT sub) {  // subresource face * 5 + level in the upload buffer: 512-byte aligned, rows 256 apart
    static const UINT per_level[kCubeLevels] = {4096, 2048, 1024, 512, 512};
    UINT o = 0;
    for (UINT k = 0; k < sub; k++) o += per_level[k % kCubeLevels];
    return o;
}
static const UINT kTexUp = 49664;  // its initial texels in the upload buffer (512-byte aligned, after the buffers' data)
// --sample-t1: a 64 x 64 R32_FLOAT input with a static sampler in the reference root signature.
static bool g_sample_t1 = false;
// --gather-levels F (translator 109, gathers at a level; with --sample-t1): t1 is a 64 x 37 texture of the DXGI format F
// with all 7 levels (64, 32, .. 1 by 37, 18, 9, 4, 2, 1, 1), its texels random bits per level (no NaN in float
// formats); SRVs t2 .. t8 are views of one level each (MostDetailedMip 0 .. 6, MipLevels 1), for the reference's Gather.
static DXGI_FORMAT g_gather_levels = DXGI_FORMAT_UNKNOWN;
// --gather-size W H (AUDIT-fable S2 of gbcull: the footprint rule on other sizes): t1 is W x H instead, still 7 levels
// and 7 level views; rows are the level's width rounded up to 256 bytes apart (64 x 37: 256, as before)
static UINT kGLWidth = 64, kGLHeight = 37;
static const UINT kGLLevels = 7;
static UINT gl_dim(UINT size, UINT level) { return (size >> level) ? (size >> level) : 1u; }
static UINT gl_bytes_per_texel();
static UINT gl_pitch(UINT level) { return std::max<UINT>(256u, (gl_dim(kGLWidth, level) * gl_bytes_per_texel() + 255) / 256 * 256); }
static UINT gl_offset(UINT level) {  // level in the upload buffer, after kSampleUp: 512-aligned
    UINT o = 0;
    for (UINT k = 0; k < level; k++) o += ((gl_dim(kGLHeight, k) * gl_pitch(k) + 511) / 512) * 512;
    return o;
}
static UINT gl_bytes_per_texel() {
    switch (g_gather_levels) {
        case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R32_UINT: return 4;
        case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R8G8_UNORM: return 2;
        case DXGI_FORMAT_R8_UNORM: return 1;
        default: return 0;
    }
}
// --tex-t1 F (translator 60, channel classes): t1 is instead a 64 x 64 Texture2D of the 4-byte DXGI format F (both
// shaders see the same view), its texels random bits; the translation's root signature gets the uint4 twins of its SRV
// ranges and the channel-class constant (xs_rootsig.h), set as the device module sets it: all bits for a float format.
static DXGI_FORMAT g_tex_t1 = DXGI_FORMAT_UNKNOWN;
static bool depth_plane_t1() { return g_tex_t1 == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; }
static bool float_channels(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT: return true;
        default: return false;
    }
}
static const char* g_sampler_source = nullptr;
static const UINT kSampleUp = kTexUp + kElems * 4;
static bool g_runtime_samplers = false, g_compare_samplers = false, g_omit_sampler = false;
static UINT g_expected_sampler_misses = 0;
static const UINT kMissUp = kSampleUp + kElems * 4;
static constexpr uint32_t kSamplerKeys[2][4] = {
    {0x3012u, 0x00fff000u, 0x14000000u, 0u},  // point
    {0x3012u, 0x00fff000u, 0x14500000u, 0u},  // linear within a mip
};
static constexpr uint32_t kComparisonKeys[2][4] = {
    {0x1012u, 0x00fff000u, 0x14000000u, 0u},  // less
    {0x4012u, 0x00fff000u, 0x14000000u, 0u},  // greater
};
// --cboff N: where in the bench's constant buffer the translation's dword view of the constants starts (256 + N; any
// multiple of 4 since translator 118: the device's span rule, src\d3d12_xs\xs_range.h dword_span)
static UINT g_cboff = 16;
// --view-offset X (translator 118, dword views): the translation's buffer views (the dword views of t0/t1/u0/u1, not
// typed or texture ones) start X bytes into their buffers, the data copied there and read back from there, as the device
// module writes a title view at any 4-byte start; its root SRV/UAV arguments too. The reference stays at 0.
// --views old: the control, the rule before 118: a table view that does not start on 16 bytes is null, a root view is
// left at the buffer's start (must FAIL at 4/8/12).
static UINT g_view_offset = 0;
static bool g_views_old = false;
static bool g_global = false;
static bool g_directory = false;
static unsigned g_directory_rows = 2;
static bool g_time_loads = false;
// The window crosses bit 32 and ends inside the actual buffer, so a missed bounds check is observable.
static constexpr uint64_t kGlobalBase = 0x1fffffff0ull;
static constexpr UINT kGlobalBytes = 3072;
// --root-far (translator 132, tests\rootfar.hlsl): the routed root SRV of a translation. Its title address kFarTitle (high
// dword 3, so a dropped high half finds no row) is bound with a room of kFarRoom bytes: the host root view reads buffer A
// (kFarBuffer at kFarA), whose bytes after the run hold a foreign pattern. The directory maps the run (row 0, home 0),
// the next title page in two halves (rows 1 and 2: home 1 at kFarHome1, then home 0 at kFarB, with foreign bytes
// before kFarB: a memo reused across rows reads them) and 32 bytes at 4 GiB - 16 past the view (row 3: the bound
// check at 0xfffffffc must not reach them); the rest has no row (reads 0). Title dword k holds pattern(k).
static bool g_root_far = false;
static constexpr uint64_t kFarTitle = 0x30000ffd8ull;   // + kFarRoom = a 64 KiB page boundary
static constexpr UINT kFarRoom = 40, kFarBytes = 0x40000, kFarA = 0x1000, kFarHome1 = 0x10000, kFarB = 0x20000, kFarBound = 0x30000;
static uint32_t far_pattern(uint32_t word) { return 0x8183f71du ^ (word * 2654435761u); }

static UINT typed_uav_bytes(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UINT: return 2;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT: return 8;
        case DXGI_FORMAT_R32_UINT: return 4;   // the title's d16 reset views (translator 115 fixture d16_mixed_width)
        default: return 0;
    }
}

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

// Channel classes of the translation (translator 104, F1: twins of typed buffers, 1D / array / 3D views, stores):
// read from the translated HLSL next to the translation's DXIL (<stem>.hlsl or <stem>.fx beside <stem>.dxil, as
// bench.cmd, negative.sh and single_wave.py write them). The twins' bits follow (root parameter, table entry); the bench
// sets each from the format bound at that view, as the device module does (xs_list.cpp typed_views_ok).
static std::string g_classes_hlsl;      // the sibling HLSL's text ("" when there is none)
struct ClassBit { uint32_t bit; uint32_t param, entry; bool uav; };
static std::vector<ClassBit> g_class_bits;
static void read_classes(const char* dxil_path) {
    std::string path = dxil_path;
    const size_t dot = path.rfind(".dxil");
    if (dot == std::string::npos) return;
    path.replace(dot, 5, ".hlsl");
    std::vector<uint8_t> text;
    if (!read_file(path.c_str(), text)) {
        path.replace(dot, 5, ".fx");   // (a rewritten translation kept out of the work folder's *.hlsl checks)
        if (!read_file(path.c_str(), text)) return;
    }
    g_classes_hlsl.assign(text.begin(), text.end());
    // the uint4 twins' declarations: "... xl_p<P>_<t|u><K>_i : register(...)"; bits are numbered in (root parameter,
    // table entry) order over them, as the translator assigns and the device module packs them (volume format bits,
    // from the top of the dword, stay 0: the bench binds no packed volume format here)
    const std::string twin = "_i : register(";
    for (size_t at = g_classes_hlsl.find(twin); at != std::string::npos; at = g_classes_hlsl.find(twin, at + 1)) {
        const size_t name = g_classes_hlsl.rfind("xl_p", at);
        if (name == std::string::npos || at - name > 32) continue;
        unsigned param = 0, entry = 0;
        char cls = 0;
        if (sscanf_s(g_classes_hlsl.c_str() + name, "xl_p%u_%c%u", &param, &cls, 1, &entry) != 3 || (cls != 't' && cls != 'u')) continue;
        g_class_bits.push_back({0, param, entry, cls == 'u'});
    }
    std::sort(g_class_bits.begin(), g_class_bits.end(), [](const ClassBit& x, const ClassBit& y) {
        return x.param != y.param ? x.param < y.param : x.entry < y.entry;
    });
    for (size_t k = 0; k < g_class_bits.size(); ++k) g_class_bits[k].bit = (uint32_t)k;
}

#define CHECK(hr, what)                                                \
    if (FAILED(hr)) {                                                  \
        fprintf(stderr, "gputest: %s failed: %#lx\n", what, (long)hr); \
        return false;                                                  \
    }

struct Bench {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12RootSignature> rs[2];  // 0: derived (translated shader), 1: the title's own (reference)
    ComPtr<ID3D12VersionedRootSignatureDeserializer> title;
    ComPtr<ID3D12DescriptorHeap> heap[2];  // as rs: 0 the translation's views, 1 the reference's
    ComPtr<ID3D12DescriptorHeap> sampler_heap;
    ComPtr<ID3D12DescriptorHeap> dsv_heap;
    std::vector<UINT> table_base;       // first heap slot of each table parameter
    ComPtr<ID3D12Resource> cb, in[2], out[2], readback[2], upload;
    ComPtr<ID3D12Resource> width_texture;
    ComPtr<ID3D12Resource> sampler_table, sampler_misses, sampler_readback;
    UINT64 fence_value = 0;
    uint8_t global_param = 0xff;
    uint8_t class_param = 0xff;
    D3D12_GPU_DESCRIPTOR_HANDLE global_table{};
    ComPtr<ID3D12Resource> global_directory;
    ComPtr<ID3D12Resource> far_buffer;   // --root-far: buffer A, the homes and the bound row's bytes (CPU-written)
    uint8_t far_param[64];

    bool buffer(UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                ComPtr<ID3D12Resource>& r) {
        D3D12_HEAP_PROPERTIES hp{heap};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = size, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1;
        d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, d.Flags = flags;
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
        CHECK(hr, "CreateCommittedResource");
        return true;
    }
    bool sampler_lookup_resources() {
        using namespace xs::runtime_sampler;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        HRESULT hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&sampler_heap));
        CHECK(hr, "CreateDescriptorHeap (runtime samplers)");
        const auto start = sampler_heap->GetCPUDescriptorHandleForHeapStart();
        const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        D3D12_SAMPLER_DESC sampler{};
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        dev->CreateSampler(&sampler, {start.ptr + SIZE_T(kFallbackSlot) * step});
        if (!g_compare_samplers) dev->CreateSampler(&sampler, start);
        sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        dev->CreateSampler(&sampler, {start.ptr + SIZE_T(kComparisonFallbackSlot) * step});
        if (g_compare_samplers) {
            sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS;
            dev->CreateSampler(&sampler, start);
            sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_GREATER;
        } else {
            sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        }
        dev->CreateSampler(&sampler, {start.ptr + step});

        if (!buffer(sizeof(Entry) * kBuckets, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                    D3D12_RESOURCE_STATE_GENERIC_READ, sampler_table) ||
            !buffer(4, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COPY_DEST, sampler_misses) ||
            !buffer(4, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                    D3D12_RESOURCE_STATE_COPY_DEST, sampler_readback)) return false;
        std::vector<Entry> table(kBuckets);
        auto insert = [&](const uint32_t (&words)[4], uint32_t slot) {
            uint32_t first = bucket(words);
            for (uint32_t probe = 0; probe < kMaxProbes; probe++) {
                Entry& e = table[(first + probe) & (kBuckets - 1)];
                if (e.slots) continue;
                memcpy(e.words, words, sizeof e.words);
                e.slots = (slot + 1) << (g_compare_samplers ? 16 : 0);
                return true;
            }
            return false;
        };
        // Occupy the second key's first bucket with the first sampler. Clamp modes leave
        // the border colour word unused, so it can vary without changing the host sampler.
        const auto& keys = g_compare_samplers ? kComparisonKeys : kSamplerKeys;
        uint32_t decoy[4];
        memcpy(decoy, keys[0], sizeof decoy);
        while (bucket(decoy) != bucket(keys[1]) && decoy[3] < 0xffffu) decoy[3]++;
        if (bucket(decoy) != bucket(keys[1]) || !insert(decoy, 0) ||
            !insert(keys[0], 0) || (!g_omit_sampler && !insert(keys[1], 1))) {
            fprintf(stderr, "gputest: could not construct the runtime sampler fixture table\n");
            return false;
        }
        void* dst = nullptr;
        const D3D12_RANGE no_read{0, 0};
        hr = sampler_table->Map(0, &no_read, &dst);
        CHECK(hr, "Map (runtime sampler table)");
        memcpy(dst, table.data(), sizeof(Entry) * table.size());
        sampler_table->Unmap(0, nullptr);
        return true;
    }
    bool wait() {
        HRESULT hr = queue->Signal(fence.Get(), ++fence_value);
        CHECK(hr, "Signal");
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(fence_value, e);
        WaitForSingleObject(e, 20000);
        CloseHandle(e);
        return fence->GetCompletedValue() >= fence_value;
    }
    bool init(bool radeon_reference = false) {
        ComPtr<IDXGIFactory6> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        CHECK(hr, "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 ad{};
        if (radeon_reference) {
            for (UINT i = 0;; ++i) {
                hr = factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf());
                CHECK(hr, "enumerate Radeon 1002:13c0 for packing thresholds");
                adapter->GetDesc1(&ad);
                if (ad.VendorId == 0x1002 && ad.DeviceId == 0x13c0) break;
            }
        } else {
            hr = factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
            CHECK(hr, "EnumAdapterByGpuPreference");
            adapter->GetDesc1(&ad);
        }
        if (g_require_single_wave_target) {
            LARGE_INTEGER umd{};
            if (FAILED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)) ||
                !xs::single_wave_adapter(ad.VendorId, ad.DeviceId, uint64_t(umd.QuadPart))) {
                fprintf(stderr, "gputest: paired loop fixture requires the probed adapter and UMD\n");
                return false;
            }
        }
        hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
        CHECK(hr, "D3D12CreateDevice");
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1{};
        dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof o1);
        printf("gputest: adapter \"%ls\", wave lanes %u..%u\n", ad.Description, o1.WaveLaneCountMin, o1.WaveLaneCountMax);
        if (g_tex64) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS9 o9{};
            if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &o9, sizeof o9)) || !o9.AtomicInt64OnTypedResourceSupported) {
                fprintf(stderr, "gputest: --tex2d64 needs AtomicInt64OnTypedResourceSupported\n");
                return false;
            }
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

        const UINT bytes = kElems * 4;
        if (g_width_views) {
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
            d.Width = 69;
            d.Height = d.DepthOrArraySize = d.SampleDesc.Count = 1;
            d.MipLevels = 3;
            d.Format = DXGI_FORMAT_R32_UINT;
            hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&width_texture));
            CHECK(hr, "CreateCommittedResource (1D width fixture)");
        }
        const UINT up_size = g_cube_t1 ? kSampleUp + cube_sub_offset(6 * kCubeLevels)
                           : g_gather_levels ? kSampleUp + gl_offset(kGLLevels)
                           : g_runtime_samplers ? kMissUp + 4 : (g_sample_t1 || g_tex_t1 ? kSampleUp : kTexUp) + bytes;
        if (!buffer(up_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, upload))
            return false;
        if (!buffer(1024, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, cb)) return false;
        for (int i = 0; i < 2; i++) {
            if (i == 1 && (g_sample_t1 || g_cube_t1 || g_tex_t1)) {
                D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width = 64, d.Height = 64, d.DepthOrArraySize = 1, d.MipLevels = 1;
                if (g_cube_t1) d.Width = d.Height = kCubeSize, d.DepthOrArraySize = 6, d.MipLevels = kCubeLevels;
                d.Format = g_tex_t1 ? g_tex_t1 : DXGI_FORMAT_R32_FLOAT, d.SampleDesc.Count = 1;
                if (g_gather_levels) d.Width = kGLWidth, d.Height = kGLHeight, d.MipLevels = kGLLevels, d.Format = g_gather_levels;
                if (depth_plane_t1()) {
                    d.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
                    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
                }
                hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                    depth_plane_t1() ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&in[i]));
                CHECK(hr, "CreateCommittedResource (sample input)");
                if (depth_plane_t1()) {
                    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
                    CHECK(dev->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&dsv_heap)), "CreateDescriptorHeap (depth plane)");
                    D3D12_DEPTH_STENCIL_VIEW_DESC view{};
                    view.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
                    view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                    dev->CreateDepthStencilView(in[i].Get(), &view, dsv_heap->GetCPUDescriptorHandleForHeapStart());
                }
            } else if (!buffer(bytes + (g_view_offset ? 256 : 0), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, in[i])) {
                return false;
            }
            if (i == 1 && g_tex_u1) {
                D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                D3D12_RESOURCE_DESC d{};
                d.Dimension = g_tex1d ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : g_tex3d ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width = tex_width(), d.Height = tex_height(), d.DepthOrArraySize = (UINT16)tex_depth(), d.MipLevels = 1;
                d.Format = tex_format(), d.SampleDesc.Count = 1, d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out[i]));
                CHECK(hr, "CreateCommittedResource (texture)");
            } else if (!buffer(bytes + (g_view_offset ? 256 : 0), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_COPY_DEST, out[i])) {
                return false;
            }
            if (!buffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, readback[i]))
                return false;
        }
        return !g_runtime_samplers || sampler_lookup_resources();
    }

    const D3D12_ROOT_SIGNATURE_DESC1& title_desc() const {
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
        title->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v);
        return v->Desc_1_1;
    }
    // The format of the view the bench binds at table entry `entry` of root parameter `param` (translator 104 class bits):
    // the title's range that holds the entry gives the register; DXGI_FORMAT_UNKNOWN reads as an integer view.
    static DXGI_FORMAT bound_format(const D3D12_ROOT_SIGNATURE_DESC1& t, uint32_t param, uint32_t entry, bool uav) {
        if (param >= t.NumParameters || t.pParameters[param].ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
            return DXGI_FORMAT_UNKNOWN;
        const auto& table = t.pParameters[param].DescriptorTable;
        UINT running = 0;
        for (UINT k = 0; k < table.NumDescriptorRanges; ++k) {
            const auto& r = table.pDescriptorRanges[k];
            const UINT start = r.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? running
                                                                                                         : r.OffsetInDescriptorsFromTableStart;
            running = start + r.NumDescriptors;
            if (entry < start || entry - start >= r.NumDescriptors) continue;
            const UINT reg = r.BaseShaderRegister + (entry - start);
            if (uav && r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
                if (reg < 2 && g_typed_uav[reg] != DXGI_FORMAT_UNKNOWN) return g_typed_uav[reg];
                if (reg == 1 && g_tex_u1) return tex_format();
            } else if (!uav && r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
                if ((int)reg == g_typed_reg) return g_typed_fmt;
                if (reg == 1 && g_tex_t1) return g_tex_t1;
                if (reg == 1 && g_sample_t1) return DXGI_FORMAT_R32_FLOAT;
            }
            return DXGI_FORMAT_UNKNOWN;
        }
        return DXGI_FORMAT_UNKNOWN;
    }

    ID3D12Resource* bench(D3D12_DESCRIPTOR_RANGE_TYPE type, UINT reg) {
        if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) return reg == 0 ? cb.Get() : nullptr;
        if (type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && g_gather_levels && reg >= 2 && reg < 2 + kGLLevels) return in[1].Get();
        if (type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) return reg < 2 ? in[reg].Get() : nullptr;
        if (type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) return reg < 2 ? out[reg].Get() : nullptr;
        return nullptr;
    }
    // Whether the translation's view of t<reg> / u<reg> is a dword view (a buffer, not typed), and where its data starts
    // for run `which` (--view-offset: the translation's only).
    static bool dword_srv(UINT reg) {
        return reg < 2 && !g_width_views && !(reg == 1 && (g_cube_t1 || g_sample_t1 || g_tex_t1)) && (int)reg != g_typed_reg;
    }
    static bool dword_uav(UINT reg) { return reg < 2 && !(reg == 1 && g_tex_u1) && g_typed_uav[reg] == DXGI_FORMAT_UNKNOWN; }
    static UINT shift(int which, bool uav, UINT reg) {
        return which == 0 && (uav ? dword_uav(reg) : dword_srv(reg)) ? g_view_offset : 0;
    }
    // A root SRV/UAV argument (the device takes any 4-byte address since 118, gate S4). The control (--views old) leaves
    // it at the buffer's start, not where the data is (a null root view cannot be bound): it must fail too.
    static UINT root_shift(int which, bool uav, UINT reg) { return g_views_old ? 0 : shift(which, uav, reg); }
    // The translation's view (translator 118): a dword view by the device's span rule (stride 4, any 4-byte start), or
    // with --views old a null one where the rule before 118 had none (a start off 16 bytes). Count 0 = null.
    static xs::DwordView dword_view_at(uint64_t start, uint64_t bytes_, uint64_t host, bool structured) {
        xs::DwordView v;
        if (xs::dword_span(start, bytes_, host, structured, &v) != xs::DwordSpan::Ok || (g_views_old && (start & 15))) v = {};
        return v;
    }

    // Both root signatures from the reference shader's embedded one, and the descriptor heap its tables need.
    bool signatures(const std::vector<uint8_t>& reference) {
        HRESULT hr = D3D12CreateVersionedRootSignatureDeserializer(reference.data(), reference.size(), IID_PPV_ARGS(&title));
        CHECK(hr, "reading the root signature of the reference shader (it needs a [RootSignature] attribute)");
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
        hr = title->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v);
        CHECK(hr, "GetRootSignatureDescAtVersion");
        const D3D12_ROOT_SIGNATURE_DESC1& t = v->Desc_1_1;
        hr = dev->CreateRootSignature(0, reference.data(), reference.size(), IID_PPV_ARGS(&rs[1]));
        CHECK(hr, "CreateRootSignature (title)");
        xs::HostRootSignature host;
        xs::derive_host_root_signature(t, host);
        if (g_runtime_samplers) {
            using namespace xs::runtime_sampler;
            D3D12_ROOT_PARAMETER1 param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            param.Descriptor = {0, kSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC};
            param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            host.params.push_back(param);
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            param.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
            host.params.push_back(param);
            host.desc.Desc_1_1.pParameters = host.params.data();
            host.desc.Desc_1_1.NumParameters = (UINT)host.params.size();
            host.desc.Desc_1_1.Flags |= D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
        }
        if (g_sampler_source) {
            FILE* source = nullptr;
            if (fopen_s(&source, g_sampler_source, "r")) return false;
            char line[512];
            while (fgets(line, sizeof line, source)) {
                UINT reg = 0, space = 0;
                uint32_t words[4];
                if (sscanf_s(line, "SamplerState %*s : register(s%u, space%u); // static sampler, hardware words %x %x %x %x",
                             &reg, &space, &words[0], &words[1], &words[2], &words[3]) == 6 &&
                    space == xs::kHostImmediateSamplerSpace)
                    host.samplers.push_back(xs::static_sampler_from_words(words, reg, false));
            }
            fclose(source);
            host.desc.Desc_1_1.NumStaticSamplers = (UINT)host.samplers.size();
            host.desc.Desc_1_1.pStaticSamplers = host.samplers.data();
        }
        if (g_global) global_param = xs::append_global_window(host);
        if (g_root_far && !xs::append_root_far(host, far_param)) {
            fprintf(stderr, "gputest: --root-far: no root dwords left for the far parameter\n");
            return false;
        }
        if (g_tex_t1 || (g_tex_u1 && !g_tex1d && !g_tex3d && !g_texarr) ||
            g_classes_hlsl.find("xl_channel_class") != std::string::npos) {
            xs::add_uint_twins(host);
            class_param = xs::append_channel_class(host);
            if (class_param == 0xff) {
                fprintf(stderr, "gputest: no root dword left for the channel-class constant\n");
                return false;
            }
        }
        ComPtr<ID3DBlob> blob, err;
        hr = D3D12SerializeVersionedRootSignature(&host.desc, &blob, &err);
        if (FAILED(hr) && err) fprintf(stderr, "gputest: %s\n", (const char*)err->GetBufferPointer());
        CHECK(hr, "D3D12SerializeVersionedRootSignature (derived)");
        hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs[0]));
        CHECK(hr, "CreateRootSignature (derived)");
        // descriptor heap: the tables one after the other, each laid out as the title's ranges say
        UINT total = 0;
        table_base.assign(t.NumParameters, 0);
        for (UINT i = 0; i < t.NumParameters; i++) {
            table_base[i] = total;
            total += host.table_size[i];
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, g_global ? total + 5 : (total ? total : 1u), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        ComPtr<ID3D12DescriptorHeap> stage[2];  // written here (CPU-only), then copied into the shader-visible heaps
        for (int w = 0; w < 2; w++) {
            hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap[w]));
            CHECK(hr, "CreateDescriptorHeap");
            D3D12_DESCRIPTOR_HEAP_DESC sd = hd;
            sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            hr = dev->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&stage[w]));
            CHECK(hr, "CreateDescriptorHeap (staging)");
        }
        UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for (UINT i = 0; i < t.NumParameters; i++) {
            if (t.pParameters[i].ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
            auto& tab = t.pParameters[i].DescriptorTable;
            for (UINT r = 0; r < tab.NumDescriptorRanges; r++) {
                const D3D12_DESCRIPTOR_RANGE1& tr = tab.pDescriptorRanges[r];
                UINT offset = host.ranges[i][r].OffsetInDescriptorsFromTableStart;  // resolved by the derivation
                for (UINT k = 0; k < tr.NumDescriptors && tr.NumDescriptors != UINT_MAX; k++) {
                    ID3D12Resource* res = bench(tr.RangeType, tr.BaseShaderRegister + k);
                    if (!res) {
                        fprintf(stderr, "gputest: the bench has no resource for range type %d register %u\n", tr.RangeType, tr.BaseShaderRegister + k);
                        return false;
                    }
                    for (int w = 0; w < 2; w++) {  // w 0: the translation's views, 1: the reference's
                        D3D12_CPU_DESCRIPTOR_HANDLE h = stage[w]->GetCPUDescriptorHandleForHeapStart();
                        h.ptr += (SIZE_T)(table_base[i] + offset + k) * step;
                        const UINT reg = tr.BaseShaderRegister + k;
                        if (tr.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && w == 1) {
                            D3D12_CONSTANT_BUFFER_VIEW_DESC d{res->GetGPUVirtualAddress(), 256};
                            dev->CreateConstantBufferView(&d, h);
                        } else if (tr.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
                            // the same 256 bytes at 256 + --cboff, as a dword view (what the device module writes for a
                            // CBV since translator 118: stride 4 at the view's byte; xs_device.cpp cbv_view)
                            const xs::DwordView v = dword_view_at(256 + g_cboff, 256, 1024, false);
                            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
                            d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                            d.Format = DXGI_FORMAT_UNKNOWN, d.Buffer.StructureByteStride = 4;
                            d.Buffer.FirstElement = v.first, d.Buffer.NumElements = v.count;
                            dev->CreateShaderResourceView(v.count ? res : nullptr, &d, h);
                        } else if (tr.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
                            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
                            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                            if (g_width_views) {
                                d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
                                d.Format = DXGI_FORMAT_R32_UINT;
                                d.Texture1D.MostDetailedMip = reg ? 2 : 0;
                                d.Texture1D.MipLevels = 1;
                                dev->CreateShaderResourceView(reg ? width_texture.Get() : nullptr, &d, h);
                                continue;
                            }
                            if (reg == 1 && g_cube_t1) {
                                d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                                d.Format = DXGI_FORMAT_R32_FLOAT;
                                d.TextureCube.MipLevels = kCubeLevels;
                                dev->CreateShaderResourceView(res, &d, h);
                                continue;
                            }
                            if (g_gather_levels && reg >= 1 && reg < 2 + kGLLevels) {
                                d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                                d.Format = g_gather_levels;
                                d.Texture2D.MostDetailedMip = reg == 1 ? 0 : reg - 2;
                                d.Texture2D.MipLevels = reg == 1 ? kGLLevels : 1;
                                dev->CreateShaderResourceView(res, &d, h);
                                continue;
                            }
                            if (reg == 1 && (g_sample_t1 || g_tex_t1)) {
                                d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                                d.Format = g_tex_t1 ? g_tex_t1 : DXGI_FORMAT_R32_FLOAT;
                                d.Texture2D.MipLevels = 1;
                                dev->CreateShaderResourceView(res, &d, h);
                                continue;
                            }
                            d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                            d.Buffer.NumElements = kElems, d.Buffer.StructureByteStride = 4;
                            if ((int)reg == g_stride_reg) d.Buffer.NumElements = kElems * 4 / g_stride, d.Buffer.StructureByteStride = g_stride;
                            if ((int)reg == g_typed_reg) d.Format = g_typed_fmt, d.Buffer.StructureByteStride = 0;
                            else if (w == 0) {
                                // the translation's: a dword view of the same bytes (translator 118), at --view-offset
                                const xs::DwordView v = dword_view_at(g_view_offset, uint64_t(kElems) * 4, res->GetDesc().Width,
                                                                      (int)reg == g_stride_reg);
                                d.Format = DXGI_FORMAT_UNKNOWN, d.Buffer.StructureByteStride = 4;
                                d.Buffer.FirstElement = v.first, d.Buffer.NumElements = v.count;
                                if (!v.count) res = nullptr;
                            } else if (reg < 2 && g_raw[0][reg])
                                d.Format = DXGI_FORMAT_R32_TYPELESS, d.Buffer.NumElements = d.Buffer.NumElements * d.Buffer.StructureByteStride / 4,
                                d.Buffer.StructureByteStride = 0, d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                            dev->CreateShaderResourceView(res, &d, h);
                            res = bench(tr.RangeType, reg);
                        } else if (reg == 1 && g_tex_u1) {
                            D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
                            d.ViewDimension = g_tex1d ? D3D12_UAV_DIMENSION_TEXTURE1D : g_tex3d ? D3D12_UAV_DIMENSION_TEXTURE3D
                                            : g_texarr ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY : D3D12_UAV_DIMENSION_TEXTURE2D;
                            d.Format = tex_format();
                            if (g_tex3d) d.Texture3D.WSize = tex_depth();
                            if (g_texarr) d.Texture2DArray.ArraySize = tex_depth();
                            dev->CreateUnorderedAccessView(res, nullptr, &d, h);
                        } else {
                            D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
                            d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                            d.Buffer.NumElements = kElems, d.Buffer.StructureByteStride = 4;
                            if (g_typed_uav[reg] != DXGI_FORMAT_UNKNOWN) {
                                d.Format = g_typed_uav[reg], d.Buffer.StructureByteStride = 0;
                                d.Buffer.NumElements = kElems * sizeof(uint32_t) / typed_uav_bytes(d.Format);
                            } else if (w == 0) {
                                // the translation's: a dword view (translator 118), at --view-offset
                                const xs::DwordView v = dword_view_at(g_view_offset, uint64_t(kElems) * 4, res->GetDesc().Width, false);
                                d.Format = DXGI_FORMAT_UNKNOWN, d.Buffer.StructureByteStride = 4;
                                d.Buffer.FirstElement = v.first, d.Buffer.NumElements = v.count ? v.count : 1;
                                if (!v.count) res = nullptr;
                            } else if (g_raw[1][reg])
                                d.Format = DXGI_FORMAT_R32_TYPELESS, d.Buffer.StructureByteStride = 0, d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                            dev->CreateUnorderedAccessView(res, nullptr, &d, h);
                            res = bench(tr.RangeType, reg);
                        }
                    }
                }
            }
        }
        for (int w = 0; w < 2; w++)
            dev->CopyDescriptorsSimple(total ? total : 1, heap[w]->GetCPUDescriptorHandleForHeapStart(), stage[w]->GetCPUDescriptorHandleForHeapStart(),
                                       D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (g_global) {
            // Split the synthetic VA at 4 GiB. The second raw view starts at
            // physical byte 16 so copying a guest offset into it twice fails.
            std::vector<uint32_t> rows = {g_directory_rows,0,0,0,
                uint32_t(kGlobalBase), uint32_t(kGlobalBase>>32),16,0x80000000,0,0,
                0,2,kGlobalBytes-16,0x80000001,0,0};
            for (unsigned i=2; i<g_directory_rows; ++i)
                rows.insert(rows.end(),{i*65536u,2,4,0x80000000u,0,0});
            if (g_root_far) {
                const uint64_t page = kFarTitle + kFarRoom, half = page + 0x8000, bound = kFarTitle + 0xfffffff0ull;
                rows = {4, 0, 0, 0,
                        uint32_t(kFarTitle), uint32_t(kFarTitle >> 32), kFarRoom, 0x80000000u, kFarA, 0,
                        uint32_t(page), uint32_t(page >> 32), 0x8000, 0x80000001u, 0, 0,
                        uint32_t(half), uint32_t(half >> 32), 0x8000, 0x80000000u, kFarB, 0,
                        uint32_t(bound), uint32_t(bound >> 32), 32, 0x80000000u, kFarBound, 0};
                // buffer A: the run, then foreign bytes; home 1 and kFarB: the page's two halves; the bound row's bytes
                D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE, D3D12_MEMORY_POOL_L0};
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = kFarBytes, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1;
                d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&far_buffer));
                CHECK(hr, "CreateCommittedResource (root far)");
                uint32_t* words = nullptr;
                hr = far_buffer->Map(0, nullptr, (void**)&words);
                CHECK(hr, "map root far buffer");
                std::vector<uint32_t> init(kFarBytes / 4);
                for (UINT i = 0; i < kFarBytes / 4; i++) init[i] = 0xf0f00000u | i;   // foreign
                for (UINT k = 0; k < kFarRoom / 4; k++) init[kFarA / 4 + k] = far_pattern(k);
                for (UINT k = 0; k < 0x8000 / 4; k++) {
                    init[kFarHome1 / 4 + k] = far_pattern(kFarRoom / 4 + k);
                    init[kFarB / 4 + k] = far_pattern((kFarRoom + 0x8000) / 4 + k);
                }
                for (UINT k = 0; k < 8; k++) init[kFarBound / 4 + k] = 0xb0d00000u | k;
                memcpy(words, init.data(), kFarBytes);
                far_buffer->Unmap(0, nullptr);
            }
            const size_t metadata_bytes=rows.size()*sizeof(uint32_t);
            if (!buffer(256+metadata_bytes,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_GENERIC_READ,global_directory)) return false;
            void* ptr = nullptr;
            hr = global_directory->Map(0,nullptr,&ptr);
            CHECK(hr, "map address directory");
            const uint32_t bounds[] = {uint32_t(kGlobalBase), uint32_t(kGlobalBase>>32), g_directory || g_root_far ? 0u : kGlobalBytes};
            memcpy(ptr, bounds, sizeof bounds);
            memcpy((char*)ptr+256, rows.data(), metadata_bytes);
            global_directory->Unmap(0,nullptr);
            auto cpu = heap[0]->GetCPUDescriptorHandleForHeapStart();
            cpu.ptr += SIZE_T(total) * step;
            global_table = heap[0]->GetGPUDescriptorHandleForHeapStart();
            global_table.ptr += UINT64(total) * step;
            D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
            raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
            raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW; raw.Buffer.NumElements = kElems;
            dev->CreateUnorderedAccessView(out[1].Get(),nullptr,&raw,cpu);
            cpu.ptr += step;
            D3D12_SHADER_RESOURCE_VIEW_DESC dir{};
            dir.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; dir.Format = DXGI_FORMAT_R32_TYPELESS;
            dir.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            dir.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW; dir.Buffer.NumElements = UINT(rows.size());
            dir.Buffer.FirstElement = 64;
            dev->CreateShaderResourceView(global_directory.Get(),&dir,cpu);
            cpu.ptr += step;
            D3D12_CONSTANT_BUFFER_VIEW_DESC cbounds{global_directory->GetGPUVirtualAddress(),256};
            dev->CreateConstantBufferView(&cbounds,cpu);
            cpu.ptr += step;
            if (g_root_far) {   // homes 0 and 1: the root far buffer, home 1 from kFarHome1
                raw.Buffer.NumElements = kFarBytes / 4;
                dev->CreateUnorderedAccessView(far_buffer.Get(),nullptr,&raw,cpu);
                cpu.ptr += step; raw.Buffer.FirstElement = kFarHome1 / 4; raw.Buffer.NumElements = (kFarBytes - kFarHome1) / 4;
                dev->CreateUnorderedAccessView(far_buffer.Get(),nullptr,&raw,cpu);
            } else {
            dev->CreateUnorderedAccessView(out[1].Get(),nullptr,&raw,cpu);
            cpu.ptr += step; raw.Buffer.FirstElement = 4; raw.Buffer.NumElements -= 4;
            dev->CreateUnorderedAccessView(out[1].Get(),nullptr,&raw,cpu);
            }
        }
        return true;
    }

    // The title's root arguments: the same calls whichever of the two signatures is bound.
    bool arguments(int which) {
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
        title->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v);
        const D3D12_ROOT_SIGNATURE_DESC1& t = v->Desc_1_1;
        UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for (UINT i = 0; i < t.NumParameters; i++) {
            const D3D12_ROOT_PARAMETER1& p = t.pParameters[i];
            ID3D12Resource* res = nullptr;
            switch (p.ParameterType) {
                case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
                    D3D12_GPU_DESCRIPTOR_HANDLE h = heap[which]->GetGPUDescriptorHandleForHeapStart();
                    h.ptr += (UINT64)table_base[i] * step;
                    list->SetComputeRootDescriptorTable(i, h);
                    break;
                }
                case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                    for (UINT k = 0; k < p.Constants.Num32BitValues; k++) {
                        const UINT constants[] = {(UINT)kGlobalBase, (UINT)(kGlobalBase >> 32), 0, 0};
                        list->SetComputeRoot32BitConstant(i, g_global && k < 4 ? constants[k] : 0x1000 + k, k);
                    }
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_CBV:
                    if (!(res = bench(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, p.Descriptor.ShaderRegister))) return false;
                    list->SetComputeRootConstantBufferView(i, res->GetGPUVirtualAddress());
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_SRV:
                    if (g_root_far && which == 0 && i < 64 && far_param[i] != 0xff) {
                        // the translation's routed view: buffer A at the run, and the title address with the room
                        const UINT far_args[3] = {UINT(kFarTitle), UINT(kFarTitle >> 32), kFarRoom};
                        list->SetComputeRootShaderResourceView(i, far_buffer->GetGPUVirtualAddress() + kFarA);
                        list->SetComputeRoot32BitConstants(far_param[i], 3, far_args, 0);
                        break;
                    }
                    if (!(res = bench(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, p.Descriptor.ShaderRegister))) return false;
                    list->SetComputeRootShaderResourceView(i, res->GetGPUVirtualAddress() + root_shift(which, false, p.Descriptor.ShaderRegister));
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_UAV:
                    if (!(res = bench(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, p.Descriptor.ShaderRegister))) return false;
                    list->SetComputeRootUnorderedAccessView(i, res->GetGPUVirtualAddress() + root_shift(which, true, p.Descriptor.ShaderRegister));
                    break;
            }
        }
        if (class_param != 0xff && which == 0) {
            const auto format = g_tex_t1 ? g_tex_t1 : tex_format();
            uint32_t value = float_channels(format) ? ~0u : 0u;
            if (!g_class_bits.empty()) {
                // translator 104: each bit from the format bound at its view (the title's register of that table entry)
                value = 0;
                for (const auto& b : g_class_bits) {
                    const DXGI_FORMAT f = bound_format(title_desc(), b.param, b.entry, b.uav);
                    if (float_channels(f)) value |= 1u << b.bit;
                }
            }
            list->SetComputeRoot32BitConstant(class_param, value, 0);
        }
        if (g_runtime_samplers && which == 0) {
            list->SetComputeRootShaderResourceView(t.NumParameters, sampler_table->GetGPUVirtualAddress());
            list->SetComputeRootUnorderedAccessView(t.NumParameters + 1, sampler_misses->GetGPUVirtualAddress());
        }
        return true;
    }

    // Runs one shader over fresh inputs; results[i] gets the contents of u<i>.
    bool run(int which, const std::vector<uint8_t>& dxil, const UINT dispatch[3], std::vector<uint32_t> results[2]) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs[which].Get();
        pd.CS = {dxil.data(), dxil.size()};
        ComPtr<ID3D12PipelineState> pso;
        HRESULT hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
        CHECK(hr, "CreateComputePipelineState");

        const UINT bytes = kElems * 4;
        uint8_t* up = nullptr;
        hr = upload->Map(0, nullptr, (void**)&up);
        CHECK(hr, "Map");
        struct Consts {
            uint32_t bias;
            float scale;
            uint32_t limit, width;
            uint32_t more[12];
        } c{};
        c.bias = 1234567, c.scale = 0.37f, c.limit = 1000, c.width = dispatch[0] * 8;
        for (int i = 0; i < 12; i++) c.more[i] = 0x9e3779b9u * (i + 1);
        memcpy(up, &c, sizeof c);
        if (g_runtime_samplers) {
            memcpy(up, g_compare_samplers ? kComparisonKeys : kSamplerKeys, sizeof kSamplerKeys);
            memset(up + kMissUp, 0, 4);
        }
        uint32_t* a = (uint32_t*)(up + 256);
        uint32_t x = 0x12345678;
        for (UINT i = 0; i < kElems; i++) {
            x = x * 1664525u + 1013904223u;
            // values on both sides of `limit`, small ones, and now and then a huge one
            a[i] = i % 7 == 0 ? (x >> 28) : i % 61 == 0 ? x : (x >> 20) % 2048;
            a[kElems + i] = x ^ (x >> 15);
            a[2 * kElems + i] = g_global ? (0x8183f71du ^ (i * 2654435761u)) : 0xdeadbeef;  // what an output holds before the shader runs
            // (the 16-bit 3D / array textures start with random halves, so that d16 loads read something)
            ((uint32_t*)(up + kTexUp))[i] = (g_tex3d || g_texarr) ? x * 0x9e3779b9u : 0xdeadbeef;
            if (g_sample_t1) ((float*)(up + kSampleUp))[i] = (float)((x >> 24) & 0x7f) / 128.0f;
            // random bits, a zero channel now and then (the title tests such texels against 0), no NaN for float views
            if (g_tex_t1) {
                uint32_t t = x * 0x9e3779b9u ^ (x >> 7);
                if (i % 5 == 0) t &= 0xffffff00u;
                if (i % 11 == 0) t = 0;
                if ((g_tex_t1 == DXGI_FORMAT_R32_FLOAT || g_tex_t1 == DXGI_FORMAT_R32_UINT) &&
                    (t & 0x7f800000u) == 0x7f800000u) t &= 0xbfffffffu;
                ((uint32_t*)(up + kSampleUp))[i] = t;
            }
        }
        if (g_min_waterfall_input) {
            for(unsigned r=0;r<8;++r) {
                const float v=float(r+1)/8.0f+(r==7?0.25f:0.0f);
                memcpy(a+12*r,&v,sizeof v);
            }
            for(unsigned lane=0;lane<64;++lane) for(unsigned item=0;item<4;++item)
                a[256+lane*4+item]=(lane+item*3)%9==0?0xffffffffu:(lane*5+item*3)&7u;
        }
        if (g_gather_levels) {  // random bits per level; float formats without NaN (a gather may change a NaN's bits)
            uint32_t x = 0x2545f491u;
            for (UINT l = 0; l < kGLLevels; l++) {
                const UINT w = gl_dim(kGLWidth, l), h = gl_dim(kGLHeight, l), bpt = gl_bytes_per_texel();
                for (UINT r = 0; r < h; r++)
                    for (UINT c = 0; c < w * bpt; c += 4) {
                        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
                        uint32_t t = x;
                        if (g_gather_levels == DXGI_FORMAT_R32_UINT) t = l << 28 | r << 14 | c / 4;  // (R32_UINT: the texel's address)
                        if (g_gather_levels == DXGI_FORMAT_R32_FLOAT) {
                            if ((t & 0x7f800000u) == 0x7f800000u && (t & 0x7fffffu)) t &= 0xbfffffffu;
                            if ((c / 4 + r) % 23 == 0 || (t & 0x7f800000u) == 0) t &= 0x80000000u;   // +-0, no denormals (the host's Gather flushes them, Load does not)
                        } else if (g_gather_levels == DXGI_FORMAT_R16G16_FLOAT || g_gather_levels == DXGI_FORMAT_R16_FLOAT) {
                            if ((t & 0x7c00u) == 0x7c00u && (t & 0x3ffu)) t &= 0xffffbfffu;
                            if ((t & 0x7c000000u) == 0x7c000000u && (t & 0x3ff0000u)) t &= 0xbfffffffu;
                        }
                        memcpy(up + kSampleUp + gl_offset(l) + r * gl_pitch(l) + c, &t, 4);
                    }
            }
        }
        if (g_cube_t1) {  // texel (x, y) of face f, level l: f + l / 8 + a random 1/1024 step, so a wrong face or level shows
            uint32_t x = 0x9e3779b9u;
            for (UINT sub = 0; sub < 6 * kCubeLevels; sub++) {
                const UINT f = sub / kCubeLevels, l = sub % kCubeLevels, n = kCubeSize >> l;
                for (UINT r = 0; r < n; r++)
                    for (UINT c = 0; c < n; c++) {
                        x = x * 1664525u + 1013904223u;
                        ((float*)(up + kSampleUp + cube_sub_offset(sub) + r * 256))[c] = (float)f + (float)l / 8.0f + (float)(x >> 25) / 1024.0f;
                    }
            }
        }
        if (g_same)  // every 8-bit value in the low bytes of the first 64 elements, then random bits
            for (UINT i = 0; i < kElems; i++) a[i] = a[kElems + i] = i < 64 ? (i * 4) * 0x01010101u + 0x03020100u : a[kElems + i];
        upload->Unmap(0, nullptr);

        alloc->Reset();
        list->Reset(alloc.Get(), pso.Get());
        list->CopyBufferRegion(cb.Get(), 0, upload.Get(), 0, 256);
        list->CopyBufferRegion(cb.Get(), 256 + g_cboff, upload.Get(), 0, 256);  // the translation's raw view of the constants
        for (int i = 0; i < 2; i++) {
            if (i == 1 && depth_plane_t1()) {
                list->ClearDepthStencilView(dsv_heap->GetCPUDescriptorHandleForHeapStart(),
                                            D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.625f, 71, 0, nullptr);
            } else if (i == 1 && g_cube_t1) {
                for (UINT sub = 0; sub < 6 * kCubeLevels; sub++) {
                    D3D12_TEXTURE_COPY_LOCATION dst{in[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                    D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                    dst.SubresourceIndex = sub;
                    const UINT n = kCubeSize >> (sub % kCubeLevels);
                    src.PlacedFootprint = {kSampleUp + cube_sub_offset(sub), {DXGI_FORMAT_R32_FLOAT, n, n, 1, 256}};
                    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                }
            } else if (i == 1 && g_gather_levels) {
                for (UINT l = 0; l < kGLLevels; l++) {
                    D3D12_TEXTURE_COPY_LOCATION dst{in[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                    D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                    dst.SubresourceIndex = l;
                    src.PlacedFootprint = {kSampleUp + gl_offset(l), {g_gather_levels, gl_dim(kGLWidth, l), gl_dim(kGLHeight, l), 1, gl_pitch(l)}};
                    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                }
            } else if (i == 1 && (g_sample_t1 || g_tex_t1)) {
                D3D12_TEXTURE_COPY_LOCATION dst{in[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                src.PlacedFootprint = {kSampleUp, {g_tex_t1 ? g_tex_t1 : DXGI_FORMAT_R32_FLOAT, 64, 64, 1, 256}};
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            } else {
                list->CopyBufferRegion(in[i].Get(), shift(which, false, i), upload.Get(), 256 + i * bytes, bytes);
            }
            if (i == 1 && g_tex_u1) {
                D3D12_TEXTURE_COPY_LOCATION dst{out[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                const UINT slices = g_texarr ? tex_depth() : 1, depth = g_texarr ? 1 : tex_depth();
                for (UINT k = 0; k < slices; k++) {
                    dst.SubresourceIndex = k;
                    src.PlacedFootprint = {kTexUp + k * tex_pitch() * tex_height(), {tex_format(), tex_width(), tex_height(), depth, tex_pitch()}};
                    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                }
            } else {
                list->CopyBufferRegion(out[i].Get(), shift(which, true, i), upload.Get(), 256 + 2 * bytes, bytes);
            }
        }
        D3D12_RESOURCE_BARRIER b[5]{};
        ID3D12Resource* rsrc[5] = {cb.Get(), in[0].Get(), in[1].Get(), out[0].Get(), out[1].Get()};
        for (int i = 0; i < 5; i++) {
            b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[i].Transition.pResource = rsrc[i];
            b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b[i].Transition.StateBefore = i == 2 && depth_plane_t1() ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_COPY_DEST;
            b[i].Transition.StateAfter = i == 0   ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                         : i < 3  ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                                  : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        list->ResourceBarrier(5, b);
        const bool bind_lookup = g_runtime_samplers && which == 0;
        D3D12_RESOURCE_BARRIER miss_barrier{};
        if (bind_lookup) {
            list->CopyBufferRegion(sampler_misses.Get(), 0, upload.Get(), kMissUp, 4);
            miss_barrier.Transition = {sampler_misses.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            list->ResourceBarrier(1, &miss_barrier);
        }
        ID3D12DescriptorHeap* heaps[] = {heap[which].Get(), sampler_heap.Get()};
        list->SetDescriptorHeaps(bind_lookup ? 2 : 1, heaps);
        list->SetComputeRootSignature(rs[which].Get());
        if (!arguments(which)) {
            fprintf(stderr, "gputest: the bench has no resource for a root descriptor of this signature\n");
            return false;
        }
        if (g_global && which == 0) {
            if (global_param == 0xff) return false;
            list->SetComputeRootDescriptorTable(global_param, global_table);
        }
        ComPtr<ID3D12QueryHeap> times;
        ComPtr<ID3D12Resource> ticks;
        constexpr UINT samples=17;
        if (g_time_loads) {
            D3D12_QUERY_HEAP_DESC query{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,samples+1,0};
            hr=dev->CreateQueryHeap(&query,IID_PPV_ARGS(&times));
            CHECK(hr,"timestamp heap");
            if (!buffer(8*(samples+1),D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COPY_DEST,ticks)) return false;
            list->Dispatch(dispatch[0],dispatch[1],dispatch[2]);
            D3D12_RESOURCE_BARRIER order{};
            order.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
            order.UAV.pResource=out[0].Get();
            list->ResourceBarrier(1,&order);
            for (UINT k=0;k<=samples;++k) {
                list->EndQuery(times.Get(),D3D12_QUERY_TYPE_TIMESTAMP,k);
                if (k==samples) break;
                list->Dispatch(dispatch[0],dispatch[1],dispatch[2]);
                list->ResourceBarrier(1,&order);
            }
            list->ResolveQueryData(times.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,samples+1,ticks.Get(),0);
        } else list->Dispatch(dispatch[0], dispatch[1], dispatch[2]);
        if (bind_lookup) {
            miss_barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            miss_barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &miss_barrier);
            list->CopyBufferRegion(sampler_readback.Get(), 0, sampler_misses.Get(), 0, 4);
        }
        for (int i = 0; i < 5; i++) {
            D3D12_RESOURCE_BARRIER t = b[i];
            t.Transition.StateBefore = b[i].Transition.StateAfter;
            t.Transition.StateAfter = i < 3 ? b[i].Transition.StateBefore : D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &t);
        }
        for (int i = 0; i < 2; i++) {
            if (i == 1 && g_tex_u1) {
                D3D12_TEXTURE_COPY_LOCATION dst{readback[i].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src{out[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                const UINT slices = g_texarr ? tex_depth() : 1, depth = g_texarr ? 1 : tex_depth();
                for (UINT k = 0; k < slices; k++) {
                    src.SubresourceIndex = k;
                    dst.PlacedFootprint = {k * tex_pitch() * tex_height(), {tex_format(), tex_width(), tex_height(), depth, tex_pitch()}};
                    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                }
            } else {
                list->CopyBufferRegion(readback[i].Get(), 0, out[i].Get(), shift(which, true, i), bytes);
            }
            D3D12_RESOURCE_BARRIER t = b[3 + i];
            t.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            t.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            list->ResourceBarrier(1, &t);
        }
        hr = list->Close();
        CHECK(hr, "Close");
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (!wait()) {
            fprintf(stderr, "gputest: GPU did not finish (device removed: %#lx)\n", (long)dev->GetDeviceRemovedReason());
            return false;
        }
        if (g_time_loads) {
            UINT64 freq=0, *v=nullptr;
            hr=queue->GetTimestampFrequency(&freq);
            CHECK(hr,"timestamp frequency");
            hr=ticks->Map(0,nullptr,(void**)&v);
            CHECK(hr,"timestamp readback");
            UINT64 intervals[samples];
            for (UINT k=0;k<samples;++k) intervals[k]=v[k+1]-v[k];
            ticks->Unmap(0,nullptr);
            std::sort(intervals,intervals+samples);
            double ns=double(intervals[samples/2])*1e9/double(freq);
            printf("raw cost %s, %u dependent loads, %u dispatches, median %.3f us, %.4f ns/load aggregate\n",
                   which?"direct":g_directory_rows==1024?"1024-row directory":g_directory?"two-row directory":"fast range",dispatch[0]*64*16,samples,ns/1000,ns/(dispatch[0]*64*16));
        }
        if (bind_lookup) {
            UINT* count = nullptr;
            const D3D12_RANGE all{0, 4}, no_write{0, 0};
            hr = sampler_readback->Map(0, &all, (void**)&count);
            CHECK(hr, "Map (runtime sampler misses)");
            const UINT misses = *count;
            sampler_readback->Unmap(0, &no_write);
            printf("gputest: runtime sampler misses %u (expected %u)\n", misses, g_expected_sampler_misses);
            if (misses != g_expected_sampler_misses) return false;
        }
        for (int i = 0; i < 2; i++) {
            uint32_t* p = nullptr;
            D3D12_RANGE r{0, bytes};
            hr = readback[i]->Map(0, &r, (void**)&p);
            CHECK(hr, "Map readback");
            results[i].assign(p, p + kElems);
            readback[i]->Unmap(0, nullptr);
        }
        return true;
    }
};

static int64_t ulp_key(uint32_t bits) {  // floats ordered as integers
    return bits & 0x80000000u ? -(int64_t)(bits & 0x7fffffffu) : (int64_t)bits;
}

// Check format conversion through a real 3D UAV. Each of the eight slices
// repeats the four input depths. The word oracle is independent of the HLSL.
static bool volume_proof(Bench& b, const std::vector<uint8_t>& code, unsigned& wrong, DXGI_FORMAT fmt = DXGI_FORMAT_R16_UNORM) {
    const bool classes = fmt != DXGI_FORMAT_R16_UNORM;
    D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 101, 0},
                                       {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 101, 1},
                                       {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 201, 0},
                                       {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 201, 1}};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].DescriptorTable = {classes ? 4u : 2u, ranges};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, xs::kHostChannelClassSpace, 1};
    D3D12_ROOT_SIGNATURE_DESC rd{classes ? 2u : 1u, params};
    ComPtr<ID3DBlob> blob, error;
    HRESULT hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
    CHECK(hr, "serialize volume root");
    ComPtr<ID3D12RootSignature> root;
    hr = b.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    CHECK(hr, "create volume root");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {code.data(), code.size()};
    ComPtr<ID3D12PipelineState> pipeline;
    hr = b.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pipeline));
    CHECK(hr, "create volume pipeline");
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> views;
    hr = b.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&views));
    CHECK(hr, "volume descriptors");
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 4;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    ComPtr<ID3D12Resource> src, dst;
    hr = b.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&src));
    CHECK(hr, "volume depth inputs");
    auto slot = views->GetCPUDescriptorHandleForHeapStart();
    b.dev->CreateShaderResourceView(src.Get(), nullptr, slot);
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    desc.DepthOrArraySize = 8;
    desc.Format = fmt;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    hr = b.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dst));
    CHECK(hr, "volume output");
    slot.ptr += b.dev->GetDescriptorHandleIncrementSize(hd.Type);
    b.dev->CreateUnorderedAccessView(dst.Get(), nullptr, nullptr, slot);
    uint8_t* mapped = nullptr;
    hr = b.upload->Map(0, nullptr, (void**)&mapped);
    CHECK(hr, "volume upload map");
    uint32_t expected[] = {8192, 16384, 32768, 49151};
    float inputs[4];
    for (unsigned x = 0; x < 4; ++x) {
        inputs[x] = classes ? float(1u << x) / 8.0f : expected[x] / 65535.0f;
        if (fmt == DXGI_FORMAT_R32_UINT) memcpy(&expected[x], &inputs[x], 4);
        if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
            const unsigned rgb = (unsigned)std::nearbyint(inputs[x] * 1023.0f);
            expected[x] = rgb | (rgb << 10) | (rgb << 20);
        }
        if (fmt == DXGI_FORMAT_R11G11B10_FLOAT) {
            const unsigned exponent = 12 + x;
            expected[x] = (exponent << 6) | (exponent << 17) | (exponent << 27);
        }
    }
    memcpy(mapped, inputs, sizeof inputs);
    memset(mapped + 512, 0xa5, 8 * 256);
    b.upload->Unmap(0, nullptr);
    hr = b.alloc->Reset(); CHECK(hr, "volume allocator reset");
    hr = b.list->Reset(b.alloc.Get(), pipeline.Get()); CHECK(hr, "volume list reset");
    D3D12_TEXTURE_COPY_LOCATION staging{b.upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    staging.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, 4, 1, 1, 256};
    D3D12_TEXTURE_COPY_LOCATION input{src.Get()}, output{dst.Get()};
    b.list->CopyTextureRegion(&input, 0, 0, 0, &staging, nullptr);
    staging.PlacedFootprint = {512, {fmt, 4, 1, 8, 256}};
    b.list->CopyTextureRegion(&output, 0, 0, 0, &staging, nullptr);
    D3D12_RESOURCE_BARRIER barriers[2]{};
    barriers[0].Transition = {src.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    barriers[1].Transition = {dst.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    b.list->ResourceBarrier(2, barriers);
    ID3D12DescriptorHeap* heaps[] = {views.Get()};
    b.list->SetDescriptorHeaps(1, heaps);
    b.list->SetComputeRootSignature(root.Get());
    b.list->SetComputeRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
    if (classes) {
        uint32_t bits = fmt == DXGI_FORMAT_R32_UINT ? 1u : 3u;
        if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) bits |= 1u << 31;
        b.list->SetComputeRoot32BitConstant(1, bits, 0);
    }
    b.list->Dispatch(1, 1, 1);
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.list->ResourceBarrier(1, barriers + 1);
    staging.pResource = b.readback[0].Get();
    staging.PlacedFootprint.Offset = 0;
    b.list->CopyTextureRegion(&staging, 0, 0, 0, &output, nullptr);
    hr = b.list->Close(); CHECK(hr, "volume list close");
    ID3D12CommandList* lists[] = {b.list.Get()};
    b.queue->ExecuteCommandLists(1, lists);
    if (!b.wait() || FAILED(b.dev->GetDeviceRemovedReason())) return false;
    hr = b.readback[0]->Map(0, nullptr, (void**)&mapped);
    CHECK(hr, "volume readback");
    for (unsigned z = 0; z < 8; ++z)
        for (unsigned x = 0; x < 4; ++x) {
            const auto actual = classes ? reinterpret_cast<const uint32_t*>(mapped + 256 * z)[x] :
                                          reinterpret_cast<const uint16_t*>(mapped + 256 * z)[x];
            if (actual != expected[x] && wrong++ == 0)
                printf("gputest: volume (%u,0,%u) read %u, expected %u\n", x, z, actual, expected[x]);
        }
    b.readback[0]->Unmap(0, nullptr);
    return true;
}

// --r9e5-proof <r9e5_proof.dxil> [--null] (translator 66 / hdrprod, xs_cast.h): an R32_UINT texture with unordered
// access made with the device module's castable list; every 32-bit pattern is written through its R32_UINT UAV and read
// back through an R9G9B9E5_SHAREDEXP view, compared on the GPU with the format's definition (all 2^32 patterns) and,
// for the first 256 texels of each of the 256 passes, on the CPU with a decode of its own. --null: the view the module
// made before (a null view): the control, which must fail.
static float r9e5_decode(uint32_t p, int c) {
    return ldexpf((float)((p >> (9 * c)) & 511u), (int)(p >> 27) - 24);
}
static bool r9e5_proof(Bench& b, const std::vector<uint8_t>& code, bool null_view, uint64_t& wrong) {
    ComPtr<ID3D12Device10> dev;
    HRESULT hr = b.dev.As(&dev);
    CHECK(hr, "ID3D12Device10");
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12{};
    hr = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof o12);
    CHECK(hr, "OPTIONS12");
    if (!o12.RelaxedFormatCastingSupported || !o12.EnhancedBarriersSupported) {
        fprintf(stderr, "gputest: the host has no relaxed format casting / enhanced barriers\n");
        return false;
    }
    ComPtr<ID3D12GraphicsCommandList7> list;
    hr = b.list.As(&list);
    CHECK(hr, "ID3D12GraphicsCommandList7");
    ComPtr<ID3D12RootSignature> root;
    hr = dev->CreateRootSignature(0, code.data(), code.size(), IID_PPV_ARGS(&root));
    CHECK(hr, "r9e5 root signature (embedded)");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {code.data(), code.size()};
    ComPtr<ID3D12PipelineState> pipeline;
    hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pipeline));
    CHECK(hr, "r9e5 pipeline");
    const UINT side = 4096, samples = 256 * 256;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC1 td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, td.Width = side, td.Height = side, td.DepthOrArraySize = 1;
    td.MipLevels = 1, td.Format = DXGI_FORMAT_R32_UINT, td.SampleDesc.Count = 1, td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    unsigned list_formats[xs_cast::kMaxCastable];
    const unsigned n = xs_cast::castable_list(td.Format, td.Flags, td.Dimension, list_formats);
    DXGI_FORMAT casts[xs_cast::kMaxCastable];
    for (unsigned i = 0; i < n; i++) casts[i] = (DXGI_FORMAT)list_formats[i];
    if (!n) {
        fprintf(stderr, "gputest: xs_cast.h gives no castable list for an R32_UINT UAV texture\n");
        return false;
    }
    ComPtr<ID3D12Resource> tex, out, readback;
    hr = dev->CreateCommittedResource3(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, nullptr, nullptr, n,
                                       casts, IID_PPV_ARGS(&tex));
    CHECK(hr, "CreateCommittedResource3 (R32_UINT castable to R9G9B9E5_SHAREDEXP)");
    const UINT64 out_bytes = 16 + uint64_t(samples) * 16;
    if (!b.buffer(out_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, out) ||
        !b.buffer(out_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, readback))
        return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> views;
    hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&views));
    CHECK(hr, "r9e5 descriptors");
    const UINT step = dev->GetDescriptorHandleIncrementSize(hd.Type);
    auto slot = views->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1, sd.Format = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    dev->CreateShaderResourceView(null_view ? nullptr : tex.Get(), &sd, slot);
    slot.ptr += step;
    sd.Format = DXGI_FORMAT_R32_UINT;
    dev->CreateShaderResourceView(tex.Get(), &sd, slot);
    slot.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D, ud.Format = DXGI_FORMAT_R32_UINT;
    dev->CreateUnorderedAccessView(tex.Get(), nullptr, &ud, slot);
    slot.ptr += step;
    ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER, ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.Buffer.NumElements = (UINT)(out_bytes / 4), ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    dev->CreateUnorderedAccessView(out.Get(), nullptr, &ud, slot);
    D3D12_TEXTURE_BARRIER tb{};
    tb.pResource = tex.Get();
    tb.Subresources.IndexOrFirstMipLevel = 0xffffffff;
    D3D12_BUFFER_BARRIER bb{D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                            D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, out.Get(), 0, UINT64_MAX};
    auto texture_to = [&](bool read) {
        tb.SyncBefore = tb.SyncAfter = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
        tb.AccessBefore = read ? D3D12_BARRIER_ACCESS_UNORDERED_ACCESS : D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        tb.AccessAfter = read ? D3D12_BARRIER_ACCESS_SHADER_RESOURCE : D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        tb.LayoutBefore = read ? D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS : D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
        tb.LayoutAfter = read ? D3D12_BARRIER_LAYOUT_SHADER_RESOURCE : D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS;
        D3D12_BARRIER_GROUP g[2] = {};
        g[0].Type = D3D12_BARRIER_TYPE_TEXTURE, g[0].NumBarriers = 1, g[0].pTextureBarriers = &tb;
        g[1].Type = D3D12_BARRIER_TYPE_BUFFER, g[1].NumBarriers = 1, g[1].pBufferBarriers = &bb;
        list->Barrier(read ? 1 : 2, g);
    };
    const UINT per_submit = 16;
    for (UINT first = 0; first < 256; first += per_submit) {
        hr = b.alloc->Reset(); CHECK(hr, "r9e5 allocator reset");
        hr = list->Reset(b.alloc.Get(), pipeline.Get()); CHECK(hr, "r9e5 list reset");
        ID3D12DescriptorHeap* heaps[] = {views.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root.Get());
        list->SetComputeRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
        for (UINT pass = first; pass < first + per_submit; pass++) {
            const UINT k0[2] = {pass << 24, 0}, k1[2] = {pass << 24, 1};
            list->SetComputeRoot32BitConstants(0, 2, k0, 0);
            list->Dispatch(side / 16, side / 16, 1);
            texture_to(true);
            list->SetComputeRoot32BitConstants(0, 2, k1, 0);
            list->Dispatch(side / 16, side / 16, 1);
            texture_to(false);
        }
        if (first + per_submit >= 256) {
            bb.SyncAfter = D3D12_BARRIER_SYNC_COPY, bb.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
            D3D12_BARRIER_GROUP g{};
            g.Type = D3D12_BARRIER_TYPE_BUFFER, g.NumBarriers = 1, g.pBufferBarriers = &bb;
            list->Barrier(1, &g);
            list->CopyBufferRegion(readback.Get(), 0, out.Get(), 0, out_bytes);
        }
        hr = list->Close(); CHECK(hr, "r9e5 list close");
        ID3D12CommandList* lists[] = {list.Get()};
        b.queue->ExecuteCommandLists(1, lists);
        if (!b.wait() || FAILED(dev->GetDeviceRemovedReason())) {
            fprintf(stderr, "gputest: r9e5 passes %u.. did not finish\n", first);
            return false;
        }
    }
    const uint8_t* mapped = nullptr;
    hr = readback->Map(0, nullptr, (void**)&mapped);
    CHECK(hr, "r9e5 readback");
    const uint32_t* w = (const uint32_t*)mapped;
    const uint64_t gpu_wrong = w[0];
    uint64_t cpu_wrong = 0;
    for (UINT k = 0; k < samples; k++) {
        const uint32_t p = ((k / 256) << 24) + (k % 256);
        const uint32_t* v = w + 4 + 4 * size_t(k);
        bool ok = v[3] == 0x3f800000u;
        for (int c = 0; c < 3; c++) {
            const float e = r9e5_decode(p, c);
            uint32_t bits;
            memcpy(&bits, &e, 4);
            ok = ok && v[c] == bits;
        }
        if (!ok && cpu_wrong++ == 0)
            printf("gputest: r9e5 pattern %#010x read %08x %08x %08x %08x\n", p, v[0], v[1], v[2], v[3]);
    }
    printf("gputest: r9e5 (%s view): %llu of 2^32 patterns decode differently on the GPU (first %#010x), %llu of %u on the CPU's decode\n",
           null_view ? "null" : "castable", (unsigned long long)gpu_wrong, gpu_wrong ? w[1] : 0u, (unsigned long long)cpu_wrong, samples);
    readback->Unmap(0, nullptr);
    wrong = gpu_wrong + cpu_wrong;
    return true;
}

// --f16-short-proof [--negative clamp|subn|rto] (README.md 11.24): the short and the long bodies of the f16 helpers
// (xl_f16_rne, xl_fma16), cut from the emitter itself (xs::f16_helper_hlsl), compiled the translator's way and compared
// on the GPU: xl_f16_rne on all 2^32 f32 inputs; the round-to-odd statement of xl_fma16 on all 2^32 sums times 16 error
// values (only the pairs the TwoSum can produce: a finite sum has a finite error, an infinite or NaN sum a NaN error);
// the whole half fma (rounded to half) on all 2^32 (a, b) half pairs for 18 addends. --negative mutates the short form
// (the clamp at 65504, the subnormal binade one off, the round-to-odd step without direction): the control must FAIL.
static bool f16_short_proof(Bench& b, const char* negative, uint64_t& wrong) {
    std::string fma_old = xs::f16_helper_hlsl(true, false), rne_old = xs::f16_helper_hlsl(false, false);
    std::string fma_new = xs::f16_helper_hlsl(true, true), rne_new = xs::f16_helper_hlsl(false, true);
    auto replace = [](std::string& s, const char* from, const char* to) {
        const size_t at = s.find(from);
        if (at == std::string::npos || s.find(from, at + 1) != std::string::npos) return false;
        s.replace(at, strlen(from), to);
        return true;
    };
    if (!replace(fma_old, "float xl_fma16(", "float xl_fma16_old(") || !replace(rne_old, "uint xl_f16_rne(", "uint xl_f16_rne_old(")) {
        fprintf(stderr, "gputest: f16 proof: the long helpers have an unexpected signature\n");
        return false;
    }
    if (negative && !(!strcmp(negative, "clamp") ? replace(rne_new, "min(a, 0x47800000u)", "min(a, 0x477fe000u)")
                      : !strcmp(negative, "subn") ? replace(rne_new, "max(am >> 23, 113u)", "max(am >> 23, 112u)")
                      : !strcmp(negative, "rto") ? replace(fma_new, "u = (u - ((asuint(e) ^ u) >> 31)) | 1u", "u = u | 1u") : false)) {
        fprintf(stderr, "gputest: f16 proof: control %s does not apply to the short helpers\n", negative);
        return false;
    }
    auto rto_line = [](const std::string& fn, std::string& line) {  // the one statement of the round-to-odd step
        const size_t at = fn.find("\n    if (");
        if (at == std::string::npos || fn.find("\n    if (", at + 1) != std::string::npos) return false;
        line = fn.substr(at + 1, fn.find('\n', at + 1) - at - 1);
        return true;
    };
    std::string rto_old, rto_new;
    if (!rto_line(fma_old, rto_old) || !rto_line(fma_new, rto_new)) {
        fprintf(stderr, "gputest: f16 proof: no single round-to-odd statement in xl_fma16\n");
        return false;
    }
    const std::string hlsl = "cbuffer C : register(b0) { uint mode; uint base; uint eclass; uint cval; };\n"
        "RWByteAddressBuffer o : register(u0);\n" + fma_old + rne_old + fma_new + rne_new +
        "uint rto_old(uint u, float e) {\n" + rto_old + "\n    return u;\n}\n"
        "uint rto_new(uint u, float e) {\n" + rto_new + "\n    return u;\n}\n" + R"(
static const uint kE[16] = {0x00000000u, 0x80000000u, 0x27800000u, 0xa7800000u, 0x3f800000u, 0xbf800000u, 0x49800000u, 0xc9800000u,
                            0x00000001u, 0x80000001u, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u, 0x7f800001u, 0x00400000u};
void report(uint input, uint aux, uint a, uint b) {
    uint k;
    o.InterlockedAdd(0, 1u, k);
    if (k < 8u) o.Store4(16u + 16u * k, uint4(input, aux, a, b));
}
[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    if (mode == 3u) { o.Store4(gi * 16u, uint4(0u, 0u, 0u, 0u)); return; }
    uint first = base + ((gid.y * 256u + gid.x) * 256u + gi) * 16u;
    for (uint j = 0u; j < 16u; j++) {
        uint x = first + j, ov, nv, aux = 0u;
        if (mode == 0u) {
            ov = xl_f16_rne_old(asfloat(x));
            nv = xl_f16_rne(asfloat(x));
        } else if (mode == 1u) {
            float e = asfloat(kE[eclass & 15u]);
            aux = eclass;
            bool sfin = (x & 0x7f800000u) != 0x7f800000u, efin = (asuint(e) & 0x7f800000u) != 0x7f800000u;
            bool enan = (asuint(e) & 0x7fffffffu) > 0x7f800000u;
            if (sfin ? !efin : !enan) continue;
            ov = rto_old(x, e);
            nv = rto_new(x, e);
        } else {
            float a = f16tof32((x >> 16) & 0xffffu), b = f16tof32(x & 0xffffu), c = f16tof32(cval & 0xffffu);
            aux = cval;
            ov = xl_f16_rne_old(xl_fma16_old(a, b, c));
            nv = xl_f16_rne(xl_fma16(a, b, c));
        }
        if (ov != nv) report(x, aux, ov, nv);
    }
    if (gi == 0u) o.InterlockedAdd(4, 1u);
}
)";
    xs::Options o;
    std::vector<uint8_t> dxil;
    std::string err;
    if (!xs::compile_hlsl(hlsl, "cs_6_6", o, dxil, err)) {
        fprintf(stderr, "gputest: f16 proof: compile failed: %s\n", err.c_str());
        return false;
    }
    D3D12_ROOT_PARAMETER1 params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 4};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsd{D3D_ROOT_SIGNATURE_VERSION_1_1};
    rsd.Desc_1_1 = {2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, eb;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&rsd, &blob, &eb);
    CHECK(hr, "f16 proof root signature");
    ComPtr<ID3D12RootSignature> rs;
    hr = b.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs));
    CHECK(hr, "f16 proof CreateRootSignature");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = rs.Get(), pd.CS = {dxil.data(), dxil.size()};
    ComPtr<ID3D12PipelineState> pso;
    hr = b.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    CHECK(hr, "f16 proof pipeline");
    ComPtr<ID3D12Resource> out, readback;
    if (!b.buffer(4096, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, out) ||
        !b.buffer(4096, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, readback))
        return false;
    // one proof: mode 0 rne, 1 rto, 2 fma with addend c; 2^32 inputs per error class / addend, 2^28 per dispatch
    auto prove = [&](uint32_t mode, uint32_t cval, uint64_t& mismatches) -> bool {
        const uint32_t passes = mode == 1 ? 16u * 16u : 16u;
        for (uint32_t p = 0; p <= passes; p++) {
            hr = b.alloc->Reset(); CHECK(hr, "f16 proof allocator reset");
            hr = b.list->Reset(b.alloc.Get(), pso.Get()); CHECK(hr, "f16 proof list reset");
            b.list->SetComputeRootSignature(rs.Get());
            const uint32_t c[4] = {p == 0 ? 3u : mode, mode == 1 ? ((p - 1) % 16u) << 28 : (p - 1) << 28, mode == 1 ? (p - 1) / 16u : 0u, cval};
            b.list->SetComputeRoot32BitConstants(0, 4, c, 0);
            b.list->SetComputeRootUnorderedAccessView(1, out->GetGPUVirtualAddress());
            if (p == 0) b.list->Dispatch(1, 1, 1);
            else b.list->Dispatch(256, 256, 1);  // 65,536 groups of 256 threads, 16 inputs each
            D3D12_RESOURCE_BARRIER ub{D3D12_RESOURCE_BARRIER_TYPE_UAV};
            ub.UAV.pResource = out.Get();
            b.list->ResourceBarrier(1, &ub);
            hr = b.list->Close(); CHECK(hr, "f16 proof list close");
            ID3D12CommandList* lists[] = {b.list.Get()};
            b.queue->ExecuteCommandLists(1, lists);
            if (!b.wait() || FAILED(b.dev->GetDeviceRemovedReason())) {
                fprintf(stderr, "gputest: f16 proof mode %u pass %u did not finish\n", mode, p);
                return false;
            }
        }
        // the readback in a submission of its own: the buffer decays to COMMON and is promoted to a copy source
        hr = b.alloc->Reset(); CHECK(hr, "f16 proof allocator reset");
        hr = b.list->Reset(b.alloc.Get(), nullptr); CHECK(hr, "f16 proof list reset");
        b.list->CopyBufferRegion(readback.Get(), 0, out.Get(), 0, 4096);
        hr = b.list->Close(); CHECK(hr, "f16 proof list close");
        ID3D12CommandList* copy[] = {b.list.Get()};
        b.queue->ExecuteCommandLists(1, copy);
        if (!b.wait()) return false;
        const uint32_t* w = nullptr;
        hr = readback->Map(0, nullptr, (void**)&w);
        CHECK(hr, "f16 proof readback");
        const uint32_t visited = w[1], expect = passes * 65536u;
        mismatches = w[0];
        printf("gputest: f16 proof %s", mode == 0 ? "xl_f16_rne, all 2^32 inputs" : mode == 1 ? "round-to-odd, 2^32 sums x 16 errors" : "half fma, all 2^32 (a, b)");
        if (mode == 2) printf(" c=%04x", cval);
        printf(": %llu mismatches, %u of %u groups ran\n", (unsigned long long)mismatches, visited, expect);
        for (uint32_t k = 0; k < 8 && k < w[0]; k++)
            printf("  input %08x aux %08x long %08x short %08x\n", w[4 + 4 * k], w[5 + 4 * k], w[6 + 4 * k], w[7 + 4 * k]);
        readback->Unmap(0, nullptr);
        if (visited != expect) mismatches += 1;  // an incomplete pass is no proof
        return true;
    };
    static const uint16_t addends[18] = {0x0000, 0x8000, 0x3c00, 0xbc00, 0x0001, 0x8001, 0x03ff, 0x0400, 0x7bff,
                                         0xfbff, 0x7c00, 0xfc00, 0x7e00, 0x7c01, 0x3555, 0xc123, 0x5bff, 0x1400};
    wrong = 0;
    uint64_t m = 0;
    const bool rne_only = negative && strcmp(negative, "rto"), rto_only = negative && !strcmp(negative, "rto");
    if (!rto_only) {
        if (!prove(0, 0, m)) return false;
        wrong += m;
    }
    if (!rne_only) {
        if (!prove(1, 0, m)) return false;
        wrong += m;
    }
    if (!negative)
        for (uint16_t c : addends) {
            if (!prove(2, c, m)) return false;
            wrong += m;
        }
    return true;
}

#include "tests/volume_thresholds.inl"

static int bench_main(int argc, char** argv) {
    if ((argc == 2 || argc == 4) && !strcmp(argv[1], "--f16-short-proof")) {
        const char* negative = argc == 4 && !strcmp(argv[2], "--negative") ? argv[3] : nullptr;
        if (argc == 4 && !negative) return 64;
        Bench b;
        uint64_t wrong = 0;
        if (!b.init() || !f16_short_proof(b, negative, wrong)) return 2;
        printf("gputest: f16 short helpers%s%s: %llu mismatches\ngputest: %s\n", negative ? ", control " : "", negative ? negative : "",
               (unsigned long long)wrong, wrong ? "FAIL" : "PASS");
        return wrong ? 1 : 0;
    }
    if (argc == 4 && !strcmp(argv[1], "--volume-thresholds")) {
        const bool radeon = !strcmp(argv[3], "radeon");
        if (!radeon && strcmp(argv[3], "host")) return 2;
        Bench b;
        std::vector<uint8_t> code;
        unsigned wrong = 0;
        if (!read_file(argv[2], code) || !b.init(radeon) || !volume_thresholds(b, code, wrong)) return 2;
        printf("gputest: %u packing thresholds or specials differ\ngputest: %s\n", wrong, wrong ? "FAIL" : "PASS");
        return wrong ? 1 : 0;
    }
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "--r9e5-proof")) {
        Bench b;
        uint64_t wrong = 0;
        std::vector<uint8_t> code;
        const bool null_view = argc == 4 && !strcmp(argv[3], "--null");
        if (!read_file(argv[2], code) || !b.init() || !r9e5_proof(b, code, null_view, wrong)) return 2;
        printf("gputest: %s\n", wrong ? "FAIL" : "PASS");
        return wrong ? 1 : 0;
    }
    if (argc == 3 && (!strcmp(argv[1], "--volume-proof") || !strcmp(argv[1], "--volume-classes"))) {
        Bench b;
        unsigned wrong = 0;
        std::vector<uint8_t> code;
        if (!read_file(argv[2], code) || !b.init()) return 2;
        if (!strcmp(argv[1], "--volume-classes")) {
            for (auto fmt : {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R11G11B10_FLOAT})
                if (!volume_proof(b, code, wrong, fmt)) return 2;
        } else if (!volume_proof(b, code, wrong)) return 2;
        if (!strcmp(argv[1], "--volume-proof")) printf("gputest: volume %u of 32 halfwords differ\n", wrong);
        else printf("gputest: volume %u of 96 texels differ\n", wrong);
        printf("gputest: %s\n", wrong ? "FAIL" : "PASS");
        return wrong ? 1 : 0;
    }
    const char* files[2] = {nullptr, nullptr};
    UINT dispatch[3] = {kElems / 64, 1, 1};
    long ulps = 0;
    int nf = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dispatch") && i + 3 < argc) {
            for (int k = 0; k < 3; k++) dispatch[k] = (UINT)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--min-waterfall-input")) {
            g_min_waterfall_input = true;
        } else if (!strcmp(argv[i], "--require-single-wave-target")) {
            g_require_single_wave_target = true;
        } else if (!strcmp(argv[i], "--typed") && i + 2 < argc) {
            g_typed_reg = atoi(argv[++i]), g_typed_fmt = (DXGI_FORMAT)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--typed-uav") && i + 2 < argc) {
            int reg = atoi(argv[++i]);
            DXGI_FORMAT format = (DXGI_FORMAT)atoi(argv[++i]);
            if (reg < 0 || reg >= 2 || !typed_uav_bytes(format)) {
                fprintf(stderr, "gputest: --typed-uav expects register 0 or 1 and a supported 16-bit or R32_UINT format\n");
                return 64;
            }
            g_typed_uav[reg] = format;
        } else if (!strcmp(argv[i], "--raw") && i + 1 < argc) {
            for (const char* q = argv[++i]; *q; q++)
                if ((*q == 't' || *q == 'u') && q[1] >= '0' && q[1] <= '1') g_raw[*q == 'u'][q[1] - '0'] = true;
        } else if (!strcmp(argv[i], "--cboff") && i + 1 < argc) {
            g_cboff = (UINT)atoi(argv[++i]);
            if (g_cboff % 4 || g_cboff > 512) {
                fprintf(stderr, "gputest: --cboff must be a multiple of 4 up to 512 (dword views start on 4 bytes)\n");
                return 64;
            }
        } else if (!strcmp(argv[i], "--view-offset") && i + 1 < argc) {
            g_view_offset = (UINT)atoi(argv[++i]);
            if (g_view_offset % 4 || g_view_offset > 252) {
                fprintf(stderr, "gputest: --view-offset must be a multiple of 4 up to 252\n");
                return 64;
            }
        } else if (!strcmp(argv[i], "--views") && i + 1 < argc && !strcmp(argv[i + 1], "old")) {
            ++i;
            g_views_old = true;
        } else if (!strcmp(argv[i], "--time-loads")) {
            g_time_loads = true;
        } else if (!strcmp(argv[i], "--global-window") || !strcmp(argv[i], "--global-directory") || !strcmp(argv[i], "--global-directory-large")) {
            g_global = true;
            g_directory = strcmp(argv[i], "--global-window") != 0;
            g_directory_rows = !strcmp(argv[i], "--global-directory-large") ? 1024 : 2;
        } else if (!strcmp(argv[i], "--root-far")) {
            g_root_far = g_global = g_directory = true;
        } else if (!strcmp(argv[i], "--tex2d")) {
            g_tex_u1 = true;
        } else if (!strcmp(argv[i], "--tex2d-format") && i + 1 < argc) {
            g_tex_u1 = true;
            g_tex2d_fmt = (DXGI_FORMAT)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--tex-t1") && i + 1 < argc) {
            g_tex_t1 = (DXGI_FORMAT)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--gather-levels") && i + 1 < argc) {
            g_gather_levels = (DXGI_FORMAT)atoi(argv[++i]);
            if (!gl_bytes_per_texel()) {
                fprintf(stderr, "gputest: --gather-levels takes R32_FLOAT, R16G16_FLOAT, R8G8B8A8_UNORM, R16_FLOAT, R8G8_UNORM or R8_UNORM\n");
                return 64;
            }
        } else if (!strcmp(argv[i], "--gather-size") && i + 2 < argc) {
            kGLWidth = (UINT)atoi(argv[++i]), kGLHeight = (UINT)atoi(argv[++i]);
            if (kGLWidth < 64 || kGLWidth > 16384 || kGLHeight < 1 || kGLHeight > 16384) {
                fprintf(stderr, "gputest: --gather-size takes W in [64, 16384] and H in [1, 16384]\n");
                return 64;
            }
        } else if (!strcmp(argv[i], "--sample-t1")) {
            g_sample_t1 = true;
        } else if (!strcmp(argv[i], "--runtime-samplers")) {
            g_runtime_samplers = g_sample_t1 = true;
        } else if (!strcmp(argv[i], "--compare-runtime-samplers")) {
            g_compare_samplers = true;
        } else if (!strcmp(argv[i], "--omit-runtime-sampler") && i + 1 < argc) {
            g_omit_sampler = true;
            g_expected_sampler_misses = (UINT)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--sampler-source") && i + 1 < argc) {
            g_sampler_source = argv[++i];
        } else if (!strcmp(argv[i], "--stride") && i + 2 < argc) {
            g_stride_reg = atoi(argv[++i]), g_stride = (UINT)atoi(argv[++i]);
            if (g_stride < 4 || g_stride % 4 || g_stride > 2048) {
                fprintf(stderr, "gputest: --stride needs a multiple of 4 up to 2048\n");
                return 64;
            }
        } else if (!strcmp(argv[i], "--tex3d16") || !strcmp(argv[i], "--tex3d16r") || !strcmp(argv[i], "--tex2da16")) {
            g_tex_u1 = true;
            g_tex3d = strcmp(argv[i], "--tex2da16") != 0, g_texarr = !g_tex3d, g_tex16r = !strcmp(argv[i], "--tex3d16r");
        } else if (!strcmp(argv[i], "--cube-t1")) {
            g_cube_t1 = true;
        } else if (!strcmp(argv[i], "--width-views")) {
            g_width_views = true;
        } else if (!strcmp(argv[i], "--tex1d")) {
            g_tex_u1 = g_tex1d = true;
        } else if (!strcmp(argv[i], "--tex2d64")) {
            g_tex_u1 = g_tex64 = true;
        } else if (!strcmp(argv[i], "--same")) {
            g_same = true;
        } else if (!strcmp(argv[i], "--ulps") && i + 1 < argc) {
            ulps = atol(argv[++i]);
        } else if (nf < 2) {
            files[nf++] = argv[i];
        }
    }
    if (nf != 2) {
        fprintf(stderr, "usage: xshader_gputest <a.dxil> <b.dxil> --dispatch X Y Z [--ulps N]\n");
        return 64;
    }
    std::vector<uint8_t> dxil[2];
    for (int i = 0; i < 2; i++)
        if (!read_file(files[i], dxil[i])) {
            fprintf(stderr, "gputest: cannot read %s\n", files[i]);
            return 1;
        }
    read_classes(files[0]);   // translator 104: the translation's channel-class bits, from its HLSL when beside it
    if (g_root_far && g_classes_hlsl.find("uint xl_root_far(uint64_t addr)") == std::string::npos) {
        // (translator 132) a translation on the direct path reads where the title's offsets say, up to 4 GiB past the
        // bench's buffer (a GPU page fault): refused before anything runs
        fprintf(stderr, "gputest: --root-far: the translation beside %s does not route its root view: not run\n", files[0]);
        return 1;
    }
    Bench bench;
    if (!bench.init() || !bench.signatures(dxil[1])) return 1;
    std::vector<uint32_t> res[2][2];
    for (int i = 0; i < 2; i++)
        if (!bench.run(i, dxil[i], dispatch, res[i])) return 1;
    bool pass = true;
    for (int o = 0; o < 2; o++) {
        size_t differ = 0, first = 0, written = 0;
        int64_t worst = 0;
        for (UINT k = 0; k < kElems; k++) {
            uint32_t a = res[0][o][k], b = res[1][o][k];
            if (a != 0xdeadbeef || b != 0xdeadbeef) written++;
            if (a != b) {
                if (!differ) first = k;
                differ++;
                // XS_GPUTEST_SHOW=N: the first N differing elements (index, translation, reference)
                static const int show = getenv("XS_GPUTEST_SHOW") ? atoi(getenv("XS_GPUTEST_SHOW")) : 0;
                if ((int)differ <= show) printf("gputest:   u%d[%u]: %#010x vs %#010x\n", o, k, a, b);
                int64_t d = ulp_key(a) - ulp_key(b);
                if (d < 0) d = -d;
                if (d > worst) worst = d;
            }
        }
        printf("gputest: u%d: %u elements, %zu written by either shader, %zu differ", o, kElems, written, differ);
        if (differ)
            printf(" (first at %zu: %#x vs %#x; largest distance as floats %lld ulp)", first, res[0][o][first], res[1][o][first],
                   (long long)worst);
        printf("\n");
        if (differ && (o == 0 || worst > ulps)) pass = false;
        if (o == 0 && written == 0) pass = false;  // a test in which nothing is written proves nothing
    }
    printf("gputest: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

// XS_RESULT_CACHE=<folder>: the verdict of an identical earlier run is replayed (result_cache.h, README.md
// "Incremental benches"); unset: every run on the GPU.
int main(int argc, char** argv) {
    // The result cache identifies the high-performance adapter. Measure the
    // separate reference adapter directly, including after a Radeon driver change.
    if (argc == 4 && !strcmp(argv[1], "--volume-thresholds") && !strcmp(argv[3], "radeon"))
        return bench_main(argc, argv);
    return xs_result_cache::run(argc, argv, "gputest", bench_main);
}
