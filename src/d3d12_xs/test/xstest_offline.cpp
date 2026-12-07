// xstest --offline <folder>: offline graphics pipelines through d3d12_xs, bit for bit against the host-compiled HLSL.
//
// The folder holds what test\xstest_cook.cmd made of test\xstest_offline.hlsl with the console SDK's compiler and its
// PC driver: the state packet, the pipeline metadata and the stage blobs of a vertex pipeline (vp.*) and of a mesh
// pipeline (mesh.*), exactly what a title stores in its shader cache. They are given to DeserializeGraphicsPipelineStateX
// as the title does; the same HLSL compiled for the host goes through CreateGraphicsPipelineState / CreatePipelineState
// (host DXIL passes through). Both are drawn into their own R32G32B32A32_FLOAT target with the same root arguments and
// vertices; every channel of the two pictures must be identical. A negative control (the offline pipeline with other
// constants) must differ. The mesh pipeline is drawn with DispatchMesh(3, 1, 1), the vertex pipeline with nine vertices
// (three triangles, both windings, culling off).
#include <d3d12_xs.h>
#include <xmem.h>

#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>
#include <windows.h>

#include "xstest_ref_vs_main.h"
#include "xstest_ref_ps_main.h"
#include "xstest_ref_ms_main.h"
#include "xstest_ref_msps_main.h"

#define OCHECK(what)                                                    \
    do {                                                                \
        HRESULT hr_ = (what);                                           \
        if (FAILED(hr_)) {                                              \
            printf("FAILED %#lx: %s (line %d)\n", hr_, #what, __LINE__); \
            return 1;                                                   \
        }                                                               \
    } while (0)

namespace {

bool read_file(const std::string& path, std::vector<unsigned char>& out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") || !f) {
        return false;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize((size_t)n);
    bool ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

struct Cooked {
    std::vector<unsigned char> packet, meta, code[7], stage_meta[7];   // ps vs gs es hs ls fs
};
const char* const kStages[7] = {"ps", "vs", "gs", "es", "hs", "ls", "fs"};

bool load(const std::string& prefix, Cooked& c) {
    if (!read_file(prefix + ".packet", c.packet) || !read_file(prefix + ".meta", c.meta)) {
        return false;
    }
    for (int i = 0; i < 7; i++) {
        read_file(prefix + "." + kStages[i] + ".gpu", c.code[i]);
        read_file(prefix + "." + kStages[i] + ".meta", c.stage_meta[i]);
    }
    return true;
}

HRESULT deserialize(ID3D12Device* device, ID3D12RootSignature* root, const Cooked& c, ID3D12PipelineState** out) {
    D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE d{};
    d.pRootSignature = root;
    d.pPacket = (void*)c.packet.data();
    d.PacketSize = c.packet.size();
    d.pMetaData = (void*)c.meta.data();
    d.MetaDataSize = c.meta.size();
    D3D12XBOX_DESERIALIZE_SHADER* s[7] = {&d.PS, &d.VS, &d.GS, &d.ES, &d.HS, &d.LS, &d.FS};
    for (int i = 0; i < 7; i++) {
        if (!c.code[i].empty()) {
            s[i]->pGpuInstructions = c.code[i].data();
            s[i]->GpuInstructionsSize = c.code[i].size();
        }
        if (!c.stage_meta[i].empty()) {
            s[i]->pMetaData = c.stage_meta[i].data();
            s[i]->MetaDataSize = c.stage_meta[i].size();
        }
    }
    return device->DeserializeGraphicsPipelineStateX(&d, IID_GRAPHICS_PPV_ARGS(out));
}

HRESULT root_signature(ID3D12Device* device, bool input_layout, ID3D12RootSignature** out) {
    D3D12_ROOT_PARAMETER1 cbv{};
    cbv.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    cbv.Descriptor.ShaderRegister = 0;
    cbv.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1.NumParameters = 1;
    desc.Desc_1_1.pParameters = &cbv;
    desc.Desc_1_1.Flags = input_layout ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT : D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&desc, &blob, &errors);
    if (SUCCEEDED(hr)) {
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(out));
        blob->Release();
    }
    if (errors) {
        errors->Release();
    }
    return hr;
}

// The state xshader_cook gives a pipeline by default (src\shader\cook.cpp), for the host-compiled references.
void cook_state(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
    for (int k = 0; k < 8; k++) {
        auto& b = d.BlendState.RenderTarget[k];
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE, b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD, b.LogicOp = D3D12_LOGIC_OP_NOOP;
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    d.SampleMask = ~0u;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    d.DepthStencilState.StencilReadMask = d.DepthStencilState.StencilWriteMask = 0xff;
    for (auto* f : {&d.DepthStencilState.FrontFace, &d.DepthStencilState.BackFace}) {
        f->StencilFailOp = f->StencilDepthFailOp = f->StencilPassOp = D3D12_STENCIL_OP_KEEP;
        f->StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    }
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    d.SampleDesc.Count = 1;
}

// The mesh reference as a pipeline-state stream ({kind, value} pairs aligned like pointers).
struct Stream {
    alignas(8) unsigned char bytes[1024];
    size_t size = 0;
    template <class T> void put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE kind, const T& value) {
        struct alignas(void*) Sub {
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE kind;
            T value;
        };
        new (bytes + size) Sub{kind, value};
        size += sizeof(Sub);
    }
};

}  // namespace

int offline_tests(ID3D12Device* device, ID3D12CommandQueue* queue, const char* folder) {
    const std::string dir = folder;
    Cooked vp, mesh;
    if (!load(dir + "\\vp", vp) || !load(dir + "\\mesh", mesh)) {
        printf("offline: the cooked pipelines are not in %s (make them with src\\d3d12_xs\\test\\xstest_cook.cmd)\n", folder);
        return 1;
    }
    ID3D12RootSignature* root_vp = nullptr;
    ID3D12RootSignature* root_mesh = nullptr;
    OCHECK(root_signature(device, true, &root_vp));
    OCHECK(root_signature(device, false, &root_mesh));

    // the four pipelines: offline vertex, host vertex, offline mesh, host mesh
    ID3D12PipelineState* pipe[4] = {};
    OCHECK(deserialize(device, root_vp, vp, &pipe[0]));
    const D3D12_INPUT_ELEMENT_DESC layout[3] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    cook_state(d);
    d.pRootSignature = root_vp;
    d.VS = {xstest_ref_vs_main, sizeof xstest_ref_vs_main};
    d.PS = {xstest_ref_ps_main, sizeof xstest_ref_ps_main};
    d.InputLayout = {layout, 3};
    OCHECK(device->CreateGraphicsPipelineState(&d, IID_GRAPHICS_PPV_ARGS(&pipe[1])));
    OCHECK(deserialize(device, root_mesh, mesh, &pipe[2]));
    {
        Stream s;
        s.put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root_mesh);
        s.put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE{xstest_ref_ms_main, sizeof xstest_ref_ms_main});
        s.put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE{xstest_ref_msps_main, sizeof xstest_ref_msps_main});
        s.put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, d.BlendState);
        s.put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, d.SampleMask);
        s.put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, d.RasterizerState);
        s.put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, d.DepthStencilState);
        D3D12_RT_FORMAT_ARRAY rts{};
        rts.NumRenderTargets = 1;
        rts.RTFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        s.put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, rts);
        s.put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT_UNKNOWN);
        s.put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
        ID3D12Device2* device2 = nullptr;
        OCHECK(device->QueryInterface(IID_GRAPHICS_PPV_ARGS(&device2)));
        D3D12_PIPELINE_STATE_STREAM_DESC sd{s.size, s.bytes};
        OCHECK(device2->CreatePipelineState(&sd, IID_GRAPHICS_PPV_ARGS(&pipe[3])));
        device2->Release();
    }

    // five targets (the fifth: the negative control), their views, one read-back buffer for all
    const UINT W = 256, H = 256, kTargets = 5;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = kTargets;
    ID3D12DescriptorHeap* rtv_heap = nullptr;
    OCHECK(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&rtv_heap)));
    const UINT rtv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_HEAP_PROPERTIES gpu{};
    gpu.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = W, td.Height = H, td.DepthOrArraySize = 1, td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = td.Format;
    ID3D12Resource* target[kTargets] = {};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[kTargets];
    for (UINT i = 0; i < kTargets; i++) {
        OCHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                               IID_GRAPHICS_PPV_ARGS(&target[i])));
        rtv[i] = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv[i].ptr += i * rtv_size;
        device->CreateRenderTargetView(target[i], nullptr, rtv[i]);
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 one = 0;
    device->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &one);
    const UINT64 slice = (one + 65535) & ~65535ull;
    D3D12_HEAP_PROPERTIES rb{};
    rb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = slice * kTargets, bd.Height = 1, bd.DepthOrArraySize = 1, bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* readback = nullptr;
    OCHECK(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                           IID_GRAPHICS_PPV_ARGS(&readback)));
    // vertices (three triangles of both windings) and two constant buffers (the second: the negative control's)
    D3D12_HEAP_PROPERTIES up{};
    up.Type = D3D12_HEAP_TYPE_UPLOAD;
    bd.Width = 64 * 1024;
    ID3D12Resource* buffer = nullptr;
    OCHECK(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                           IID_GRAPHICS_PPV_ARGS(&buffer)));
    unsigned char* mapped = nullptr;
    OCHECK(buffer->Map(0, nullptr, (void**)&mapped));
    struct Vertex { float pos[3], color[4], uv[2]; };
    const Vertex v[9] = {
        {{-0.9f, -0.9f, 0.5f}, {1, 0, 0, 1}, {0, 0}},   {{0.1f, -0.9f, 0.5f}, {0, 1, 0, 1}, {1, 0}},
        {{-0.9f, 0.1f, 0.5f}, {0, 0, 1, 1}, {0, 1}},    {{0.9f, 0.9f, 0.25f}, {1, 1, 0, 0.5f}, {1, 1}},
        {{0.9f, -0.1f, 0.25f}, {0, 1, 1, 1}, {1, 0.25f}}, {{-0.1f, 0.9f, 0.25f}, {1, 0, 1, 1}, {0.25f, 1}},
        {{-0.5f, 0.2f, 0.75f}, {0.5f, 0.5f, 0.5f, 1}, {0, 0}}, {{0.6f, 0.0f, 0.75f}, {0.25f, 0.75f, 1, 1}, {2, 0.5f}},
        {{0.0f, 0.7f, 0.75f}, {1, 0.5f, 0.25f, 1}, {0.5f, 2}}};
    memcpy(mapped, v, sizeof v);
    const float constants[2][8] = {{0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.75f, 0.5f, 1.0f},
                                   {0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.5f, 0.5f, 1.0f}};
    memcpy(mapped + 4096, constants[0], sizeof constants[0]);
    memcpy(mapped + 4096 + 256, constants[1], sizeof constants[1]);
    const D3D12_GPU_VIRTUAL_ADDRESS at = buffer->GetGPUVirtualAddress();

    ID3D12CommandAllocator* allocator = nullptr;
    OCHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&allocator)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12GraphicsCommandList* list = nullptr;
    OCHECK(device->CreateCommandListX(&ld, allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&list)));
    ID3D12GraphicsCommandList6* list6 = nullptr;
    OCHECK(list->QueryInterface(IID_GRAPHICS_PPV_ARGS(&list6)));
    OCHECK(list->Close());
    ID3D12Fence* fence = nullptr;
    OCHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&fence)));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fence_value = 0;

    // The pipelines are built on the module's pool; until they are, their draws are left out (the module never waits).
    // So: draw, read back, and again until every picture has something in it (bounded).
    int result = 2;
    const float zero[4] = {0, 0, 0, 0};
    for (int attempt = 0; attempt < 240; attempt++) {
        OCHECK(allocator->Reset());
        OCHECK(list->Reset(allocator, nullptr));
        const D3D12_VIEWPORT viewport{0, 0, (float)W, (float)H, 0, 1};
        const D3D12_RECT scissor{0, 0, (LONG)W, (LONG)H};
        for (UINT i = 0; i < kTargets; i++) {
            list->ClearRenderTargetView(rtv[i], zero, 0, nullptr);
            list->OMSetRenderTargets(1, &rtv[i], FALSE, nullptr);
            list->RSSetViewports(1, &viewport);
            list->RSSetScissorRects(1, &scissor);
            const bool mesh_pipe = i == 2 || i == 3;
            list->SetGraphicsRootSignature(mesh_pipe ? root_mesh : root_vp);
            list->SetGraphicsRootConstantBufferView(0, at + 4096 + (i == 4 ? 256 : 0));
            list->SetPipelineState(pipe[i == 4 ? 0 : i]);
            if (mesh_pipe) {
                list6->DispatchMesh(3, 1, 1);
            } else {
                list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                const D3D12_VERTEX_BUFFER_VIEW vb{at, sizeof v, sizeof(Vertex)};
                list->IASetVertexBuffers(0, 1, &vb);
                list->DrawInstanced(9, 1, 0, 0);
            }
        }
        for (UINT i = 0; i < kTargets; i++) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = target[i];
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION to{}, from{};
            to.pResource = readback;
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint = fp;
            to.PlacedFootprint.Offset = slice * i;
            from.pResource = target[i];
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            list->ResourceBarrier(1, &b);
        }
        OCHECK(list->Close());
        ID3D12CommandList* lists[1] = {list};
        queue->ExecuteCommandLists(1, lists);
        OCHECK(queue->Signal(fence, ++fence_value));
        if (fence->GetCompletedValue() < fence_value) {
            OCHECK(fence->SetEventOnCompletion(fence_value, event));
            WaitForSingleObject(event, 10000);
        }
        if (fence->GetCompletedValue() < fence_value) {
            printf("offline: FAILED: the GPU did not finish (fence at %llu of %llu)\n", fence->GetCompletedValue(), fence_value);
            return 1;
        }
        const unsigned char* pixels = nullptr;
        OCHECK(readback->Map(0, nullptr, (void**)&pixels));
        // values written (not zero) per picture; values that differ between a pair
        size_t written[kTargets] = {};
        auto channel = [&](UINT t, UINT x, UINT y, UINT c) {
            return *(const unsigned*)(pixels + slice * t + fp.Offset + (size_t)y * fp.Footprint.RowPitch + x * 16 + c * 4);
        };
        size_t differ_vp = 0, differ_mesh = 0, differ_negative = 0;
        for (UINT y = 0; y < H; y++) {
            for (UINT x = 0; x < W; x++) {
                for (UINT c = 0; c < 4; c++) {
                    for (UINT t = 0; t < kTargets; t++) {
                        written[t] += channel(t, x, y, c) != 0;
                    }
                    differ_vp += channel(0, x, y, c) != channel(1, x, y, c);
                    differ_mesh += channel(2, x, y, c) != channel(3, x, y, c);
                    differ_negative += channel(4, x, y, c) != channel(1, x, y, c);
                }
            }
        }
        readback->Unmap(0, nullptr);
        bool all = true;
        for (UINT t = 0; t < kTargets; t++) {
            all = all && written[t] > 1000;
        }
        if (!all && attempt + 1 < 240) {
            Sleep(250);   // a pipeline is still being built
            continue;
        }
        printf("offline vertex pipeline (DeserializeGraphicsPipelineStateX): %zu values written, host-compiled %zu: %zu "
               "differ\n",
               written[0], written[1], differ_vp);
        printf("offline mesh pipeline (DispatchMesh(3, 1, 1)): %zu values written, host-compiled %zu: %zu differ\n",
               written[2], written[3], differ_mesh);
        printf("negative control (the offline vertex pipeline with other constants): %zu values differ (must not be 0)\n",
               differ_negative);
        const bool ok = all && differ_vp == 0 && differ_mesh == 0 && differ_negative > 0;
        printf(ok ? "PASS: offline graphics and mesh pipelines are bit-identical to the host-compiled HLSL (after %d "
                    "attempts)\n"
                  : "FAIL: offline pipelines (after %d attempts)\n",
               attempt + 1);
        result = ok ? 0 : 2;
        break;
    }
    // A third SDK-cooked PS proves the actual fixed-view gate (not merely
    // the translator's HLSL). The cooked folder made by xstest_cook.cmd
    // includes d16; older folders remain usable for the two original tests.
    Cooked d16;
    if(result==0 && load(dir+"\\d16",d16)){
        constexpr UINT N=64*64, width=64;
        using CounterFn=uint64_t(*)(const char*);
        const auto counter=reinterpret_cast<CounterFn>(GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"),"XsTestCounter"));
        if(!counter)return 1;
        D3D12_DESCRIPTOR_RANGE1 range[2]={
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE,0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE,1}};
        D3D12_ROOT_PARAMETER1 param{};param.ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable={2,range};param.ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d{};d.Version=D3D_ROOT_SIGNATURE_VERSION_1_1;
        d.Desc_1_1.NumParameters=1;d.Desc_1_1.pParameters=&param;
        d.Desc_1_1.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ID3DBlob *blob=nullptr,*err=nullptr;OCHECK(D3D12SerializeVersionedRootSignature(&d,&blob,&err));
        ID3D12RootSignature* sig=nullptr;OCHECK(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_GRAPHICS_PPV_ARGS(&sig)));
        blob->Release();if(err)err->Release();
        ID3D12PipelineState* d16pipe=nullptr;OCHECK(deserialize(device,sig,d16,&d16pipe));
        D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=2;
        hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ID3D12DescriptorHeap* vid=nullptr;OCHECK(device->CreateDescriptorHeap(&hd,IID_GRAPHICS_PPV_ARGS(&vid)));
        const UINT step=device->GetDescriptorHandleIncrementSize(hd.Type);
        const auto entry=[&](UINT i){return D3D12_CPU_DESCRIPTOR_HANDLE{vid->GetCPUDescriptorHandleForHeapStart().ptr+SIZE_T(i)*step};};
        auto* pool=static_cast<unsigned char*>(XMemVirtualAlloc(nullptr,2u<<20,0x20003000,0x183,0x22004));
        if(!pool)return 1;Sleep(300);memset(pool,0xee,2u<<20);
        const uint32_t packed[2]={0xa596f180u,0x12347531u};memcpy(pool,packed,sizeof packed);
        auto slice_of=[&](UINT i){return pool+size_t(i)*65536;};
        D3D12_RESOURCE_DESC buf{};buf.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buf.Width=2*4;
        buf.Height=buf.DepthOrArraySize=buf.MipLevels=1;buf.SampleDesc.Count=1;buf.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12XBOX_SHADER_RESOURCE_VIEW_DESC sv{};sv.Format=DXGI_FORMAT_R32_TYPELESS;
        sv.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;sv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Buffer.NumElements=2;sv.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;sv.ResourceLocation=(D3D12_GPU_VIRTUAL_ADDRESS)pool;
        device->CreatePlacedRawShaderResourceViewX(&buf,&sv,entry(1));
        auto uav=[&](UINT i,DXGI_FORMAT format){
            D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};uv.Format=format;uv.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
            uv.Buffer.NumElements=N;uv.ResourceLocation=(D3D12_GPU_VIRTUAL_ADDRESS)slice_of(i);
            buf.Width=UINT64(N)*8;device->CreatePlacedRawUnorderedAccessViewX(&buf,&uv,entry(0));
        };
        auto exact=[&](UINT i){size_t bad=0;for(UINT q=0;q<N;++q)bad+=memcmp(slice_of(i)+size_t(q)*8,packed,8)!=0;return bad;};
        auto untouched=[&](UINT i){for(UINT q=0;q<N*8;++q)if(slice_of(i)[q]!=0xee)return false;return true;};
        const Vertex full[3]={{{-1,-1,.5f},{},{}} , {{-1,3,.5f},{},{}} , {{3,-1,.5f},{},{}}};
        memcpy(mapped+8192,full,sizeof full);
        auto record=[&](){
            if(FAILED(allocator->Reset())||FAILED(list->Reset(allocator,nullptr)))return false;
            const D3D12_VIEWPORT vp{0,0,float(width),float(width),0,1};const D3D12_RECT sc{0,0,LONG(width),LONG(width)};
            ID3D12DescriptorHeap* heaps[]={vid};list->SetDescriptorHeaps(1,heaps);
            list->SetGraphicsRootSignature(sig);list->SetGraphicsRootDescriptorTable(0,vid->GetGPUDescriptorHandleForHeapStart());
            list->SetPipelineState(d16pipe);list->OMSetRenderTargets(1,&rtv[0],FALSE,nullptr);
            list->RSSetViewports(1,&vp);list->RSSetScissorRects(1,&sc);
            const D3D12_VERTEX_BUFFER_VIEW vb{at+8192,sizeof full,sizeof(Vertex)};list->IASetVertexBuffers(0,1,&vb);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);list->DrawInstanced(3,1,0,0);
            return SUCCEEDED(list->Close());
        };
        auto execute=[&](){
            ID3D12CommandList* lists[]={list};queue->ExecuteCommandLists(1,lists);
            if(FAILED(queue->Signal(fence,++fence_value)))return false;
            if(fence->GetCompletedValue()<fence_value){
                if(FAILED(fence->SetEventOnCompletion(fence_value,event)))return false;
                if(WaitForSingleObject(event,10000)!=WAIT_OBJECT_0)return false;
            }
            return fence->GetCompletedValue()>=fence_value;
        };
        uav(1,DXGI_FORMAT_R16G16B16A16_UINT);const auto initial=counter("d16_proven");
        bool ok=false;
        for(unsigned i=0;i<120;++i){if(!record()||!execute())break;if(counter("d16_proven")>initial){ok=exact(1)==0;break;}Sleep(25);}
        printf("pixel d16: RGBA16_UINT exact %zu/%u pixels, proved %llu draw(s)\n",size_t(N)-exact(1),N,counter("d16_proven")-initial);
        uav(2,DXGI_FORMAT_R16G16B16A16_FLOAT);auto refused=counter("d16_view_refused");
        ok=record()&&execute()&&counter("d16_view_refused")==refused+1&&untouched(2)&&ok;
        printf("pixel d16: wrong FLOAT at record untouched %u, refusals %llu\n",unsigned(untouched(2)),counter("d16_view_refused")-refused);
        uav(3,DXGI_FORMAT_R16G16B16A16_UINT);auto rewritten=counter("d16_exec_rewritten");
        bool r=record();uav(4,DXGI_FORMAT_R16G16B16A16_UINT);
        ok=r&&execute()&&untouched(3)&&exact(4)==0&&counter("d16_exec_rewritten")==rewritten+1&&ok;
        printf("pixel d16: valid rewrite untouched old %u, exact new %zu/%u\n",unsigned(untouched(3)),size_t(N)-exact(4),N);
        uav(5,DXGI_FORMAT_R16G16B16A16_UINT);auto lost=counter("d16_exec_lost");r=record();uav(6,DXGI_FORMAT_R16G16B16A16_FLOAT);
        ok=r&&execute()&&untouched(5)&&untouched(6)&&counter("d16_exec_lost")==lost+1&&ok;
        printf("pixel d16: incompatible post-record rewrite lost %llu, untouched %u/%u\n",counter("d16_exec_lost")-lost,unsigned(untouched(5)),unsigned(untouched(6)));
        OCHECK(allocator->Reset());OCHECK(list->Reset(allocator,nullptr));OCHECK(list->Close());
        d16pipe->Release();sig->Release();vid->Release();VirtualFree(pool,0,MEM_RELEASE);
        if(!ok)result=2;printf(ok?"PASS: offline pixel d16 publication controls\n":"FAIL: offline pixel d16 publication controls\n");
    }else if(result==0)printf("offline: d16 fixture not provided (run xstest_cook.cmd for the publication suite)\n");
    CloseHandle(event);
    fence->Release();
    list6->Release();
    list->Release();
    allocator->Release();
    buffer->Release();
    readback->Release();
    for (auto* t : target) {
        t->Release();
    }
    rtv_heap->Release();
    for (auto* p : pipe) {
        p->Release();
    }
    root_vp->Release();
    root_mesh->Release();
    return result;
}
