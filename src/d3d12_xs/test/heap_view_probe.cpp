// heap_view_probe: what made the host's OpenExistingHeapFromAddress hang on 2026-12-04 (site4; audit S3c,
// xl-scratch\claude-site4\AUDIT-fable.md). There, with 32 views of three 2 MiB chunk sections still open behind a held
// queue, opening one more view of one of them did not return. The raw directory avoids that by design (one host heap
// per chunk, xs_raw_window.cpp small_chunk); this probe isolates the cause, host D3D12 only (no layer, no title):
//   case "one":      k views (MapViewOfFile) of ONE 2 MiB page-file section, each opened as a host heap with a placed
//                    buffer, then one view more;
//   case "distinct": k views of k DISTINCT sections, then one more section;
// each without and with a HELD queue (a GPU Wait on a fence the probe signals at the end) that has a copy out of every
// open buffer in flight, k = 2, 4, 8, 16, 32, 64. Every host call that opens a heap runs on a worker thread with a
// 10 s bound: a call that does not return is reported ("HANG") and the process ends at once (exit 3), so the scaling
// stops at the first hang. Run it alone: gpurun --exclusive --max-seconds 120 (CONTRIBUTING.md: a hang must meet no other
// job). Sections are page-file backed and opened by ADDRESS only (never OpenExistingHeapFromFileMapping, CONTRIBUTING.md).
#define NOMINMAX
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>

#include <cstdio>
#include <cstring>
#include <vector>

static ID3D12Device3* device;
static const SIZE_T kChunk = 2u << 20;

struct View {
    HANDLE section;     // owned when `own`
    bool own;
    void* cpu;
    ID3D12Heap* heap;
    ID3D12Resource* buffer;
};

// OpenExistingHeapFromAddress on a worker with a bound: a call that hangs ends the probe (exit 3) with its case named.
static ID3D12Heap* open_bounded(void* cpu, const char* what, unsigned k, unsigned i) {
    struct Job {
        void* cpu;
        ID3D12Heap* heap;
        HRESULT hr;
    } job{cpu, nullptr, E_FAIL};
    HANDLE t = CreateThread(nullptr, 0, [](void* p) -> DWORD {
        auto* j = static_cast<Job*>(p);
        j->hr = device->OpenExistingHeapFromAddress(j->cpu, IID_PPV_ARGS(&j->heap));
        return 0;
    }, &job, 0, nullptr);
    const ULONGLONG from = GetTickCount64();
    if (WaitForSingleObject(t, 10000) != WAIT_OBJECT_0) {
        printf("heap_view_probe: HANG: OpenExistingHeapFromAddress did not return in 10 s (%s, k %u, view %u)\n", what, k, i);
        fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 3);
    }
    CloseHandle(t);
    const ULONGLONG ms = GetTickCount64() - from;
    if (ms > 500) printf("  slow: %s k %u view %u took %llu ms\n", what, k, i, ms);
    if (FAILED(job.hr)) printf("  OpenExistingHeapFromAddress failed %#lx (%s, k %u, view %u)\n", (unsigned long)job.hr, what, k, i);
    return job.heap;
}

static bool open_view(View& v, const char* what, unsigned k, unsigned i) {
    v.cpu = MapViewOfFile(v.section, FILE_MAP_ALL_ACCESS, 0, 0, kChunk);
    if (!v.cpu) return false;
    memset(v.cpu, (int)(i & 0xff), 4096);
    v.heap = open_bounded(v.cpu, what, k, i);
    if (!v.heap) return false;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = kChunk;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return SUCCEEDED(device->CreatePlacedResource(v.heap, 0, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&v.buffer)));
}

static void close_view(View& v) {
    if (v.buffer) v.buffer->Release();
    if (v.heap) v.heap->Release();
    if (v.cpu) UnmapViewOfFile(v.cpu);
    if (v.own && v.section) CloseHandle(v.section);
    v = {};
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    IDXGIFactory6* factory = nullptr;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    IDXGIAdapter1* adapter = nullptr;
    if (!factory || FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))))
        return 2;
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&device)))) {
        printf("heap_view_probe: no device\n");
        return 2;
    }
    printf("heap_view_probe on \"%ls\"\n", ad.Description);
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Fence *hold = nullptr, *done = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list))))
        return 2;
    list->Close();
    // The destination of the held copies: one default buffer, 4 KiB per view.
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC dd{};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    dd.Width = 4096 * 128;
    dd.Height = dd.DepthOrArraySize = dd.MipLevels = 1;
    dd.SampleDesc.Count = 1;
    dd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* dst = nullptr;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&dst))))
        return 2;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 hold_value = 0, done_value = 0;
    const unsigned ks[] = {2, 4, 8, 16, 32, 64};
    for (int one = 0; one < 2; ++one) {
        for (int held = 0; held < 2; ++held) {
            for (unsigned k : ks) {
                char what[64];
                sprintf_s(what, "%s, %s", one ? "views of one section" : "distinct sections", held ? "held queue" : "idle queue");
                std::vector<View> views(k + 1);
                HANDLE shared = one ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)kChunk, nullptr) : nullptr;
                if (held) queue->Wait(hold, ++hold_value);
                bool ok = true;
                const ULONGLONG from = GetTickCount64();
                for (unsigned i = 0; ok && i <= k; ++i) {   // k views, then one more (the call that hung)
                    View& v = views[i];
                    v.own = !one;
                    v.section = one ? shared : CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)kChunk, nullptr);
                    ok = v.section && open_view(v, what, k, i);
                    if (ok && held && i + 1 == k) {
                        // Work in flight that reads every view open so far, parked behind the held queue's Wait (one
                        // list: its allocator is reset only after the queue drained).
                        allocator->Reset();
                        list->Reset(allocator, nullptr);
                        for (unsigned j = 0; j < k; ++j) list->CopyBufferRegion(dst, 4096ull * (j % 128), views[j].buffer, 0, 4096);
                        list->Close();
                        ID3D12CommandList* lists[] = {list};
                        queue->ExecuteCommandLists(1, lists);
                    }
                }
                const ULONGLONG ms = GetTickCount64() - from;
                if (held) hold->Signal(hold_value);
                queue->Signal(done, ++done_value);
                done->SetEventOnCompletion(done_value, event);
                const bool idle = WaitForSingleObject(event, 10000) == WAIT_OBJECT_0;
                for (auto& v : views) close_view(v);
                if (shared) CloseHandle(shared);
                printf("heap_view_probe: %s, k %u: %s, %llu ms for k+1 views%s\n", what, k, ok ? "all opened" : "FAILED", ms,
                       idle ? "" : " (the queue did not drain)");
                if (!ok || !idle) return 1;
            }
        }
    }
    printf("heap_view_probe: no hang in any case\n");
    dst->Release();
    list->Release();
    allocator->Release();
    done->Release();
    hold->Release();
    queue->Release();
    device->Release();
    return 0;
}
