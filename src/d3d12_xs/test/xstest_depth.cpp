// xstest --d16s8: the console's D16_UNORM_S8_UINT (118) on the host (xs_resource.cpp host_format). Checks:
//   1. a committed 118 depth texture with a 118 clear value is made (as R16_TYPELESS) and counted;
//   2. a pipeline with DSVFormat 118 and the depth test on is real; the same with the stencil test on stays a stand-in
//      (the host has no 16-bit depth format with stencil);
//   3. a clear of depth and stencil through a 118 view clears the depth (the stencil part goes to the stencil home or is
//      left out, counted either way: never to the host's depth view), a
//      draw at z = 0.123456789 writes the 16-bit value round(z * 65535) = 8091, the texels outside it keep the clear
//      value 65535: read back through a copy of plane 0 in the console's 2-byte footprint (format 119). A 32-bit or
//      24-bit stand-in fails this (it stores z itself or 24 bits of it);
//   4. a (legacy) transition of plane 1 alone is left out (counted), a view of plane 1 (format 120) is a view of the
//      stencil home (xs_twin.cpp; xstest --depth-twin checks what it reads) or, with XL_DEPTH_TWIN=0, a null view;
//   5. the stencil-less mark of a 118 depth view follows CopyDescriptors / CopyDescriptorsSimple: a D24S8 view copied
//      over a marked entry gets its stencil clear, a 118 view copied to another entry has its stencil part left out.
//      Control XL_D16S8_DSV_COPY_MARKS=0 must FAIL check 5 (build.cmd).
#include <d3d12_xs.h>

#include <cstdio>
#include <cstring>
#include <memory>

#include "xs_test.h"
#include "xstest_depth_array_cs.h"
#include "xstest_vs.h"

namespace {

int g_failed, g_checks;
#define EXPECT(what)                                                     \
    do {                                                                 \
        g_checks++;                                                      \
        if (!(what)) {                                                   \
            printf("FAILED: %s (line %d)\n", #what, __LINE__);           \
            g_failed++;                                                  \
        }                                                                \
    } while (0)
#define HR(what)                                                         \
    do {                                                                 \
        HRESULT hr_ = (what);                                            \
        if (FAILED(hr_)) {                                               \
            printf("FAILED %#lx: %s (line %d)\n", hr_, #what, __LINE__); \
            return 1;                                                    \
        }                                                                \
    } while (0)

uint64_t counter(const char* name) {
    static decltype(&XsTestCounter) fn =
        (decltype(fn))GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    return fn ? fn(name) : ~0ull;
}
// Stencil parts of clears of 118 views kept from the host's depth view: left out, or cleared on the stencil home.
uint64_t stencil_parts_away() { return counter("d16s8_stencil_clears") + counter("twin_stencil_clears"); }

int depth_array_srv_test(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list,
                         ID3D12Fence* fence, HANDLE event) {
    const auto release = [](auto* resource) { resource->Release(); };
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = texture.Height = 4;
    texture.DepthOrArraySize = 2;
    texture.MipLevels = texture.SampleDesc.Count = 1;
    texture.Format = DXGI_FORMAT_R16_TYPELESS;
    texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    ID3D12Resource* depth = nullptr;
    HR(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&depth)));
    std::unique_ptr<ID3D12Resource, decltype(release)> own_depth(depth, release);

    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap* dsv_heap = nullptr;
    HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&dsv_heap)));
    std::unique_ptr<ID3D12DescriptorHeap, decltype(release)> own_dsv(dsv_heap, release);
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* views = nullptr;
    HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&views)));
    std::unique_ptr<ID3D12DescriptorHeap, decltype(release)> own_views(views, release);

    constexpr UINT expected[] = {0x5555, 0xaaaa};
    auto dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
    auto srv = views->GetCPUDescriptorHandleForHeapStart();
    for (UINT slice = 0; slice < 2; ++slice) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = DXGI_FORMAT_D16_UNORM;
        dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        dd.Texture2DArray.FirstArraySlice = slice;
        dd.Texture2DArray.ArraySize = 1;
        device->CreateDepthStencilView(depth, &dd, dsv);
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, expected[slice] / 65535.0f, 0, 0, nullptr);
        dsv.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R16_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2DArray.MipLevels = 1;
        sd.Texture2DArray.FirstArraySlice = slice;
        sd.Texture2DArray.ArraySize = 1;
        device->CreateShaderResourceView(depth, &sd, srv);
        srv.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }

    D3D12_DESCRIPTOR_RANGE1 range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
    D3D12_ROOT_PARAMETER1 params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1.NumParameters = 2;
    rd.Desc_1_1.pParameters = params;
    ID3DBlob* blob = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rd, &blob, nullptr));
    std::unique_ptr<ID3DBlob, decltype(release)> own_blob(blob, release);
    ID3D12RootSignature* rs = nullptr;
    HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs)));
    std::unique_ptr<ID3D12RootSignature, decltype(release)> own_rs(rs, release);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = rs;
    pd.CS = {xstest_depth_array_cs, sizeof xstest_depth_array_cs};
    ID3D12PipelineState* pipeline = nullptr;
    const uint64_t real = counter("real_pipelines");
    HR(device->CreateComputePipelineState(&pd, IID_GRAPHICS_PPV_ARGS(&pipeline)));
    std::unique_ptr<ID3D12PipelineState, decltype(release)> own_pipeline(pipeline, release);
    const ULONGLONG deadline = GetTickCount64() + 10000;
    while (counter("real_pipelines") == real && GetTickCount64() < deadline) Sleep(10);
    if (counter("real_pipelines") == real) return 1;

    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 65536;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* output = nullptr;
    HR(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&output)));
    std::unique_ptr<ID3D12Resource, decltype(release)> own_output(output, release);
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* readback = nullptr;
    HR(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                       nullptr, IID_GRAPHICS_PPV_ARGS(&readback)));
    std::unique_ptr<ID3D12Resource, decltype(release)> own_readback(readback, release);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {depth, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(1, &barrier);
    list->SetDescriptorHeaps(1, &views);
    list->SetComputeRootSignature(rs);
    list->SetPipelineState(pipeline);
    list->SetComputeRootUnorderedAccessView(0, output->GetGPUVirtualAddress());
    list->SetComputeRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
    list->Dispatch(1, 1, 1);
    barrier.Transition = {output, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(readback, 0, output, 0, sizeof expected);
    HR(list->Close());
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    HR(queue->Signal(fence, 1));
    if (fence->GetCompletedValue() < 1) {
        HR(fence->SetEventOnCompletion(1, event));
        if (WaitForSingleObject(event, 10000) != WAIT_OBJECT_0) return 1;
    }

    const D3D12_RANGE range_read{0, sizeof expected}, no_write{0, 0};
    void* mapped = nullptr;
    HR(readback->Map(0, &range_read, &mapped));
    UINT got[2];
    memcpy(got, mapped, sizeof got);
    readback->Unmap(0, &no_write);
    printf("Array depth SRV readback: slice 0 = %#x (expected %#x), slice 1 = %#x (expected %#x)\n",
           got[0], expected[0], got[1], expected[1]);
    return got[0] == expected[0] && got[1] == expected[1] ? 0 : 3;
}

}  // namespace

int d16s8_tests(bool array_srv_only) {
    printf("xstest %s\n", array_srv_only ? "--depth-array-srv" : "--d16s8");
    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    D3D12ConfigureVirtualMemoryX(&memory);
    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    ID3D12Device* device = nullptr;
    HR(D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&device)));
    D3D12XBOX_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    HR(device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&queue)));
    ID3D12CommandAllocator* allocator = nullptr;
    HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&allocator)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12GraphicsCommandList* list = nullptr;
    HR(device->CreateCommandListX(&ld, allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&list)));
    ID3D12Fence* fence = nullptr;
    HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&fence)));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (array_srv_only) {
        const int result = depth_array_srv_test(device, queue, list, fence, event);
        CloseHandle(event);
        fence->Release();
        list->Release();
        allocator->Release();
        queue->Release();
        device->Release();
        return result;
    }

    // 1. The depth texture.
    const UINT W = 64, H = 64;
    const uint64_t textures0 = counter("d16s8_textures");
    D3D12_HEAP_PROPERTIES gpu_heap{};
    gpu_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = W;
    td.Height = H;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = (DXGI_FORMAT)118;   // DXGI_FORMAT_D16_UNORM_S8_UINT
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = td.Format;
    clear.DepthStencil.Depth = 1.0f;
    clear.DepthStencil.Stencil = 7;
    ID3D12Resource* depth = nullptr;
    const HRESULT made = device->CreateCommittedResource(&gpu_heap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                         &clear, IID_GRAPHICS_PPV_ARGS(&depth));
    printf("1. D16_UNORM_S8_UINT texture %u x %u: %#lx, counted %llu\n", W, H, made, counter("d16s8_textures") - textures0);
    EXPECT(SUCCEEDED(made));
    EXPECT(counter("d16s8_textures") == textures0 + 1);
    if (FAILED(made)) {
        return 3;
    }

    // Views: a depth view in 118 and one without a description; a data view of plane 1 (120).
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap* dsv_heap = nullptr;
    HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&dsv_heap)));
    const UINT dsv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart(), dsv_null = dsv;
    dsv_null.ptr += dsv_size;
    D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = td.Format;
    dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(depth, &dd, dsv);
    device->CreateDepthStencilView(depth, nullptr, dsv_null);
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* view_heap = nullptr;
    HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&view_heap)));
    const uint64_t stencil_views0 = counter("d16s8_stencil_views"), stencil_srvs0 = counter("twin_stencil_srvs");
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = (DXGI_FORMAT)119;   // R16_UNORM_X8_TYPELESS: the depth plane
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(depth, &sd, view_heap->GetCPUDescriptorHandleForHeapStart());
    sd.Format = (DXGI_FORMAT)120;   // X16_TYPELESS_G8_UINT: the stencil plane
    sd.Texture2D.PlaneSlice = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE second = view_heap->GetCPUDescriptorHandleForHeapStart();
    second.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device->CreateShaderResourceView(depth, &sd, second);
    const uint64_t stencil_views = counter("d16s8_stencil_views") - stencil_views0;
    const uint64_t stencil_srvs = counter("twin_stencil_srvs") - stencil_srvs0;

    // 2. Pipelines: depth only (no pixel stage, no targets), with the stencil test off and on.
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* blob = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rd, &blob, nullptr));
    ID3D12RootSignature* rs = nullptr;
    HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs)));
    const D3D12_INPUT_ELEMENT_DESC layout[2] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = rs;
    pd.VS = {xstest_vs, sizeof xstest_vs};
    pd.SampleMask = ~0u;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pd.InputLayout = {layout, 2};
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.DSVFormat = td.Format;
    pd.SampleDesc.Count = 1;
    const uint64_t real0 = counter("real_pipelines");
    ID3D12PipelineState* pipeline = nullptr;
    HR(device->CreateGraphicsPipelineState(&pd, IID_GRAPHICS_PPV_ARGS(&pipeline)));
    const ULONGLONG deadline = GetTickCount64() + 20000;
    while (counter("real_pipelines") < real0 + 1 && GetTickCount64() < deadline) {
        Sleep(10);
    }
    const uint64_t real1 = counter("real_pipelines");
    pd.DepthStencilState.StencilEnable = TRUE;
    pd.DepthStencilState.StencilReadMask = pd.DepthStencilState.StencilWriteMask = 0xFF;
    pd.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
    pd.DepthStencilState.BackFace = pd.DepthStencilState.FrontFace;
    ID3D12PipelineState* stencil = nullptr;
    HR(device->CreateGraphicsPipelineState(&pd, IID_GRAPHICS_PPV_ARGS(&stencil)));
    Sleep(500);   // (a real one would have been built by now: the first took far less)
    const uint64_t real2 = counter("real_pipelines");
    printf("2. pipelines with DSV format 118: depth test %s, stencil test %s\n", real1 == real0 + 1 ? "real" : "NOT REAL",
           real2 == real1 ? "a stand-in" : "REAL (the host would test a plane it has not)");
    EXPECT(real1 == real0 + 1);
    EXPECT(real2 == real1);

    // 3. Clear (depth 1, stencil 3), a triangle over the upper left half at z = 0.123456789, a copy of plane 0.
    D3D12_HEAP_PROPERTIES upload{};
    upload.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 64 * 1024;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* vb = nullptr;
    HR(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                       IID_GRAPHICS_PPV_ARGS(&vb)));
    const float z = 0.123456789f;
    const float vertices[3][7] = {{-1, 1, z, 1, 1, 1, 1}, {1, 1, z, 1, 1, 1, 1}, {-1, -1, z, 1, 1, 1, 1}};
    void* mapped = nullptr;
    HR(vb->Map(0, nullptr, &mapped));
    memcpy(mapped, vertices, sizeof vertices);
    vb->Unmap(0, nullptr);
    D3D12_HEAP_PROPERTIES readback_heap{};
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    const UINT pitch = 256;   // 64 texels of 2 bytes, rows on 256 bytes
    bd.Width = (UINT64)pitch * H;
    ID3D12Resource* readback = nullptr;
    HR(device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                       IID_GRAPHICS_PPV_ARGS(&readback)));
    const uint64_t clears0 = stencil_parts_away(), barriers0 = counter("d16s8_barriers_dropped");
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 3, 0, nullptr);
    list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
    const D3D12_VIEWPORT viewport{0, 0, (float)W, (float)H, 0, 1};
    const D3D12_RECT scissor{0, 0, (LONG)W, (LONG)H};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->SetGraphicsRootSignature(rs);
    list->SetPipelineState(pipeline);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof vertices, sizeof vertices[0]};
    list->IASetVertexBuffers(0, 1, &vbv);
    list->DrawInstanced(3, 1, 0, 0);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = depth;
    b.Transition.Subresource = 1;   // plane 1 (the stencil) alone
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &b);
    b.Transition.Subresource = 0;
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = readback;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Footprint = {(DXGI_FORMAT)119, W, H, 1, pitch};
    from.pResource = depth;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = 0;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    list->ResourceBarrier(1, &b);
    HR(list->Close());
    ID3D12CommandList* lists[1] = {list};
    queue->ExecuteCommandLists(1, lists);
    HR(queue->Signal(fence, 1));
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, event);
        WaitForSingleObject(event, 10000);
    }
    EXPECT(fence->GetCompletedValue() >= 1);
    const uint16_t want = (uint16_t)(z * 65535.0f + 0.5f);   // the D3D rule: round to nearest (+0.5, truncate)
    uint16_t drawn = 0, outside = 0;
    void* back = nullptr;
    const D3D12_RANGE all{0, (SIZE_T)pitch * H};
    if (SUCCEEDED(readback->Map(0, &all, &back))) {
        const unsigned char* rows = (const unsigned char*)back;
        drawn = *(const uint16_t*)(rows + 2 * pitch + 2 * 2);                       // texel (2, 2): inside
        outside = *(const uint16_t*)(rows + (H - 3) * pitch + (W - 3) * 2);         // texel (61, 61): outside
        readback->Unmap(0, nullptr);
    }
    printf("3. depth texel inside the triangle %u (want %u = round(%.9f * 65535)), outside %u (want 65535 from the "
           "clear); stencil parts of clears left out %llu\n",
           drawn, want, z, outside, stencil_parts_away() - clears0);
    EXPECT(want == 8091);
    EXPECT(drawn == want);
    EXPECT(outside == 65535);
    EXPECT(stencil_parts_away() == clears0 + 1);

    // 4. Plane 1.
    const uint64_t dropped = counter("d16s8_barriers_dropped") - barriers0;
    printf("4. transitions of plane 1 left out %llu, views of plane 1 made null %llu, on the stencil home %llu\n", dropped,
           stencil_views, stencil_srvs);
    EXPECT(dropped == 1);
    EXPECT(stencil_views + stencil_srvs == 1);

    // 5. The stencil-less mark follows descriptor copies. A D24_UNORM_S8_UINT texture (a real stencil plane) has its
    // view at entry 3. (b) A 118 view made at entry 2 (marked), then entry 3 copied over it (CopyDescriptors): a clear of
    // its stencil must reach the host. (a) Entry 0 (a 118 view) copied to entry 3 (CopyDescriptorsSimple): the stencil
    // part of a clear of entry 3 must be left out. Control XL_D16S8_DSV_COPY_MARKS=0 (copies leave the marks; the module
    // before 2026-12-02) fails both: (b) drops a real stencil clear, (a) gives the host a stencil clear of a D16 view.
    ID3D12Resource* stencil_target = nullptr;
    {
        D3D12_RESOURCE_DESC sd2 = td;
        sd2.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        D3D12_CLEAR_VALUE sc{};
        sc.Format = sd2.Format;
        sc.DepthStencil.Depth = 1.0f;
        HR(device->CreateCommittedResource(&gpu_heap, D3D12_HEAP_FLAG_NONE, &sd2, D3D12_RESOURCE_STATE_DEPTH_WRITE, &sc,
                                           IID_GRAPHICS_PPV_ARGS(&stencil_target)));
    }
    D3D12_CPU_DESCRIPTOR_HANDLE e2 = dsv, e3 = dsv;
    e2.ptr += 2 * (SIZE_T)dsv_size;
    e3.ptr += 3 * (SIZE_T)dsv_size;
    D3D12_DEPTH_STENCIL_VIEW_DESC d24{};
    d24.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    d24.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(stencil_target, &d24, e3);
    device->CreateDepthStencilView(depth, &dd, e2);   // marked
    const UINT one = 1;
    device->CopyDescriptors(1, &e2, &one, 1, &e3, &one, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);   // entry 2: the D24S8 view
    allocator->Reset();
    HR(list->Reset(allocator, nullptr));
    const uint64_t clears5 = stencil_parts_away();
    list->ClearDepthStencilView(e2, D3D12_CLEAR_FLAG_STENCIL, 1.0f, 5, 0, nullptr);
    const uint64_t over_b = stencil_parts_away() - clears5;
    device->CopyDescriptorsSimple(1, e3, dsv, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);   // entry 3: the 118 view
    list->ClearDepthStencilView(e3, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 5, 0, nullptr);
    const uint64_t over_a = stencil_parts_away() - clears5 - over_b;
    HR(list->Close());
    queue->ExecuteCommandLists(1, lists);
    HR(queue->Signal(fence, 2));
    if (fence->GetCompletedValue() < 2) {
        fence->SetEventOnCompletion(2, event);
        WaitForSingleObject(event, 10000);
    }
    printf("5. stencil parts left out: of a D24S8 view copied over a marked entry %llu (want 0), of a 118 view copied "
           "to another entry %llu (want 1); executed %s\n",
           over_b, over_a, fence->GetCompletedValue() >= 2 ? "yes" : "NO");
    EXPECT(over_b == 0);
    EXPECT(over_a == 1);
    EXPECT(fence->GetCompletedValue() >= 2);
    stencil_target->Release();

    readback->Release();
    vb->Release();
    stencil->Release();
    pipeline->Release();
    rs->Release();
    blob->Release();
    view_heap->Release();
    dsv_heap->Release();
    depth->Release();
    CloseHandle(event);
    fence->Release();
    list->Release();
    allocator->Release();
    queue->Release();
    device->Release();
    printf("d16s8: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 3 : 0;
}
