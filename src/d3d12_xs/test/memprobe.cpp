// memprobe: can the host GPU read title memory where it lies? A host-only experiment behind the memory design in
// ..\README.md. It asks the host device, on this adapter and driver:
//   1. can a heap be opened over a section (file mapping), the thing xmem backs title memory with?
//   2. does a buffer placed in that heap show the GPU what the CPU wrote through a view of the section, at once and
//      again after the CPU writes more (no copy of ours anywhere)?
//   3. can the tiles of a RESERVED buffer be mapped onto that heap in any order (64 KiB tiles = the console's 64 KiB
//      graphics pages), so that the title's page mappings become tile mappings?
//   4. can a heap be opened over plain VirtualAlloc memory; can a texture be placed in such heaps?
// Prints one line per answer; exit code 0 when 1 and 2 hold (the design's minimum).
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>

#include <cstdio>
#include <cstring>

static ID3D12Device10* device;
static ID3D12CommandQueue* queue;
static ID3D12CommandAllocator* allocator;
static ID3D12GraphicsCommandList* list;
static ID3D12Fence* fence;
static UINT64 fence_value;
static ID3D12Resource* readback;
static const UINT64 kTile = 65536, kBytes = 16 * kTile;

static void run() {
    list->Close();
    ID3D12CommandList* lists[1] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, ++fence_value);
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(fence_value, event);
    WaitForSingleObject(event, 10000);
    CloseHandle(event);
    allocator->Reset();
    list->Reset(allocator, nullptr);
}

// Copies `source` to the readback buffer on the GPU and says whether tile t of it holds the bytes of tile expect[t].
static bool gpu_sees(ID3D12Resource* source, const int* expect, int tiles, unsigned stamp, const char* what) {
    list->CopyBufferRegion(readback, 0, source, 0, tiles * kTile);
    run();
    unsigned* bytes = nullptr;
    D3D12_RANGE range{0, (SIZE_T)(tiles * kTile)};
    readback->Map(0, &range, (void**)&bytes);
    bool ok = SUCCEEDED(device->GetDeviceRemovedReason());
    for (int t = 0; t < tiles && ok; t++) {
        ok = bytes[t * kTile / 4] == (stamp ^ (unsigned)expect[t]) && bytes[(t + 1) * kTile / 4 - 1] == ~(unsigned)expect[t];
    }
    readback->Unmap(0, nullptr);
    printf("  %-64s %s\n", what, ok ? "yes" : "NO");
    return ok;
}

static void fill(unsigned* view, unsigned stamp) {
    for (int t = 0; t < 16; t++) {
        view[t * kTile / 4] = stamp ^ (unsigned)t;
        view[(t + 1) * kTile / 4 - 1] = ~(unsigned)t;
    }
}

// WARNING (2026-11-29): a heap opened with OpenExistingHeapFromFileMapping keeps the section's whole commit alive in
// the system after this process has ended, until a reboot (measured with gpumem_probe leak). Question 1 is asked
// only with --leak-commit-until-reboot; without it the heap is opened from the view's address (no leak).
int main(int argc, char** argv) {
    // --no-tiles: leave out question 3 (where it is refused the device is removed and 4 and 5 cannot be asked).
    bool tiles = !(argc > 1 && !strcmp(argv[1], "--no-tiles"));
    bool by_mapping = false;
    for (int i = 1; i < argc; i++) {
        by_mapping |= !strcmp(argv[i], "--leak-commit-until-reboot");
    }
    IDXGIFactory6* factory = nullptr;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    IDXGIAdapter1* adapter = nullptr;
    factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    DXGI_ADAPTER_DESC1 adapter_desc{};
    adapter->GetDesc1(&adapter_desc);
    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&device)))) {
        printf("no device\n");
        return 2;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options);
    printf("memprobe on \"%ls\": tiled resources tier %d, resource heap tier %d, cross-adapter row-major textures %d\n",
           adapter_desc.Description, (int)options.TiledResourcesTier, (int)options.ResourceHeapTier,
           (int)options.CrossAdapterRowMajorTextureSupported);
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue));
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list));
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = kBytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES readback_heap{D3D12_HEAP_TYPE_READBACK};
    device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                    IID_PPV_ARGS(&readback));
    const int identity[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

    // 1. A heap over a section.
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)kBytes, nullptr);
    unsigned* view = (unsigned*)MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, kBytes);
    fill(view, 0x11110000);
    ID3D12Heap* heap = nullptr;
    HRESULT hr = by_mapping ? device->OpenExistingHeapFromFileMapping(section, IID_PPV_ARGS(&heap))
                            : device->OpenExistingHeapFromAddress(view, IID_PPV_ARGS(&heap));
    printf("1. %s over a %llu KiB section: %#lx\n",
           by_mapping ? "OpenExistingHeapFromFileMapping (LEAKS its commit until reboot)" : "OpenExistingHeapFromAddress of its view",
           kBytes / 1024, hr);
    bool minimum = false;
    if (heap) {
        D3D12_HEAP_DESC d = heap->GetDesc();
        printf("  the heap: %llu bytes, type %d (cpu page %d, pool %d), flags %#x, alignment %llu\n", d.SizeInBytes,
               (int)d.Properties.Type, (int)d.Properties.CPUPageProperty, (int)d.Properties.MemoryPoolPreference,
               (unsigned)d.Flags, d.Alignment);
        // 2. A buffer placed in it. Shared heaps want the cross-adapter flag on what is placed in them.
        ID3D12Resource* placed = nullptr;
        D3D12_RESOURCE_DESC shared = buffer;
        shared.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        hr = device->CreatePlacedResource(heap, 0, &shared, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&placed));
        if (FAILED(hr)) {
            printf("  placed buffer with ALLOW_CROSS_ADAPTER: %#lx; trying without the flag\n", hr);
            hr = device->CreatePlacedResource(heap, 0, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&placed));
        }
        printf("2. a buffer placed over the whole section: %#lx", hr);
        if (placed) {
            printf(", host GPU address %#llx\n", placed->GetGPUVirtualAddress());
            minimum = gpu_sees(placed, identity, 16, 0x11110000, "the GPU reads what the CPU wrote before the heap was opened:");
            fill(view, 0x22220000);
            minimum &= gpu_sees(placed, identity, 16, 0x22220000, "the GPU reads what the CPU wrote afterwards, with no copy:");
            // And the other way: the GPU writes, the CPU reads through its view.
            unsigned* up = nullptr;
            D3D12_HEAP_PROPERTIES upload_heap{D3D12_HEAP_TYPE_UPLOAD};
            ID3D12Resource* upload = nullptr;
            device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                                            nullptr, IID_PPV_ARGS(&upload));
            upload->Map(0, nullptr, (void**)&up);
            fill(up, 0x33330000);
            list->CopyBufferRegion(placed, 0, upload, 0, kBytes);
            run();
            bool back = view[0] == 0x33330000 && view[5 * kTile / 4] == (0x33330000 ^ 5);
            printf("  %-64s %s\n", "the CPU reads through its view what the GPU wrote:", back ? "yes" : "NO");
            upload->Release();
        } else {
            printf("\n");
        }
        // 3. A reserved buffer whose tiles are mapped onto the section's heap, out of order.
        ID3D12Resource* reserved = nullptr;
        hr = tiles ? device->CreateReservedResource(&buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&reserved))
                   : E_ABORT;
        printf("3. a reserved buffer of 16 tiles: %#lx\n", hr);
        if (reserved) {
            int order[16];
            D3D12_TILED_RESOURCE_COORDINATE at[16]{};
            D3D12_TILE_REGION_SIZE size[16]{};
            D3D12_TILE_RANGE_FLAGS flags[16]{};
            UINT offsets[16], counts[16];
            for (int t = 0; t < 16; t++) {
                order[t] = (t * 7 + 3) % 16;
                at[t].X = (UINT)t;
                size[t].NumTiles = 1;
                offsets[t] = (UINT)order[t];
                counts[t] = 1;
            }
            fill(view, 0x44440000);
            queue->UpdateTileMappings(reserved, 16, at, size, heap, 16, flags, offsets, counts, D3D12_TILE_MAPPING_FLAG_NONE);
            bool mapped = gpu_sees(reserved, order, 16, 0x44440000, "its tiles, mapped onto the section's heap out of order:");
            if (!mapped) {
                printf("  (device removed reason %#lx)\n", device->GetDeviceRemovedReason());
            }
            reserved->Release();
        }
        // 4b. A texture in the section's heap.
        if (SUCCEEDED(device->GetDeviceRemovedReason())) {
            D3D12_RESOURCE_DESC texture{};
            texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            texture.Width = texture.Height = 256;
            texture.DepthOrArraySize = 1;
            texture.MipLevels = 1;
            texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            texture.SampleDesc.Count = 1;
            ID3D12Resource* placed_texture = nullptr;
            hr = device->CreatePlacedResource(heap, 0, &texture, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&placed_texture));
            printf("4. a 256 x 256 texture placed in the section's heap: %#lx", hr);
            texture.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            ID3D12Resource* row_major = nullptr;
            hr = device->CreatePlacedResource(heap, 0, &texture, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&row_major));
            printf("; row-major and cross-adapter: %#lx\n", hr);
        }
    }
    // 4. A heap over plain memory.
    if (SUCCEEDED(device->GetDeviceRemovedReason())) {
        void* memory = VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        ID3D12Heap* plain = nullptr;
        hr = device->OpenExistingHeapFromAddress(memory, IID_PPV_ARGS(&plain));
        printf("5. OpenExistingHeapFromAddress over VirtualAlloc memory: %#lx\n", hr);
    }
    printf("device removed reason at the end: %#lx\n", device->GetDeviceRemovedReason());
    return minimum ? 0 : 1;
}
