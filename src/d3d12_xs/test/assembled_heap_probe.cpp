// Phase 0 of the mapped placed-buffer design. Host only, run under gpurun --exclusive.
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <vector>

extern "C" {
__declspec(dllexport) extern const UINT D3D12SDKVersion = D3D12_SDK_VERSION;
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}

namespace {
using Microsoft::WRL::ComPtr;
constexpr size_t page = 65536;
constexpr size_t words_per_page = page / sizeof(UINT);
std::atomic<bool> debug_error;
ComPtr<ID3D12Device13> device;
ComPtr<IDXGIAdapter3> adapter;

struct Failure {};
void require(bool ok, const char* step) {
    if (ok && !debug_error.load()) return;
    printf("%s failed (Win32 %lu, debug error %d)\n", step, GetLastError(), debug_error.load());
    throw Failure{};
}
void check(HRESULT hr, const char* step) {
    if (FAILED(hr)) printf("%s returned %#lx\n", step, hr);
    require(SUCCEEDED(hr), step);
}
void CALLBACK message(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id,
                      LPCSTR description, void*) {
    if (severity <= D3D12_MESSAGE_SEVERITY_ERROR && !debug_error.exchange(true))
        printf("D3D12 debug error %u: %s\n", id, description);
}
double now_us() {
    LARGE_INTEGER counter, frequency;
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return counter.QuadPart * 1e6 / frequency.QuadPart;
}
uint64_t nonlocal() {
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    check(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &info), "non-local usage");
    return info.CurrentUsage;
}
size_t commit() {
    PERFORMANCE_INFORMATION info{sizeof info};
    require(GetPerformanceInfo(&info, sizeof info), "system commit");
    return info.CommitTotal * info.PageSize;
}

struct Section {
    HANDLE file = nullptr;
    UINT* cpu = nullptr;
    ComPtr<ID3D12Heap> heap;
    ComPtr<ID3D12Resource> buffer;
    ~Section() {
        buffer.Reset();
        heap.Reset();
        if (cpu) printf("canonical view unmap %d\n", UnmapViewOfFile(cpu));
        if (file) CloseHandle(file);
    }
    void create(size_t bytes) {
        file = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0, DWORD(bytes), nullptr);
        require(file != nullptr, "create section");
    }
};

// Each piece starts as part of the same reservation. Preserve the placeholders on teardown so partial setup can
// also release the full reservation. The view must outlive the D3D12 objects opened over it.
struct Views {
    char* base;
    size_t bytes;
    struct Piece { char* at; bool mapped; };
    std::vector<Piece> pieces;
    size_t used = 0;
    explicit Views(size_t size, size_t count) : base(nullptr), bytes(size) {
        pieces.reserve(count + 1);
        base = static_cast<char*>(VirtualAlloc2(nullptr, nullptr, bytes, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                               PAGE_NOACCESS, nullptr, 0));
        require(base != nullptr, "reserve placeholder");
    }
    void append(HANDLE section, size_t offset, size_t size) {
        char* at = base + used;
        if (size < bytes - used)
            require(VirtualFree(at, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), "split placeholder");
        pieces.push_back({at, false});
        used += size;
        pieces.back().mapped = MapViewOfFile3(section, nullptr, at, offset, size, MEM_REPLACE_PLACEHOLDER,
                                             PAGE_READWRITE, nullptr, 0) == at;
        require(pieces.back().mapped, "replace placeholder");
    }
    bool close() {
        if (!base) return true;
        size_t failed = 0;
        for (const auto& p : pieces)
            if (p.mapped && !UnmapViewOfFileEx(p.at, MEM_PRESERVE_PLACEHOLDER)) ++failed;
        const size_t count = pieces.size() + (used < bytes);
        if (!failed && count > 1 && !VirtualFree(base, bytes, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) ++failed;
        if (!failed && !VirtualFree(base, 0, MEM_RELEASE)) ++failed;
        printf("view teardown: %zu pieces, %zu failures\n", count, failed);
        base = nullptr;
        return !failed;
    }
    ~Views() { close(); }
};

D3D12_RESOURCE_DESC desc(size_t bytes) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}
ComPtr<ID3D12Resource> place(ID3D12Heap* heap, size_t bytes) {
    auto d = desc(bytes);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> result;
    check(device->CreatePlacedResource(heap, 0, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&result)),
          "place CROSS_ADAPTER | UAV buffer");
    return result;
}
ComPtr<ID3D12Resource> transfer(size_t bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES p{};
    p.Type = type;
    auto d = desc(bytes);
    ComPtr<ID3D12Resource> result;
    check(device->CreateCommittedResource(&p, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&result)),
          "create transfer buffer");
    return result;
}

struct Copy {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    UINT64 value = 0;
    ~Copy() { if (event) CloseHandle(event); }
    void start() {
        D3D12_COMMAND_QUEUE_DESC d{};
        d.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        check(device->CreateCommandQueue(&d, IID_PPV_ARGS(&queue)), "create copy queue");
        check(device->CreateCommandAllocator(d.Type, IID_PPV_ARGS(&allocator)), "create allocator");
        check(device->CreateCommandList(0, d.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "create list");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create fence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(event != nullptr, "create fence event");
    }
    void submit() {
        check(list->Close(), "close copy list before submission");
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        check(queue->Signal(fence.Get(), ++value), "signal copy fence");
        check(fence->SetEventOnCompletion(value, event), "arm copy fence");
        if (WaitForSingleObject(event, 2000) != WAIT_OBJECT_0 || FAILED(device->GetDeviceRemovedReason())) {
            ComPtr<ID3D12DeviceRemovedExtendedData> dred;
            if (SUCCEEDED(device.As(&dred))) {
                D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs{};
                D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
                dred->GetAutoBreadcrumbsOutput(&breadcrumbs);
                dred->GetPageFaultAllocationOutput(&fault);
                printf("copy fence failed: device %#lx, breadcrumb %p, page fault %#llx\n",
                       device->GetDeviceRemovedReason(), breadcrumbs.pHeadAutoBreadcrumbNode, fault.PageFaultVA);
            }
            std::exit(2);
        }
        check(allocator->Reset(), "reset allocator");
        check(list->Reset(allocator.Get(), nullptr), "reset list");
    }
};

size_t differences(ID3D12Resource* readback, const std::vector<UINT>& expected) {
    D3D12_RANGE read{0, expected.size() * sizeof(UINT)}, empty{};
    void* mapped = nullptr;
    check(readback->Map(0, &read, &mapped), "map readback");
    const auto* actual = static_cast<const UINT*>(mapped);
    size_t wrong = 0;
    for (size_t i = 0; i < expected.size(); ++i) wrong += actual[i] != expected[i];
    readback->Unmap(0, &empty);
    return wrong;
}

void timing(size_t count) {
    constexpr size_t bytes = 384 * page;
    Section section;
    section.create(bytes);
    Views views(bytes, count);
    for (size_t offset = 0; offset < bytes; offset += bytes / count) views.append(section.file, offset, bytes / count);
    const auto before = nonlocal();
    ComPtr<ID3D12Heap> heap;
    const double start = now_us();
    HRESULT hr = device->OpenExistingHeapFromAddress1(views.base, bytes, IID_PPV_ARGS(&heap));
    const double open = now_us() - start;
    printf("timing: %zu views, 24 MiB, open %#lx in %.1f us (%.1f us/MiB)\n", count, hr, open, open / 24);
    check(hr, "timing Address1");
    const auto opened = nonlocal();
    const double close_start = now_us();
    heap.Reset();
    const double close = now_us() - close_start;
    const auto closed = nonlocal();
    printf("timing: %zu views, close %.1f us (%.1f us/MiB), non-local open/closed delta %lld/%lld bytes\n",
           count, close, close / 24, int64_t(opened) - int64_t(before), int64_t(closed) - int64_t(before));
    require(views.close(), "unmap timed views after heap close");
}

void probe() {
    Section homes[2];
    for (UINT i = 0; i < 2; ++i) {
        auto& home = homes[i];
        home.create(4 * page);
        home.cpu = static_cast<UINT*>(MapViewOfFile(home.file, FILE_MAP_WRITE, 0, 0, 4 * page));
        require(home.cpu != nullptr, "map canonical view");
        for (UINT j = 0; j < 4 * words_per_page; ++j) home.cpu[j] = ((i + 1) << 24) | j;
        if (i == 0) {
            check(device->OpenExistingHeapFromAddress1(home.cpu, 4 * page, IID_PPV_ARGS(&home.heap)),
                  "Address1 single-view control");
        } else {
            check(device->OpenExistingHeapFromAddress(home.cpu, IID_PPV_ARGS(&home.heap)), "Address whole-view heap");
        }
        home.buffer = place(home.heap.Get(), 4 * page);
        printf("canonical %u: heap size %llu bytes\n", i, home.heap->GetDesc().SizeInBytes);
    }
    struct Run { UINT home, first, pages; };
    const std::array<Run, 5> layout{{{0, 3, 1}, {1, 0, 2}, {0, 1, 1}, {0, 3, 1}, {1, 3, 1}}};
    constexpr size_t bytes = 6 * page;
    auto readback = transfer(8 * page, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    auto read = [&](bool swap) {
        Views views(bytes, layout.size());
        auto order = layout;
        if (swap) std::swap(order[3], order[4]);
        for (auto r : order) views.append(homes[r.home].file, r.first * page, r.pages * page);
        const auto before = nonlocal();
        ComPtr<ID3D12Heap> heap;
        const HRESULT hr = device->OpenExistingHeapFromAddress1(views.base, bytes, IID_PPV_ARGS(&heap));
        printf("%s Address1: %#lx\n", swap ? "swapped" : "assembled", hr);
        check(hr, "open 6-page assembled heap");
        auto buffer = place(heap.Get(), bytes);
        printf("assembled non-local delta %lld bytes\n", int64_t(nonlocal()) - int64_t(before));

        // Build the reference from the canonical views, independently of the actual mapping order.
        auto expected = [&] {
            std::vector<UINT> words;
            for (auto r : layout) {
                const UINT* first = homes[r.home].cpu + r.first * words_per_page;
                words.insert(words.end(), first, first + r.pages * words_per_page);
            }
            return words;
        };
        Copy copy;
        copy.start();
        auto compare = [&](const char* label) {
            copy.list->CopyBufferRegion(readback.Get(), 0, buffer.Get(), 0, bytes);
            copy.submit();
            const auto want = expected();
            const size_t wrong = differences(readback.Get(), want);
            printf("%s: %zu differences / %zu words\n", label, wrong, want.size());
            return wrong;
        };
        if (swap) {
            require(compare("swapped views control") == 2 * words_per_page, "reject swapped views");
        } else {
            require(compare("full CPU pattern") == 0, "check full CPU pattern");
            for (size_t i = 0; i < 2; ++i)
                for (size_t j = 0; j < 4 * words_per_page; ++j) homes[i].cpu[j] ^= 0x11220000u;
            require(compare("CPU writes after open") == 0, "check CPU writes after open");
            auto upload = transfer(8, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            const D3D12_RANGE empty{};
            void* mapped = nullptr;
            check(upload->Map(0, &empty, &mapped), "map GPU stamp input");
            constexpr UINT stamp[] = {0x0BADCAFE, 0x1234ABCD};
            static_cast<UINT*>(mapped)[0] = stamp[0];
            static_cast<UINT*>(mapped)[1] = stamp[1];
            upload->Unmap(0, nullptr);
            copy.list->CopyBufferRegion(buffer.Get(), page - sizeof(UINT), upload.Get(), 0, sizeof stamp);
            copy.submit();
            require(homes[0].cpu[4 * words_per_page - 1] == stamp[0] && homes[1].cpu[0] == stamp[1] &&
                    reinterpret_cast<const UINT*>(views.base)[5 * words_per_page - 1] == stamp[0],
                    "GPU cross-view stamp in CPU canonical and duplicate views");
            for (size_t i = 0; i < 2; ++i)
                copy.list->CopyBufferRegion(readback.Get(), i * 4 * page, homes[i].buffer.Get(), 0, 4 * page);
            copy.submit();
            std::vector<UINT> canonical;
            for (const auto& home : homes) canonical.insert(canonical.end(), home.cpu, home.cpu + 4 * words_per_page);
            const size_t wrong = differences(readback.Get(), canonical);
            printf("GPU stamp through canonical heaps: %zu differences / %zu words\n", wrong, canonical.size());
            require(wrong == 0, "check canonical GPU heaps");
        }
        buffer.Reset();
        heap.Reset();
        require(views.close(), "unmap assembled views after heap close");
    };
    read(false);
    read(true);
    timing(2);
    timing(384);
}
}  // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    int result = 1;
    try {
        ComPtr<ID3D12Debug> debug;
        check(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)), "get debug layer");
        debug->EnableDebugLayer();
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
        check(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)), "get DRED");
        dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        ComPtr<IDXGIFactory6> factory;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "create DXGI factory");
        check(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)),
              "get high-performance adapter");
        DXGI_ADAPTER_DESC desc{};
        check(adapter->GetDesc(&desc), "get adapter description");
        printf("P2 on %ls with debug and DRED, system commit before %zu bytes\n", desc.Description, commit());
        check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&device)), "create Device13");
        ComPtr<ID3D12InfoQueue1> info;
        check(device.As(&info), "get debug info queue");
        DWORD cookie;
        check(info->RegisterMessageCallback(message, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS, nullptr, &cookie),
              "register debug callback");
        probe();
        check(info->UnregisterMessageCallback(cookie), "unregister debug callback");
        result = 0;
    } catch (const Failure&) {
        if (device) printf("device reason %#lx\n", device->GetDeviceRemovedReason());
    }
    device.Reset();
    adapter.Reset();
    PERFORMANCE_INFORMATION info{sizeof info};
    if (GetPerformanceInfo(&info, sizeof info)) printf("system commit after teardown %zu bytes\n", info.CommitTotal * info.PageSize);
    printf("P2 %s\n", result ? "FAIL" : "PASS");
    return result;
}
