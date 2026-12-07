// dword_probe_test (translator 118, gate T2): see dword_probe_test.hlsl. The host's side of the dword-view exactness
// argument (src\d3d12_xs\README.md "Dword views"): every value a translation reads or writes through a stride-4
// structured view at 4, 8 and 12 bytes past 16 is the title's dword, out of range reads 0 and stores and atomics do
// nothing (as the console's raw accesses past NUM_RECORDS), signed min/max through <int> elements compare signed, root
// views off 16 bytes, null dword views read 0; 0 debug-layer messages (with GPU-based validation on WARP).
// usage: dword_probe_test warp|host [--control stride|raw12]
//   warp: WARP with the debug layer and GPU-based validation; host: the high-performance adapter with the debug layer.
//   --control stride: a stride-4 declaration on a stride-24 view (GBV id 1387) must be reported: exit 1.
//   --control raw12:  a RAW view at 12 bytes past 16 (what views needed before 118) must be refused by the runtime
//                     (a debug-layer error or a removed device; WARP only): exit 1.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include "dword_probe_main.h"
#include "dword_probe_mismatch.h"

static ID3D12Device* dev;
static ID3D12InfoQueue* iq;
static int messages;
static int drain(const char* step, int want_id = -1, bool* seen = nullptr) {
    int n = 0;
    if (!iq) return 0;
    const UINT64 count = iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; i++) {
        SIZE_T len = 0;
        iq->GetMessage(i, nullptr, &len);
        std::vector<char> buf(len);
        auto* m = (D3D12_MESSAGE*)buf.data();
        iq->GetMessage(i, m, &len);
        if (m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && m->ID != 1328 /* CheckFeatureSupport superseded */) {
            printf("  [%s] severity %d id %d: %.240s\n", step, (int)m->Severity, (int)m->ID, m->pDescription);
            if (seen && (want_id < 0 || m->ID == want_id)) *seen = true;
            n++;
        }
    }
    iq->ClearStoredMessages();
    return n;
}
static ID3D12Resource* buffer(D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{type};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = bytes; d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = flags;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)))) printf("buffer failed\n");
    return r;
}
static const UINT64 B = 4096;      // data: dword i holds 0x10000 + i
static const UINT64 OUTB = 1024;   // results: 256 dwords
// One dispatch of `cs` with the views below; the data buffer and the results read back. Nonzero: it did not run.
static int run(const void* cs, size_t cs_size, uint32_t* result, uint32_t* after, bool* removed) {
    ID3D12Resource* data = buffer(D3D12_HEAP_TYPE_DEFAULT, B, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource* out = buffer(D3D12_HEAP_TYPE_DEFAULT, OUTB, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource* up = buffer(D3D12_HEAP_TYPE_UPLOAD, B + OUTB + 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* rb = buffer(D3D12_HEAP_TYPE_READBACK, B + OUTB, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!data || !out || !up || !rb) return 2;
    uint32_t* p = nullptr;
    up->Map(0, nullptr, (void**)&p);
    for (unsigned i = 0; i < B / 4; i++) p[i] = 0x10000 + i;
    for (unsigned i = 0; i < OUTB / 4; i++) p[B / 4 + i] = 0xdeadbeef;
    p[(B + OUTB) / 4] = 0xffffffffu; p[(B + OUTB) / 4 + 1] = 0;   // b0: big, zero
    up->Unmap(0, nullptr);
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap* heap = nullptr;
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto at = [&](int i) { D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += i * inc; return h; };
    messages += drain("setup");
    auto srv = [&](int slot, UINT64 first, UINT count, UINT stride, ID3D12Resource* res, const char* what) {
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Format = DXGI_FORMAT_UNKNOWN; s.Buffer.FirstElement = first; s.Buffer.NumElements = count; s.Buffer.StructureByteStride = stride;
        dev->CreateShaderResourceView(res, &s, at(slot));
        messages += drain(what);
    };
    auto uav = [&](int slot, UINT64 first, UINT count, ID3D12Resource* res, const char* what) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; u.Format = DXGI_FORMAT_UNKNOWN;
        u.Buffer.FirstElement = first; u.Buffer.NumElements = count; u.Buffer.StructureByteStride = 4;
        dev->CreateUnorderedAccessView(res, nullptr, &u, at(slot));
        messages += drain(what);
    };
    srv(0, 1, 5, 4, data, "dword SRV at byte 4");
    srv(1, 2 + 16, 3, 4, data, "dword SRV at byte 72 (8 mod 16)");
    srv(2, 3 + 32, 3, 4, data, "dword SRV at byte 140 (12 mod 16)");
    for (int k : {3, 4, 5, 7}) srv(k, 0, 0, 4, nullptr, "null dword SRV (unused entry)");
    srv(6, 43, 2, 24, data, "structured stride 24 SRV at byte 1032, 2 elements");
    srv(8, 0, 0, 4, nullptr, "null dword SRV, NumElements 0");
    srv(9, 0, 1, 4, nullptr, "null dword SRV, NumElements 1");
    uav(10, 21, 3, data, "dword UAV at byte 84");
    uav(11, 41, 4, data, "dword UAV at byte 164");
    uav(12, 0, UINT(OUTB / 4), out, "results UAV");
    uav(13, 0, 0, nullptr, "null dword UAV, NumElements 0");
    uav(14, 0, 1, nullptr, "null dword UAV, NumElements 1");
    {   // a dword UAV at byte 84 WITH a counter (gate M1: the counter stays attached): creation only
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; u.Format = DXGI_FORMAT_UNKNOWN;
        u.Buffer.FirstElement = 21; u.Buffer.NumElements = 3; u.Buffer.StructureByteStride = 4; u.Buffer.CounterOffsetInBytes = 0;
        dev->CreateUnorderedAccessView(data, out, &u, at(15));
        messages += drain("dword UAV at byte 84 with a counter");
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 10, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 5, 0, 0, 10}};
    D3D12_ROOT_PARAMETER params[4]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; params[0].DescriptorTable = {2, ranges};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; params[2].Descriptor = {0, 1};
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; params[3].Descriptor = {0, 1};
    D3D12_ROOT_SIGNATURE_DESC rsd{4, params};
    ID3DBlob *blob = nullptr, *err = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return 2;
    ID3D12RootSignature* rs = nullptr;
    dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = rs; pd.CS = {cs, cs_size};
    ID3D12PipelineState* pso = nullptr;
    if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) { printf("pipeline failed\n"); drain("pipeline"); return 2; }
    ID3D12CommandQueue* q = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    ID3D12CommandAllocator* ca = nullptr;
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca));
    ID3D12GraphicsCommandList* cl = nullptr;
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl));
    D3D12_RESOURCE_BARRIER b[2]{};
    auto barrier = [&](D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        for (int i = 0; i < 2; i++) {
            b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[i].Transition.pResource = i ? out : data;
            b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b[i].Transition.StateBefore = from; b[i].Transition.StateAfter = to;
        }
        cl->ResourceBarrier(2, b);
    };
    barrier(D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyBufferRegion(data, 0, up, 0, B);
    cl->CopyBufferRegion(out, 0, up, B, OUTB);
    barrier(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->SetComputeRootSignature(rs);
    cl->SetDescriptorHeaps(1, &heap);
    cl->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
    cl->SetComputeRootConstantBufferView(1, up->GetGPUVirtualAddress() + B + OUTB);
    cl->SetComputeRootShaderResourceView(2, data->GetGPUVirtualAddress() + 2052);   // dword 513, 4 mod 16
    cl->SetComputeRootUnorderedAccessView(3, data->GetGPUVirtualAddress() + 3080);  // dword 770, 8 mod 16
    cl->SetPipelineState(pso);
    cl->Dispatch(1, 1, 1);
    barrier(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->CopyBufferRegion(rb, 0, data, 0, B);
    cl->CopyBufferRegion(rb, B, out, 0, OUTB);
    cl->Close();
    messages += drain("recording");
    q->ExecuteCommandLists(1, (ID3D12CommandList**)&cl);
    ID3D12Fence* fence = nullptr;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    q->Signal(fence, 1);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, ev);
    if (WaitForSingleObject(ev, 20000) != WAIT_OBJECT_0) { printf("the dispatch did not finish in 20 s\n"); return 2; }
    if (FAILED(dev->GetDeviceRemovedReason())) { *removed = true; return 2; }
    uint32_t* m = nullptr;
    rb->Map(0, nullptr, (void**)&m);
    memcpy(after, m, B);
    memcpy(result, m + B / 4, OUTB);
    rb->Unmap(0, nullptr);
    return 0;
}
static int bad;
static void check(const char* what, uint32_t got, uint32_t want) {
    if (got != want) bad++;
    if (got != want) printf("  %-64s %08x != WANT %08x\n", what, got, want);
}
int main(int argc, char** argv) {
    if (argc < 2 || (strcmp(argv[1], "warp") && strcmp(argv[1], "host"))) return 64;
    const bool warp = !strcmp(argv[1], "warp");
    const char* control = argc > 3 && !strcmp(argv[2], "--control") ? argv[3] : "";
    ID3D12Debug1* dbg = nullptr;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) {
        dbg->EnableDebugLayer();
        dbg->SetEnableGPUBasedValidation(warp);
    } else {
        printf("dword_probe_test: no debug layer\n");
        return 2;
    }
    IDXGIFactory6* f = nullptr;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&f));
    IDXGIAdapter1* a = nullptr;
    if (warp) f->EnumWarpAdapter(IID_PPV_ARGS(&a));
    else f->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a));
    DXGI_ADAPTER_DESC1 ad{};
    if (a) a->GetDesc1(&ad);
    printf("dword_probe_test: adapter %ls (vendor %04x), debug layer on, GPU-based validation %s\n", ad.Description, ad.VendorId,
           warp ? "on" : "off");
    if (FAILED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)))) return 2;
    dev->QueryInterface(IID_PPV_ARGS(&iq));
    if (iq) iq->SetMuteDebugOutput(TRUE);
    static uint32_t o[256], m[1024];
    bool removed = false;
    if (!strcmp(control, "raw12")) {
        if (!warp) return 64;   // (a removed hardware device is not a test)
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
        ID3D12DescriptorHeap* heap = nullptr;
        dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
        ID3D12Resource* data = buffer(D3D12_HEAP_TYPE_DEFAULT, B, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Format = DXGI_FORMAT_R32_TYPELESS; s.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        s.Buffer.FirstElement = 3 + 32; s.Buffer.NumElements = 3;   // byte 140: 12 mod 16
        dev->CreateShaderResourceView(data, &s, heap->GetCPUDescriptorHandleForHeapStart());
        bool seen = false;
        drain("control raw12", -1, &seen);
        removed = FAILED(dev->GetDeviceRemovedReason());
        printf("control raw12: a raw view at 12 bytes past 16: %s%s (must be refused)\n", seen ? "debug-layer error" : "no message",
               removed ? ", device removed" : "");
        return seen || removed ? 1 : 0;
    }
    if (!strcmp(control, "stride")) {
        if (!warp) return 64;
        bool seen = false;
        const int rc = run(xs_dword_probe_mismatch, sizeof xs_dword_probe_mismatch, o, m, &removed);
        drain("control stride", 1387, &seen);
        printf("control stride: a stride-4 declaration on a stride-24 view: %s (rc %d; must be reported)\n",
               seen ? "GPU-based validation id 1387" : "no message", rc);
        return seen ? 1 : 0;
    }
    if (run(xs_dword_probe_main, sizeof xs_dword_probe_main, o, m, &removed)) {
        printf("dword_probe_test: the dispatch did not run%s\n", removed ? " (device removed)" : "");
        drain("removed");
        return 2;
    }
    messages += drain("dispatch");
    check("ran to the end", o[127], 0x600DF00D);
    check("a4 GetDimensions elements", o[0], 5);
    check("a4 GetDimensions stride", o[1], 4);
    for (unsigned k = 0; k < 5; k++) check("a4[k] = dword 1 + k (4 mod 16)", o[2 + k], 0x10001 + k);
    check("a4[5] out of range", o[7], 0);
    check("a4[0xffffffff]", o[8], 0);
    check("a4[0x3fffffff]", o[9], 0);
    for (unsigned k = 0; k < 3; k++) check("a8[k] = dword 18 + k (8 mod 16)", o[10 + k], 0x10012 + k);
    check("a8[3] out of range", o[13], 0);
    for (unsigned k = 0; k < 3; k++) check("a12[k] = dword 35 + k (12 mod 16)", o[14 + k], 0x10023 + k);
    check("a12[3] out of range", o[17], 0);
    check("w[0] (dword 21)", m[21], 0xA0);
    check("w[1] after +5 (dword 22)", m[22], 0xA6);
    check("w[2] (dword 23)", m[23], 0xA2);
    check("dword 20 before the view untouched", m[20], 0x10014);
    check("dword 24 (w[3]: store, exchange, or out of range) untouched", m[24], 0x10018);
    check("dword 28 (w[7]: add out of range) untouched", m[28], 0x1001c);
    check("InterlockedAdd old", o[18], 0xA1);
    check("InterlockedAdd out of range returns 0", o[19], 0);
    check("InterlockedExchange out of range returns 0", o[20], 0);
    check("InterlockedCompareExchange at 0xffffffff returns 0", o[21], 0);
    check("InterlockedOr out of range returns 0", o[22], 0);
    check("signed InterlockedMin old (int declaration)", o[23], 0x1002b);
    check("dword 43 after signed min(-1)", m[43], 0xffffffff);
    check("signed InterlockedMax out of range returns 0", o[24], 0);
    check("dword 50 (wi[9] out of range) untouched", m[50], 0x10032);
    for (unsigned k = 0; k < 4; k++) check("root SRV dword k = dword 513 + k (4 mod 16)", o[100 + k], 0x10201 + k);
    check("root UAV store 0 (dword 770, 8 mod 16)", m[770], 0xB0);
    check("root UAV store 1 (dword 771)", m[771], 0xB1);
    check("root UAV load 2 (dword 772)", o[104], 0x10304);
    check("dword 769 before the root UAV untouched", m[769], 0x10301);
    for (unsigned k = 110; k <= 118; k++) check("null dword views: GetDimensions, loads, atomic old: 0", o[k], 0);
    printf("dword_probe_test %s: %d value(s) differ, %d debug-layer message(s)\n", argv[1], bad, messages);
    return bad || messages;
}
