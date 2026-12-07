// Two independently selected volume outputs share a table with a Texture2D read.
// This native test program is ours. No host root constant is supplied by the test.
#include <d3d12_xs.h>
#include <windows.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <utility>
#include <string>
#include <vector>
#include "xs_test.h"

using Microsoft::WRL::ComPtr;
namespace {
#define CHECK_HR(call) do { const HRESULT hr = (call); if (FAILED(hr)) { \
    printf("volume: %s failed at line %d (%08lx)\n", #call, __LINE__, hr); return 1; } } while (0)
uint64_t count(const char* name) {
    static auto fn = reinterpret_cast<decltype(&XsTestCounter)>(GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter"));
    return fn ? fn(name) : ~0ull;
}
constexpr uint64_t integer_edges[] = {0, 1, 254, 255, 256, 257, 0x80000000ull, 0xffffffffull, 0x100000000ull};
constexpr unsigned edge_count = _countof(integer_edges);
uint32_t edge_word(unsigned x, unsigned channel) {
    // max+1 for UINT32 wraps while writing the VGPR, before the typed store.
    return static_cast<uint32_t>(integer_edges[(x + 2 * channel) % edge_count]);
}
// FloatEvidence (translator 111, black107): Formats with v20 = 0.5 + v6 (v_add_f32: float evidence for both stores)
enum class VolumeProgram { Formats, Integers, NarrowWrap, WideHighBit, FloatEvidence };
HRESULT pipeline(ID3D12Device* device, bool volatile_table, ID3D12RootSignature** root, ID3D12PipelineState** out,
                 VolumeProgram program = VolumeProgram::Formats) {
    const auto flags = volatile_table ? D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE : D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
    D3D12_DESCRIPTOR_RANGE1 ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,flags,0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,2,0,0,flags,1}};
    D3D12_ROOT_PARAMETER1 param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {2, ranges};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.NumParameters = 1; rs.Desc_1_1.pParameters = &param;
    ComPtr<ID3DBlob> blob;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&rs, &blob, nullptr);
    if (FAILED(hr)) return hr;
    hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(root));
    if (FAILED(hr)) return hr;

    // Load three eight-dword descriptors. Read texel (0,0) into v6, build
    // (0.5, v6, 0.5, 0.5) as register bits, store to both volumes at (0,0,0).
    std::vector<uint32_t> code = {0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,0xf40c0602,0xfa000040,
        0xf0001108,0x00020600,0xbf8c0000,0x7e2802ff,0x3f000000,0x7e2a0306,0x7e2c0314,0x7e2e0314,
        0xf0201f10,0x00041400,0xf0201f10,0x00061400,0xbf810000};
    if (program == VolumeProgram::FloatEvidence) code[9] = 0x06280cffu;   // v_add_f32 v20, 0.5 (literal), v6
    if (program != VolumeProgram::Formats && program != VolumeProgram::FloatEvidence) {
        code.resize(9); // Keep the three descriptor loads, SRV read and wait.
        auto move = [&](uint32_t vgpr, uint32_t value) {
            code.push_back(0x7e0002ffu | (vgpr << 17)); // v_mov_b32_e32 with a literal
            code.push_back(value);
        };
        for (uint32_t x = 0; x < edge_count; ++x) {
            move(0, x);
            for (uint32_t c = 0; c < 4; ++c) {
                uint32_t value = edge_word(x, c);
                if (program == VolumeProgram::NarrowWrap) value &= 255;
                if (program == VolumeProgram::WideHighBit) value ^= 0x80000000u;
                move(20 + c, value);
            }
            code.insert(code.end(), {0xf0201f10,0x00041400,0xf0201f10,0x00061400});
        }
        code.push_back(0xbf810000);
    }
    uint32_t packet[] = {0x4005cf00,0x6c090102,0,0x00010001,0x00100001,0,20 | 128 | (2 << 11)};
    uint32_t meta[] = {0x403,0,uint32_t(code.size()),0,0,0,
        0x41,0x300,0,0,0,0x408,0,0, 0x41,0x303,8,0,0,0x408,0,0, 0x41,0x303,16,1,0,0x408,0,0,
        0x43,0x923a121c,0x834c,0x92,9,0};
    meta[1] = sizeof(meta) - 20;
    D3D12XBOX_DESERIALIZE_COMPUTE_PIPELINE_STATE d{};
    d.pRootSignature = *root; d.pPacket = packet; d.PacketSize = sizeof(packet);
    d.CS.pGpuInstructions = code.data(); d.CS.GpuInstructionsSize = UINT(code.size() * sizeof(code[0]));
    d.CS.pMetaData = meta; d.CS.MetaDataSize = sizeof(meta);
    return device->DeserializeComputePipelineStateX(&d, IID_GRAPHICS_PPV_ARGS(out));
}
// A new committed resource has no defined contents, on the console as here. The console's driver takes its memory
// from XMemAlloc (the title's allocation hooks, or XMemVirtualAlloc, whose 64 KiB / 2 MiB pages the title partition
// returns uninitialised); the console's D3D12 has no CREATE_NOT_ZEROED flag because nothing is zeroed to opt out of.
// The layer places host textures in CREATE_NOT_ZEROED blocks and refills freed ranges (xs_vram.cpp), so a fresh volume
// may hold what an earlier case wrote. Tests that expect "nothing was written" zero their volumes first, on a list
// of their own (a list left out at submission must not take the zeroing with it). XL_RESOURCE_RELEASE_NOW=1 makes the
// reuse immediate (build.cmd runs --volume-packing with it): without this zeroing that run reads earlier values.
struct Zeroer {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> zeros;   // an upload buffer the CPU fills with zeros once
    UINT64 serial = 0;
    HRESULT init(ID3D12Device* device) {
        HRESULT hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(alloc.GetAddressOf()));
        D3D12XBOX_COMMAND_LIST_DESC ld{}; ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (SUCCEEDED(hr)) hr = device->CreateCommandListX(&ld, alloc.Get(), nullptr, IID_GRAPHICS_PPV_ARGS(list.GetAddressOf()));
        if (SUCCEEDED(hr)) hr = list->Close();
        if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(fence.GetAddressOf()));
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 4096;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES up{}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
        if (SUCCEEDED(hr)) hr = device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                                nullptr, IID_GRAPHICS_PPV_ARGS(zeros.GetAddressOf()));
        void* data = nullptr;
        if (SUCCEEDED(hr)) hr = zeros->Map(0, nullptr, &data);
        if (SUCCEEDED(hr)) { memset(data, 0, 4096); zeros->Unmap(0, nullptr); }
        return hr;
    }
    // Zeroes 1-deep, 1-high volumes in UNORDERED_ACCESS (at most 256 bytes a row) and waits (bounded) for it.
    bool run(ID3D12CommandQueue* queue, ID3D12Resource* const* volumes, unsigned n) {
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) return false;
        for (unsigned i = 0; i < n; ++i) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {volumes[i], 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST};
            list->ResourceBarrier(1, &b);
            const D3D12_RESOURCE_DESC d = volumes[i]->GetDesc();
            D3D12_TEXTURE_COPY_LOCATION to{}, from{};
            to.pResource = volumes[i];
            from.pResource = zeros.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint = {0, {d.Format, UINT(d.Width), 1, 1, 256}};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list->ResourceBarrier(1, &b);
        }
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (FAILED(queue->Signal(fence.Get(), ++serial))) return false;
        for (const auto end = GetTickCount64() + 10000; fence->GetCompletedValue() < serial && GetTickCount64() < end;) Sleep(1);
        return fence->GetCompletedValue() >= serial;
    }
};
}

int volume_evidence_tests(ID3D12Device* device, ID3D12CommandQueue* queue, bool strict);
int volume_tests(ID3D12Device* device, ID3D12CommandQueue* queue, bool mutate) {
    wchar_t setting[8]{};
    GetEnvironmentVariableW(L"XL_UNEMULATED_CONVERT", setting, _countof(setting));
    const bool strict = !_wcsicmp(setting,L"refuse");
    ComPtr<ID3D12RootSignature> roots[2];
    ComPtr<ID3D12RootSignature> integer_roots[2][2];
    ComPtr<ID3D12PipelineState> kernels[2];
    ComPtr<ID3D12PipelineState> integer_kernels[2][2];
    const uint64_t ready = count("real_pipelines");
    for (int i = 0; i < 2; ++i) CHECK_HR(pipeline(device, i != 0, &roots[i], &kernels[i]));
    for (int i = 0; i < 2; ++i) {
        CHECK_HR(pipeline(device, i != 0, &integer_roots[i][0], &integer_kernels[i][0],
                          mutate ? VolumeProgram::WideHighBit : VolumeProgram::Integers));
        if (mutate) CHECK_HR(pipeline(device, i != 0, &integer_roots[i][1], &integer_kernels[i][1],
                                     VolumeProgram::NarrowWrap));
    }
    const unsigned expected_pipelines = mutate ? 6 : 4;
    const auto deadline = GetTickCount64() + 30000;
    while (count("real_pipelines") < ready + expected_pipelines && GetTickCount64() < deadline) Sleep(1);
    if (count("real_pipelines") != ready + expected_pipelines) { puts("volume: translated pipelines missing"); return 1; }

    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1245184,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK_HR(device->CreateDescriptorHeap(&hd,IID_GRAPHICS_PPV_ARGS(heap.GetAddressOf())));
    const auto inc = device->GetDescriptorHandleIncrementSize(hd.Type);
    auto cpu = [&](unsigned i) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i)*inc}; };
    auto gpu = [&](unsigned i) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i)*inc}; };
    ComPtr<ID3D12CommandAllocator> alloc;
    CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_GRAPHICS_PPV_ARGS(alloc.GetAddressOf())));
    ComPtr<ID3D12GraphicsCommandList> list;
    D3D12XBOX_COMMAND_LIST_DESC ld{}; ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(device->CreateCommandListX(&ld,alloc.Get(),nullptr,IID_GRAPHICS_PPV_ARGS(list.GetAddressOf())));
    CHECK_HR(list->Close());
    ComPtr<ID3D12Fence> fence;
    CHECK_HR(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_GRAPHICS_PPV_ARGS(fence.GetAddressOf())));
    UINT64 serial = 0;
    auto submit = [&]() {
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1,lists);
        if (FAILED(queue->Signal(fence.Get(),++serial))) return false;
        const auto end = GetTickCount64() + 10000;
        while (fence->GetCompletedValue() < serial && GetTickCount64() < end) Sleep(1);
        return fence->GetCompletedValue() == serial;
    };
    D3D12_HEAP_PROPERTIES local{}; local.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D; tex.Width = tex.Height = tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
    tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto make = [&](DXGI_FORMAT format, ID3D12Resource** dst) {
        tex.Format = format;
        return device->CreateCommittedResource(&local,D3D12_HEAP_FLAG_NONE,&tex,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_GRAPHICS_PPV_ARGS(dst));
    };
    auto uav = [&](unsigned i, DXGI_FORMAT format, ID3D12Resource* resource) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{}; v.Format = format; v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        v.Texture3D.WSize = 1; device->CreateUnorderedAccessView(resource,nullptr,&v,cpu(i));
    };
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=4096; bd.Height=bd.DepthOrArraySize=bd.MipLevels=bd.SampleDesc.Count=1;
    bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES rb{}; rb.Type=D3D12_HEAP_TYPE_READBACK;
    ComPtr<ID3D12Resource> read;
    CHECK_HR(device->CreateCommittedResource(&rb,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_GRAPHICS_PPV_ARGS(read.GetAddressOf())));
    Zeroer zero;
    CHECK_HR(zero.init(device));
    const DXGI_FORMAT formats[] = {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R11G11B10_FLOAT,
                                    DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R16_UINT,
                                    DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN,
                                    DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R8_UINT,
                                    DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8_SINT,
                                    DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R16_FLOAT};
    // nullview fix: case 15 is an R16_FLOAT volume without evidence (the deferred lighting's stores): exact-proven
    // (f16store_test --format r16f), served through the float arm, the texel holds half 0.5. Control XL_VOLUME_R16F=0
    // (the rule before) refuses it, so this test must FAIL then (build.cmd).
    // vol32: case 4 is the title's own null R32_UINT Texture3D UAV (CreateUnorderedAccessView with no resource): served
    // since vol32 (the GDK's null descriptor discards writes, as the host's does), the other store lands, nothing else is
    // written. Case 14 is a null view the LAYER writes for a title resource (a Texture3D without unordered access: the
    // host takes no UAV of it): it proves nothing and stays refused (counted as volume_bad_1, format byte 252).
    // XL_TITLE_NULL_VOLUME=0 (control): the layer refuses case 4 as before vol32, so this test must FAIL (build.cmd).
    constexpr unsigned first_edge_case = 8, end_edge_cases = 12;
    unsigned failures = 0;
    for (unsigned path=0; path<3; ++path) for (unsigned test=mutate ? first_edge_case : 0;
            test < (mutate ? end_edge_cases : _countof(formats)); ++test) {
        const bool integer = test >= first_edge_case && test < end_edge_cases, narrow = test == 10;
        const bool ring = path==2, rewrite=test==6 || test==7;
        const unsigned table=(ring ? 1100000 : 100) + 8*test;
        const unsigned kind=rewrite ? 2 : test;
        const auto fmt=kind==4 ? DXGI_FORMAT_R32_UINT : formats[kind];
        // RGBA16F (kind 3) is exact-proven since f16vol (f16store_test.cpp): served through the float arm
        const bool title_null = kind==4, layer_null = test==14;
        // RGBA8_UNORM (test 12) is served since vol32 through its 8-bit UNORM selector (translator 114), named as the
        // PC GFX10.3 assumption like RGB10A2 (refused under XL_UNEMULATED_CONVERT=refuse)
        const bool packing_refusal = kind==5 || (test >= end_edge_cases && test != 12 && test != 15);
        const bool assumption = kind==1 || test==12;
        const unsigned bad_reason = layer_null ? 1 : 5;   // (the census reason of the refused slot: layer null / no proof)
        const bool refused=packing_refusal || (strict && assumption);
        const bool dropped=rewrite && !ring;
        tex.Width = integer ? edge_count : 1;
        ComPtr<ID3D12Resource> first, second, replacement;
        CHECK_HR(make(fmt,&first));
        CHECK_HR(make(DXGI_FORMAT_R32_UINT,&second));
        // the replacements change the packing (RGB10A2) or lose the proof (R16G16_FLOAT: float, not exact-proven)
        if (rewrite) CHECK_HR(make(test==6 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R16G16_FLOAT,&replacement));
        ComPtr<ID3D12Resource> noaccess;   // (case 14: a Texture3D the host takes no UAV of)
        if (layer_null) {
            D3D12_RESOURCE_DESC plain = tex; plain.Format = fmt; plain.Flags = D3D12_RESOURCE_FLAG_NONE;
            CHECK_HR(device->CreateCommittedResource(&local,D3D12_HEAP_FLAG_NONE,&plain,D3D12_RESOURCE_STATE_COMMON,nullptr,
                                                     IID_GRAPHICS_PPV_ARGS(noaccess.GetAddressOf())));
        }
        ID3D12Resource* const viewed = kind==4 ? nullptr : layer_null ? noaccess.Get() : first.Get();
        ID3D12Resource* fresh[] = {first.Get(), second.Get()};
        if (!zero.run(queue, fresh, 2)) { puts("volume: zeroing fence timeout"); return 1; }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.Format=DXGI_FORMAT_R32_UINT; srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels=1;
        device->CreateShaderResourceView(nullptr,&srv,cpu(table)); // defined zero input
        // Alternate which store has the packed target so that both independent format bits are exercised.
        const unsigned slot=(path+test)%2;
        if (!path || rewrite) {
            uav(table+1+slot,fmt,viewed);
        } else {
            const unsigned source = table + 4;
            uav(source,fmt,viewed);
            if (ring) memcpy(reinterpret_cast<void*>(cpu(table+1+slot).ptr), reinterpret_cast<const void*>(cpu(source).ptr), 32);
            else device->CopyDescriptorsSimple(1,cpu(table+1+slot),cpu(source),hd.Type);
        }
        uav(table+2-slot,DXGI_FORMAT_R32_UINT,second.Get());
        CHECK_HR(alloc->Reset()); CHECK_HR(list->Reset(alloc.Get(),nullptr));
        ID3D12DescriptorHeap* heaps[]={heap.Get()}; list->SetDescriptorHeaps(1,heaps);
        list->SetComputeRootSignature(integer ? integer_roots[path!=0][mutate && narrow].Get() : roots[path!=0].Get());
        list->SetPipelineState(integer ? integer_kernels[path!=0][mutate && narrow].Get() : kernels[path!=0].Get());
        char format_counter[40];
        sprintf_s(format_counter, "volume_packing_format_%u", layer_null ? 252u : unsigned(fmt));   // (252: kLayerNullUav)
        const auto format_refused = count(format_counter);
        const auto dispatched=count("dispatches_recorded"), packed=count("volume_packing_refused"),
            changed=count("typed_rewrites"), assumed=count("volume_assumption_refused"), copies=count("volume_ring_tables");
        const auto bad_slots=count((std::string("volume_bad_")+char('0'+bad_reason)).c_str());
        list->SetComputeRootDescriptorTable(0,gpu(table));
        // The ring must diagnose the copied UNORM view even after its source is rewritten to UINT.
        if (ring && fmt == DXGI_FORMAT_R8G8B8A8_UNORM) uav(table+1+slot,DXGI_FORMAT_R32_UINT,second.Get());
        list->Dispatch(1,1,1); CHECK_HR(list->Close());
        if (rewrite) uav(table+1+slot,replacement->GetDesc().Format,replacement.Get());
        if (!submit()) { puts("volume: dispatch fence timeout"); return 1; }
        // The readback buffer is shared by all cases and an 8-bit volume's copy fills only its first byte: clear it, or
        // a refused R8 case reads the bytes 1..3 an earlier served case left there (vol32: case 13 after case 12).
        { void* clear=nullptr; CHECK_HR(read->Map(0,nullptr,&clear)); memset(clear,0,4096);
          const D3D12_RANGE all{0,4096}; read->Unmap(0,&all); }
        // A separate list reads even when the preceding list was rejected at submission.
        CHECK_HR(alloc->Reset()); CHECK_HR(list->Reset(alloc.Get(),nullptr));
        ID3D12Resource* resources[]={first.Get(),second.Get()};
        for (unsigned n=0;n<2;++n) {
            D3D12_RESOURCE_BARRIER b{}; b.Transition={resources[n],0,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE};
            list->ResourceBarrier(1,&b);
            D3D12_TEXTURE_COPY_LOCATION to{},from{}; from.pResource=resources[n];
            to.pResource=read.Get(); to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint={n*1024ull,{resources[n]->GetDesc().Format,UINT(tex.Width),1,1,256}};
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        }
        CHECK_HR(list->Close()); if (!submit()) return 1;
        void* data=nullptr; CHECK_HR(read->Map(0,nullptr,&data));
        if (integer) {
            const unsigned channels = test == 8 ? 2 : test == 9 ? 4 : 1;
            unsigned mismatches = 0, expected_mismatches = 0, control_mismatches = 0;
            for (unsigned x = 0; x < edge_count; ++x) {
                for (unsigned c = 0; c < channels; ++c) {
                    const uint32_t word = edge_word(x, c);
                    const uint32_t expected = narrow && word > 255 ? 255 : word;
                    uint32_t actual = 0;
                    const size_t index = x * channels + c;
                    if (narrow) actual = static_cast<const uint8_t*>(data)[index];
                    else memcpy(&actual, static_cast<const char*>(data) + index * 4, 4);
                    mismatches += actual != expected;
                    const uint32_t changed = narrow ? word % 256 : word ^ 0x80000000u;
                    expected_mismatches += mutate && changed != expected;
                    control_mismatches += actual != (mutate ? changed : expected);
                }
            }
            read->Unmap(0,nullptr);
            const bool pass = mismatches == expected_mismatches && !control_mismatches &&
                              count("dispatches_recorded") - dispatched == 1 &&
                              count("volume_packing_refused") == packed && count(format_counter) == format_refused &&
                              ((count("volume_ring_tables") > copies) == ring);
            printf("volume integer %s format %u: %u of %u channels differ from the CPU reference (%s)\n",
                   ring ? "ring" : path ? "volatile" : "static", unsigned(fmt), mismatches, edge_count * channels,
                   pass ? "PASS" : "FAIL");
            failures += !pass;
            continue;
        }
        uint32_t a,b; memcpy(&a,data,4); memcpy(&b,(char*)data+1024,4); read->Unmap(0,nullptr);
        const uint32_t expected=kind==1 ? 0xa0000200u : kind==2 ? 0x70000380u : kind==3 || kind==15 ? 0x00003800u :
                                test==12 ? 0x80800080u : 0x3f000000u;   // (12: (0.5, 0, 0.5, 0.5) -> 128, 0, 128, 128)
        const bool wrote=!refused && !dropped;
        // (a served title null view: its store went nowhere, the other store landed)
        const bool pass=a==(wrote && !title_null ? expected : 0) && b==(wrote ? 0x3f000000u : 0) &&
            count((std::string("volume_bad_")+char('0'+bad_reason)).c_str())-bad_slots==(packing_refusal ? 1u : 0u) &&
            count("dispatches_recorded")-dispatched==!refused && count("typed_rewrites")-changed==dropped &&
            count("volume_packing_refused")-packed==packing_refusal && count(format_counter)-format_refused==packing_refusal &&
            count("volume_assumption_refused")-assumed==(strict && assumption) &&
            ((count("volume_ring_tables")>copies)==ring);
        printf("volume %s format %u slot %u rewrite %u: %08x %08x, dispatch %llu packing refusal %llu changed %llu rings %llu %s\n",
               ring?"ring":path?"volatile":"static",unsigned(fmt),slot,test,a,b,count("dispatches_recorded")-dispatched,
               count("volume_packing_refused")-packed,count("typed_rewrites")-changed,count("volume_ring_tables")-copies,
               pass?"PASS":"FAIL volume format selection");
        failures+=!pass;
    }
    return failures!=0 || (!mutate && volume_evidence_tests(device, queue, strict) != 0);
}

// Translator 111 (black107; AUDIT-fable of ctwins B1). The same two volume stores, but the stored words carry float
// evidence (v_add_f32), so each is a volume twin with Binding::volume_evidence = 2. 106 served such a store through its
// single float declaration on any float view; 107 demanded the exact packing proof and refused RGBA16F (the world's
// 33^3 grading LUT bakes: every frame black). Cases, on a static, a volatile and a ring table:
//   RGBA16F view: exact-proven since f16vol, so served by the proof, not by class (volume_evidence_served + 0), the texel
//   is (0.5, 0, 0.5, 0.5) as halves;
//   R16G16_FLOAT view (float, no proof): served without the proof (volume_evidence_served + 1), halves (0.5, 0);
//   R16_UINT view (class differs from the evidence, no proof): refused (volume_packing_refused + 1), nothing written;
//   RGBA8_UNORM view: served as the named float-to-UNORM conversion (refused under XL_UNEMULATED_CONVERT=refuse).
// The second store goes to R32_UINT (exact-proven: served through the uint arm, raw words, as in 107).
// Control XL_VOLUME_EVIDENCE=0 (107's rule) must FAIL the R16G16_FLOAT and RGBA8_UNORM cases (build.cmd).
int volume_evidence_tests(ID3D12Device* device, ID3D12CommandQueue* queue, bool strict) {
    ComPtr<ID3D12RootSignature> roots[2];
    ComPtr<ID3D12PipelineState> kernels[2];
    const uint64_t ready = count("real_pipelines");
    for (int i = 0; i < 2; ++i) CHECK_HR(pipeline(device, i != 0, &roots[i], &kernels[i], VolumeProgram::FloatEvidence));
    for (const auto deadline = GetTickCount64() + 30000; count("real_pipelines") < ready + 2 && GetTickCount64() < deadline;)
        Sleep(1);
    if (count("real_pipelines") != ready + 2) { puts("volume evidence: translated pipelines missing"); return 1; }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1245184,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK_HR(device->CreateDescriptorHeap(&hd,IID_GRAPHICS_PPV_ARGS(heap.GetAddressOf())));
    const auto inc = device->GetDescriptorHandleIncrementSize(hd.Type);
    auto cpu = [&](unsigned i) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i)*inc}; };
    auto gpu = [&](unsigned i) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i)*inc}; };
    ComPtr<ID3D12CommandAllocator> alloc;
    CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_GRAPHICS_PPV_ARGS(alloc.GetAddressOf())));
    ComPtr<ID3D12GraphicsCommandList> list;
    D3D12XBOX_COMMAND_LIST_DESC ld{}; ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(device->CreateCommandListX(&ld,alloc.Get(),nullptr,IID_GRAPHICS_PPV_ARGS(list.GetAddressOf())));
    CHECK_HR(list->Close());
    ComPtr<ID3D12Fence> fence;
    CHECK_HR(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_GRAPHICS_PPV_ARGS(fence.GetAddressOf())));
    UINT64 serial = 0;
    auto submit = [&]() {
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1,lists);
        if (FAILED(queue->Signal(fence.Get(),++serial))) return false;
        for (const auto end = GetTickCount64() + 10000; fence->GetCompletedValue() < serial && GetTickCount64() < end;) Sleep(1);
        return fence->GetCompletedValue() == serial;
    };
    D3D12_HEAP_PROPERTIES local{}; local.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D; tex.Width = tex.Height = tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
    tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto make = [&](DXGI_FORMAT format, ID3D12Resource** dst) {
        tex.Format = format;
        return device->CreateCommittedResource(&local,D3D12_HEAP_FLAG_NONE,&tex,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_GRAPHICS_PPV_ARGS(dst));
    };
    auto uav = [&](unsigned i, DXGI_FORMAT format, ID3D12Resource* resource) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{}; v.Format = format; v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        v.Texture3D.WSize = 1; device->CreateUnorderedAccessView(resource,nullptr,&v,cpu(i));
    };
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=4096; bd.Height=bd.DepthOrArraySize=bd.MipLevels=bd.SampleDesc.Count=1;
    bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES rb{}; rb.Type=D3D12_HEAP_TYPE_READBACK;
    ComPtr<ID3D12Resource> read;
    CHECK_HR(device->CreateCommittedResource(&rb,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_GRAPHICS_PPV_ARGS(read.GetAddressOf())));
    Zeroer zero;
    CHECK_HR(zero.init(device));
    const DXGI_FORMAT formats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R8G8B8A8_UNORM,
                                   DXGI_FORMAT_R16G16_FLOAT};
    unsigned failures = 0;
    for (unsigned path = 0; path < 3; ++path) for (unsigned test = 0; test < _countof(formats); ++test) {
        const bool ring = path == 2;
        const DXGI_FORMAT fmt = formats[test];
        const bool unorm = fmt == DXGI_FORMAT_R8G8B8A8_UNORM, mismatch = fmt == DXGI_FORMAT_R16_UINT;
        // RGBA8_UNORM is proven since vol32 too (its 8-bit UNORM selector, translator 114): served by the proof, not by class
        const bool proven = fmt == DXGI_FORMAT_R16G16B16A16_FLOAT || unorm, pair = fmt == DXGI_FORMAT_R16G16_FLOAT;
        const bool served = !mismatch && !(unorm && strict);
        const unsigned table = (ring ? 1100000 : 100) + 8 * (32 + test);
        ComPtr<ID3D12Resource> first, second;
        CHECK_HR(make(fmt,&first));
        CHECK_HR(make(DXGI_FORMAT_R32_UINT,&second));
        ID3D12Resource* fresh[] = {first.Get(), second.Get()};
        if (!zero.run(queue, fresh, 2)) { puts("volume evidence: zeroing fence timeout"); return 1; }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.Format=DXGI_FORMAT_R32_UINT; srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels=1;
        device->CreateShaderResourceView(nullptr,&srv,cpu(table)); // defined zero input: v6 = 0
        const unsigned slot = (path + test) % 2;
        if (!path) {
            uav(table+1+slot,fmt,first.Get());
        } else {
            const unsigned source = table + 4;
            uav(source,fmt,first.Get());
            if (ring) memcpy(reinterpret_cast<void*>(cpu(table+1+slot).ptr), reinterpret_cast<const void*>(cpu(source).ptr), 32);
            else device->CopyDescriptorsSimple(1,cpu(table+1+slot),cpu(source),hd.Type);
        }
        uav(table+2-slot,DXGI_FORMAT_R32_UINT,second.Get());
        CHECK_HR(alloc->Reset()); CHECK_HR(list->Reset(alloc.Get(),nullptr));
        ID3D12DescriptorHeap* heaps[]={heap.Get()}; list->SetDescriptorHeaps(1,heaps);
        list->SetComputeRootSignature(roots[path!=0].Get());
        list->SetPipelineState(kernels[path!=0].Get());
        const auto dispatched=count("dispatches_recorded"), packed=count("volume_packing_refused"),
            by_class=count("volume_evidence_served"), changed=count("typed_rewrites");
        list->SetComputeRootDescriptorTable(0,gpu(table));
        list->Dispatch(1,1,1); CHECK_HR(list->Close());
        if (!submit()) { puts("volume evidence: dispatch fence timeout"); return 1; }
        CHECK_HR(alloc->Reset()); CHECK_HR(list->Reset(alloc.Get(),nullptr));
        ID3D12Resource* resources[]={first.Get(),second.Get()};
        for (unsigned n=0;n<2;++n) {
            D3D12_RESOURCE_BARRIER b{}; b.Transition={resources[n],0,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE};
            list->ResourceBarrier(1,&b);
            D3D12_TEXTURE_COPY_LOCATION to{},from{}; from.pResource=resources[n];
            to.pResource=read.Get(); to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint={n*1024ull,{resources[n]->GetDesc().Format,1,1,1,256}};
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        }
        CHECK_HR(list->Close()); if (!submit()) return 1;
        void* data=nullptr; CHECK_HR(read->Map(0,nullptr,&data));
        uint32_t a[2] = {}, b = 0;
        memcpy(a,data,8); memcpy(&b,(char*)data+1024,4); read->Unmap(0,nullptr);
        bool value = false;
        if (!served) value = !(a[0] & (mismatch ? 0xffffu : ~0u)) && !b;   // (R16_UINT: one 2-byte texel; the rest is stale)
        else if (unorm) value = a[0] == 0x80800080u && b == 0x3f000000u;   // 0.5 -> 128 (the console's: nearest, ties even)
        else if (pair) value = a[0] == 0x00003800u && b == 0x3f000000u;                            // halves 0.5, 0
        else value = a[0] == 0x00003800u && a[1] == 0x38003800u && b == 0x3f000000u;               // halves 0.5, 0, 0.5, 0.5
        const bool pass = value && count("dispatches_recorded") - dispatched == served &&
                          count("volume_packing_refused") - packed == mismatch &&
                          count("volume_evidence_served") - by_class == (served && !proven) && count("typed_rewrites") == changed;
        printf("volume evidence %s format %u slot %u: %08x %08x %08x, dispatch %llu packing refusal %llu by class %llu %s\n",
               ring?"ring":path?"volatile":"static",unsigned(fmt),slot,a[0],a[1],b,count("dispatches_recorded")-dispatched,
               count("volume_packing_refused")-packed,count("volume_evidence_served")-by_class,
               pass?"PASS":"FAIL volume evidence");
        failures+=!pass;
    }
    return failures!=0;
}

// vol32 audit S1 / S2 (train117): a title thread rewrites a volatile table's volume slot while typed_views_ok checks the
// dispatch that uses it (XsTestTypedViewsStep runs the rewrite inside the check, on this thread). The kernel is the
// evidence kernel (float evidence on both stores); slot 0 is the rewritten volume, slot 1 an R32_UINT volume.
//   S1 (step at point 2, between the passes): RGBA8_UNORM (its 8-bit selector chosen by the first pass) rewritten to
//   R16G16_FLOAT (no proof, served by its class in the second pass). The second pass must keep the slot's packing check,
//   so the list is left out at submission: typed_rewrites + 1, nothing written. Control XL_TEST_RECHECK_MASK=1 (the code
//   before S1): the check is dropped, the dispatch stores 128/255 through the selector into the R16G16_FLOAT view
//   (half 0x3804, neither view's result) and the case fails.
//   S2 (step at point 1, between the ExactStore and Unorm8 reads): R32_FLOAT (exact) rewritten to RGBA8_UNORM. Read in
//   publication order the first pass pairs the new Unorm8 bit with the proof, so the dispatch is served with the selector:
//   the RGBA8 texel 0x80800080, typed_rewrites + 0. Control XL_TEST_UNORM8_FIRST=1 (the order before S2): the old Unorm8
//   = 0 pairs with the new proof, the slot is checked as a plain exact one, and the list is dropped at submission.
int volume_race_tests(ID3D12Device* device, ID3D12CommandQueue* queue) {
    const auto step_at = reinterpret_cast<decltype(&XsTestTypedViewsStep)>(
        GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestTypedViewsStep"));
    if (!step_at) { puts("volume race: XsTestTypedViewsStep missing"); return 1; }
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> kernel;
    const uint64_t ready = count("real_pipelines");
    CHECK_HR(pipeline(device, true, &root, &kernel, VolumeProgram::FloatEvidence));
    for (const auto deadline = GetTickCount64() + 30000; count("real_pipelines") < ready + 1 && GetTickCount64() < deadline;)
        Sleep(1);
    if (count("real_pipelines") != ready + 1) { puts("volume race: translated pipeline missing"); return 1; }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1245184,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK_HR(device->CreateDescriptorHeap(&hd,IID_GRAPHICS_PPV_ARGS(heap.GetAddressOf())));
    const auto inc = device->GetDescriptorHandleIncrementSize(hd.Type);
    auto cpu = [&](unsigned i) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i)*inc}; };
    auto gpu = [&](unsigned i) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i)*inc}; };
    ComPtr<ID3D12CommandAllocator> alloc;
    CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_GRAPHICS_PPV_ARGS(alloc.GetAddressOf())));
    ComPtr<ID3D12GraphicsCommandList> list;
    D3D12XBOX_COMMAND_LIST_DESC ld{}; ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(device->CreateCommandListX(&ld,alloc.Get(),nullptr,IID_GRAPHICS_PPV_ARGS(list.GetAddressOf())));
    CHECK_HR(list->Close());
    ComPtr<ID3D12Fence> fence;
    CHECK_HR(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_GRAPHICS_PPV_ARGS(fence.GetAddressOf())));
    UINT64 serial = 0;
    auto submit = [&]() {
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1,lists);
        if (FAILED(queue->Signal(fence.Get(),++serial))) return false;
        for (const auto end = GetTickCount64() + 10000; fence->GetCompletedValue() < serial && GetTickCount64() < end;) Sleep(1);
        return fence->GetCompletedValue() == serial;
    };
    D3D12_HEAP_PROPERTIES local{}; local.Type = D3D12_HEAP_TYPE_DEFAULT;
    auto make = [&](DXGI_FORMAT format, ID3D12Resource** dst) {
        D3D12_RESOURCE_DESC tex{};
        tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        tex.Width = tex.Height = tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
        tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; tex.Format = format;
        return device->CreateCommittedResource(&local,D3D12_HEAP_FLAG_NONE,&tex,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_GRAPHICS_PPV_ARGS(dst));
    };
    struct Rewrite { ID3D12Device* device; D3D12_CPU_DESCRIPTOR_HANDLE at; ID3D12Resource* resource; DXGI_FORMAT format; bool done; };
    auto uav = [](ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE at, ID3D12Resource* resource, DXGI_FORMAT format) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{}; v.Format = format; v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        v.Texture3D.WSize = 1; device->CreateUnorderedAccessView(resource,nullptr,&v,at);
    };
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=4096; bd.Height=bd.DepthOrArraySize=bd.MipLevels=bd.SampleDesc.Count=1;
    bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES rb{}; rb.Type=D3D12_HEAP_TYPE_READBACK;
    ComPtr<ID3D12Resource> read;
    CHECK_HR(device->CreateCommittedResource(&rb,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_GRAPHICS_PPV_ARGS(read.GetAddressOf())));
    Zeroer zero;
    CHECK_HR(zero.init(device));
    unsigned failures = 0;
    for (unsigned test = 0; test < 2; ++test) {
        const bool s1 = test == 0;
        const DXGI_FORMAT before = s1 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R32_FLOAT;
        const DXGI_FORMAT after = s1 ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
        const unsigned table = 100 + 8 * (48 + test);
        ComPtr<ID3D12Resource> old_view, new_view, second;
        CHECK_HR(make(before,&old_view));
        CHECK_HR(make(after,&new_view));
        CHECK_HR(make(DXGI_FORMAT_R32_UINT,&second));
        ID3D12Resource* fresh[] = {old_view.Get(), new_view.Get(), second.Get()};
        if (!zero.run(queue, fresh, 3)) { puts("volume race: zeroing fence timeout"); return 1; }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.Format=DXGI_FORMAT_R32_UINT; srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels=1;
        device->CreateShaderResourceView(nullptr,&srv,cpu(table)); // defined zero input: v6 = 0
        uav(device,cpu(table+1),old_view.Get(),before);
        uav(device,cpu(table+2),second.Get(),DXGI_FORMAT_R32_UINT);
        Rewrite rewrite{device,cpu(table+1),new_view.Get(),after,false};
        CHECK_HR(alloc->Reset()); CHECK_HR(list->Reset(alloc.Get(),nullptr));
        ID3D12DescriptorHeap* heaps[]={heap.Get()}; list->SetDescriptorHeaps(1,heaps);
        list->SetComputeRootSignature(root.Get());
        list->SetPipelineState(kernel.Get());
        const auto dispatched=count("dispatches_recorded"), changed=count("typed_rewrites");
        list->SetComputeRootDescriptorTable(0,gpu(table));
        step_at(s1 ? 2u : 1u, [](void* c) {
            auto& r = *static_cast<Rewrite*>(c);
            D3D12_UNORDERED_ACCESS_VIEW_DESC v{}; v.Format = r.format; v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            v.Texture3D.WSize = 1; r.device->CreateUnorderedAccessView(r.resource,nullptr,&v,r.at);
            r.done = true;
        }, &rewrite);
        list->Dispatch(1,1,1);
        step_at(0u, nullptr, nullptr);   // (disarm, should the step not have run)
        CHECK_HR(list->Close());
        if (!submit()) { puts("volume race: dispatch fence timeout"); return 1; }
        CHECK_HR(alloc->Reset()); CHECK_HR(list->Reset(alloc.Get(),nullptr));
        ID3D12Resource* resources[]={old_view.Get(),new_view.Get(),second.Get()};
        for (unsigned n=0;n<3;++n) {
            D3D12_RESOURCE_BARRIER b{}; b.Transition={resources[n],0,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE};
            list->ResourceBarrier(1,&b);
            D3D12_TEXTURE_COPY_LOCATION to{},from{}; from.pResource=resources[n];
            to.pResource=read.Get(); to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint={n*1024ull,{resources[n]->GetDesc().Format,1,1,1,256}};
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        }
        CHECK_HR(list->Close()); if (!submit()) return 1;
        void* data=nullptr; CHECK_HR(read->Map(0,nullptr,&data));
        uint32_t o = 0, n = 0, b = 0;
        memcpy(&o,data,4); memcpy(&n,(char*)data+1024,4); memcpy(&b,(char*)data+2048,4); read->Unmap(0,nullptr);
        const uint64_t rewrites = count("typed_rewrites") - changed, recorded = count("dispatches_recorded") - dispatched;
        // S1: left out whole at submission; S2: served with the selector (0.5 -> 128 in all four bytes but the green 0)
        const bool pass = rewrite.done && recorded == 1 &&
            (s1 ? rewrites == 1 && !o && !n && !b : rewrites == 0 && !o && n == 0x80800080u && b == 0x3f000000u);
        printf("volume race %s (format %u rewritten to %u %s): old %08x new %08x second %08x, dispatch %llu changed %llu %s\n",
               s1 ? "S1" : "S2", unsigned(before), unsigned(after), s1 ? "between the passes" : "between ExactStore and Unorm8",
               o, n, b, recorded, rewrites, pass ? "PASS" : "FAIL volume race");
        failures += !pass;
    }
    return failures != 0;
}

// Audit N2 (colorchain2): a list whose typed (volume) check fails at submission is left out whole, but the memory
// value and the fence signal it recorded must still be applied: another queue waits on that fence. The list writes
// R11G11B10_FLOAT/R32_UINT volumes through a volatile table; after Close the first view is rewritten to RGB10A2_UNORM,
// so the submission check leaves its GPU work out (typed_rewrites + 1). Expected: the second queue's wait ends, the
// value is written, both volumes stay zero (no partial execution), lists_left_out_kept/values + 1.
// Control XL_LEFT_OUT_VALUES=0 (the list removed from the batch, the behaviour before): the signal is missing. Every
// wait here is bounded: on a missing signal the test signals the fence from the CPU itself so that the second queue is
// released, prints "signal missing" and fails.
// XSTEST_LEFT_OUT_CUT=1 (integ98: list cuts x audit N2): the same list with a mid-list wait between a write after work and
// a second dispatch, so it is cut into two host lists (xs_cut.cpp) and then left out whole at submission: part A's value
// must arrive before part B's wait opens, part B's fence signal only after it (the CPU sets the waited word about 150 ms
// after the submission), neither part's dispatch may run, list_cuts and cut_lists_submitted + 1.
int left_out_values_test(ID3D12Device* device, ID3D12CommandQueue* queue) {
    wchar_t setting[8]{};
    const bool control = GetEnvironmentVariableW(L"XL_LEFT_OUT_VALUES", setting, _countof(setting)) && setting[0] == L'0';
    const bool cut = GetEnvironmentVariableW(L"XSTEST_LEFT_OUT_CUT", setting, _countof(setting)) && setting[0] == L'1';
    static volatile UINT64 gate = 0;   // the mid-list wait's word (cut variant): set by the CPU after the submission
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> kernel;
    const uint64_t ready = count("real_pipelines");
    CHECK_HR(pipeline(device, true, &root, &kernel));
    for (const auto deadline = GetTickCount64() + 30000; count("real_pipelines") < ready + 1 && GetTickCount64() < deadline;)
        Sleep(1);
    if (count("real_pipelines") != ready + 1) { puts("left-out values: translated pipeline missing"); return 1; }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1245184,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK_HR(device->CreateDescriptorHeap(&hd,IID_GRAPHICS_PPV_ARGS(heap.GetAddressOf())));
    const auto inc = device->GetDescriptorHandleIncrementSize(hd.Type);
    auto cpu = [&](unsigned i) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i)*inc}; };
    auto gpu = [&](unsigned i) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i)*inc}; };
    ComPtr<ID3D12CommandAllocator> alloc;
    CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_GRAPHICS_PPV_ARGS(alloc.GetAddressOf())));
    ComPtr<ID3D12GraphicsCommandList> list;
    D3D12XBOX_COMMAND_LIST_DESC ld{}; ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(device->CreateCommandListX(&ld,alloc.Get(),nullptr,IID_GRAPHICS_PPV_ARGS(list.GetAddressOf())));
    D3D12XBOX_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> second_queue;
    CHECK_HR(device->CreateCommandQueueX(&qd,IID_GRAPHICS_PPV_ARGS(second_queue.GetAddressOf())));
    ComPtr<ID3D12Fence1> signalled;   // signalled inside the left-out list (a 64-bit write to its address)
    ComPtr<ID3D12Fence> done, own;
    CHECK_HR(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_GRAPHICS_PPV_ARGS(signalled.GetAddressOf())));
    CHECK_HR(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_GRAPHICS_PPV_ARGS(done.GetAddressOf())));
    CHECK_HR(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_GRAPHICS_PPV_ARGS(own.GetAddressOf())));
    const D3D12_GPU_VIRTUAL_ADDRESS fence_address = signalled->GetGpuAddressX();
    if (!fence_address) { puts("left-out values: the fence has no address"); return 1; }
    static volatile uint32_t word = 0;
    const uint32_t kValue = 0x600dcafe;
    const UINT64 kSignal = 7;

    D3D12_HEAP_PROPERTIES local{}; local.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D; tex.Width = tex.Height = tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
    tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> first, second, replacement;
    auto make = [&](DXGI_FORMAT format, ID3D12Resource** dst) {
        tex.Format = format;
        return device->CreateCommittedResource(&local,D3D12_HEAP_FLAG_NONE,&tex,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_GRAPHICS_PPV_ARGS(dst));
    };
    auto uav = [&](unsigned i, ID3D12Resource* resource) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{}; v.Format = resource->GetDesc().Format; v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        v.Texture3D.WSize = 1; device->CreateUnorderedAccessView(resource,nullptr,&v,cpu(i));
    };
    CHECK_HR(make(DXGI_FORMAT_R11G11B10_FLOAT,&first));
    CHECK_HR(make(DXGI_FORMAT_R32_UINT,&second));
    CHECK_HR(make(DXGI_FORMAT_R10G10B10A2_UNORM,&replacement));
    {
        Zeroer zero;
        CHECK_HR(zero.init(device));
        ID3D12Resource* fresh[] = {first.Get(), second.Get()};
        if (!zero.run(queue, fresh, 2)) { puts("left-out values: zeroing fence timeout"); return 1; }
    }
    const unsigned table = 200;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.Format=DXGI_FORMAT_R32_UINT; srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels=1;
    device->CreateShaderResourceView(nullptr,&srv,cpu(table));
    uav(table+1,first.Get()); uav(table+2,second.Get());

    ID3D12DescriptorHeap* heaps[]={heap.Get()}; list->SetDescriptorHeaps(1,heaps);
    list->SetComputeRootSignature(root.Get()); list->SetPipelineState(kernel.Get());
    list->SetComputeRootDescriptorTable(0,gpu(table)); list->Dispatch(1,1,1);
    list->Write32BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&word, kValue, D3D12XBOX_FLUSH_NONE,
                                       D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
    const uint64_t cuts = count("list_cuts"), cut_lists = count("cut_lists_submitted");
    if (cut) {   // a write after work, then a wait, then work: the list is cut at the wait
        gate = 0;
        list->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&gate, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1, D3D12XBOX_WAIT_FLAG_NONE);
        list->Dispatch(1,1,1);
    }
    list->Write64BitValueBottomOfPipeX(fence_address, kSignal, D3D12XBOX_FLUSH_NONE, D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
    CHECK_HR(list->Close());
    uav(table+1,replacement.Get());   // the class/packing changes after recording: the submission check fails
    const uint64_t rewrites = count("typed_rewrites"), kept = count("lists_left_out_kept"),
                   valued = count("lists_left_out_values");
    // The waiter first (its wait is not yet satisfied), then the list on the title's queue.
    CHECK_HR(second_queue->Wait(signalled.Get(), kSignal));
    CHECK_HR(second_queue->Signal(done.Get(), 1));
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1,lists);
    CHECK_HR(queue->Signal(own.Get(), 1));
    bool early_signal = false;   // (cut variant) part B's signal before its wait opened
    uint32_t value_before_gate = 0;
    if (cut) {
        for (const auto end = GetTickCount64() + 150; GetTickCount64() < end && word != kValue;) Sleep(1);
        Sleep(20);
        value_before_gate = word;
        early_signal = signalled->GetCompletedValue() >= kSignal || done->GetCompletedValue() >= 1;
        gate = 1;
    }
    bool reached = false;
    for (const auto end = GetTickCount64() + 5000; !(reached = done->GetCompletedValue() >= 1) && GetTickCount64() < end;)
        Sleep(1);
    for (const auto end = GetTickCount64() + 2000; word != kValue && GetTickCount64() < end;) Sleep(1);
    const uint32_t seen = word;
    const UINT64 fence_at_check = signalled->GetCompletedValue();
    if (!reached) {
        // Release the second queue ourselves: the test never leaves a host queue waiting on a value nobody writes.
        signalled->Signal(kSignal);
        for (const auto end = GetTickCount64() + 5000; done->GetCompletedValue() < 1 && GetTickCount64() < end;) Sleep(1);
        printf("left-out values%s: signal missing: the second queue's wait did not end in 5 s (fence %llu of %llu, "
               "value %08x of %08x; released by the CPU: %s); typed rewrites %llu, kept %llu\n",
               control ? " control" : "", (unsigned long long)fence_at_check, (unsigned long long)kSignal, seen, kValue,
               done->GetCompletedValue() >= 1 ? "yes" : "NO", count("typed_rewrites") - rewrites,
               count("lists_left_out_kept") - kept);
        return 1;
    }
    for (const auto end = GetTickCount64() + 10000; own->GetCompletedValue() < 1 && GetTickCount64() < end;) Sleep(1);
    // No partial execution: both volumes stay zero.
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=4096; bd.Height=bd.DepthOrArraySize=bd.MipLevels=bd.SampleDesc.Count=1;
    bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES rb{}; rb.Type=D3D12_HEAP_TYPE_READBACK;
    ComPtr<ID3D12Resource> read;
    CHECK_HR(device->CreateCommittedResource(&rb,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_GRAPHICS_PPV_ARGS(read.GetAddressOf())));
    CHECK_HR(alloc->Reset()); CHECK_HR(list->Reset(alloc.Get(),nullptr));
    ID3D12Resource* resources[]={first.Get(),second.Get()};
    for (unsigned n=0;n<2;++n) {
        D3D12_RESOURCE_BARRIER b{}; b.Transition={resources[n],0,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1,&b);
        D3D12_TEXTURE_COPY_LOCATION to{},from{}; from.pResource=resources[n];
        to.pResource=read.Get(); to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint={n*1024ull,{resources[n]->GetDesc().Format,1,1,1,256}};
        list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
    }
    CHECK_HR(list->Close());
    queue->ExecuteCommandLists(1,lists);
    CHECK_HR(queue->Signal(own.Get(), 2));
    for (const auto end = GetTickCount64() + 10000; own->GetCompletedValue() < 2 && GetTickCount64() < end;) Sleep(1);
    if (own->GetCompletedValue() < 2) { puts("left-out values: readback fence timeout"); return 1; }
    void* data=nullptr; CHECK_HR(read->Map(0,nullptr,&data));
    uint32_t a,b; memcpy(&a,data,4); memcpy(&b,(char*)data+1024,4); read->Unmap(0,nullptr);
    const uint64_t rewrites_n = count("typed_rewrites") - rewrites, kept_n = count("lists_left_out_kept") - kept,
                   valued_n = count("lists_left_out_values") - valued;
    bool pass = seen == kValue && fence_at_check >= kSignal && a == 0 && b == 0 && rewrites_n == 1 &&
                kept_n == 1 && valued_n == 1;
    if (cut) {
        const uint64_t cuts_n = count("list_cuts") - cuts, cut_lists_n = count("cut_lists_submitted") - cut_lists;
        const bool cut_pass = cuts_n == 1 && cut_lists_n == 1 && value_before_gate == kValue && !early_signal;
        printf("left-out values (cut list): cuts %llu, cut lists submitted %llu, part A's value before part B's wait opened "
               "%08x, part B's signal before it %s %s\n", (unsigned long long)cuts_n, (unsigned long long)cut_lists_n,
               value_before_gate, early_signal ? "YES" : "no", cut_pass ? "PASS" : "FAIL");
        pass = pass && cut_pass;
    }
    printf("left-out values%s: second queue released yes, fence %llu, value %08x, volumes %08x %08x, typed rewrites %llu, "
           "kept %llu (with values %llu) %s\n",
           control ? " control" : "", (unsigned long long)fence_at_check, seen, a, b, rewrites_n, kept_n, valued_n,
           pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

// capfix: a recording whose volatile typed views need more than one 512-word check block (xs_list.cpp TypedChecks).
// One list records 2,000 dispatches, each on its own volatile table (one check word each: 3 full blocks and 464 words in
// a fourth). Probes (dispatch 0 and every 50th from 49 on, so each block holds some) write their own pair of R32_UINT
// volumes; the other dispatches share a sink pair. Phase 1: every dispatch is recorded (no "capacity" refusal), the
// list executes, every probe reads 0x3f000000. Phase 2: the same list Reset (its blocks reused, none allocated) and
// recorded again onto fresh probe volumes; after Close the first view of the LAST dispatch's table (in the fourth block)
// is rewritten to R16G16B16A16_FLOAT, which the submission check must see: the list is left out whole (typed_rewrites +1,
// every phase-2 probe stays zero). Control XL_TEST_TYPED_CHECK_FIRST_BLOCK=1 (the execution check walks the first block
// only) misses that rewrite: the list runs and the test fails.
int typed_chain_test(ID3D12Device* device, ID3D12CommandQueue* queue) {
    constexpr unsigned kDispatches = 2000, kStride = 8, kBase = 64;
    std::vector<unsigned> probes = {0};
    for (unsigned i = 49; i < kDispatches; i += 50) probes.push_back(i);
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> kernel;
    const uint64_t ready = count("real_pipelines");
    CHECK_HR(pipeline(device, true, &root, &kernel));
    for (const auto deadline = GetTickCount64() + 30000; count("real_pipelines") < ready + 1 && GetTickCount64() < deadline;)
        Sleep(1);
    if (count("real_pipelines") != ready + 1) { puts("typed chain: translated pipeline missing"); return 1; }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1245184,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK_HR(device->CreateDescriptorHeap(&hd,IID_GRAPHICS_PPV_ARGS(heap.GetAddressOf())));
    const auto inc = device->GetDescriptorHandleIncrementSize(hd.Type);
    auto cpu = [&](unsigned i) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i)*inc}; };
    auto gpu = [&](unsigned i) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i)*inc}; };
    ComPtr<ID3D12CommandAllocator> alloc;
    CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_GRAPHICS_PPV_ARGS(alloc.GetAddressOf())));
    ComPtr<ID3D12GraphicsCommandList> list;
    D3D12XBOX_COMMAND_LIST_DESC ld{}; ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(device->CreateCommandListX(&ld,alloc.Get(),nullptr,IID_GRAPHICS_PPV_ARGS(list.GetAddressOf())));
    CHECK_HR(list->Close());
    ComPtr<ID3D12Fence> fence;
    CHECK_HR(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_GRAPHICS_PPV_ARGS(fence.GetAddressOf())));
    UINT64 serial = 0;
    auto submit = [&]() {
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1,lists);
        if (FAILED(queue->Signal(fence.Get(),++serial))) return false;
        const auto end = GetTickCount64() + 10000;
        while (fence->GetCompletedValue() < serial && GetTickCount64() < end) Sleep(1);
        return fence->GetCompletedValue() == serial;
    };
    D3D12_HEAP_PROPERTIES local{}; local.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D; tex.Width = tex.Height = tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
    tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto make = [&](DXGI_FORMAT format, ID3D12Resource** dst) {
        tex.Format = format;
        return device->CreateCommittedResource(&local,D3D12_HEAP_FLAG_NONE,&tex,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_GRAPHICS_PPV_ARGS(dst));
    };
    auto uav = [&](unsigned i, ID3D12Resource* resource) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{}; v.Format = resource->GetDesc().Format; v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        v.Texture3D.WSize = 1; device->CreateUnorderedAccessView(resource,nullptr,&v,cpu(i));
    };
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=UINT64(2 * probes.size()) * 512; bd.Height=bd.DepthOrArraySize=bd.MipLevels=bd.SampleDesc.Count=1;
    bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES rb{}; rb.Type=D3D12_HEAP_TYPE_READBACK;
    ComPtr<ID3D12Resource> read;
    CHECK_HR(device->CreateCommittedResource(&rb,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_GRAPHICS_PPV_ARGS(read.GetAddressOf())));
    ComPtr<ID3D12Resource> sink[2], replacement;
    CHECK_HR(make(DXGI_FORMAT_R32_UINT,&sink[0])); CHECK_HR(make(DXGI_FORMAT_R32_UINT,&sink[1]));
    CHECK_HR(make(DXGI_FORMAT_R16G16B16A16_FLOAT,&replacement));
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.Format=DXGI_FORMAT_R32_UINT; srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels=1;
    for (unsigned i = 0; i < kDispatches; ++i) {
        const unsigned table = kBase + kStride * i;
        device->CreateShaderResourceView(nullptr,&srv,cpu(table));   // defined zero input
        uav(table + 1, sink[0].Get()); uav(table + 2, sink[1].Get());
    }
    unsigned failures = 0;
    for (unsigned phase = 1; phase <= 2; ++phase) {
        std::vector<ComPtr<ID3D12Resource>> volumes(2 * probes.size());
        for (size_t p = 0; p < probes.size(); ++p) {
            CHECK_HR(make(DXGI_FORMAT_R32_UINT,&volumes[2*p])); CHECK_HR(make(DXGI_FORMAT_R32_UINT,&volumes[2*p+1]));
            const unsigned table = kBase + kStride * probes[p];
            uav(table + 1, volumes[2*p].Get()); uav(table + 2, volumes[2*p+1].Get());
        }
        const uint64_t dispatched = count("dispatches_recorded"), capacity = count("typed_capacity_refused"),
                       no_memory = count("typed_check_memory_refused"), rewrites = count("typed_rewrites"),
                       kept = count("lists_left_out_kept"), blocks_before = count("typed_check_blocks");
        CHECK_HR(alloc->Reset()); CHECK_HR(list->Reset(alloc.Get(),nullptr));
        ID3D12DescriptorHeap* heaps[]={heap.Get()}; list->SetDescriptorHeaps(1,heaps);
        list->SetComputeRootSignature(root.Get()); list->SetPipelineState(kernel.Get());
        for (unsigned i = 0; i < kDispatches; ++i) {
            list->SetComputeRootDescriptorTable(0,gpu(kBase + kStride * i));
            list->Dispatch(1,1,1);
        }
        CHECK_HR(list->Close());
        const uint64_t blocks = count("typed_check_blocks");
        const bool rewrite = phase == 2;
        if (rewrite) uav(kBase + kStride * (kDispatches - 1) + 1, replacement.Get());   // after Close, in the fourth block
        if (!submit()) { puts("typed chain: dispatch fence timeout"); return 1; }
        const uint64_t rewrites_n = count("typed_rewrites") - rewrites, kept_n = count("lists_left_out_kept") - kept;
        // Read every probe back in a separate list.
        CHECK_HR(alloc->Reset()); CHECK_HR(list->Reset(alloc.Get(),nullptr));
        for (size_t n = 0; n < volumes.size(); ++n) {
            D3D12_RESOURCE_BARRIER b{}; b.Transition={volumes[n].Get(),0,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE};
            list->ResourceBarrier(1,&b);
            D3D12_TEXTURE_COPY_LOCATION to{},from{}; from.pResource=volumes[n].Get();
            to.pResource=read.Get(); to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint={n*512ull,{DXGI_FORMAT_R32_UINT,1,1,1,256}};
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        }
        CHECK_HR(list->Close()); if (!submit()) { puts("typed chain: readback fence timeout"); return 1; }
        void* data=nullptr; CHECK_HR(read->Map(0,nullptr,&data));
        const uint32_t expected = rewrite ? 0 : 0x3f000000u;
        unsigned wrong = 0, first_wrong = ~0u;
        for (size_t n = 0; n < volumes.size(); ++n) {
            uint32_t v; memcpy(&v, static_cast<const char*>(data) + n * 512, 4);
            if (v != expected) { ++wrong; if (first_wrong == ~0u) first_wrong = probes[n / 2]; }
        }
        read->Unmap(0,nullptr);
        const uint64_t dispatched_n = count("dispatches_recorded") - dispatched;
        const uint64_t capacity_n = count("typed_capacity_refused") - capacity, no_memory_n = count("typed_check_memory_refused") - no_memory;
        // 2,000 words: four blocks alive after phase 1; phase 2 reuses them (Reset keeps a list's blocks).
        const bool blocks_ok = phase == 1 ? blocks - blocks_before >= 3 : blocks == blocks_before;
        const bool pass = dispatched_n == kDispatches && !capacity_n && !no_memory_n && !wrong && blocks_ok &&
                          rewrites_n == (rewrite ? 1u : 0u) && kept_n == (rewrite ? 1u : 0u);
        printf("typed chain phase %u (%s): %llu of %u dispatches recorded, capacity refusals %llu, no memory %llu, check blocks "
               "%llu (+%lld), probes %u of %zu wrong (first at dispatch %d), rewrites %llu, lists left out %llu %s\n",
               phase, rewrite ? "late-block rewrite after Close" : "all executed", dispatched_n, kDispatches, capacity_n,
               no_memory_n, blocks, (long long)(blocks - blocks_before), wrong, volumes.size(),
               first_wrong == ~0u ? -1 : int(first_wrong), rewrites_n, kept_n, pass ? "PASS" : "FAIL");
        failures += !pass;
    }
    return failures != 0;
}

int exact_texture_tests(ID3D12Device* device, ID3D12CommandQueue* queue, const char* mode) {
    const bool mixed = !strcmp(mode, "--mixed-view"), computed = !strcmp(mode, "--computed-view");
    const bool packed = !mixed && !computed;
    const bool mutate = GetEnvironmentVariableW(L"XL_TEST_EXACT_TEXTURE_MUTATION", nullptr, 0) != 0;
    // One lane reads XY, swaps the words and submits an unsigned 64-bit max.
    // No second UAV or copy is needed by the shader.
    uint32_t atomic_code[] = {
        0xf40c0202,0xfa000000,                            // s_load_dwordx8 s[8:15], s[2:3], 0
        0x7e000280,0x7e020280,0xbf8c0000,                 // v0 = v1 = 0; wait
        0xf0001308,0x00020400,0xbf8c0000,                 // image_load.xy v[4:5]
        mutate ? 0x7e0c0304u : 0x7e0c0305u,
        mutate ? 0x7e0e0305u : 0x7e0e0304u,
        0xf05c1308,0x00020600,0xbf810000                  // image_atomic_umax.xy v[6:7]
    };
    uint32_t packet[] = {0x4005cf00,0x6c090102,0,0x00010001,0x00100001,0,20 | 128 | (2 << 11)};
    uint32_t mixed_code[] = {
        0xf40c0202,0xfa000000,0x7e000280,0x7e020280,0xbf8c0000,
        0xf0001108,0x00020400,0xbf8c0000,                 // v4 = image_load.x
        mutate ? 0x060808f4u : 0x060808f2u,               // v4 = asuint(asfloat(v4) + 1.0f)
        0xf0001108,0x00020500,0xbf8c0000,                 // v5 = image_load.x
        0x4a0a0a81,0x3a080b04,                            // v4 ^= v5 + 1
        0xf0201108,0x00020400,0xbf810000
    };
    uint32_t computed_code[] = {
        0xbe8c03a0,0xf40c0202,0x18000000,                 // s12 = 32; load the second table entry
        0x7e000280,0x7e020280,0xbf8c0000,
        0xf0001108,0x00020400,0xbf8c0000,
        mutate ? 0x4a080882u : 0x4a080881u,               // v4 += 1
        0xf0201108,0x00020400,0xbf810000
    };
    const uint32_t* code = packed ? atomic_code : mixed ? mixed_code : computed_code;
    const uint32_t code_bytes = packed ? sizeof atomic_code : mixed ? sizeof mixed_code : sizeof computed_code;
    const uint32_t offset = computed ? 1 : 0;
    uint32_t meta[] = {0x403,0,code_bytes / 4,0,0,0, 0x41,0x303,offset*8,0,0,0x408,0,0, 0x43,0x923a121c,0x834c,0x92,9,0};
    meta[1] = sizeof(meta) - 20;
    D3D12_DESCRIPTOR_RANGE1 range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,offset+1,0,0,D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE,0};
    D3D12_ROOT_PARAMETER1 parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable = {1, &range};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.NumParameters = 1;
    rs.Desc_1_1.pParameters = &parameter;
    ComPtr<ID3DBlob> blob;
    CHECK_HR(D3D12SerializeVersionedRootSignature(&rs, &blob, nullptr));
    ComPtr<ID3D12RootSignature> root;
    CHECK_HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(root.GetAddressOf())));
    D3D12XBOX_DESERIALIZE_COMPUTE_PIPELINE_STATE ps{};
    ps.pRootSignature = root.Get();
    ps.pPacket = packet;
    ps.PacketSize = sizeof packet;
    ps.CS.pGpuInstructions = code;
    ps.CS.GpuInstructionsSize = code_bytes;
    ps.CS.pMetaData = meta;
    ps.CS.MetaDataSize = sizeof meta;
    ComPtr<ID3D12PipelineState> kernel;
    const uint64_t ready = count("real_pipelines");
    CHECK_HR(device->DeserializeComputePipelineStateX(&ps, IID_GRAPHICS_PPV_ARGS(kernel.GetAddressOf())));
    const uint64_t deadline = GetTickCount64() + 20000;
    while (count("real_pipelines") == ready && GetTickCount64() < deadline) Sleep(1);
    if (count("real_pipelines") == ready) { printf("%s: translated pipeline missing\n", mode); return 1; }

    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1245184,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK_HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(heap.GetAddressOf())));
    const UINT increment = device->GetDescriptorHandleIncrementSize(hd.Type);
    auto cpu = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * increment}; };
    auto gpu = [&](UINT i) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * increment}; };
    ComPtr<ID3D12CommandAllocator> alloc;
    CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(alloc.GetAddressOf())));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK_HR(device->CreateCommandListX(&ld, alloc.Get(), nullptr, IID_GRAPHICS_PPV_ARGS(list.GetAddressOf())));
    CHECK_HR(list->Close());
    ComPtr<ID3D12Fence> fence;
    CHECK_HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(fence.GetAddressOf())));
    uint64_t serial = 0;
    auto submit = [&]() {
        ID3D12CommandList* cmd[] = {list.Get()};
        queue->ExecuteCommandLists(1, cmd);
        if (FAILED(queue->Signal(fence.Get(), ++serial))) return false;
        const auto end = GetTickCount64() + 10000;
        while (fence->GetCompletedValue() < serial && GetTickCount64() < end) Sleep(1);
        return fence->GetCompletedValue() == serial;
    };
    D3D12_HEAP_PROPERTIES local{};
    local.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = td.DepthOrArraySize = td.MipLevels = td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto make = [&](DXGI_FORMAT format, ID3D12Resource** out) {
        td.Format = format;
        return device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                               nullptr, IID_GRAPHICS_PPV_ARGS(out));
    };
    const auto good = packed ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32_UINT;
    const auto wrong = packed ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R32_FLOAT;
    ComPtr<ID3D12Resource> input, other, bad, array, output, upload;
    CHECK_HR(make(good, &input));
    CHECK_HR(make(good, &other));
    CHECK_HR(make(wrong, &bad));
    td.DepthOrArraySize = 2;
    CHECK_HR(make(good, &array));
    auto uav = [&](unsigned slot, ID3D12Resource* image, DXGI_FORMAT format) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = format;
        v.ViewDimension = image == array.Get() ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY : D3D12_UAV_DIMENSION_TEXTURE2D;
        if (image == array.Get()) v.Texture2DArray.ArraySize = 2;
        device->CreateUnorderedAccessView(image, nullptr, &v, cpu(slot));
    };
    D3D12_HEAP_PROPERTIES readback{};
    readback.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 1024;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    CHECK_HR(device->CreateCommittedResource(&readback,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr,IID_GRAPHICS_PPV_ARGS(output.GetAddressOf())));
    const UINT seed[] = {packed ? 0xdc010203u : 0x3fc00000u, packed ? 0x3f123456u : 0u, 0, 0};
    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    CHECK_HR(device->CreateCommittedResource(&upload_heap,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_GENERIC_READ,
                                             nullptr,IID_GRAPHICS_PPV_ARGS(upload.GetAddressOf())));
    void* mapped_upload;
    CHECK_HR(upload->Map(0, nullptr, &mapped_upload));
    memcpy(mapped_upload, seed, sizeof seed);
    upload->Unmap(0, nullptr);
    const uint64_t original = (uint64_t(seed[1]) << 32) | seed[0];
    const uint64_t swapped = (uint64_t(seed[0]) << 32) | seed[1];
    // 1.5f + 1.0f is 2.5f (0x40200000). The integer path increments the
    // stored bit pattern, so an accidental numeric conversion changes the XOR.
    const uint64_t expected = packed ? (original > swapped ? original : swapped) :
                              mixed ? (0x40200000u ^ (seed[0] + 1u)) : seed[0] + 1u;
    const char* refused_counter = packed ? "packed_atomic_refused" : "exact_r32_texture_refused";
    unsigned failures = 0;
    for (unsigned test = 0; test < (mutate ? 1u : 12u); ++test) {
        const UINT slot = test == 4 ? 1100000 : 64 + 8 * test;
        uav(0, input.Get(), good);
        uav(1, other.Get(), good);
        if (computed) uav(slot, bad.Get(), wrong);
        uav(slot + offset, test == 1 ? bad.Get() : test == 6 ? array.Get() : input.Get(), test == 1 ? wrong : good);
        // Native full-slot copies resolve into the 16-byte identity at bind.
        // The source is either current (7/8/10) or stale (9). Case 8 then
        // overwrites that identity after Close; case 10 copies a resolved copy,
        // and case 11 restores an older identity of the entry itself.
        if (test >= 7) {
            memcpy(reinterpret_cast<void*>(cpu(slot + offset).ptr),
                   reinterpret_cast<const void*>(cpu(1).ptr), 32);
            if (test == 9) uav(1, input.Get(), good);
        }
        CHECK_HR(alloc->Reset());
        CHECK_HR(list->Reset(alloc.Get(), nullptr));
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        for (ID3D12Resource* image : {input.Get(), other.Get()}) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Transition = {image, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST};
            list->ResourceBarrier(1, &barrier);
            D3D12_TEXTURE_COPY_LOCATION to{image}, from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            from.PlacedFootprint = {0, {good, 1, 1, 1, 256}};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            list->ResourceBarrier(1, &barrier);
        }
        CHECK_HR(list->Close());
        if (!submit()) return 1;
        CHECK_HR(alloc->Reset());
        CHECK_HR(list->Reset(alloc.Get(), nullptr));
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root.Get());
        list->SetPipelineState(kernel.Get());
        list->SetComputeRootDescriptorTable(0, gpu(slot));
        if (test == 10) {
            // Bind resolved the first copy. Copy its first 16 bytes, exactly
            // the native form the resolver published, then bind the new slot.
            memcpy(reinterpret_cast<void*>(cpu(slot + offset + 4).ptr),
                   reinterpret_cast<const void*>(cpu(slot + offset).ptr), 16);
            list->SetComputeRootDescriptorTable(0, gpu(slot + 4));
        }
        if (test == 11) {
            uint32_t old[4];
            memcpy(old, reinterpret_cast<const void*>(cpu(slot + offset).ptr), sizeof old);
            uav(slot + offset, other.Get(), good);
            memcpy(reinterpret_cast<void*>(cpu(slot + offset).ptr), old, sizeof old);
            list->SetComputeRootDescriptorTable(0, gpu(slot));
        }
        const auto refused = count(refused_counter), rewrites = count("typed_rewrites");
        list->Dispatch(1, 1, 1);
        CHECK_HR(list->Close());
        if (test == 2 || test == 4) uav(slot + offset, bad.Get(), wrong);
        if (test == 3) uav(slot + offset, other.Get(), good);
        if (test == 5) memcpy(reinterpret_cast<void*>(cpu(slot + offset).ptr), reinterpret_cast<const void*>(cpu(1).ptr), 32);
        if (test == 8) memcpy(reinterpret_cast<void*>(cpu(slot + offset).ptr), reinterpret_cast<const void*>(cpu(0).ptr), 32);
        if (!submit()) return 1;
        failures += count(refused_counter) != refused + (test == 1 || test == 6 || test == 9 || test == 11);
        failures += count("typed_rewrites") != rewrites + (test == 2 || test == 5 || test == 8);

        CHECK_HR(alloc->Reset());
        CHECK_HR(list->Reset(alloc.Get(), nullptr));
        for (unsigned i = 0; i < 2; ++i) {
            ID3D12Resource* image = i ? other.Get() : input.Get();
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Transition = {image, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            list->ResourceBarrier(1, &barrier);
            D3D12_TEXTURE_COPY_LOCATION from{image}, to{output.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            to.PlacedFootprint = {512ull * i, {good, 1, 1, 1, 256}};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            list->ResourceBarrier(1, &barrier);
        }
        CHECK_HR(list->Close());
        if (!submit()) return 1;
        void* mapped;
        CHECK_HR(output->Map(0, nullptr, &mapped));
        const auto* result = static_cast<const uint64_t*>(mapped);
        const uint64_t mask = packed ? ~0ull : 0xffffffffu;
        const bool match = (result[0] & mask) == (test == 0 || test == 4 ? expected : original) &&
                           (result[64] & mask) == (test == 3 || test == 7 || test == 10 ? expected : original);
        printf("%s case %u: %016llx %016llx %s\n", mode, test, result[0] & mask, result[64] & mask, match ? "PASS" : "MISMATCH");
        output->Unmap(0, nullptr);
        failures += !match;
    }
    return failures ? 3 : 0;
}
