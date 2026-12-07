// d3d12_xs: XL_OVERLAY (see xs_overlay.h). One translation unit with the HOST's headers at global scope.
//
// Cost design (frame times come first):
//  - Per frame: one QPC timestamp into a ring, one GetAsyncKeyState, a 256-byte copy of the text into a mapped upload
//    slot, and recording one draw of three vertices (viewport and scissor = the box, ~1/40 of the screen) with two
//    timestamp queries around it. No allocation, no lock, no syscall besides the key poll.
//  - Twice a second: the statistics (QueryVideoMemoryInfo, GetProcessMemoryInfo, GlobalMemoryStatusEx, GetProcessTimes,
//    GetSystemTimes) and the text. The frame ring holds the last second; the p99 is an nth_element over a copy.
//  - Everything that needs creating (root signature, pipeline, RTV heap, constant slots, query heap) is made once per
//    swap chain.
// What differs from the usual overlay (an extra swap-chain layer or a second window): the box is drawn into OUR back
// buffer on the present's own list, so there is no extra present, no extra surface, no composition.
#define NOMINMAX
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "xl.h"
#include "xs_overlay.h"
#include "xs_overlay_vs.h"
#include "xs_overlay_ps.h"

namespace xso {

bool g_armed = false;

namespace {
const unsigned kRing = 2048;      // frame timestamps (last second at up to ~2000 fps)
const unsigned kSlots = 4;        // the present ring's entries (kOwnLists)
const unsigned kCols = 64, kRows = 4, kMaxRows = 5, kUsed = 48, kBannerUsed = 52;   // row 5: a banner (XL_DEBUG_VIEW)
const unsigned kSlotBytes = 512;  // aligned constant buffer slot: header + 256 bytes of text

struct State {
    bool configured = false, on = false, key_down = false;
    // frame ring (present thread only)
    uint64_t stamp[kRing]{};
    float dt_us[kRing]{};
    unsigned head = 0, filled = 0;
    uint64_t last = 0, qpc_freq = 0, next_gather = 0;
    char text[kMaxRows][kCols]{};
    bool banner = false;
    // process times
    uint64_t proc_prev = 0, sys_idle_prev = 0, sys_total_prev = 0;
    double proc_cpu = 0, sys_cpu = 0;
    // GPU objects
    ID3D12Device* device = nullptr;
    IDXGIAdapter3* adapter = nullptr;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* rtv_heap = nullptr;
    unsigned rtv_step = 0, buffer_count = 0, width = 0, height = 0;
    ID3D12Resource* cbv = nullptr;
    uint8_t* cbv_map = nullptr;
    ID3D12QueryHeap* qheap = nullptr;
    ID3D12Resource* qread = nullptr;
    const uint64_t* qticks = nullptr;
    uint64_t gpu_freq = 0;
    bool slot_used[kSlots]{};
    unsigned scale = 2, box_w = 0, box_h = 0, box_x = 0, box_y = 0;
    // own cost
    double cpu_us_sum = 0, cpu_us_max = 0, gpu_us_sum = 0, gather_us_sum = 0, gather_us_max = 0;
    uint64_t cpu_n = 0, gpu_n = 0, gather_n = 0;
} g;

uint64_t now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}
double us(uint64_t ticks) { return (double)ticks * 1e6 / (double)g.qpc_freq; }
uint64_t ft(const FILETIME& f) { return ((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime; }

void gather(uint64_t t, const Extra& extra) {
    const uint64_t t0 = now();
    // frame times of the last second, from the ring (newest backwards)
    float samples[kRing];
    unsigned n = 0;
    double sum = 0;
    for (unsigned i = 0; i < g.filled; i++) {
        const unsigned at = (g.head + kRing - 1 - i) % kRing;
        if (t - g.stamp[at] > g.qpc_freq) {
            break;
        }
        samples[n++] = g.dt_us[at];
        sum += g.dt_us[at];
    }
    double fps = 0, avg = 0, p99 = 0;
    if (n) {
        avg = sum / n;
        fps = n * 1e6 / sum;   // frames over the time they covered
        const unsigned k = std::min(n - 1, (unsigned)(n * 0.99));
        std::nth_element(samples, samples + k, samples + n);
        p99 = samples[k];
    }
    // Video memory (process, local segment); texture residency comes from the worker.
    DXGI_QUERY_VIDEO_MEMORY_INFO vm{};
    if (g.adapter) {
        g.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vm);
    }
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof pm;
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    FILETIME c, e, k, u, si, sk, su;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    GetSystemTimes(&si, &sk, &su);
    const uint64_t proc = ft(k) + ft(u), idle = ft(si), total = ft(sk) + ft(su);   // 100 ns; kernel includes idle
    if (g.sys_total_prev) {
        // the system's time is summed over all cores, so the process's share of it is already "per core"
        const uint64_t dp = proc - g.proc_prev, dt = total - g.sys_total_prev;
        g.proc_cpu = dt ? 100.0 * (double)dp / (double)dt : 0;
        g.sys_cpu = dt ? 100.0 * (double)(dt - (idle - g.sys_idle_prev)) / (double)dt : 0;
    }
    g.proc_prev = proc;
    g.sys_idle_prev = idle;
    g.sys_total_prev = total;

    const double gb = 1.0 / (1024.0 * 1024.0 * 1024.0);
    char line[kRows][96];
    if (extra.gpu_ms >= 0) {
        snprintf(line[0], sizeof line[0], "FPS %.0f  FT %.1f P99 %.1f GPU %.1f MS", fps, avg / 1000, p99 / 1000, extra.gpu_ms);
    } else {
        snprintf(line[0], sizeof line[0], "FPS %.0f  FT %.1f P99 %.1f MS", fps, avg / 1000, p99 / 1000);
    }
    snprintf(line[1], sizeof line[1], "VRAM %.1f/%.1f GB  RAM %.1f WS %.1f GB", vm.CurrentUsage * gb, vm.Budget * gb,
             pm.PrivateUsage * gb, pm.WorkingSetSize * gb);
    snprintf(line[2], sizeof line[2], "COMMIT %.1f/%.1f GB  CPU %.0f%% SYS %.0f%%",
             (double)(ms.ullTotalPageFile - ms.ullAvailPageFile) * gb, (double)ms.ullTotalPageFile * gb, g.proc_cpu, g.sys_cpu);
    const uint64_t textures = extra.live_bytes + extra.cache_bytes;
    const uint64_t other = vm.CurrentUsage > textures ? vm.CurrentUsage - textures : 0;
    snprintf(line[3], sizeof line[3], "VRAM LIVE %.1f / CACHE %.1f / OTHER %.1f GB",
             extra.live_bytes * gb, extra.cache_bytes * gb, other * gb);
    for (unsigned r = 0; r < kRows; r++) {
        memset(g.text[r], 0, kCols);
        for (unsigned i = 0; i < kUsed && line[r][i]; i++) {
            char ch = line[r][i];
            g.text[r][i] = (ch >= 'a' && ch <= 'z') ? (char)(ch - 32) : ch;
        }
    }
    const double took = us(now() - t0);
    g.gather_us_sum += took;
    g.gather_us_max = std::max(g.gather_us_max, took);
    g.gather_n++;
}

void release_gpu() {
    if (g.cbv) { g.cbv->Unmap(0, nullptr); g.cbv->Release(); g.cbv = nullptr; g.cbv_map = nullptr; }
    if (g.qread) { g.qread->Unmap(0, nullptr); g.qread->Release(); g.qread = nullptr; g.qticks = nullptr; }
    for (IUnknown** p : {(IUnknown**)&g.qheap, (IUnknown**)&g.rtv_heap, (IUnknown**)&g.pso, (IUnknown**)&g.root,
                         (IUnknown**)&g.adapter, (IUnknown**)&g.device}) {
        if (*p) { (*p)->Release(); *p = nullptr; }
    }
    memset(g.slot_used, 0, sizeof g.slot_used);
}

ID3D12Resource* make_buffer(UINT64 bytes, void** map, D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                 type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ
                                                                                : D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    D3D12_RANGE none{};
    if (FAILED(r->Map(0, type == D3D12_HEAP_TYPE_UPLOAD ? &none : nullptr, map))) {
        r->Release();
        return nullptr;
    }
    return r;
}
}  // namespace

void configure() {
    if (g.configured) {
        return;
    }
    g.configured = true;
    wchar_t v[8];
    if (GetEnvironmentVariableW(L"XL_OVERLAY", v, 8) && v[0] != L'0') {
        g_armed = true;
        g.on = v[0] == L'1';
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g.qpc_freq = (uint64_t)f.QuadPart;
        xl::log("d3d12_xs overlay: armed (%s), F9 toggles", g.on ? "on" : "off until F9");
    }
}

void frame_begin(uint64_t t, void* window) {
    if (g.last) {
        g.stamp[g.head] = t;
        g.dt_us[g.head] = (float)us(t - g.last);
        g.head = (g.head + 1) % kRing;
        g.filled = std::min(g.filled + 1, kRing);
    }
    g.last = t;
    const bool down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (down && !g.key_down && GetForegroundWindow() == (HWND)window) {
        g.on = !g.on;
        g.next_gather = 0;
    }
    g.key_down = down;
}

bool visible() { return g_armed && g.on && g.pso; }
bool due() { return now() >= g.next_gather; }

bool create(void* device, void* queue, void* adapter, void* const* buffers, unsigned count, unsigned format,
            unsigned width, unsigned height) {
    destroy();
    if (!g_armed) {
        return false;
    }
    g.device = (ID3D12Device*)device;
    g.device->AddRef();
    g.adapter = nullptr;
    if (adapter) {
        ((IUnknown*)adapter)->QueryInterface(IID_PPV_ARGS(&g.adapter));
    }
    // the host's serialiser, by name (this unit has no import library for it)
    wchar_t path[MAX_PATH];
    GetSystemDirectoryW(path, MAX_PATH);
    lstrcatW(path, L"\\d3d12.dll");
    HMODULE d3d12 = LoadLibraryW(path);
    auto serialize = d3d12 ? (decltype(&D3D12SerializeRootSignature))GetProcAddress(d3d12, "D3D12SerializeRootSignature") : nullptr;
    if (!serialize) {
        release_gpu();
        return false;
    }
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp.Descriptor = {0, 0};
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 1;
    rs.pParameters = &rp;
    rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
               D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;
    ID3DBlob *blob = nullptr, *errors = nullptr;
    HRESULT hr = serialize(&rs, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &errors);
    if (errors) errors->Release();
    if (FAILED(hr) || FAILED(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root)))) {
        if (blob) blob->Release();
        release_gpu();
        return false;
    }
    blob->Release();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g.root;
    pd.VS = {xs_overlay_vs, sizeof xs_overlay_vs};
    pd.PS = {xs_overlay_ps, sizeof xs_overlay_ps};
    auto& rt = pd.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ZERO;
    rt.DestBlendAlpha = D3D12_BLEND_ONE;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = 7;   // colour only: the alpha of the back buffer stays
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = (DXGI_FORMAT)format;
    pd.SampleDesc.Count = 1;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = count;
    void *cmap = nullptr, *qmap = nullptr;
    D3D12_QUERY_HEAP_DESC qd{};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = kSlots * 2;
    if (FAILED(g.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g.pso))) ||
        FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.rtv_heap))) ||
        !(g.cbv = make_buffer(kSlots * kSlotBytes, &cmap, D3D12_HEAP_TYPE_UPLOAD)) ||
        FAILED(g.device->CreateQueryHeap(&qd, IID_PPV_ARGS(&g.qheap))) ||
        !(g.qread = make_buffer(kSlots * 16, &qmap, D3D12_HEAP_TYPE_READBACK))) {
        xl::log("d3d12_xs overlay: could not create its GPU objects; off");
        release_gpu();
        return false;
    }
    g.cbv_map = (uint8_t*)cmap;
    g.qticks = (const uint64_t*)qmap;
    ((ID3D12CommandQueue*)queue)->GetTimestampFrequency(&g.gpu_freq);
    g.rtv_step = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g.buffer_count = count;
    D3D12_CPU_DESCRIPTOR_HANDLE h = g.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC vd{};
    vd.Format = (DXGI_FORMAT)format;
    vd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    for (unsigned i = 0; i < count; i++) {
        g.device->CreateRenderTargetView((ID3D12Resource*)buffers[i], &vd, h);
        h.ptr += g.rtv_step;
    }
    g.width = width;
    g.height = height;
    g.scale = std::max(1u, (height + 539) / 540);   // 540 -> 1, 1080 -> 2, 2160 -> 4
    g.box_w = (kUsed * 6 + 4) * g.scale;
    g.box_h = (kRows * 9 + 4) * g.scale;
    g.box_x = g.box_y = 4 * g.scale;
    xl::log("d3d12_xs overlay: ready at %u x %u (text scale %u, box %u x %u px)", width, height, g.scale, g.box_w, g.box_h);
    return true;
}

void destroy() { release_gpu(); }

void banner(const char* text) {
    g.banner = text != nullptr;
    memset(g.text[kRows], 0, kCols);
    for (unsigned i = 0; text && i < kBannerUsed && text[i]; i++) {
        const char ch = text[i];
        g.text[kRows][i] = (ch >= 'a' && ch <= 'z') ? (char)(ch - 32) : ch;
    }
}

bool record(void* list_, void* back, unsigned back_index, unsigned slot, const Extra& extra) {
    if (!visible() || slot >= kSlots || back_index >= g.buffer_count) {
        return false;
    }
    const uint64_t t0 = now();
    auto list = (ID3D12GraphicsCommandList*)list_;
    if (g.slot_used[slot]) {   // the previous use of this slot has completed (the present ring guarantees it)
        const uint64_t a = g.qticks[slot * 2], b = g.qticks[slot * 2 + 1];
        if (g.gpu_freq && b >= a) {
            g.gpu_us_sum += (double)(b - a) * 1e6 / (double)g.gpu_freq;
            g.gpu_n++;
        }
    }
    if (t0 >= g.next_gather) {
        gather(t0, extra);
        g.next_gather = t0 + g.qpc_freq / 2;
    }
    uint32_t* c = (uint32_t*)(g.cbv_map + slot * kSlotBytes);
    c[0] = g.scale;
    // (without a banner: the box of before, 48 x 4 characters)
    const unsigned rows = g.banner ? kMaxRows : kRows, used = g.banner ? kBannerUsed : kUsed;
    g.box_w = (used * 6 + 4) * g.scale;
    g.box_h = (rows * 9 + 4) * g.scale;
    c[1] = used;
    c[2] = rows;
    c[3] = g.box_x | (g.box_y << 16);
    memcpy(c + 4, g.text, kMaxRows * kCols);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition.pResource = (ID3D12Resource*)back;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &b);
    list->EndQuery(g.qheap, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += (SIZE_T)back_index * g.rtv_step;
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->SetGraphicsRootSignature(g.root);
    list->SetPipelineState(g.pso);
    list->SetGraphicsRootConstantBufferView(0, g.cbv->GetGPUVirtualAddress() + slot * kSlotBytes);
    D3D12_VIEWPORT vp{(float)g.box_x, (float)g.box_y, (float)g.box_w, (float)g.box_h, 0, 1};
    D3D12_RECT sc{(LONG)g.box_x, (LONG)g.box_y, (LONG)(g.box_x + g.box_w), (LONG)(g.box_y + g.box_h)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    list->EndQuery(g.qheap, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
    list->ResolveQueryData(g.qheap, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, g.qread, (uint64_t)slot * 16);
    g.slot_used[slot] = true;
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    const double took = us(now() - t0);
    g.cpu_us_sum += took;
    g.cpu_us_max = std::max(g.cpu_us_max, took);
    g.cpu_n++;
    return true;
}

void log() {
    if (!g.cpu_n) {
        return;
    }
    xl::log("d3d12_xs overlay cost: record %.1f us per frame on average (max %.0f us, %llu frames), GPU pass %.1f us "
            "(%llu samples), statistics %.0f us each (max %.0f us, %llu times, twice a second)",
            g.cpu_us_sum / g.cpu_n, g.cpu_us_max, g.cpu_n, g.gpu_n ? g.gpu_us_sum / g.gpu_n : 0.0, g.gpu_n,
            g.gather_n ? g.gather_us_sum / g.gather_n : 0.0, g.gather_us_max, g.gather_n);
}

}  // namespace xso
