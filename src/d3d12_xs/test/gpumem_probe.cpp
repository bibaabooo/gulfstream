// gpumem_probe: M7 of docs\unified-memory-design.md, measured before the graphics module pins the title's pools.
// Host only (no title, no layer modules). Questions:
//   1. Does a buffer over a heap opened over a page-file SECTION (how xmem backs the title's SHARED_* pools) accept
//      ALLOW_UNORDERED_ACCESS, and does a compute shader write through it so that the CPU's view sees the bytes?
//   2. How fast does the GPU read (SRV) and write (UAV) through such a buffer, against a committed default-heap
//      buffer (video memory) and a GPU upload heap (video memory the CPU maps)?
//   3. Does it matter whether the CPU's view of the section is cached or write-combined (the title's two pools)?
//      For the CPU (write and read speed through the view) and for the GPU.
//   4. Small constant reads (the pattern of many small draws: 256 bytes of root constants each): per dispatch.
// Prints a table; exit code 0 if question 1 holds.
#define NOMINMAX
#include <windows.h>
#include <psapi.h>

#include <d3d12.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "gpumem_read.h"
#include "gpumem_write.h"
#include "gpumem_small.h"

static ID3D12Device10* device;
static ID3D12CommandQueue* queue;
static ID3D12CommandAllocator* allocator;
static ID3D12GraphicsCommandList* list;
static ID3D12Fence* fence;
static UINT64 fence_value;
static ID3D12QueryHeap* queries;
static ID3D12Resource* query_readback;
static ID3D12RootSignature* root;
static ID3D12PipelineState *read_pso, *write_pso, *small_pso;
static UINT64 ticks_per_second;
static const UINT64 kBytes = 256ull << 20;

static void run() {
    list->Close();
    ID3D12CommandList* lists[1] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, ++fence_value);
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(fence_value, event);
    WaitForSingleObject(event, 20000);
    CloseHandle(event);
    allocator->Reset();
    list->Reset(allocator, nullptr);
}

static ID3D12PipelineState* pso(const void* code, size_t size) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.CS = {code, size};
    ID3D12PipelineState* p = nullptr;
    device->CreateComputePipelineState(&d, IID_PPV_ARGS(&p));
    return p;
}

static D3D12_RESOURCE_DESC buffer_desc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

// GPU time of `reps` dispatches of `pipeline` reading `src` and writing `dst`, best of 5 rounds, in seconds per rep.
static double gpu_time(ID3D12PipelineState* pipeline, ID3D12Resource* src, ID3D12Resource* dst, UINT groups, UINT passes,
                       UINT reps, ID3D12Resource* cbv = nullptr, UINT64 cbv_step = 0) {
    double best = 1e9;
    for (int round = 0; round < 5; round++) {
        list->SetComputeRootSignature(root);
        list->SetPipelineState(pipeline);
        list->SetComputeRootShaderResourceView(0, src->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(1, dst->GetGPUVirtualAddress());
        list->SetComputeRootConstantBufferView(2, (cbv ? cbv : src)->GetGPUVirtualAddress());
        UINT args[4] = {(UINT)(kBytes / 4), passes, 0x5eed0000u + round, 0};
        list->SetComputeRoot32BitConstants(3, 4, args, 0);
        list->EndQuery(queries, D3D12_QUERY_TYPE_TIMESTAMP, 0);
        for (UINT r = 0; r < reps; r++) {
            if (cbv) {
                list->SetComputeRootConstantBufferView(2, cbv->GetGPUVirtualAddress() + (r * cbv_step) % (kBytes - 4096));
            }
            list->Dispatch(groups, 1, 1);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = dst;
            list->ResourceBarrier(1, &b);
        }
        list->EndQuery(queries, D3D12_QUERY_TYPE_TIMESTAMP, 1);
        list->ResolveQueryData(queries, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, query_readback, 0);
        run();
        UINT64* t = nullptr;
        query_readback->Map(0, nullptr, (void**)&t);
        double seconds = double(t[1] - t[0]) / ticks_per_second / reps;
        query_readback->Unmap(0, nullptr);
        best = std::min(best, seconds);
    }
    return best;
}

static double now() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return double(c.QuadPart) / f.QuadPart;
}

struct Candidate {
    const char* name;
    ID3D12Resource* buffer = nullptr;
    unsigned* cpu = nullptr;   // the CPU's view (sections, upload heap), else null
};

// D30/P1: only the view passed to D3D12 should be locked. Keep every heap and
// placed buffer alive until the peak count, then release before unmapping.
static int probe_runs(IDXGIAdapter1* adapter, bool whole_group) {
    constexpr UINT64 page = 65536;
    constexpr UINT64 group_size = 256ull << 20;
    constexpr unsigned count = 8192;
    struct Run {
        HANDLE section = nullptr;
        void* view = nullptr;
        ID3D12Heap* heap = nullptr;
        ID3D12Resource* buffer = nullptr;
    };
    auto is_locked = [](void* address) {
        PSAPI_WORKING_SET_EX_INFORMATION info{};
        info.VirtualAddress = address;
        return K32QueryWorkingSetEx(GetCurrentProcess(), &info, sizeof info)
            && info.VirtualAttributes.Valid && info.VirtualAttributes.Locked;
    };
    auto close = [](Run& run) {
        if (run.buffer) run.buffer->Release();
        if (run.heap) run.heap->Release();
        if (run.view) UnmapViewOfFile(run.view);
        if (run.section) CloseHandle(run.section);
    };
    Run group;
    IDXGIAdapter3* budget_adapter = nullptr;
    adapter->QueryInterface(IID_PPV_ARGS(&budget_adapter));
    auto nonlocal_usage = [budget_adapter] {
        DXGI_QUERY_VIDEO_MEMORY_INFO usage{};
        if (budget_adapter) budget_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &usage);
        return usage.CurrentUsage;
    };
    const UINT64 nonlocal_before = nonlocal_usage();
    group.section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
        PAGE_READWRITE | SEC_RESERVE, 0, DWORD(group_size), nullptr);
    if (group.section) group.view = MapViewOfFile(group.section, FILE_MAP_WRITE, 0, 0, group_size);
    auto* base = static_cast<char*>(group.view);
    std::vector<Run> runs(whole_group ? 1 : count);
    std::vector<double> open_us, close_us;
    open_us.reserve(runs.size());
    close_us.reserve(runs.size());
    HRESULT hr = E_FAIL;
    bool locked = false, alias_exact = false;
    if (base && VirtualAlloc(base, whole_group ? group_size : 2 * page, MEM_COMMIT, PAGE_READWRITE)) {
        volatile char* untouched = base + page;
        *untouched = 11;
        for (unsigned i = 0; i < runs.size(); ++i) {
            Run& run = runs[i];
            // 4095 distinct runs per section, leaving one independently queried page in the first.
            if (i == 4095 || i == 8191) {
                run.section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                    PAGE_READWRITE | SEC_RESERVE, 0, DWORD(group_size), nullptr);
                if (!run.section) break;
            }
            HANDLE section = i < 4095 ? group.section : runs[i < 8191 ? 4095 : 8191].section;
            const DWORD offset = DWORD((i < 4095 ? (i ? i + 1 : 0) : i < 8191 ? i - 4095 : 0) * page);
            const UINT64 bytes = whole_group ? group_size : page;
            double begin = now();
            run.view = whole_group ? base : MapViewOfFile(section, FILE_MAP_WRITE, 0, offset, bytes);
            if (!run.view) break;
            if (!whole_group && !VirtualAlloc(run.view, bytes, MEM_COMMIT, PAGE_READWRITE)) break;
            hr = device->OpenExistingHeapFromAddress(run.view, IID_PPV_ARGS(&run.heap));
            if (FAILED(hr)) break;
            auto desc = buffer_desc(bytes, D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER |
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            hr = device->CreatePlacedResource(run.heap, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(&run.buffer));
            if (FAILED(hr)) break;
            open_us.push_back((now() - begin) * 1e6);
            if (i == 0) {
                *static_cast<volatile char*>(run.view) = 73;
                alias_exact = *static_cast<volatile char*>(group.view) == 73;
                locked = is_locked(const_cast<char*>(untouched));
            }
        }
    }
    const UINT64 nonlocal_peak = nonlocal_usage();
    for (auto it = runs.rbegin(); it != runs.rend(); ++it) {
        const double begin = now();
        if (whole_group) it->view = nullptr; // The group owns this view.
        close(*it);
        close_us.push_back((now() - begin) * 1e6);
    }
    close(group);
    if (budget_adapter) budget_adapter->Release();
    auto percentile = [](std::vector<double>& samples, size_t p) {
        if (samples.empty()) return 0.0;
        std::sort(samples.begin(), samples.end());
        return samples[(samples.size() - 1) * p / 100];
    };
    const double open_p99 = percentile(open_us, 99);
    printf("P1 %s: %zu/%zu live, untouched page locked %d, alias exact %d, HRESULT %#lx, removed %#lx\n"
           "open p50/p99 %.1f/%.1f us, close p50/p99 %.1f/%.1f us; process non-local usage %.1f -> %.1f MiB\n",
        whole_group ? "group" : "run", open_us.size(), runs.size(), locked, alias_exact, hr,
        device->GetDeviceRemovedReason(), percentile(open_us, 50), open_p99,
        percentile(close_us, 50), percentile(close_us, 99), nonlocal_before / 1048576.0, nonlocal_peak / 1048576.0);
    return open_us.size() == runs.size() && locked == whole_group && alias_exact
        && SUCCEEDED(device->GetDeviceRemovedReason()) && (whole_group || open_p99 <= 2000) ? 0 : 1;
}

int main() {
    if (__argc >= 2 && !strcmp(__argv[1], "run")) {
        ID3D12DeviceRemovedExtendedDataSettings* dred = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->Release();
        }
    }
    IDXGIFactory6* factory = nullptr;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    IDXGIAdapter1* adapter = nullptr;
    factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&device)))) {
        printf("no device\n");
        return 2;
    }
    printf("gpumem_probe on \"%ls\", buffers of %llu MiB\n", ad.Description, kBytes >> 20);
    if (__argc >= 2 && !strcmp(__argv[1], "run")) {
        char pin[16]{};
        GetEnvironmentVariableA("XL_PAGED_PIN", pin, sizeof pin);
        const int result = probe_runs(adapter, !strcmp(pin, "group"));
        device->Release();
        adapter->Release();
        factory->Release();
        return result;
    }
    // gpumem_probe leak <n> <mode>: n sections of 256 MiB opened as heaps (mode 1: + a placed buffer, 2: + the buffer
    // used by a copy), everything released in order (mode 3: the section handle closed BEFORE the heap), then exit:
    // the system's commit before and after the process shows whether anything outlives it.
    // gpumem_probe check <pid> <n>: how many of the named sections of that (ended) leak run still exist.
    if (__argc >= 4 && !strcmp(__argv[1], "check")) {
        int alive = 0;
        for (int i = 0; i < atoi(__argv[3]); i++) {
            wchar_t name[64];
            swprintf_s(name, L"Local\\xlgpumem%hs_%d", __argv[2], i);
            HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
            if (h) {
                alive++;
                CloseHandle(h);
            }
        }
        printf("sections of process %s still alive after it ended: %d of %s\n", __argv[2], alive, __argv[3]);
        return 0;
    }
    if (__argc >= 3 && !strcmp(__argv[1], "leak")) {
        const int n = atoi(__argv[2]), mode = __argc >= 4 ? atoi(__argv[3]) : 1;
        // Modes 0, 1, 3, 4 open from the file mapping and LEAK n x 256 MiB of system commit until a reboot.
        if ((mode == 0 || mode == 1 || mode == 3 || mode == 4) && !(__argc >= 5 && !strcmp(__argv[4], "--leak-commit-until-reboot"))) {
            printf("mode %d leaks %d x 256 MiB of system commit until a reboot: add --leak-commit-until-reboot\n", mode, n);
            return 2;
        }
        for (int i = 0; i < n; i++) {
            wchar_t name[64];
            swprintf_s(name, L"Local\\xlgpumem%lu_%d", GetCurrentProcessId(), i);   // named: "check" finds it after we end
            HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0, (DWORD)kBytes, name);
            void* view = MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, kBytes);
            memset(view, 1, 4096);
            ID3D12Heap* heap = nullptr;
            void* plain = nullptr;
            if (mode == 5) {   // a heap over plain VirtualAlloc memory
                plain = VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                device->OpenExistingHeapFromAddress(plain, IID_PPV_ARGS(&heap));
            } else if (mode == 6 || mode == 7) {   // a heap over the section's view, by address
                device->OpenExistingHeapFromAddress(view, IID_PPV_ARGS(&heap));
                if (mode == 7 && i == 0) {   // can the CPU's view still be protected (the title does that in its pools)?
                    DWORD old = 0;
                    BOOL p1 = VirtualProtect((char*)view + (1 << 20), 65536, PAGE_READONLY, &old);
                    DWORD e1 = GetLastError();
                    BOOL p2 = VirtualProtect((char*)view + (1 << 20), 65536, PAGE_READWRITE, &old);
                    printf("heap from the view's address %s; VirtualProtect of 64 KiB of the view: %s (%lu), back: %s\n",
                           heap ? "made" : "NOT made", p1 ? "works" : "refused", p1 ? 0 : e1, p2 ? "works" : "refused");
                }
            } else if (mode >= 0) {
                device->OpenExistingHeapFromFileMapping(section, IID_PPV_ARGS(&heap));
            }
            ID3D12Resource* b = nullptr;
            if (heap && mode >= 1 && mode != 4) {
                D3D12_RESOURCE_DESC d = buffer_desc(kBytes, D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                device->CreatePlacedResource(heap, 0, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b));
            }
            if (mode == 3) {
                UnmapViewOfFile(view);
                CloseHandle(section);
            }
            if (b) {
                b->Release();
            }
            if (heap) {
                heap->Release();
            }
            if (mode != 3) {
                UnmapViewOfFile(view);
                CloseHandle(section);
            }
            if (plain) {
                VirtualFree(plain, 0, MEM_RELEASE);
            }
        }
        if (mode == 4) {   // the device too (every reference): does its end let the sections go?
            ULONG left = device->Release();
            printf("device released, %lu references left\n", left);
        }
        printf("leak test: %d sections of %llu MiB opened as heaps (mode %d) and released; pid %lu\n", n, kBytes >> 20, mode,
               GetCurrentProcessId());
        return 0;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    queue->GetTimestampFrequency(&ticks_per_second);
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list));
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
    device->CreateQueryHeap(&qh, IID_PPV_ARGS(&queries));
    D3D12_HEAP_PROPERTIES readback_heap{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rb = buffer_desc(4096, D3D12_RESOURCE_FLAG_NONE);
    device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &rb, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                    IID_PPV_ARGS(&query_readback));
    D3D12_ROOT_PARAMETER p[4]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[3].Constants = {1, 0, 4};
    D3D12_ROOT_SIGNATURE_DESC rs{4, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob *blob = nullptr, *errors = nullptr;
    D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    read_pso = pso(gpumem_read, sizeof gpumem_read);
    write_pso = pso(gpumem_write, sizeof gpumem_write);
    small_pso = pso(gpumem_small, sizeof gpumem_small);
    if (!read_pso || !write_pso || !small_pso) {
        printf("pipelines not made\n");
        return 2;
    }

    std::vector<Candidate> c;
    // 1. Sections, as xmem backs SHARED_CACHED (view PAGE_READWRITE) and SHARED_WC (view PAGE_READWRITE |
    //    PAGE_WRITECOMBINE) pools.
    bool question1 = true;
    const D3D12_RESOURCE_FLAGS shared_flags =
        D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for (int wc = 0; wc < 2; wc++) {
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0, (DWORD)kBytes, nullptr);
        void* view = MapViewOfFile3(section, GetCurrentProcess(), nullptr, 0, kBytes, 0,
                                    wc ? (PAGE_READWRITE | PAGE_WRITECOMBINE) : PAGE_READWRITE, nullptr, 0);
        if (!view) {
            printf("section view %s: refused (%lu)\n", wc ? "write-combined" : "cached", GetLastError());
            continue;
        }
        double t0 = now();
        ID3D12Heap* heap = nullptr;
        // From the view's address: a heap from the file mapping leaks the section's commit past the process (see leak).
        HRESULT hr = device->OpenExistingHeapFromAddress(view, IID_PPV_ARGS(&heap));
        double open_ms = (now() - t0) * 1e3;
        ID3D12Resource* buffer = nullptr;
        D3D12_RESOURCE_DESC d = buffer_desc(kBytes, shared_flags);
        HRESULT hr2 = heap ? device->CreatePlacedResource(heap, 0, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer))
                           : E_FAIL;
        printf("1. section %s: OpenExistingHeapFromAddress of its view %#lx (%.1f ms for %llu MiB), buffer with "
               "ALLOW_UNORDERED_ACCESS | ALLOW_CROSS_ADAPTER placed over it: %#lx\n",
               wc ? "with a write-combined view" : "with a cached view", hr, open_ms, kBytes >> 20, hr2);
        if (!buffer) {
            question1 = false;
            continue;
        }
        c.push_back({wc ? "section, write-combined view (SHARED_WC)" : "section, cached view (SHARED_CACHED)", buffer, (unsigned*)view});
    }
    // 2. Video memory: a committed default buffer, and a GPU upload heap.
    {
        D3D12_HEAP_PROPERTIES h{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = buffer_desc(kBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ID3D12Resource* b = nullptr;
        device->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b));
        if (b) {
            c.push_back({"committed default heap (video memory)", b, nullptr});
        }
        D3D12_HEAP_PROPERTIES g{(D3D12_HEAP_TYPE)5 /* GPU_UPLOAD */};
        ID3D12Resource* u = nullptr;
        HRESULT hr = device->CreateCommittedResource(&g, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&u));
        void* mapped = nullptr;
        if (u && SUCCEEDED(u->Map(0, nullptr, &mapped))) {
            c.push_back({"GPU upload heap (video memory the CPU maps)", u, (unsigned*)mapped});
        } else {
            printf("GPU upload heap: %#lx\n", hr);
        }
    }
    // 3. System memory the host's own ways: custom heaps in L0 (write-back, write-combined), a heap opened over plain
    //    VirtualAlloc memory.
    for (int wc = 0; wc < 2; wc++) {
        D3D12_HEAP_PROPERTIES h{D3D12_HEAP_TYPE_CUSTOM, wc ? D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE : D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                                D3D12_MEMORY_POOL_L0, 0, 0};
        D3D12_RESOURCE_DESC d = buffer_desc(kBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ID3D12Resource* b = nullptr;
        HRESULT hr = device->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b));
        void* mapped = nullptr;
        if (b && SUCCEEDED(b->Map(0, nullptr, &mapped))) {
            c.push_back({wc ? "custom heap L0, write-combined (system RAM)" : "custom heap L0, write-back (system RAM)", b, (unsigned*)mapped});
        } else {
            printf("custom heap L0 %s: %#lx\n", wc ? "write-combined" : "write-back", hr);
        }
    }
    {
        void* memory = VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        ID3D12Heap* heap = nullptr;
        HRESULT hr = device->OpenExistingHeapFromAddress(memory, IID_PPV_ARGS(&heap));
        ID3D12Resource* b = nullptr;
        D3D12_RESOURCE_DESC d = buffer_desc(kBytes, shared_flags);
        if (heap) {
            hr = device->CreatePlacedResource(heap, 0, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b));
        }
        if (b) {
            c.push_back({"heap over VirtualAlloc memory (from address)", b, (unsigned*)memory});
        } else {
            printf("heap over VirtualAlloc memory: %#lx\n", hr);
        }
    }
    ID3D12Resource* sink = nullptr;
    {
        D3D12_HEAP_PROPERTIES h{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = buffer_desc(1 << 20, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        device->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&sink));
    }

    ID3D12Resource* vram_source = c.size() > 2 ? c[2].buffer : nullptr;   // the committed default buffer
    printf("\n%-46s %10s %10s %10s %10s %12s %10s %10s\n", "where the buffer lies", "GPU read", "GPU write", "CPU write",
           "CPU read", "small reads", "GPU wrote?", "copy in");
    printf("%-46s %10s %10s %10s %10s %12s %10s %10s\n", "", "GiB/s", "GiB/s", "GiB/s", "GiB/s", "us/dispatch", "CPU sees",
           "GiB/s");
    for (Candidate& k : c) {
        // CPU first (fills the buffer for the GPU's reads).
        double cpu_write = 0, cpu_read = 0;
        if (k.cpu) {
            double t = now();
            for (int r = 0; r < 3; r++) {
                memset(k.cpu, 0x11 + r, kBytes);
            }
            cpu_write = 3.0 * kBytes / (now() - t) / (1ull << 30);
            const UINT64 read_bytes = std::min<UINT64>(kBytes, 64ull << 20);   // write-combined reads are slow
            t = now();
            volatile unsigned long long sum = 0;
            const unsigned long long* q = (const unsigned long long*)k.cpu;
            unsigned long long s = 0;
            for (UINT64 i = 0; i < read_bytes / 8; i += 1) {
                s += q[i];
            }
            sum = s;
            cpu_read = double(read_bytes) / (now() - t) / (1ull << 30);
        }
        const UINT groups = 4096, passes = 16;   // 4096 x 256 threads x 16 bytes x 16 passes = 256 MiB
        double read_s = gpu_time(read_pso, k.buffer, sink, groups, passes, 4);
        double write_s = gpu_time(write_pso, sink, k.buffer, groups, passes, 4);
        double small_s = gpu_time(small_pso, k.buffer, sink, 1, 1, 2000, k.buffer, 4096 + 256);
        // Did the GPU's last writes arrive where the CPU looks? (stamp of round 4)
        const char* seen = "-";
        if (k.cpu) {
            const unsigned stamp = 0x5eed0004u;
            bool ok = true;
            for (UINT64 at = 0; at < kBytes && ok; at += 4093 * 16) {
                ok = k.cpu[at / 4] == (stamp ^ (unsigned)at);
            }
            seen = ok ? "yes" : "NO";
            question1 &= ok || k.cpu == nullptr;
        }
        // The copy engine of the direct queue writing it (video memory -> here), 64 MiB.
        double copy_best = 1e9;
        for (int round = 0; round < 3 && vram_source && vram_source != k.buffer; round++) {
            list->EndQuery(queries, D3D12_QUERY_TYPE_TIMESTAMP, 0);
            list->CopyBufferRegion(k.buffer, 0, vram_source, 0, 64ull << 20);
            list->EndQuery(queries, D3D12_QUERY_TYPE_TIMESTAMP, 1);
            list->ResolveQueryData(queries, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, query_readback, 0);
            run();
            UINT64* t = nullptr;
            query_readback->Map(0, nullptr, (void**)&t);
            copy_best = std::min(copy_best, double(t[1] - t[0]) / ticks_per_second);
            query_readback->Unmap(0, nullptr);
        }
        printf("%-46s %10.1f %10.2f %10.1f %10.2f %12.2f %10s %10.1f\n", k.name, kBytes / read_s / (1ull << 30),
               kBytes / write_s / (1ull << 30), cpu_write, cpu_read, small_s * 1e6, seen,
               (64ull << 20) / copy_best / (1ull << 30));
    }
    printf("\ndevice removed reason at the end: %#lx\n", device->GetDeviceRemovedReason());
    return question1 && SUCCEEDED(device->GetDeviceRemovedReason()) ? 0 : 1;
}
