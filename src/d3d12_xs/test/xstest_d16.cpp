// xstest --d16: scalar d16 stores whose channel type the code does not show (translator Binding::d16_uint_view),
// through tables whose ranges are all DESCRIPTORS_VOLATILE, as in every root signature of the title (src\d3d12_xs\README.md,
// "d16 stores through R16_UINT views"). The kernel (xstest_d16.hlsl, console compiler) copies the low 16 bits of each
// word of a raw buffer into a typed 16-bit UAV. Checks:
//   1. an R16_UINT view: the pipeline is real (before translator 55 it was a stand-in: no static UAV table), the dispatch
//      is proven and every element holds the word's low half;
//   2. an R16_FLOAT view at the same table position: the dispatch is left out, counted, its slice untouched;
//   3. the entry rewritten with another R16_UINT view after the dispatch was recorded, before the execution: the
//      execution counts a rewrite, no loss, and the GPU writes through the NEW view (the host reads the entry when the
//      dispatch runs, as the console does);
//   4. the entry rewritten with R16_FLOAT before submission: the list is refused and the new view stays untouched.
// R32_UINT reads back the zero-extended low half; R8_UINT admits the bounded kernel and refuses the arbitrary input.
// XL_TEST_D16_MUTATION selects the wrong input half and byte constant and must produce numerical failures.
#include <d3d12_xs.h>
#include <xmem.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

#include "xs_test.h"
#include "xstest_d16_byte.h"
#include "xstest_d16_byte_mutation.h"
#include "xstest_d16_atomic.h"
#include "xstest_d16_atomic_mutation.h"
#include "xstest_d16_console.h"
#include "xstest_d16_half_mutation.h"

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

const size_t M = 1 << 20;
const UINT kElements = 64;

uint64_t counter(const char* name) {
    static decltype(&XsTestCounter) fn =
        (decltype(fn))GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    return fn ? fn(name) : ~0ull;
}

}  // namespace

int d16_tests() {
    printf("xstest --d16\n");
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
    ID3D12GraphicsCommandList8* list = nullptr;
    HR(device->CreateCommandListX(&ld, allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&list)));
    list->Close();
    ID3D12Fence* fence = nullptr;
    HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&fence)));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fence_value = 0;

    // The kernel's signature: one table, a typed UAV then a raw SRV, both DESCRIPTORS_VOLATILE (the title's ranges).
    D3D12_DESCRIPTOR_RANGE1 ranges[2] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 1}};
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p.DescriptorTable = {2, ranges};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1.NumParameters = 1;
    rd.Desc_1_1.pParameters = &p;
    ID3DBlob *blob = nullptr, *errors = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rd, &blob, &errors));
    ID3D12RootSignature* rs = nullptr;
    HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs)));
    const bool mutate = GetEnvironmentVariableW(L"XL_TEST_D16_MUTATION", nullptr, 0) != 0;
    auto make_kernel = [&](D3D12_SHADER_BYTECODE code, ID3D12PipelineState** out) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = rs;
        cd.CS = code;
        return device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(out));
    };
    const uint64_t ready0 = counter("real_pipelines");
    ID3D12PipelineState *kernel = nullptr, *byte_kernel = nullptr;
    HR(make_kernel(mutate ? D3D12_SHADER_BYTECODE{xstest_d16_half_mutation, sizeof xstest_d16_half_mutation}
                          : D3D12_SHADER_BYTECODE{xstest_d16_console, sizeof xstest_d16_console}, &kernel));
    HR(make_kernel(mutate ? D3D12_SHADER_BYTECODE{xstest_d16_byte_mutation, sizeof xstest_d16_byte_mutation}
                          : D3D12_SHADER_BYTECODE{xstest_d16_byte, sizeof xstest_d16_byte}, &byte_kernel));
    const ULONGLONG deadline = GetTickCount64() + 20000;
    while (counter("real_pipelines") < ready0 + 2 && GetTickCount64() < deadline) Sleep(1);
    const bool real = counter("real_pipelines") == ready0 + 2;
    printf("1. %llu real d16 pipelines\n", counter("real_pipelines") - ready0);
    EXPECT(real);

    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1245184,
                                 D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* heap = nullptr;
    HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&heap)));
    const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto entry = [&](UINT k) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)k * stride}; };
    auto gpu_entry = [&](UINT k) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)k * stride}; };

    // Title memory (SHARED_CACHED: the CPU reads it back): source words at 0, destination slices at 4 KiB steps.
    unsigned char* out = (unsigned char*)XMemVirtualAlloc(nullptr, 2 * M, 0x20003000, 0x183, 0x22004);
    EXPECT(out != nullptr);
    if (!out) return 2;
    Sleep(300);   // the pool's heap is opened on the module's worker
    memset(out, 0xEE, 2 * M);
    uint32_t* words = (uint32_t*)out;
    for (UINT i = 0; i < kElements; i++) words[i] = 0x5A5A0000u ^ (0x1234u + i * 0x0101u) ^ (i << 20);
    auto slice = [&](UINT n) { return out + 0x1000 * (size_t)n; };
    auto placed_uav = [&](D3D12_CPU_DESCRIPTOR_HANDLE dst, UINT n, DXGI_FORMAT format, UINT element_bytes, UINT first = 0) {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (kElements + first) * element_bytes;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = format;
        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.FirstElement = first;
        uv.Buffer.NumElements = kElements;
        if (format == DXGI_FORMAT_R32_TYPELESS) uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)slice(n);
        device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, dst);
    };
    auto uav = [&](UINT k, UINT n, DXGI_FORMAT format, UINT element_bytes = 2) {
        placed_uav(entry(k), n, format, element_bytes);
    };
    auto srv = [&](UINT k) {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kElements * 4;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Buffer.NumElements = kElements;
        v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)words;
        device->CreatePlacedRawShaderResourceViewX(&bd, &v, entry(k));
    };
    auto holds_low_halves = [&](UINT n) {
        for (UINT i = 0; i < kElements; i++)
            if (((const uint16_t*)slice(n))[i] != (uint16_t)words[i]) return false;
        return true;
    };
    auto untouched = [&](UINT n) {
        for (UINT i = 0; i < kElements * sizeof(uint32_t); i++)
            if (slice(n)[i] != 0xEE) return false;
        return true;
    };
    auto begin = [&](ID3D12PipelineState* pipeline) {
        list->Reset(allocator, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {heap};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(rs);
        list->SetPipelineState(pipeline);
    };
    auto dispatch = [&](UINT table) {
        list->SetComputeRootDescriptorTable(0, gpu_entry(table));
        list->Dispatch(1, 1, 1);
    };
    auto record = [&](UINT table, ID3D12PipelineState* pipeline) {
        begin(pipeline);
        dispatch(table);
        list->Close();
    };
    auto execute = [&](bool reset = true) {
        ID3D12CommandList* lists[1] = {list};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, ++fence_value);
        if (fence->GetCompletedValue() < fence_value) {
            fence->SetEventOnCompletion(fence_value, event);
            WaitForSingleObject(event, 10000);
        }
        const bool done = fence->GetCompletedValue() >= fence_value;
        if (done && reset) allocator->Reset();
        return done;
    };

    // tables: A = entries 0, 1 (R16_UINT over slice 1); B = entries 2, 3 (R16_FLOAT over slice 2)
    uav(0, 1, DXGI_FORMAT_R16_UINT);
    srv(1);
    uav(2, 2, DXGI_FORMAT_R16_FLOAT);
    srv(3);

    // 1. R16_UINT: proven, every element the word's low half.
    uint64_t proven = counter("d16_proven"), refused = counter("d16_view_refused");
    record(0, kernel);
    EXPECT(execute());
    EXPECT(counter("d16_proven") == proven + 1);
    EXPECT(holds_low_halves(1));
    printf("1. R16_UINT view: dispatches proven %llu, slice %s\n", counter("d16_proven") - proven,
           holds_low_halves(1) ? "holds every low half" : "WRONG");

    // 2. R16_FLOAT at the same table position: left out, counted, untouched.
    proven = counter("d16_proven");
    record(2, kernel);
    EXPECT(execute());
    EXPECT(counter("d16_proven") == proven);
    EXPECT(counter("d16_view_refused") == refused + 1);
    EXPECT(untouched(2));
    printf("2. R16_FLOAT view: left out %llu, slice %s\n", counter("d16_view_refused") - refused,
           untouched(2) ? "untouched" : "WRITTEN");

    // 3. rewritten with another R16_UINT view after recording: a counted rewrite, the new view written.
    uint64_t rewritten = counter("d16_exec_rewritten"), lost = counter("d16_exec_lost");
    record(0, kernel);
    uav(0, 3, DXGI_FORMAT_R16_UINT);
    EXPECT(execute());
    EXPECT(counter("d16_exec_rewritten") == rewritten + 1);
    EXPECT(counter("d16_exec_lost") == lost);
    EXPECT(holds_low_halves(3));
    printf("3. rewritten with R16_UINT before execution: rewrites %llu, losses %llu, new slice %s\n",
           counter("d16_exec_rewritten") - rewritten, counter("d16_exec_lost") - lost,
           holds_low_halves(3) ? "holds every low half" : "WRONG");

    // 4. rewritten with R16_FLOAT after recording: reject the list and leave the new view untouched.
    rewritten = counter("d16_exec_rewritten"), lost = counter("d16_exec_lost");
    uav(0, 1, DXGI_FORMAT_R16_UINT);
    record(0, kernel);
    uav(0, 4, DXGI_FORMAT_R16_FLOAT);
    EXPECT(execute());
    EXPECT(counter("d16_exec_rewritten") == rewritten + 1);
    EXPECT(counter("d16_exec_lost") == lost + 1);
    EXPECT(untouched(4));
    printf("4. rewritten with R16_FLOAT before execution: rewrites %llu, losses %llu, slice %s\n",
           counter("d16_exec_rewritten") - rewritten, counter("d16_exec_lost") - lost,
           untouched(4) ? "untouched" : "WRITTEN");

    uav(4, 5, DXGI_FORMAT_R32_UINT, 4);
    srv(5);
    uav(6, 6, DXGI_FORMAT_R8_UINT, 1);
    srv(7);

    // Exercise the descriptor-copy metadata as well as the wider format conversion.
    device->CopyDescriptorsSimple(1, entry(8), entry(4), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    srv(9);
    proven = counter("d16_proven");
    record(8, kernel);
    EXPECT(execute());
    EXPECT(counter("d16_proven") == proven + 1);
    unsigned wrong32 = 0;
    for (UINT i = 0; i < kElements; ++i)
        wrong32 += ((const uint32_t*)slice(5))[i] != (words[i] & 0xffffu);
    printf("5. R32_UINT low-half readback: %u differences across %u words\n", wrong32, kElements);
    EXPECT(wrong32 == 0);
    EXPECT(slice(5)[kElements * sizeof(uint32_t)] == 0xEE);

    refused = counter("d16_view_refused");
    record(6, kernel);
    EXPECT(execute());
    EXPECT(counter("d16_view_refused") == refused + 1);
    EXPECT(untouched(6));

    proven = counter("d16_proven");
    record(6, byte_kernel);
    EXPECT(execute());
    EXPECT(counter("d16_proven") == proven + 1);
    unsigned wrong8 = 0;
    for (UINT i = 0; i < kElements; ++i) wrong8 += slice(6)[i] != 64;
    printf("6. R8_UINT bounded readback: %u differences across %u bytes\n", wrong8, kElements);
    EXPECT(wrong8 == 0);
    EXPECT(slice(6)[kElements] == 0xEE);

    lost = counter("d16_exec_lost");
    record(4, kernel);
    uav(4, 7, DXGI_FORMAT_R8_UINT, 1);
    EXPECT(execute());
    EXPECT(counter("d16_exec_lost") == lost + 1);
    EXPECT(untouched(7));

    lost = counter("d16_exec_lost");
    uav(4, 7, DXGI_FORMAT_R32_UINT, 4);
    record(4, byte_kernel);
    uav(4, 7, DXGI_FORMAT_R8_UINT, 1);
    EXPECT(execute());
    EXPECT(counter("d16_exec_lost") == lost);
    EXPECT(slice(7)[0] == (mutate ? 255 : 64));

    // Seed the transient destination with a different, backed R32_UINT
    // descriptor before copying a single native buffer descriptor into it.
    const bool ring = GetEnvironmentVariableW(L"XL_TEST_D16_RING", nullptr, 0) != 0;
    const UINT table = ring ? 1100000 : 728839;
    constexpr UINT kBufferWords = D3D12XBOX_DESCRIPTOR_BUFFER_VIEW_SIZE_IN_DWORDS;
    auto copy_words = [&](UINT dst, D3D12_CPU_DESCRIPTOR_HANDLE src) {
        memcpy(D3D12XboxGetWritePointer(entry(dst)), D3D12XboxGetCachedReadPointer(src), kBufferWords * sizeof(uint32_t));
    };
    auto high_canaries = [&](UINT n) {
        auto* data = reinterpret_cast<const uint32_t*>(slice(n));
        return data[0] == 0xEEEEEEEE && data[kElements + 1] == 0xEEEEEEEE;
    };
    auto high_readback = [&](UINT n) {
        const auto* data = reinterpret_cast<const uint32_t*>(slice(n));
        unsigned wrong = 0;
        for (UINT i = 0; i < kElements; ++i) wrong += data[i + 1] != (words[i] & 0xffffu);
        return wrong;
    };
    D3D12_DESCRIPTOR_HEAP_DESC cpu_desc = hd;
    cpu_desc.NumDescriptors = 4;
    cpu_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ID3D12DescriptorHeap* cpu = nullptr;
    HR(device->CreateDescriptorHeap(&cpu_desc, IID_GRAPHICS_PPV_ARGS(&cpu)));
    const auto source = cpu->GetCPUDescriptorHandleForHeapStart();
    placed_uav(source, 8, DXGI_FORMAT_R32_UINT, 4, 1);
    const auto middle = entry(10);
    device->CopyDescriptors(1, &middle, nullptr, 1, &source, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    uav(table, 9, DXGI_FORMAT_R32_UINT, 4);
    srv(table + 1);
    copy_words(table, middle);
    proven = counter("d16_proven");
    record(table, kernel);
    EXPECT(counter("d16_proven") == proven + 1);
    EXPECT(execute(false));
    printf("7. %s 16-byte buffer copy: %u differences across %u words\n",
           ring ? "ring" : "windowed", high_readback(8), kElements);
    EXPECT(high_readback(8) == 0);
    EXPECT(high_canaries(8));
    EXPECT(untouched(9));

    // Replay the closed list after rewriting the CPU source.
    placed_uav(source, 9, DXGI_FORMAT_R32_UINT, 4, 1);
    memset(slice(8), 0xee, 4096);
    EXPECT(execute());
    EXPECT(high_readback(8) == 0);
    EXPECT(high_canaries(8));
    EXPECT(untouched(9));

    // A newer compatible format at the source is still the wrong publication.
    uint32_t token[kBufferWords];
    memcpy(token, D3D12XboxGetCachedReadPointer(source), sizeof token);
    placed_uav(source, 10, DXGI_FORMAT_R32_UINT, 4, 1);
    memcpy(D3D12XboxGetWritePointer(entry(table)), token, sizeof token);
    refused = counter("d16_identity_refused");
    record(table, kernel);
    EXPECT(execute());
    EXPECT(counter("d16_identity_refused") == refused + 1);
    EXPECT(untouched(9) && untouched(10));

    // Destroy and recreate the registry slot with the same entry and write count.
    cpu->Release();
    HR(device->CreateDescriptorHeap(&cpu_desc, IID_GRAPHICS_PPV_ARGS(&cpu)));
    const auto recycled = cpu->GetCPUDescriptorHandleForHeapStart();
    placed_uav(recycled, 9, DXGI_FORMAT_R32_UINT, 4, 1);
    placed_uav(recycled, 10, DXGI_FORMAT_R32_UINT, 4, 1);
    memcpy(D3D12XboxGetWritePointer(entry(table)), token, sizeof token);
    refused = counter("d16_identity_refused");
    record(table, kernel);
    EXPECT(execute());
    EXPECT(counter("d16_identity_refused") == refused + 1);
    EXPECT(untouched(9) && untouched(10));

    // CopyDescriptorsSimple reads a source the title has filled by hand.
    copy_words(12, recycled);
    device->CopyDescriptorsSimple(1, entry(table), entry(12), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    proven = counter("d16_proven");
    record(table, kernel);
    EXPECT(counter("d16_proven") == proven + 1);
    EXPECT(execute());
    EXPECT(high_readback(10) == 0);
    EXPECT(high_canaries(10));

    placed_uav(recycled, 11, DXGI_FORMAT_R32_TYPELESS, 4);
    copy_words(table, recycled);
    refused = counter("d16_view_refused");
    record(table, kernel);
    EXPECT(execute());
    EXPECT(counter("d16_view_refused") == refused + 1);
    EXPECT(untouched(11));
    cpu->Release();

    // The archived title failure had a current R32_UINT identity and no host
    // buffer, because the 24 MiB placed resource had no single backing span.
    void* paged = XMemVirtualAlloc(nullptr, 24 * M, 0x20402000, 0x23, 0x2004);
    EXPECT(paged != nullptr);
    if (!paged) return 2;
    D3D12_RESOURCE_DESC missing_desc{};
    missing_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    missing_desc.Width = 24 * M;
    missing_desc.Height = missing_desc.DepthOrArraySize = missing_desc.MipLevels = 1;
    missing_desc.SampleDesc.Count = 1;
    missing_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    missing_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* missing = nullptr;
    HR(device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)paged, &missing_desc, D3D12_RESOURCE_STATE_COMMON,
                                     nullptr, IID_GRAPHICS_PPV_ARGS(&missing)));
    D3D12_UNORDERED_ACCESS_VIEW_DESC missing_view{};
    missing_view.Format = DXGI_FORMAT_R32_UINT;
    missing_view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    missing_view.Buffer.NumElements = UINT(missing_desc.Width / 4);
    device->CreateUnorderedAccessView(missing, nullptr, &missing_view, entry(table));
    refused = counter("d16_backing_refused");
    record(table, kernel);
    EXPECT(execute());
    EXPECT(counter("d16_backing_refused") == refused + 1);
    missing->Release();
    EXPECT(VirtualFree(paged, 0, MEM_RELEASE));

    // The resource-backed entry point publishes the same 16-byte identity.
    D3D12_RESOURCE_DESC backed_desc = missing_desc;
    backed_desc.Width = 4096;
    ID3D12Resource* backed = nullptr;
    HR(device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)slice(16), &backed_desc, D3D12_RESOURCE_STATE_COMMON,
                                     nullptr, IID_GRAPHICS_PPV_ARGS(&backed)));
    D3D12_UNORDERED_ACCESS_VIEW_DESC backed_view = missing_view;
    backed_view.Buffer.FirstElement = 1;
    backed_view.Buffer.NumElements = kElements;
    device->CreateUnorderedAccessView(backed, nullptr, &backed_view, entry(13));
    copy_words(table, entry(13));
    proven = counter("d16_proven");
    record(table, kernel);
    EXPECT(counter("d16_proven") == proven + 1);
    EXPECT(execute());
    EXPECT(high_readback(16) == 0);
    EXPECT(high_canaries(16));
    backed->Release();

    // The SDK's four-component store in kernel replicates the low half into each
    // channel. Exercise a native-size copy and the nonzero element origin.
    placed_uav(entry(13), 17, DXGI_FORMAT_R16G16B16A16_UINT, 8, 1);
    copy_words(table, entry(13));
    proven = counter("d16_proven");
    record(table, kernel);
    EXPECT(execute());
    EXPECT(counter("d16_proven") == proven + 1);
    const uint16_t* rgba = reinterpret_cast<const uint16_t*>(slice(17));
    unsigned wrong_rgba = 0;
    for (UINT i = 0; i < kElements; ++i)
        for (UINT channel = 0; channel < 4; ++channel)
            wrong_rgba += rgba[(1 + i) * 4 + channel] != uint16_t(words[i]);
    EXPECT(wrong_rgba == 0);
    for (UINT channel = 0; channel < 4; ++channel)
        EXPECT(rgba[channel] == 0xeeee && rgba[(1 + kElements) * 4 + channel] == 0xeeee);
    printf("RGBA16_UINT: %u channel differences across %u copied elements\n", wrong_rgba, kElements);

    uav(0, 18, DXGI_FORMAT_R16G16B16A16_UINT, 8);
    record(0, kernel);
    lost = counter("d16_exec_lost");
    uav(0, 18, DXGI_FORMAT_R16G16B16A16_UNORM, 8);
    EXPECT(execute());
    EXPECT(counter("d16_exec_lost") == lost + 1);
    for (UINT i = 0; i < kElements * 8; ++i) EXPECT(slice(18)[i] == 0xee);

    // Exercise the overflow checks and replay the same recording after a rewrite.
    constexpr UINT first_table = 256, first_slice = 32, outputs = 32;
    for (UINT i = 0; i < outputs; ++i) {
        uav(first_table + i * 2, first_slice + i, DXGI_FORMAT_R16G16B16A16_UINT, 8);
        srv(first_table + i * 2 + 1);
    }
    const UINT last = first_table + 2 * (outputs - 1), replacement = first_slice + outputs;
    begin(kernel);
    proven = counter("d16_proven");
    for (UINT i = 0; i < outputs; ++i) dispatch(first_table + i * 2);
    EXPECT(counter("d16_proven") == proven + outputs);
    refused = counter("d16_view_refused");
    dispatch(first_table + 1);   // the table starts on an SRV instead of the UAV
    EXPECT(counter("d16_view_refused") == refused + 1);
    HR(list->Close());
    uav(last, replacement, DXGI_FORMAT_R16G16B16A16_UINT, 8);
    rewritten = counter("d16_exec_rewritten");
    if (!execute(false)) return 1;
    EXPECT(counter("d16_exec_rewritten") == rewritten + 1);
    unsigned wrong_outputs = 0;
    for (UINT i = 0; i < outputs; ++i) {
        const auto* values = reinterpret_cast<const uint16_t*>(slice(i + 1 == outputs ? replacement : first_slice + i));
        for (UINT j = 0; j < kElements * 4; ++j) wrong_outputs += values[j] != uint16_t(words[j / 4]);
    }
    EXPECT(wrong_outputs == 0);
    EXPECT(untouched(first_slice + outputs - 1));
    printf("%u distinct volatile RGBA16_UINT views: %u channel differences after a compatible rewrite\n", outputs, wrong_outputs);

    uav(last, replacement + 1, DXGI_FORMAT_R16G16B16A16_UNORM, 8);
    lost = counter("d16_exec_lost");
    memset(slice(first_slice), 0xEE, kElements * 8);
    EXPECT(execute());
    EXPECT(counter("d16_exec_lost") == lost + 1);
    EXPECT(untouched(first_slice));
    EXPECT(untouched(replacement + 1));

    // 8. (chain2, 2026-12-05) The title's OWN null typed buffer UAV at the d16 entry (pResource null: the console's null
    // descriptor, reads 0 and writes discarded, whatever format and element count the description gives). World run r1:
    // the lighting chain's counter clears 17d052f416146e19 / b232ff818848470a hold R32_UINT null views (elements 0) in
    // d16 entries they do not store to on that dispatch, and were left out. A UINT null view now proves the store (it goes
    // nowhere on both sides); a float-format null view stays refused; the same list then writes a backed R16_UINT view
    // (the device took the null stores: nothing removed, every low half there). Control: XL_D16_TITLE_NULL=0 refuses
    // all three (build.cmd: exit 3, "proven 0").
    {
        auto title_null = [&](UINT k, DXGI_FORMAT format, UINT elements) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC nv{};
            nv.Format = format;
            nv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            nv.Buffer.NumElements = elements;
            device->CreateUnorderedAccessView(nullptr, nullptr, &nv, entry(k));
        };
        title_null(40, DXGI_FORMAT_R32_UINT, 0);
        srv(41);
        title_null(42, DXGI_FORMAT_R32_UINT, kElements);
        srv(43);
        title_null(44, DXGI_FORMAT_R16_FLOAT, kElements);
        srv(45);
        uav(46, 48, DXGI_FORMAT_R16_UINT);
        srv(47);
        memset(slice(48), 0xEE, kElements * 4);
        proven = counter("d16_proven");
        begin(kernel);
        dispatch(40);
        dispatch(42);
        const uint64_t nulls_proven = counter("d16_proven") - proven;
        refused = counter("d16_view_refused");
        dispatch(44);
        const uint64_t float_refused = counter("d16_view_refused") - refused;
        dispatch(46);
        HR(list->Close());
        const bool done = execute();
        EXPECT(done);
        EXPECT(nulls_proven == 2);
        EXPECT(float_refused == 1);
        EXPECT(holds_low_halves(48));
        printf("8. the title's own null views: R32_UINT (elements 0 and %u) proven %llu, R16_FLOAT refused %llu; "
               "the list ran (%s), the backed view after them %s\n", kElements, nulls_proven, float_refused,
               done ? "fence reached" : "NOT REACHED", holds_low_halves(48) ? "holds every low half" : "WRONG");
    }

    // 9. Typed buffer atomics (translator 123, xstest_d16.hlsl typed_atomic_cs): the console kernel reads counts[15] with
    // buffer_load_format_x and changes counts with buffer_atomic_* on its typed view. (a) An R32_UINT view: proven, the
    // memory exactly as the console leaves it (slots a permutation, max, nothing past the view, the old values past it 0).
    // (b) An R16_UINT view at the same table position: left out, untouched. (c) R32_UINT when recorded, R16_UINT before
    // the execution: the list is refused, the new view untouched. Mutation (XL_TEST_D16_MUTATION): the kernel steps by 2.
    {
        ID3D12PipelineState* atomic_kernel = nullptr;
        const uint64_t before = counter("real_pipelines");
        HR(make_kernel(mutate ? D3D12_SHADER_BYTECODE{xstest_d16_atomic_mutation, sizeof xstest_d16_atomic_mutation}
                              : D3D12_SHADER_BYTECODE{xstest_d16_atomic, sizeof xstest_d16_atomic}, &atomic_kernel));
        const ULONGLONG until = GetTickCount64() + 20000;
        while (counter("real_pipelines") < before + 1 && GetTickCount64() < until) Sleep(1);
        EXPECT(counter("real_pipelines") == before + 1);
        const UINT kLimit = 30;
        auto prepare = [&](UINT n) {
            uint32_t* c = (uint32_t*)slice(n);
            memset(c, 0, kElements * 4);
            memset(c + kElements, 0xEE, 0x1000 - kElements * 4);   // past the view: must stay as it is
            c[15] = kLimit;
        };
        auto exact = [&](UINT n, UINT* wrong) {
            const uint32_t* c = (const uint32_t*)slice(n);
            uint32_t expect[kElements] = {};
            expect[15] = kLimit, expect[20] = kLimit, expect[21] = kLimit - 1, expect[22] = 0;
            bool seen[kLimit] = {};
            UINT bad = 0;
            for (UINT i = 0; i < kElements; i++) {
                if (i >= 32 && i < 32 + kLimit) {
                    if (c[i] < 1 || c[i] > kLimit || seen[c[i] - 1]) bad++;
                    else seen[c[i] - 1] = true;
                } else if (c[i] != expect[i]) bad++;
            }
            for (UINT i = kElements * 4; i < 0x1000; i++)
                if (((const unsigned char*)c)[i] != 0xEE) { bad++; break; }
            *wrong = bad;
            return !bad;
        };
        // (a)
        prepare(60);
        placed_uav(entry(50), 60, DXGI_FORMAT_R32_UINT, 4);
        srv(51);
        uint64_t proven = counter("d16_proven"), refused = counter("d16_view_refused");
        record(50, atomic_kernel);
        const bool ran = execute();
        UINT wrong = 0;
        const bool ok = exact(60, &wrong);
        EXPECT(ran);
        EXPECT(counter("d16_proven") == proven + 1);
        EXPECT(ok);
        const uint32_t* c = (const uint32_t*)slice(60);
        printf("9a. R32_UINT counter view: proven %llu, count %u, max %u, old values past the view %u, %u words wrong\n",
               counter("d16_proven") - proven, c[20], c[21], c[22], wrong);
        // (b)
        memset(slice(61), 0xEE, 0x1000);
        placed_uav(entry(52), 61, DXGI_FORMAT_R16_UINT, 2);
        srv(53);
        proven = counter("d16_proven"), refused = counter("d16_view_refused");
        record(52, atomic_kernel);
        EXPECT(execute());
        EXPECT(counter("d16_proven") == proven);
        EXPECT(counter("d16_view_refused") == refused + 1);
        EXPECT(untouched(61));
        printf("9b. R16_UINT view: left out %llu, slice %s\n", counter("d16_view_refused") - refused,
               untouched(61) ? "untouched" : "WRITTEN");
        // (c)
        prepare(62);
        memset(slice(63), 0xEE, 0x1000);
        placed_uav(entry(54), 62, DXGI_FORMAT_R32_UINT, 4);
        srv(55);
        const uint64_t lost = counter("d16_exec_lost");
        record(54, atomic_kernel);
        placed_uav(entry(54), 63, DXGI_FORMAT_R16_UINT, 2);
        EXPECT(execute());
        EXPECT(counter("d16_exec_lost") == lost + 1);
        EXPECT(untouched(63));
        printf("9c. R32_UINT recorded, R16_UINT before execution: losses %llu, slice %s\n",
               counter("d16_exec_lost") - lost, untouched(63) ? "untouched" : "WRITTEN");
        atomic_kernel->Release();
    }

    typedef void (*LogFn)();
    if (LogFn log = (LogFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsLogCounters")) log();
    kernel->Release();
    byte_kernel->Release();
    rs->Release();
    heap->Release();
    list->Release();
    allocator->Release();
    fence->Release();
    CloseHandle(event);
    queue->Release();
    blob->Release();
    device->Release();
    printf("d16: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 3 : 0;
}

// xstest --d16-race (U1 of the 2026-12-03 audit): a title thread recreates a source buffer UAV B (a CPU-only heap's
// entry) as R32_FLOAT and R32_UINT over the same bytes, as fast as it can with short pauses, while this thread copies
// B's 16 native bytes into D (a shader-visible entry), binds D's table and records the d16 kernel. The bind resolves
// D's words (one host copy of B's view); a d16 store is proven only for a UINT view. Every proven recording must find
// D's host descriptor equal to a reference R32_UINT view of those bytes: one equal to the R32_FLOAT view (or to neither)
// is a d16 store accepted on a float view. XL_TEST_COPY_STALL_US widens the window between the host copy and the carry
// (build.cmd: 20 us). Control: XL_DESCRIPTOR_CARRY_UNCHECKED=1 (the carry before U1) must accept float views (exit 3).
int d16_race_tests() {
    printf("xstest --d16-race\n");
    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    D3D12ConfigureVirtualMemoryX(&memory);
    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    ID3D12Device* device = nullptr;
    HR(D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&device)));
    ID3D12CommandAllocator* allocator = nullptr;
    HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&allocator)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12GraphicsCommandList8* list = nullptr;
    HR(device->CreateCommandListX(&ld, allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&list)));
    list->Close();
    D3D12_DESCRIPTOR_RANGE1 ranges[2] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 1}};
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p.DescriptorTable = {2, ranges};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1.NumParameters = 1;
    rd.Desc_1_1.pParameters = &p;
    ID3DBlob *blob = nullptr, *errors = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rd, &blob, &errors));
    ID3D12RootSignature* rs = nullptr;
    HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs)));
    const uint64_t ready0 = counter("real_pipelines");
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = rs;
    cd.CS = {xstest_d16_console, sizeof xstest_d16_console};
    ID3D12PipelineState* kernel = nullptr;
    HR(device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&kernel)));
    const ULONGLONG deadline = GetTickCount64() + 20000;
    while (counter("real_pipelines") < ready0 + 1 && GetTickCount64() < deadline) Sleep(1);
    EXPECT(counter("real_pipelines") == ready0 + 1);

    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* heap = nullptr;
    HR(device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&heap)));
    D3D12_DESCRIPTOR_HEAP_DESC cpu_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap* cpu = nullptr;
    HR(device->CreateDescriptorHeap(&cpu_desc, IID_GRAPHICS_PPV_ARGS(&cpu)));
    const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto entry = [&](UINT k) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)k * stride}; };
    auto gpu_entry = [&](UINT k) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)k * stride}; };
    unsigned char* out = (unsigned char*)XMemVirtualAlloc(nullptr, 2 * M, 0x20003000, 0x183, 0x22004);
    EXPECT(out != nullptr);
    if (!out) return 2;
    Sleep(300);   // the pool's heap is opened on the module's worker
    memset(out, 0, 2 * M);
    auto view = [&](D3D12_CPU_DESCRIPTOR_HANDLE dst, size_t at, DXGI_FORMAT format, UINT elements) {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = elements * 4;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = format;
        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = elements;
        uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + at);
        device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, dst);
    };
    {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kElements * 4;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Buffer.NumElements = kElements;
        v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + 0x10000);
        device->CreatePlacedRawShaderResourceViewX(&bd, &v, entry(101));
    }
    const UINT D = 100, R = 200, F = 201, R2 = 202;
    view(entry(R), 0x1000, DXGI_FORMAT_R32_UINT, kElements);
    view(entry(F), 0x1000, DXGI_FORMAT_R32_FLOAT, kElements);
    view(entry(R2), 0x1000, DXGI_FORMAT_R32_UINT, kElements);
    auto host_bytes = (uint32_t(*)(uintptr_t, void*, uint32_t))GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestHostDescriptor");
    EXPECT(host_bytes != nullptr);
    if (!host_bytes) return 2;
    unsigned char ref_uint[64], ref_float[64], ref_uint2[64], got[64];
    const uint32_t n = host_bytes(entry(R).ptr, ref_uint, sizeof ref_uint);
    host_bytes(entry(F).ptr, ref_float, sizeof ref_float);
    host_bytes(entry(R2).ptr, ref_uint2, sizeof ref_uint2);
    const bool references = n && !memcmp(ref_uint, ref_uint2, n) && memcmp(ref_uint, ref_float, n);
    printf("references: %u host bytes per view; two R32_UINT views %s, R32_UINT and R32_FLOAT %s\n", n,
           n && !memcmp(ref_uint, ref_uint2, n) ? "equal" : "DIFFER", n && memcmp(ref_uint, ref_float, n) ? "differ" : "EQUAL");
    EXPECT(references);
    if (!references) return 2;

    const auto source = cpu->GetCPUDescriptorHandleForHeapStart();
    view(source, 0x1000, DXGI_FORMAT_R32_UINT, kElements);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> writes{0};
    std::thread title([&] {
        uint32_t seed = 12345;
        auto pause = [&] {
            seed = seed * 1664525u + 1013904223u;
            const ULONGLONG until = __rdtsc() + (seed >> 24) * 200;   // 0 .. ~50,000 ticks
            while (__rdtsc() < until) YieldProcessor();
        };
        while (!stop.load(std::memory_order_relaxed)) {
            view(source, 0x1000, DXGI_FORMAT_R32_FLOAT, kElements);
            pause();
            view(source, 0x1000, DXGI_FORMAT_R32_UINT, kElements);
            pause();
            writes.fetch_add(1, std::memory_order_relaxed);
        }
    });
    constexpr UINT kBufferWords = D3D12XBOX_DESCRIPTOR_BUFFER_VIEW_SIZE_IN_DWORDS;
    const uint64_t moved0 = counter("buffer_sync_moved"), unavailable0 = counter("buffer_sync_unavailable"),
                   published0 = counter("buffer_sync_published"), reused0 = counter("buffer_sync_reused");
    uint64_t iterations = 0, accepted_uint = 0, accepted_float = 0, accepted_other = 0, refused = 0;
    const ULONGLONG end = GetTickCount64() + 3000;
    while (GetTickCount64() < end && iterations < 200000) {
        memcpy(D3D12XboxGetWritePointer(entry(D)), D3D12XboxGetCachedReadPointer(source), kBufferWords * sizeof(uint32_t));
        const uint64_t proven = counter("d16_proven");
        allocator->Reset();
        list->Reset(allocator, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {heap};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(rs);
        list->SetPipelineState(kernel);
        list->SetComputeRootDescriptorTable(0, gpu_entry(D));
        list->Dispatch(1, 1, 1);
        list->Close();
        ++iterations;
        if (counter("d16_proven") == proven) {
            ++refused;
            continue;
        }
        host_bytes(entry(D).ptr, got, n);
        if (!memcmp(got, ref_uint, n)) ++accepted_uint;
        else if (!memcmp(got, ref_float, n)) ++accepted_float;
        else ++accepted_other;
    }
    stop = true;
    title.join();
    const uint64_t moved = counter("buffer_sync_moved") - moved0;
    printf("%llu bind iterations against %llu source rewrites (FLOAT then UINT): d16 stores proven on a R32_UINT view %llu, "
           "on a R32_FLOAT view %llu, on neither %llu; refused %llu\n",
           iterations, writes.load(), accepted_uint, accepted_float, accepted_other, refused);
    printf("guest copies: published %llu, reused %llu, refused because the source moved during the copy %llu, because the "
           "publication was gone %llu\n", counter("buffer_sync_published") - published0,
           counter("buffer_sync_reused") - reused0, moved, counter("buffer_sync_unavailable") - unavailable0);
    EXPECT(accepted_uint > 0);
    EXPECT(accepted_float == 0);
    EXPECT(accepted_other == 0);
    EXPECT(moved > 0);   // the race was met: a source moved inside the window and was refused

    typedef void (*LogFn)();
    if (LogFn log = (LogFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsLogCounters")) log();
    kernel->Release();
    rs->Release();
    cpu->Release();
    heap->Release();
    list->Release();
    allocator->Release();
    blob->Release();
    device->Release();
    printf("d16-race: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 3 : 0;
}
