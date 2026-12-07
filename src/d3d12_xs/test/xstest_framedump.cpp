#include <d3d12_xs.h>
#include <xmem.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#define CHECK(call) do { const HRESULT hr = (call); if (FAILED(hr)) { \
    printf("frame dump: %s failed (%#lx)\n", #call, hr); return 1; } } while (0)

int framedump_test(bool budget_test, bool ei_test) {
    auto step = [&](const char* what) { if (ei_test) { fprintf(stderr, "EI capture fixture: %s\n", what); fflush(stderr); } };
    wchar_t control[4]{};
    const bool wrong_ei_address = ei_test && GetEnvironmentVariableW(L"XL_TEST_EI_WRONG_ADDRESS", control, 4) == 1 && control[0] == L'1';
    constexpr size_t span = 2u << 20;
    auto* memory = static_cast<unsigned char*>(XMemVirtualAlloc(nullptr, 3 * span, 0x20402000, 0x3, 0x801));
    if (!memory) return 1;
    // The render-target reservation is GPU-only. The two fixture buffers
    // need the same CPU-visible shared allocation used by xstest_ring.
    auto* ei_memory = ei_test ? static_cast<unsigned char*>(XMemVirtualAlloc(nullptr,
        span, 0x20003000, 0x183, 0x22004)) : nullptr;
    auto* ei_source = ei_test ? static_cast<unsigned char*>(XMemVirtualAlloc(nullptr,
        span, 0x20003000, 0x183, 0x22004)) : nullptr;
    if (ei_test && (!ei_memory || !ei_source)) return 1;
    wchar_t root[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"XL_TEST_DIR", root, MAX_PATH) && !GetTempPathW(MAX_PATH, root)) return 1;
    const auto folder = std::filesystem::path(root) / (L"xstest-dump-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(folder);
    SetEnvironmentVariableW(L"XL_FRAME_DUMP", L"1");
    SetEnvironmentVariableW(L"XL_FRAME_DUMP_DIR", folder.c_str());
    SetEnvironmentVariableW(L"XL_FRAME_DUMP_LISTS", L"1");
    SetEnvironmentVariableW(L"XL_FRAME_DUMP_LAST_PASS", budget_test ? L"0" : L"1");
    SetEnvironmentVariableW(L"XL_FRAME_DUMP_BUDGET_MB", budget_test ? L"1" : L"128");
    SetEnvironmentVariableW(L"XL_FRAME_DUMP_VALUE_FRAMES", L"3");
    SetEnvironmentVariableW(L"XL_D3D_DEBUG", L"1");
    wchar_t address[24];
    swprintf_s(address, L"%llx", (uint64_t)memory);
    SetEnvironmentVariableW(L"XL_FRAME_DUMP_ADDRS", address);
    swprintf_s(address, L"%llx", (uint64_t)(ei_test ? ei_memory + (wrong_ei_address ? 36 : 32) : memory + span));
    if (ei_test) SetEnvironmentVariableW(L"XL_FRAME_DUMP_EI_VALUES", L"1");
    SetEnvironmentVariableW(L"XL_FRAME_DUMP_VALUES", address);

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12_SDK_VERSION;
    params.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    params.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    params.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    ID3D12Device* device = nullptr;
    step("create device");
    CHECK(D3D12XboxCreateDevice(nullptr, &params, IID_GRAPHICS_PPV_ARGS(&device)));
    step("create queue");
    D3D12XBOX_COMMAND_QUEUE_DESC qdesc{};
    ID3D12CommandQueue* queue = nullptr;
    CHECK(device->CreateCommandQueueX(&qdesc, IID_GRAPHICS_PPV_ARGS(&queue)));
    step("create textures");
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 3;
    ID3D12DescriptorHeap* heap = nullptr;
    CHECK(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&heap)));
    ID3D12Resource* targets[3]{};
    D3D12_CPU_DESCRIPTOR_HANDLE views[3]{};
    for (UINT i = 0; i < 3; ++i) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = 5;
        desc.Height = i == 1 ? 1 : 9;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        CHECK(device->CreatePlacedResourceX(uint64_t(memory + i * span), &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                           nullptr, IID_GRAPHICS_PPV_ARGS(&targets[i])));
        views[i] = heap->GetCPUDescriptorHandleForHeapStart();
        views[i].ptr += i * device->GetDescriptorSizeInOwordsFromHeapType(hd.Type) * 16;
        device->CreateRenderTargetView(targets[i], nullptr, views[i]);
    }
    ID3D12Resource *ei_args = nullptr, *ei_src = nullptr;
    ID3D12CommandSignature* ei_signature = nullptr;
    if (ei_test) {
        step("create indirect buffers");
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 256;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        memset(ei_memory, 0x55, 256);
        CHECK(device->CreatePlacedResourceX(uint64_t(ei_memory), &bd,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_GRAPHICS_PPV_ARGS(&ei_args)));
        CHECK(device->CreatePlacedResourceX(uint64_t(ei_source), &bd,
                    D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_GRAPHICS_PPV_ARGS(&ei_src)));
        D3D12_INDIRECT_ARGUMENT_DESC dispatch{};
        dispatch.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sd{};
        sd.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
        sd.NumArgumentDescs = 1;
        sd.pArgumentDescs = &dispatch;
        CHECK(device->CreateCommandSignature(&sd, nullptr, IID_GRAPHICS_PPV_ARGS(&ei_signature)));
    }
    step("create command list");
    ID3D12CommandAllocator* allocator = nullptr;
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&allocator)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ID3D12GraphicsCommandList* list = nullptr;
    CHECK(device->CreateCommandListX(&ld, allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&list)));
    CHECK(list->Close());
    ID3D12Fence* fence = nullptr;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&fence)));
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!done) return 1;
    ID3D12GraphicsCommandList* held[2]{};
    uint64_t submitted = 0;
    auto submit = [&]() -> HRESULT {
        HRESULT hr = list->Close();
        if (FAILED(hr)) return hr;
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        hr = queue->Signal(fence, ++submitted);
        if (SUCCEEDED(hr)) hr = fence->SetEventOnCompletion(submitted, done);
        if (FAILED(hr)) return hr;
        return WaitForSingleObject(done, 5000) == WAIT_OBJECT_0 ? S_OK : E_FAIL;
    };
    step("start capture");
    CHECK(queue->PresentX(0, nullptr, nullptr));
    for (unsigned frame = 1; frame <= 3; ++frame) {
        if (frame == 1) {
            CHECK(allocator->Reset());
            CHECK(list->Reset(allocator, nullptr));
            const float excluded[] = {9, 9, 9, 9};
            list->ClearRenderTargetView(views[0], excluded, 0, nullptr);  // list 0 is excluded
            CHECK(submit());
        }
        CHECK(allocator->Reset());
        CHECK(list->Reset(allocator, nullptr));
        if (frame == 1) {
            const float first[] = {8, 8, 8, 8};
            const float last[] = {1, 2, 3, 4};
            list->ClearRenderTargetView(views[0], first, 0, nullptr);
            list->ClearRenderTargetView(views[2], first, 0, nullptr); // unrelated address
            list->ClearRenderTargetView(views[0], last, 0, nullptr);
            if (budget_test) {
                for (unsigned i = 0; i < 20; ++i) list->ClearRenderTargetView(views[0], last, 0, nullptr);
            }
        }
        const float rgba[] = {float(frame), 0.25f, 0.5f, 0.75f};
        list->ClearRenderTargetView(views[1], rgba, 0, nullptr);
        if (ei_test) {
            D3D12_DISPATCH_ARGUMENTS values{frame + 6, 3, 1};
            memcpy(ei_source + 64, &values, sizeof values);
            step("copy arguments");
            list->CopyBufferRegion(ei_args, 32, ei_src, 64, sizeof values);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {ei_args, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
            list->ResourceBarrier(1, &barrier);
            // No compute PSO was set: this EI is refused by the layer, but
            // the diagnostic must still read the completed GPU copy at it.
            step("execute indirect");
            list->ExecuteIndirect(ei_signature, 1, ei_args, 32, nullptr, 0);
            step("execute indirect recorded");
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            list->ResourceBarrier(1, &barrier);
        }
        CHECK(submit());
        CHECK(queue->PresentX(0, nullptr, nullptr));
        if (budget_test && frame < 3) {
            // Keep these readbacks live even if the writer finishes early.
            // The third value must fit behind the previous two recordings.
            held[frame - 1] = list;
            CHECK(device->CreateCommandListX(&ld, allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&list)));
            CHECK(list->Close());
        }
    }
    step("finish capture");
    for (unsigned i = 0; i < 3; ++i) CHECK(queue->PresentX(0, nullptr, nullptr));
    std::string stats;
    const uint64_t deadline = GetTickCount64() + 5000;
    do {
        std::ifstream in(folder / L"snapshots.txt");
        stats.assign(std::istreambuf_iterator<char>(in), {});
        if (stats.find("capture complete:") != std::string::npos) break;
        Sleep(10);
    } while (GetTickCount64() < deadline);
    const char* summary = budget_test ? "capture complete: 16 written, 16 recorded, 9 budget refusals" :
                                        "capture complete: 4 written, 5 recorded, 0 budget refusals";
    const bool original_ok = stats.find(summary) != std::string::npos &&
        stats.find("20 texels sampled (four rows)") != std::string::npos && stats.find("mean 1 2 3 4") != std::string::npos &&
        stats.find("texel (4,0,0): 1 0.25 0.5 0.75") != std::string::npos &&
        stats.find("texel (4,0,0): 2 0.25 0.5 0.75") != std::string::npos &&
        stats.find("texel (4,0,0): 3 0.25 0.5 0.75") != std::string::npos;
    const bool ei_ok = stats.find("indirect argument values: 3 selected calls, 3 recorded copies") != std::string::npos &&
        stats.find("hex: 07 00 00 00 03 00 00 00 01 00 00 00") != std::string::npos &&
        stats.find("hex: 08 00 00 00 03 00 00 00 01 00 00 00") != std::string::npos &&
        stats.find("hex: 09 00 00 00 03 00 00 00 01 00 00 00") != std::string::npos &&
        stats.find("0 missing values;") != std::string::npos;
    const bool wrong_ei_ok = stats.find("indirect argument values: 0 selected calls, 0 recorded copies") != std::string::npos &&
        stats.find("3 missing values;") != std::string::npos && stats.find("_ei_args") == std::string::npos;
    const bool ok = ei_test ? (wrong_ei_address ? wrong_ei_ok : ei_ok) : original_ok;
    if (!ok) printf("%s\n", stats.c_str());
    printf("frame dump fixture %s (%ls)\n", ok ? "passed" : "FAILED", folder.c_str());
    CloseHandle(done);
    for (auto* recording : held) if (recording) recording->Release();
    list->Release();
    allocator->Release();
    fence->Release();
    heap->Release();
    for (auto* target : targets) target->Release();
    if (ei_signature) ei_signature->Release();
    if (ei_src) ei_src->Release();
    if (ei_args) ei_args->Release();
    // The snapshot source stays referenced until the recording retires.
    // Advance the normal queue progress points before freeing its pool.
    if (ei_test) {
        for (unsigned i = 0; i < 4; ++i) CHECK(queue->PresentX(0, nullptr, nullptr));
        Sleep(20);
    }
    queue->Release();
    device->Release();
    if (ei_source) VirtualFree(ei_source, 0, MEM_RELEASE);
    if (ei_memory) VirtualFree(ei_memory, 0, MEM_RELEASE);
    return ok ? 0 : 3;
}
