// Title-size timing fixture for the translated FP16 wave reduction.
// Usage: dpp_f16_timing.exe <translated DXIL> <groups 1..256> (through gpurun).
// Synthetic homogeneous inputs and title-observed view formats; no game data in this file.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>
using Microsoft::WRL::ComPtr;
void ck(HRESULT hr, const char* w) {
    if (FAILED(hr)) {
        fprintf(stderr, "%s: HRESULT %08lx\n", w, (unsigned long)hr);
        exit(2);
    }
}
D3D12_HEAP_PROPERTIES hp(D3D12_HEAP_TYPE t) {
    D3D12_HEAP_PROPERTIES p{};
    p.Type = t;
    p.CreationNodeMask = p.VisibleNodeMask = 1;
    return p;
}
D3D12_RESOURCE_DESC buf(UINT64 n, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = n;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}
ComPtr<ID3D12Resource> make(ID3D12Device* d, UINT64 n, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                            D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    auto h = hp(type);
    auto r = buf(n, flags);
    ComPtr<ID3D12Resource> p;
    ck(d->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &r, state, nullptr, IID_PPV_ARGS(&p)), "resource");
    return p;
}
void transition(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER t{};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    l->ResourceBarrier(1, &t);
}
int main(int argc, char** argv) {
    if (argc != 3)
        return 64;
    const unsigned groups = atoi(argv[2]);
    if (groups == 0 || groups > 256)
        return 64;
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<char> code((std::istreambuf_iterator<char>(in)), {});
    if (code.empty())
        return 64;
    ComPtr<IDXGIFactory6> f;
    ck(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "factory");
    ComPtr<IDXGIAdapter1> a;
    ck(f->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)), "adapter");
    DXGI_ADAPTER_DESC1 ad{};
    a->GetDesc1(&ad);
    wprintf(L"%ls\n", ad.Description);
    if (ad.VendorId != 0x10de)
        return 2;
    ComPtr<ID3D12Device> d;
    ck(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d)), "device");
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o{};
    ck(d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o, sizeof o), "wave features");
    if (o.WaveLaneCountMin != 32 || o.WaveLaneCountMax != 32)
        return 2;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> q;
    ck(d->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "queue");
    ComPtr<ID3D12CommandAllocator> al;
    ck(d->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&al)), "allocator");
    ComPtr<ID3D12GraphicsCommandList> l;
    ck(d->CreateCommandList(0, qd.Type, al.Get(), nullptr, IID_PPV_ARGS(&l)), "list");
    ComPtr<ID3D12Fence> fence;
    ck(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    HANDLE event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (!event)
        return 2;
    UINT64 seq = 0;
    auto submit = [&] {
        ck(l->Close(), "close");
        ID3D12CommandList* lists[] = {l.Get()};
        q->ExecuteCommandLists(1, lists);
        ck(q->Signal(fence.Get(), ++seq), "signal");
        ck(fence->SetEventOnCompletion(seq, event), "event");
        if (WaitForSingleObject(event, 5000) != WAIT_OBJECT_0) {
            fprintf(stderr, "GPU wait timed out, removed %08lx\n", (unsigned long)d->GetDeviceRemovedReason());
            exit(2);
        }
        ck(d->GetDeviceRemovedReason(), "removal");
        ck(al->Reset(), "allocator reset");
        ck(l->Reset(al.Get(), nullptr), "list reset");
    };
    D3D12_DESCRIPTOR_RANGE ranges[3] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 100, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 200, 3},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 100, 6}};
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {3, ranges};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 95, 1};
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 2;
    rs.pParameters = p;
    ComPtr<ID3DBlob> sig, err;
    ck(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err), "serialize root");
    ComPtr<ID3D12RootSignature> root;
    ck(d->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root)), "root");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {code.data(), code.size()};
    ComPtr<ID3D12PipelineState> pso;
    ck(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)), "pipeline");
    const UINT rows = groups * 16, cols = 256, outputBase = 65536;
    const UINT values = rows * cols / 4;
    const UINT64 aBytes = UINT64(values) * 8, bBytes = UINT64(outputBase + rows + 256) * 2;
    // u1 and u2 are two typed views of one allocation, as seen in the title's frame dump; homogeneous inputs are
    // independently checkable (every matrix row dot product is cols * 1 * 1). Output starts well past the inputs.
    auto A = make(d.Get(), aBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    auto B = make(d.Get(), bBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    auto upA = make(d.Get(), aBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto upB = make(d.Get(), bBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto C = make(d.Get(), 32, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint16_t* z = nullptr;
    ck(upA->Map(0, nullptr, (void**)&z), "map A");
    std::fill_n(z, aBytes / 2, uint16_t(0x3c00));
    upA->Unmap(0, nullptr);
    ck(upB->Map(0, nullptr, (void**)&z), "map B");
    std::fill_n(z, bBytes / 2, uint16_t(0x3c00));
    std::fill_n(z + outputBase, rows, uint16_t(0xdead));
    upB->Unmap(0, nullptr);
    uint32_t* w = nullptr;
    ck(C->Map(0, nullptr, (void**)&w), "map C");
    const uint32_t constants[] = {outputBase / 8, 0, 0, 0, 1, cols, rows, 0};
    std::copy_n(constants, 8, w);
    C->Unmap(0, nullptr);
    l->CopyBufferRegion(A.Get(), 0, upA.Get(), 0, aBytes);
    l->CopyBufferRegion(B.Get(), 0, upB.Get(), 0, bBytes);
    transition(l.Get(), A.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(l.Get(), B.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    submit();
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 7;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> heap;
    ck(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "heap");
    const UINT inc = d->GetDescriptorHandleIncrementSize(hd.Type);
    auto at = [&](unsigned n) {
        auto h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += UINT64(n) * inc;
        return h;
    };
    for (unsigned n = 0; n < 6; n++) {
        unsigned slot = n % 3;
        bool integer = n >= 3;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Format = slot == 2 ? (integer ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R16_FLOAT)
                             : (integer ? DXGI_FORMAT_R16G16B16A16_UINT : DXGI_FORMAT_R16G16B16A16_FLOAT);
        u.Buffer.NumElements = slot == 0 ? values : unsigned(bBytes / (slot == 2 ? 2 : 8));
        d->CreateUnorderedAccessView(integer ? (slot == 0 ? A.Get() : B.Get()) : nullptr, nullptr, &u, at(n));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC sr{};
    sr.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sr.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sr.Format = DXGI_FORMAT_UNKNOWN;
    sr.Buffer.NumElements = 8;
    sr.Buffer.StructureByteStride = 4;
    d->CreateShaderResourceView(C.Get(), &sr, at(6));
    auto r = make(d.Get(), bBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    auto ts = make(d.Get(), 16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_QUERY_HEAP_DESC th{};
    th.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    th.Count = 2;
    ComPtr<ID3D12QueryHeap> query;
    ck(d->CreateQueryHeap(&th, IID_PPV_ARGS(&query)), "timestamp heap");
    UINT64 freq = 0;
    ck(q->GetTimestampFrequency(&freq), "timestamp frequency");
    std::vector<double> times;
    for (unsigned k = 0; k < 11; k++) {
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        l->SetDescriptorHeaps(1, heaps);
        l->SetComputeRootSignature(root.Get());
        l->SetPipelineState(pso.Get());
        l->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        l->SetComputeRoot32BitConstant(1, 0, 0);
        l->EndQuery(query.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        l->Dispatch(groups, 1, 1);
        l->EndQuery(query.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = B.Get();
        l->ResourceBarrier(1, &u);
        l->ResolveQueryData(query.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, ts.Get(), 0);
        submit();
        UINT64* t = nullptr;
        ck(ts->Map(0, nullptr, (void**)&t), "map time");
        double ms = 1000.0 * (t[1] - t[0]) / double(freq);
        ts->Unmap(0, nullptr);
        if (k)
            times.push_back(ms);
        printf("dispatch %u: %.4f ms\n", groups, ms);
        if (ms > 20.0) {
            fprintf(stderr, "too slow, stop\n");
            return 3;
        }
    }
    transition(l.Get(), B.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(r.Get(), 0, B.Get(), 0, bBytes);
    submit();
    ck(r->Map(0, nullptr, (void**)&z), "map result");
    unsigned bad = 0;
    for (unsigned i = 0; i < rows; i++)
        if (z[outputBase + i] != 0x5c00) {
            if (bad++ < 5)
                printf("row %u: %04x expected 5c00\n", i, z[outputBase + i]);
        }
    r->Unmap(0, nullptr);
    std::sort(times.begin(), times.end());
    printf("rows %u differences %u; GPU ms p50 %.4f max %.4f\n", rows, bad, times[times.size() / 2], times.back());
    CloseHandle(event);
    return bad ? 1 : 0;
}
