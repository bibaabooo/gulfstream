// Find the first binary32 giving each next RGB/alpha code in a real 3D UAV.
// Every submitted batch writes just 1024 texels. Each batch finishes before its input is reused.
static bool volume_thresholds(Bench& b, const std::vector<uint8_t>& code, unsigned& wrong) {
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].DescriptorTable = {1, &range};
    D3D12_ROOT_SIGNATURE_DESC rd{2, params};
    ComPtr<ID3DBlob> signature, errors;
    HRESULT hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &errors);
    CHECK(hr, "threshold root signature");
    ComPtr<ID3D12RootSignature> root;
    hr = b.dev->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&root));
    CHECK(hr, "threshold root");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {code.data(), code.size()};
    ComPtr<ID3D12PipelineState> pso;
    hr = b.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    CHECK(hr, "threshold pipeline");
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> heap;
    hr = b.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    CHECK(hr, "threshold view heap");
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    desc.Width = 1024;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> target;
    hr = b.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&target));
    CHECK(hr, "threshold volume");
    b.dev->CreateUnorderedAccessView(target.Get(), nullptr, nullptr, heap->GetCPUDescriptorHandleForHeapStart());
    uint32_t inputs[1024][2]{}, results[1024]{};
    auto batch = [&]() {
        void* mapped = nullptr;
        HRESULT hr = b.upload->Map(0, nullptr, &mapped);
        CHECK(hr, "threshold input");
        memcpy(mapped, inputs, sizeof inputs);
        b.upload->Unmap(0, nullptr);
        hr = b.alloc->Reset(); CHECK(hr, "threshold allocator reset");
        hr = b.list->Reset(b.alloc.Get(), pso.Get()); CHECK(hr, "threshold list reset");
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        b.list->SetDescriptorHeaps(1, heaps);
        b.list->SetComputeRootSignature(root.Get());
        b.list->SetComputeRootShaderResourceView(0, b.upload->GetGPUVirtualAddress());
        b.list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        b.list->Dispatch(16, 1, 1);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        b.list->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION from{target.Get()}, to{b.readback[0].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = {0, {desc.Format,1024,1,1,4096}};
        b.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        b.list->ResourceBarrier(1, &barrier);
        hr = b.list->Close(); CHECK(hr, "threshold list close");
        ID3D12CommandList* lists[] = {b.list.Get()};
        b.queue->ExecuteCommandLists(1, lists);
        if (!b.wait() || FAILED(b.dev->GetDeviceRemovedReason())) return false;
        hr = b.readback[0]->Map(0, nullptr, &mapped); CHECK(hr, "threshold readback");
        memcpy(results, mapped, sizeof results);
        b.readback[0]->Unmap(0, nullptr);
        return true;
    };

    // Binary64 represents a binary32 multiplied by 1023 exactly. Bracket each
    // rational half-step between adjacent input words, including the exact tie at 0.5.
    for (unsigned side = 0; side < 2; ++side) {
        for (unsigned j = 0; j < 1023; ++j) for (unsigned c = 0; c < 2; ++c) {
            const unsigned levels = c ? 3 : 1023, edge = j % levels;
            const double half = edge + 0.5;
            float at = float(half / levels);
            uint32_t bits; memcpy(&bits, &at, 4);
            if (double(at) * levels < half) ++bits;
            inputs[j][c] = bits - 1 + side;
        }
        if (!batch()) return false;
        for (unsigned j = 0; j < 1023; ++j) {
            const uint32_t rgb = j + side, alpha = (j % 3) + side;
            wrong += results[j] != (rgb | rgb << 10 | rgb << 20 | alpha << 30);
        }
    }
    const uint32_t specials[] = {0,0x80000000,1,0x80000001,0xff800000,0x7f800000,0x7fc00000,0xffc00000,
        0x7f800001,0x3f000000,0x3f800000,0x3f800001,0xbf800000,0x7f7fffff,0xff7fffff};
    const uint32_t expected[] = {0,0,0,0,0,~0u,0,0,0,0xa0080200u,~0u,~0u,0,~0u,0};
    for (unsigned i = 0; i < _countof(specials); ++i) inputs[i][0] = inputs[i][1] = specials[i];
    if (!batch()) return false;
    for (unsigned i = 0; i < _countof(specials); ++i) wrong += results[i] != expected[i];
    printf("volume: both adjacent binary32 inputs at 1023 RGB and 3 alpha transitions, 15 specials\n");
    return true;
}
