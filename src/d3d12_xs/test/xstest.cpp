// xstest: a console title of our own, the proof that d3d12_xs.dll's objects are laid out as the console header says.
//
// Compiled against the console SDK's header ONLY (no host Direct3D here) and linked against the console SDK's own
// import library: every call below goes through the header's inline methods, exactly the code a game carries, and
// lands in whichever d3d12_xs.dll lies beside the executable. It creates what a title's start-up creates, draws a
// triangle into a texture of its own, presents it the console's way and reads the picture back to check it.
//
//   xstest [--frames N] [--dump] [--packets] [--trace] [--no-check] [--calls]      exit code 0: the picture is right
//   xstest --barriers | --sync                       the barrier and synchronisation tests (xstest_sync.cpp)
//   xstest --cpu-texture   placed textures the GPU does not write, over aliased pages (xstest_cpu.cpp)
//   xstest --cpu-pool-unmap  writes after the first upload in a write-combined pool (xstest_video.cpp)
//   xstest --lost          AllocateFromCommandAllocatorX, DispatchX, raw UAVs, the texture sweep (xstest_lost.cpp)
//   xstest --typed-chain   one recording with 2,000 volatile typed view check words; a late-block rewrite (xstest_volume.cpp)
//   xstest --ring          a heap larger than the host's, bound as the game's descriptor ring (xstest_ring.cpp)
//   xstest --windows [bench]  the same heap on three host heaps as windows, no copies (xstest_windows.cpp)
//   xstest --raw-outputs   raw outputs the title serves with typed and structured views (xstest_ring.cpp)
//   xstest --cpu-watch     X4 C1: CPU writes after the upload, page chains, their ends (xstest_video.cpp)
//   xstest --cpu-video     X4 C2: a decoder's planes every frame, the sync thread and its tickets (xstest_video.cpp)
//   xstest --jobs          a middleware module's job runs whole or not at all (xstest_jobs.cpp, xstest_mw.dll)
//   xstest --blocks        section 16 S1: texture blocks by size class, the limit, compaction (xstest_onehome.cpp)
//   xstest --defer         host textures that went: not freed under a pending recording, no wait under the lock
//   xstest --release       a title resource released under a recording that names it keeps its host object
//   xstest --queues        a list executed on another queue while its previous queue still has work
//   xstest --supersede     section 16 S2: one host texture per address and layout, exact extents, supersede
//   xstest --lists         lists reset or allocators reset under the GPU / an open list, CopyMemoryToMemoryX (xstest_lists.cpp)
//   xstest --d16-race      a guest copy's source rewritten while a bind resolves it: no d16 store on a float view
//   xstest --desc <case>   the descriptor write protocol: stripes, memo, copies, self, bytes, gap, binds,
//                          store, moving (xstest_desc.cpp)
//   xstest --descriptor-cost [N]   ns per table bind, descriptor copy and descriptor write (xstest_desc.cpp)
//   xstest --d16s8         the console's D16_UNORM_S8_UINT: exact 16-bit depth, its stencil plane refused (xstest_depth.cpp)
//   xstest --depth-twin    twins of depth resources: UAVs of depth planes, the stencil home (xstest_twin.cpp)
//   xstest --depth-twin redo   a twinned UAV made again under its entry's stripe (twins made before the begin)
//   xstest --window-close [case]   closing the window ends the run with the exit reports (xstest_close.cpp)
//   xstest --offline <folder>   offline graphics and mesh pipelines against the host-compiled HLSL (xstest_offline.cpp)
#include <d3d12_xs.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "xstest_vs.h"
#include "xstest_ps.h"

int framedump_test(bool budget_test, bool ei_test = false);

#define CHECK(what)                                                     \
    do {                                                                \
        HRESULT hr_ = (what);                                           \
        if (FAILED(hr_)) {                                              \
            printf("FAILED %#lx: %s (line %d)\n", hr_, #what, __LINE__); \
            return 1;                                                   \
        }                                                               \
    } while (0)

static bool g_trace;
int volume_tests(ID3D12Device*, ID3D12CommandQueue*, bool mutate);
int exact_texture_tests(ID3D12Device*, ID3D12CommandQueue*, const char* mode);
int left_out_values_test(ID3D12Device*, ID3D12CommandQueue*);   // audit N2: values of a list left out at submission
int volume_race_tests(ID3D12Device*, ID3D12CommandQueue*);   // vol32 audit S1 / S2: rewrites inside the typed check
int typed_chain_test(ID3D12Device*, ID3D12CommandQueue*);   // capfix: typed view checks beyond one 512-word block
int offline_tests(ID3D12Device* device, ID3D12CommandQueue* queue, const char* folder);   // xstest_offline.cpp
#define STEP(what)          \
    do {                    \
        if (g_trace) {      \
            puts(what);     \
        }                   \
    } while (0)

static void dump(const char* name, const void* object, size_t bytes) {
    const unsigned* words = (const unsigned*)object;
    printf("  %-10s %p table %p flags %08x refs %u:", name, object, *(void* const*)object, words[2], words[3]);
    for (size_t i = 4; i < bytes / 4 && i < 14; i++) {
        printf(" %08x", words[i]);
    }
    printf("\n");
}

// Memory values the console GPU writes and waits on (Write*BitValueBottomOfPipeX, Wait64BitValueX), a fence's GPU
// address, and the other list and device calls the game makes. `memory` is an upload buffer's mapped bytes, `at` its
// GPU address (the same number). With the SDK's PC driver (null GPU, signals refused) the calls are made and their
// answers printed; the GPU-side checks are for our module.
static int memory_value_tests(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12PipelineState* pipeline,
                              unsigned char* memory, D3D12_GPU_VIRTUAL_ADDRESS at) {
    int checks = 0, failed = 0;
    auto expect = [&](bool ok, const char* what) {
        checks++;
        if (!ok) {
            failed++;
            printf("FAIL: %s\n", what);
        }
    };
    ID3D12CommandAllocator* allocator = nullptr;
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&allocator)));
    D3D12XBOX_COMMAND_LIST_DESC list_desc{};
    list_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12GraphicsCommandList* list = nullptr;
    CHECK(device->CreateCommandListX(&list_desc, allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&list)));
    const bool ours = list->m_Putter.m_pCurrent == nullptr;   // the SDK's driver writes packets inline
    ID3D12GraphicsCommandList6* list6 = nullptr;
    CHECK(list->QueryInterface(IID_GRAPHICS_PPV_ARGS(&list6)));
    ID3D12Fence* fence = nullptr;
    ID3D12Fence* done = nullptr;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&fence)));
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&done)));
    ID3D12Fence1* fence1 = nullptr;
    CHECK(fence->QueryInterface(IID_GRAPHICS_PPV_ARGS(&fence1)));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto wait_for = [&](ID3D12Fence* f, UINT64 value, DWORD ms) {
        if (f->GetCompletedValue() >= value) {
            return true;
        }
        f->SetEventOnCompletion(value, event);
        WaitForSingleObject(event, ms);
        return f->GetCompletedValue() >= value;
    };
    auto submit = [&]() {
        list->Close();
        ID3D12CommandList* lists[1] = {list};
        queue->ExecuteCommandLists(1, lists);
    };

    // 1. The fence's value in memory: what GetCompletedValue says, also after a CPU signal.
    const D3D12_GPU_VIRTUAL_ADDRESS fence_at = fence1->GetGpuAddressX();
    volatile UINT64* fence_value = (volatile UINT64*)fence_at;
    printf("fence GPU address %#llx, value there %llu\n", fence_at, fence_at ? *fence_value : 0ull);
    if (ours) {
        expect(fence_at != 0 && *fence_value == 0, "a new fence's value in memory is 0");
        fence->Signal(7);
        expect(*fence_value == 7 && fence->GetCompletedValue() == 7, "a CPU signal reaches the fence's memory");
    }

    // 2. Writes at the bottom of the pipe: 32 and 64 bits to title memory, a GPU timestamp, and the fence's address
    //    (a GPU signal of the fence). When the fence's event fires, the writes before it are visible.
    memset(memory + 0x800, 0, 0x40);
    if (!ours) printf("  %s\n", "Write32BitValueBottomOfPipeX");
    list->Write32BitValueBottomOfPipeX(at + 0x800, 0x12345678, D3D12XBOX_FLUSH_NONE, D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
    if (!ours) printf("  %s\n", "Write64BitValueBottomOfPipeX");
    list->Write64BitValueBottomOfPipeX(at + 0x808, 0x1122334455667788ull, D3D12XBOX_FLUSH_NONE,
                                       D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
    if (!ours) printf("  %s\n", "Write64BitValueBottomOfPipeX");
    list->Write64BitValueBottomOfPipeX(at + 0x810, 0, D3D12XBOX_FLUSH_NONE, D3D12XBOX_WRITE_VALUE_BOP_FLAG_GPU_TIMESTAMP);
    if (!ours) printf("  %s\n", "Write64BitValueBottomOfPipeX");
    list->Write64BitValueBottomOfPipeX(fence_at, 9, D3D12XBOX_FLUSH_NONE, D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
    // the calls the game makes on its lists that the host has no counterpart for, or the same one
    if (!ours) printf("  %s\n", "RSSetShadingRate");
    list6->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
    if (!ours) printf("  %s\n", "SetPixelShaderDepthForceZOrderX");
    list->SetPixelShaderDepthForceZOrderX(FALSE);
    if (!ours) printf("  %s\n", "OMSetSampleMaskX");
    list6->OMSetSampleMaskX(~0ull);
    if (!ours) printf("  %s\n", "Close + ExecuteCommandLists");
    submit();
    if (ours) {
        bool reached = wait_for(fence, 9, 2000);
        expect(reached && *fence_value == 9, "a list's write to the fence's address signals the fence");
        expect(*(volatile UINT32*)(memory + 0x800) == 0x12345678, "Write32BitValueBottomOfPipeX");
        expect(*(volatile UINT64*)(memory + 0x808) == 0x1122334455667788ull, "Write64BitValueBottomOfPipeX");
        expect(*(volatile UINT64*)(memory + 0x810) != 0, "a GPU timestamp is written");
        printf("written: %08x %016llx, timestamp %llu\n", *(UINT32*)(memory + 0x800), *(UINT64*)(memory + 0x808),
               *(UINT64*)(memory + 0x810));
    }

    // 3. A wait for a value in title memory that the CPU writes later: the queue must not run past it before.
    if (ours) {
        allocator->Reset();
        list->Reset(allocator, nullptr);
        *(volatile UINT64*)(memory + 0x818) = 0;
        list->Wait64BitValueX(at + 0x818, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 5, D3D12XBOX_WAIT_FLAG_NONE);
        list->Write32BitValueBottomOfPipeX(at + 0x820, 0xabc, D3D12XBOX_FLUSH_NONE, D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        submit();
        queue->Signal(done, 1);
        Sleep(100);
        expect(done->GetCompletedValue() < 1 && *(volatile UINT32*)(memory + 0x820) != 0xabc,
               "the queue waits for the value in memory");
        *(volatile UINT64*)(memory + 0x818) = 5;
        expect(wait_for(done, 1, 2000) && *(volatile UINT32*)(memory + 0x820) == 0xabc,
               "the queue goes on once the CPU wrote the value");
    }

    // 4. A wait on the fence's address: a host queue wait, released by a CPU signal of the fence.
    if (ours) {
        allocator->Reset();
        list->Reset(allocator, nullptr);
        list->Wait64BitValueX(fence_at, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 12, D3D12XBOX_WAIT_FLAG_NONE);
        submit();
        queue->Signal(done, 2);
        Sleep(100);
        expect(done->GetCompletedValue() < 2, "the queue waits for the fence's value");
        fence->Signal(12);
        expect(wait_for(done, 2, 2000), "the queue goes on after the fence's signal");
        expect(*fence_value == 12, "the fence's memory follows the CPU signal");
    }

    // 5. A pipeline derived from another with a blend state of its own. (The SDK's PC driver faults deriving from a
    //    pipeline made of host DXIL, which it accepted for creation: left out there.)
    if (ours) {
        D3D12XBOX_DERIVED_GRAPHICS_STATE_DESC derived_desc{};
        derived_desc.Type = D3D12XBOX_DERIVED_GRAPHICS_STATE_TYPE_BLEND;
        derived_desc.BlendDesc.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED;
        ID3D12PipelineState* derived = nullptr;
        HRESULT derived_made = device->CreateDerivedGraphicsPipelineStateX(pipeline, 1, &derived_desc,
                                                                           IID_GRAPHICS_PPV_ARGS(&derived));
        printf("CreateDerivedGraphicsPipelineStateX -> %#lx\n", derived_made);
        expect(SUCCEEDED(derived_made) && derived, "CreateDerivedGraphicsPipelineStateX");
        if (derived) {
            derived->Release();
        }
    }

    // Everything back to idle before the objects go (the SDK's PC driver refuses signals).
    if (ours) {
        queue->Signal(done, 3);
        wait_for(done, 3, 2000);
    }
    CloseHandle(event);
    fence1->Release();
    done->Release();
    fence->Release();
    list6->Release();
    list->Release();
    allocator->Release();
    printf("memory values and other calls: %d checks, %d failed%s\n", checks, failed,
           ours ? "" : " (the SDK's PC driver: GPU-side checks left out)");
    return failed ? 3 : 0;
}

int barrier_tests();   // xstest_sync.cpp
int sync_tests();
int cpu_pool_unmap_test();
int cpu_texture_tests();   // xstest_cpu.cpp
int lost_tests();          // xstest_lost.cpp
int ring_tests();          // xstest_ring.cpp
int d16_tests();           // xstest_d16.cpp
int d16_race_tests();      // the same: a source buffer UAV rewritten while a bind resolves its copy (U1)
int desc_tests(const char* which);              // xstest_desc.cpp: the descriptor write protocol (night4fix)
int descriptor_cost_tests(const char* count);   // the same file: ns per bind, copy and write
int windows_tests(const char* mode);   // xstest_windows.cpp
int raw_output_tests();   // xstest_ring.cpp
int cpu_watch_tests();     // xstest_video.cpp: X4 C1
int cpu_video_tests(int frames, const char* mode);   // X4 C2
int jobs_tests();          // xstest_jobs.cpp
int blocks_tests();         // xstest_onehome.cpp: section 16 S1
int supersede_tests();      // S2
int valve_tests();          // S6
int vram_target_tests();
int records_tests();        // texture record reclamation, canonical keys, live-following commit
int defer_tests();          // host textures that went: freed by frames or by a point, never on a guess
int release_tests();        // a resource released under a recording that names it
int queues_tests();         // a list executed on one queue, then on another while the first has work
int owner_tests(const char* variant);   // a target written on one queue, read on another
int lists_tests();         // xstest_lists.cpp
int d16s8_tests(bool array_srv_only = false);   // xstest_depth.cpp
int depth_twin_tests(const char* which);    // xstest_twin.cpp: twins of depth resources (UAVs, the stencil home, slices)
int audit_x4c_tests();     // xstest_video.cpp: repro tests of the audit of X4 C1/C2
int x4fix_tests(const char* which);       // xstest_video.cpp: the fixes after that audit (placed textures)
int x4fix_raw_tests(const char* which);   // xstest_onehome.cpp: ... (raw views)
int window_close_tests(const char* only);   // xstest_close.cpp: closing the window ends the run
int window_close_child(const char* which);

// --title-copy: the constant buffer view is made in a CPU-only heap and copied into the shader-visible heap with a
// plain memory copy of its 32 bytes, as the game's code does (the header's inline CopyDescriptorsSimple): the module
// must give the host entry the descriptor those bytes name (xs_device.cpp, descriptor identities). Without that the
// shader reads a null view (tint 0): the triangle is black and the check fails (XL_DESCRIPTOR_SYNC=0 shows it).
static bool title_copy = false;
int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--frame-dump")) return framedump_test(false);
    if (argc == 2 && !strcmp(argv[1], "--frame-dump-budget")) return framedump_test(true);
    if (argc == 2 && !strcmp(argv[1], "--frame-dump-ei")) return framedump_test(false, true);
    setvbuf(stdout, nullptr, _IONBF, 0);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--barriers")) {
            return barrier_tests();   // every barrier shape on direct, compute and copy lists, debug layer on
        }
        if (!strcmp(argv[i], "--sync")) {
            return sync_tests();      // timed-out waits, frame points, fence events, a presenting queue that goes
        }
        if (!strcmp(argv[i], "--cpu-pool-unmap")) {
            return cpu_pool_unmap_test();
        }
        if (!strcmp(argv[i], "--cpu-texture")) {
            return cpu_texture_tests();   // design 15.6 step A: CPU-filled placed textures through the texture path
        }
        if (!strcmp(argv[i], "--cpu-watch")) {
            return cpu_watch_tests();   // design 15.6 step C1: chains, arm before every read, end on drop and release
        }
        if (!strcmp(argv[i], "--audit-x4c")) {
            return audit_x4c_tests();   // xl-scratch\audit-x4c\FINDINGS.md, findings 1 and 2
        }
        if (!strcmp(argv[i], "--x4fix")) {
            // the other fixes after that audit: drain|points|watchdog|lend|budget, classes|tail|grace
            const char* which = i + 1 < argc ? argv[i + 1] : "";
            const bool raw = !strcmp(which, "classes") || !strcmp(which, "tail") || !strcmp(which, "grace");
            return raw ? x4fix_raw_tests(which) : x4fix_tests(which);
        }
        if (!strcmp(argv[i], "--cpu-video")) {
            // design 15.6 step C2: the sync thread, tickets, ordering: [frames] [double|single|straddle|stall|target]
            const int frames = i + 1 < argc && argv[i + 1][0] != '-' ? atoi(argv[i + 1]) : 600;
            const char* mode = i + 2 < argc ? argv[i + 2] : "double";
            return cpu_video_tests(frames > 0 ? frames : 600, mode);
        }
        if (!strcmp(argv[i], "--lost")) {
            return lost_tests();   // the calls missing when the user's run lost the device; the texture sweep
        }
        if (!strcmp(argv[i], "--blocks")) {
            return blocks_tests();
        }
        if (!strcmp(argv[i], "--supersede")) {
            return supersede_tests();
        }
        if (!strcmp(argv[i], "--valve")) {
            return valve_tests();
        }
        if (!strcmp(argv[i], "--vram-target")) {
            return vram_target_tests();
        }
        if (!strcmp(argv[i], "--records")) {
            return records_tests();
        }
        if (!strcmp(argv[i], "--defer")) {
            return defer_tests();   // the device removal and the stall while the world loads (deferred releases)
        }
        if (!strcmp(argv[i], "--release")) {
            return release_tests();   // host objects of released title resources go by the same list
        }
        if (!strcmp(argv[i], "--queues")) {
            return queues_tests();   // lists are not tied to a queue (the device removal while the world loads)
        }
        if (!strcmp(argv[i], "--owner")) {
            return owner_tests(i + 1 < argc ? argv[i + 1] : "clear-copy");
        }
        if (!strcmp(argv[i], "--raw-outputs")) {
            return raw_output_tests();   // raw outputs served by typed and structured views (raw UAV aliases)
        }
        if (!strcmp(argv[i], "--ring")) {
            return ring_tests();   // the bind ring: tables beyond the host heap (the world-loading hang)
        }
        if (!strcmp(argv[i], "--d16")) {
            return d16_tests();   // d16 stores of unknown channel type through volatile tables (translator 55)
        }
        if (!strcmp(argv[i], "--d16-race")) {
            return d16_race_tests();   // a source rewritten R32_FLOAT <-> R32_UINT while a bind resolves its copy
        }
        if (!strcmp(argv[i], "--desc")) {
            return desc_tests(i + 1 < argc ? argv[i + 1] : nullptr);   // stripes|memo|copies|self|bytes|gap|binds|store|moving
        }
        if (!strcmp(argv[i], "--descriptor-cost")) {
            return descriptor_cost_tests(i + 1 < argc ? argv[i + 1] : nullptr);
        }
        if (!strcmp(argv[i], "--windows")) {
            return windows_tests(i + 1 < argc ? argv[i + 1] : nullptr);   // heap windows: the whole heap on three host heaps
        }
        if (!strcmp(argv[i], "--lists")) {
            return lists_tests();   // list and allocator reuse the host forbids; CopyMemoryToMemoryX
        }
        if (!strcmp(argv[i], "--d16s8")) {
            return d16s8_tests();   // the console's D16_UNORM_S8_UINT: the host's D16_UNORM, the stencil plane refused
        }
        if (!strcmp(argv[i], "--depth-twin")) {
            return depth_twin_tests(i + 1 < argc ? argv[i + 1] : nullptr);   // (redo: check N alone)
        }
        if (!strcmp(argv[i], "--depth-array-srv")) {
            return d16s8_tests(true);
        }
        if (!strcmp(argv[i], "--window-close")) {
            return window_close_tests(i + 1 < argc ? argv[i + 1] : nullptr);
        }
        if (!strcmp(argv[i], "--window-close-child") && i + 1 < argc) {
            return window_close_child(argv[i + 1]);
        }
        if (!strcmp(argv[i], "--jobs")) {
            return jobs_tests();   // job groups: a pass does not run on memory its job's stand-in passes never wrote
        }
    }
    const bool volume_mutation = argc == 2 && !strcmp(argv[1], "--volume-integer-mutation");
    const bool exact_texture = argc == 2 && (!strcmp(argv[1], "--packed-atomic") || !strcmp(argv[1], "--mixed-view") ||
                                             !strcmp(argv[1], "--computed-view"));
    if (argc == 2 && (volume_mutation || exact_texture || !strcmp(argv[1], "--volume-packing") ||
                      !strcmp(argv[1], "--left-out-values") || !strcmp(argv[1], "--typed-chain") ||
                      !strcmp(argv[1], "--volume-race"))) {
        SetEnvironmentVariableW(L"XL_DESCRIPTOR_WINDOWS", L"1");
        SetEnvironmentVariableW(L"XL_DESCRIPTOR_RING", L"16384");
    }
    int frames = 120;
    bool dump_objects = false, check_picture = true, dump_packets = false, calls_only = false;
    const char* offline = nullptr;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            frames = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--dump")) {
            dump_objects = true;
        } else if (!strcmp(argv[i], "--packets")) {
            dump_packets = true;
        } else if (!strcmp(argv[i], "--trace")) {
            g_trace = true;
        } else if (!strcmp(argv[i], "--calls")) {
            calls_only = true;   // only the memory-value and other call tests, no frames (for the SDK's PC driver)
        } else if (!strcmp(argv[i], "--offline") && i + 1 < argc) {
            offline = argv[++i];
        } else if (!strcmp(argv[i], "--title-copy")) {
            title_copy = true;
        } else if (!strcmp(argv[i], "--no-check")) {
            check_picture = false;
        }
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    const UINT width = 1280, height = 720;

    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    HRESULT configured = D3D12ConfigureVirtualMemoryX(&memory);
    printf("D3D12ConfigureVirtualMemoryX -> %#lx, graphics addresses %#llx..%#llx\n", configured,
           memory.MinimumValidGraphicsAddress, memory.MaximumValidGraphicsAddress);

    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    ID3D12Device* device = nullptr;
    CHECK(D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&device)));
    ID3D12Device11* device11 = nullptr;
    CHECK(device->QueryInterface(IID_GRAPHICS_PPV_ARGS(&device11)));

    D3D12XBOX_GPU_HARDWARE_CONFIGURATION hardware{};
    device->GetGpuHardwareConfigurationX(&hardware);
    printf("hardware version %d, GPU frequency %llu\n", (int)hardware.HardwareVersion, hardware.GpuFrequency);
    for (int type = D3D12_HEAP_TYPE_DEFAULT; type <= D3D12_HEAP_TYPE_READBACK; type++) {
        D3D12_HEAP_PROPERTIES custom = device->GetCustomHeapProperties(1, (D3D12_HEAP_TYPE)type);
        printf("custom heap properties of type %d: type %d, CPU page %d, pool %d, masks %u %u\n", type, (int)custom.Type,
               (int)custom.CPUPageProperty, (int)custom.MemoryPoolPreference, custom.CreationNodeMask,
               custom.VisibleNodeMask);
    }

    D3D12XBOX_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    CHECK(device->CreateCommandQueueX(&queue_desc, IID_GRAPHICS_PPV_ARGS(&queue)));
    if (argc == 2 && !strcmp(argv[1], "--left-out-values")) {
        const int rc = left_out_values_test(device, queue);
        queue->Release(); device11->Release(); device->Release();
        return rc;
    }
    if (argc == 2 && !strcmp(argv[1], "--volume-race")) {
        const int rc = volume_race_tests(device, queue);
        queue->Release(); device11->Release(); device->Release();
        return rc;
    }
    if (argc == 2 && !strcmp(argv[1], "--typed-chain")) {
        const int rc = typed_chain_test(device, queue);
        queue->Release(); device11->Release(); device->Release();
        return rc;
    }
    if (exact_texture) {
        const int rc = exact_texture_tests(device, queue, argv[1]);
        queue->Release(); device11->Release(); device->Release();
        return rc;
    }
    if (argc == 2 && (volume_mutation || !strcmp(argv[1], "--volume-packing"))) {
        const int rc = volume_tests(device, queue, volume_mutation);
        queue->Release(); device11->Release(); device->Release();
        return rc;
    }
    if (offline) {
        const int result = offline_tests(device, queue, offline);
        queue->Release();
        device11->Release();
        device->Release();
        return result;
    }
    ID3D12CommandAllocator* allocator = nullptr;
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&allocator)));
    D3D12XBOX_COMMAND_LIST_DESC list_desc{};
    list_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12GraphicsCommandList* list = nullptr;
    CHECK(device->CreateCommandListX(&list_desc, allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&list)));
    ID3D12GraphicsCommandList6* list6 = nullptr;
    CHECK(list->QueryInterface(IID_GRAPHICS_PPV_ARGS(&list6)));
    list6->Release();
    ID3D12Fence* fence = nullptr;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&fence)));
    HANDLE fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // Descriptor heaps: render target views, and a shader-visible heap with a constant buffer view.
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap_desc.NumDescriptors = 4;
    ID3D12DescriptorHeap* rtv_heap = nullptr;
    CHECK(device->CreateDescriptorHeap(&heap_desc, IID_GRAPHICS_PPV_ARGS(&rtv_heap)));
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 64;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap* view_heap = nullptr;
    CHECK(device->CreateDescriptorHeap(&heap_desc, IID_GRAPHICS_PPV_ARGS(&view_heap)));
    const UINT rtv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT view_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    printf("descriptor sizes: rtv %u, cbv/srv/uav %u, sampler %u, dsv %u; view heap cpu %#zx gpu %#llx, rtv heap cpu %#zx\n",
           rtv_size, view_size, device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER),
           device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV),
           view_heap->GetCPUDescriptorHandleForHeapStart().ptr, view_heap->GetGPUDescriptorHandleForHeapStart().ptr,
           rtv_heap->GetCPUDescriptorHandleForHeapStart().ptr);

    // A committed texture to draw into and to present, and a committed buffer for the vertices and the constants.
    D3D12_HEAP_PROPERTIES gpu_heap{};
    gpu_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC target_desc{};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = width;
    target_desc.Height = height;
    target_desc.DepthOrArraySize = 1;
    target_desc.MipLevels = 1;
    target_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    target_desc.SampleDesc.Count = 1;
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const float clear_color[4] = {0.0f, 0.125f, 0.25f, 1.0f};
    D3D12_CLEAR_VALUE clear{};
    clear.Format = target_desc.Format;
    memcpy(clear.Color, clear_color, sizeof clear_color);
    ID3D12Resource* target = nullptr;
    // A texture that is presented is a "swap resource": its heap is flagged for display (the SDK's PC driver insists).
    CHECK(device->CreateCommittedResource(&gpu_heap, D3D12_HEAP_FLAG_ALLOW_DISPLAY, &target_desc, D3D12_RESOURCE_STATE_PRESENT,
                                          &clear, IID_GRAPHICS_PPV_ARGS(&target)));
    printf("render target: GPU address %#llx\n", target->GetGPUVirtualAddress());
    {
        // What textures take in the console's memory (a title lays out its own memory by these numbers).
        D3D12_RESOURCE_DESC sizes[3] = {target_desc, target_desc, target_desc};
        sizes[1].Width = sizes[1].Height = 1024;
        sizes[1].MipLevels = 11;
        sizes[1].Format = DXGI_FORMAT_BC7_UNORM;
        sizes[1].Flags = D3D12_RESOURCE_FLAG_NONE;
        sizes[2] = sizes[1];
        sizes[2].Width = sizes[2].Height = 64;
        sizes[2].MipLevels = 7;
        sizes[2].Format = DXGI_FORMAT_BC1_UNORM;
        for (const D3D12_RESOURCE_DESC& size : sizes) {
            D3D12_RESOURCE_ALLOCATION_INFO info = device->GetResourceAllocationInfo(1, 1, &size);
            printf("allocation info of %llu x %u, %u mips, format %d, flags %#x: %llu bytes, alignment %llu\n", size.Width,
                   size.Height, size.MipLevels, (int)size.Format, (unsigned)size.Flags, info.SizeInBytes, info.Alignment);
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += rtv_size;   // not the first entry: the index arithmetic is part of the test
    device->CreateRenderTargetView(target, nullptr, rtv);

    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = 64 * 1024;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buffer = nullptr;
    CHECK(device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                          D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_GRAPHICS_PPV_ARGS(&buffer)));
    struct Vertex { float position[3]; float color[4]; };
    const Vertex vertices[3] = {{{0.0f, 0.8f, 0.5f}, {1, 0, 0, 1}},
                                {{0.8f, -0.8f, 0.5f}, {0, 1, 0, 1}},
                                {{-0.8f, -0.8f, 0.5f}, {0, 0, 1, 1}}};
    void* mapped = nullptr;
    CHECK(buffer->Map(0, nullptr, &mapped));
    memcpy(mapped, vertices, sizeof vertices);
    // A rectangle of the console's RECTLIST (topology 17): three corners, top left, bottom left, bottom right (the
    // order of the game's full-screen rectangles); the fourth (top right) is the hardware's, here the module's
    // geometry stage. In the lower left of the picture, clear of the triangle.
    const Vertex rectangle[3] = {{{-0.95f, -0.55f, 0.5f}, {1, 1, 0, 1}},
                                 {{-0.95f, -0.95f, 0.5f}, {1, 1, 0, 1}},
                                 {{-0.55f, -0.95f, 0.5f}, {1, 1, 0, 1}}};
    memcpy((char*)mapped + 512, rectangle, sizeof rectangle);
    const float tint[4] = {1, 1, 1, 1};
    memcpy((char*)mapped + 256, tint, sizeof tint);
    const D3D12_GPU_VIRTUAL_ADDRESS buffer_address = buffer->GetGPUVirtualAddress();
    printf("buffer: mapped %p, GPU address %#llx (%s)\n", mapped, buffer_address,
           (void*)buffer_address == mapped ? "the same" : "different");
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
    cbv.BufferLocation = buffer_address + 256;
    cbv.SizeInBytes = 256;
    D3D12_CPU_DESCRIPTOR_HANDLE cbv_cpu = view_heap->GetCPUDescriptorHandleForHeapStart();
    cbv_cpu.ptr += 5 * view_size;
    ID3D12DescriptorHeap* cpu_heap = nullptr;
    const UINT64 live_link = 0x123456789ab0ull;
    if (title_copy) {
        D3D12_DESCRIPTOR_HEAP_DESC cpu_desc{};
        cpu_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        cpu_desc.NumDescriptors = 8;
        CHECK(device->CreateDescriptorHeap(&cpu_desc, IID_GRAPHICS_PPV_ARGS(&cpu_heap)));
        D3D12_CPU_DESCRIPTOR_HANDLE staging = cpu_heap->GetCPUDescriptorHandleForHeapStart();
        staging.ptr += 3 * view_size;
        memcpy((char*)staging.ptr + 24, &live_link, sizeof(live_link));
        auto* table = reinterpret_cast<const D3D12Device_Function_Table*>(device->m_pFunction);
        table->CreateConstantBufferView(device, &cbv, staging);
        CHECK(!memcmp((const char*)staging.ptr + 24, &live_link, sizeof(live_link)) ? S_OK : E_FAIL);
        const UINT64 dest_link = live_link + 16;
        memcpy((char*)cbv_cpu.ptr + 24, &dest_link, sizeof(dest_link));
        table->CopyDescriptorsSimple(device, 1, cbv_cpu, staging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        CHECK(!memcmp((const char*)cbv_cpu.ptr + 24, &dest_link, sizeof(dest_link)) ? S_OK : E_FAIL);
        // The range copy must leave the inline view's 16 bytes in the destination (as the console's copy does), not
        // the words the entry held before: descriptor_sync would otherwise act on those at the next bind.
        memset((void*)cbv_cpu.ptr, 0, 16);
        table->CopyDescriptors(device, 1, &cbv_cpu, nullptr, 1, &staging, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        CHECK(!memcmp((const char*)cbv_cpu.ptr + 24, &dest_link, sizeof(dest_link)) ? S_OK : E_FAIL);
        CHECK(!memcmp((const void*)cbv_cpu.ptr, (const void*)staging.ptr, 16) ? S_OK : E_FAIL);

        memcpy((void*)cbv_cpu.ptr, (const void*)staging.ptr, view_size);   // the title's own copy
        printf("title copy: the constant buffer view made in a CPU-only heap and copied with memcpy (%u bytes)\n", view_size);
    } else {
        device->CreateConstantBufferView(&cbv, cbv_cpu);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE cbv_gpu = view_heap->GetGPUDescriptorHandleForHeapStart();
    cbv_gpu.ptr += 5 * view_size;
    if (dump_objects) {
        const unsigned long long* entry = (const unsigned long long*)cbv_cpu.ptr;
        printf("the constant buffer view's entry in the heap's memory: %016llx %016llx %016llx %016llx\n", entry[0],
               entry[1], entry[2], entry[3]);
    }

    // A buffer the picture is copied into, to read it back.
    D3D12_HEAP_PROPERTIES readback_heap{};
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 readback_bytes = 0;
    device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &readback_bytes);
    printf("copyable footprint: %u x %u, row pitch %u, %llu bytes\n", footprint.Footprint.Width,
           footprint.Footprint.Height, footprint.Footprint.RowPitch, readback_bytes);
    buffer_desc.Width = readback_bytes;
    ID3D12Resource* readback = nullptr;
    CHECK(device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_GRAPHICS_PPV_ARGS(&readback)));

    // Root signature (a descriptor table with the constant buffer) through the module's serialiser, and a pipeline.
    D3D12_DESCRIPTOR_RANGE1 range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER1 parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC signature_desc{};
    signature_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    signature_desc.Desc_1_1.NumParameters = 1;
    signature_desc.Desc_1_1.pParameters = &parameter;
    signature_desc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* signature_blob = nullptr;
    ID3DBlob* errors = nullptr;
    CHECK(D3D12SerializeVersionedRootSignature(&signature_desc, &signature_blob, &errors));
    const unsigned* blob_words = (const unsigned*)signature_blob->GetBufferPointer();
    printf("root signature blob: %zu bytes, first words %08x %08x %08x %08x\n", signature_blob->GetBufferSize(),
           blob_words[0], blob_words[1], blob_words[2], blob_words[3]);
    ID3D12RootSignature* signature = nullptr;
    CHECK(device->CreateRootSignature(0, signature_blob->GetBufferPointer(), signature_blob->GetBufferSize(),
                                      IID_GRAPHICS_PPV_ARGS(&signature)));
    // The same with the console's own flags (how root arguments reach the native shaders), as the game passes them.
    {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC console_desc = signature_desc;
        console_desc.Desc_1_1.Flags |= D3D12XBOX_ROOT_SIGNATURE_FLAG_FORCE_MEMORY_BASED_ABI |
                                       D3D12XBOX_ROOT_SIGNATURE_FLAG_FORCE_COMPUTE_2_SPILL_AREA;
        ID3DBlob* console_blob = nullptr;
        HRESULT serialised = D3D12SerializeVersionedRootSignature(&console_desc, &console_blob, &errors);
        ID3D12RootSignature* console_signature = nullptr;
        HRESULT created = FAILED(serialised) ? serialised
                                             : device->CreateRootSignature(0, console_blob->GetBufferPointer(),
                                                                           console_blob->GetBufferSize(),
                                                                           IID_GRAPHICS_PPV_ARGS(&console_signature));
        printf("root signature with console flags 0x3000000: serialise %#lx (%zu bytes), create %#lx\n", serialised,
               console_blob ? console_blob->GetBufferSize() : 0, created);
        if (FAILED(created)) {
            return 1;
        }
        console_signature->Release();
        console_blob->Release();
    }
    ID3D12RootSignatureDeserializer* deserializer = nullptr;
    CHECK(D3D12CreateRootSignatureDeserializer(signature_blob->GetBufferPointer(), signature_blob->GetBufferSize(),
                                               IID_GRAPHICS_PPV_ARGS(&deserializer)));
    printf("deserialised: %u parameters, flags %#x\n", deserializer->GetRootSignatureDesc()->NumParameters,
           (unsigned)deserializer->GetRootSignatureDesc()->Flags);
    deserializer->Release();

    const D3D12_INPUT_ELEMENT_DESC layout[2] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline_desc{};
    pipeline_desc.pRootSignature = signature;
    pipeline_desc.VS = {xstest_vs, sizeof xstest_vs};
    pipeline_desc.PS = {xstest_ps, sizeof xstest_ps};
    pipeline_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pipeline_desc.SampleMask = ~0u;
    pipeline_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline_desc.RasterizerState.DepthClipEnable = TRUE;
    pipeline_desc.InputLayout = {layout, 2};
    pipeline_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline_desc.NumRenderTargets = 1;
    pipeline_desc.RTVFormats[0] = target_desc.Format;
    pipeline_desc.SampleDesc.Count = 1;
    using TestCounter = UINT64 (*)(const char*);
    const auto count = reinterpret_cast<TestCounter>(
        GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter"));
    const UINT64 real_before = count ? count("real_pipelines") : ~0ull;
    ID3D12PipelineState* pipeline = nullptr;
    HRESULT pipeline_made = device->CreateGraphicsPipelineState(&pipeline_desc, IID_GRAPHICS_PPV_ARGS(&pipeline));
    printf("CreateGraphicsPipelineState with host DXIL shaders -> %#lx\n", pipeline_made);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC rect_desc = pipeline_desc;
    rect_desc.PrimitiveTopologyType = D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_RECT;
    ID3D12PipelineState* rect_pipeline = nullptr;
    HRESULT rect_made = device->CreateGraphicsPipelineState(&rect_desc, IID_GRAPHICS_PPV_ARGS(&rect_pipeline));
    printf("CreateGraphicsPipelineState of rectangles (topology type RECT) -> %#lx\n", rect_made);

    // The pixel checks need both host PSOs. At Idle a compile can outlast
    // the whole timed present loop, so wait for completion before timing it.
    if (count && real_before != ~0ull && check_picture && !calls_only) {
        const UINT64 want = real_before + (pipeline != nullptr) + (rect_pipeline != nullptr);
        const ULONGLONG deadline = GetTickCount64() + 20000;
        while (count("real_pipelines") < want && GetTickCount64() < deadline) Sleep(10);
        if (count("real_pipelines") < want) {
            printf("FAILED: the host graphics pipelines were still pending after 20 s\n");
            return 1;
        }
    }

    if (dump_objects) {
        printf("objects (address, function table, flags, references, bytes from +16):\n");
        dump("device", device, sizeof *device);
        dump("queue", queue, sizeof *queue);
        dump("allocator", allocator, sizeof *allocator);
        dump("list", list, 72);
        dump("fence", fence, sizeof *fence);
        dump("heap", view_heap, sizeof *view_heap);
        dump("resource", target, sizeof *target);
        if (pipeline) {
            dump("pipeline", pipeline, sizeof *pipeline);
        }
        printf("  sizes the header gives: device %zu, queue %zu, list %zu, pipeline %zu, resource %zu\n", sizeof *device,
               sizeof *queue, sizeof *list, sizeof *pipeline, sizeof *target);
        printf("  list put pointer %p, limits %p %p %p %p; queue type %d; list type %d; device out-of-line flags %u, "
               "null constant buffer %#llx\n",
               (void*)list->m_Putter.m_pCurrent, (void*)list->m_Putter.m_pLimit, (void*)list->m_Putter.m_pLimit_Draw,
               (void*)list->m_Putter.m_pLimit_Api, (void*)list->m_Putter.m_pUnbiasedLimit_Api, (int)queue->m_Type,
               (int)list->m_Type, device->m_OutOfLineFlags, device->m_NullConstantBufferAddress);
    }
    if (calls_only && pipeline) {
        return memory_value_tests(device, queue, pipeline, (unsigned char*)mapped, buffer_address);
    }
    if (!pipeline) {
        printf("no pipeline: stopping before the frames\n");
        return check_picture ? 1 : 0;
    }

    // Frames: the console's pacing (frame interval, origin events), its submission and its present.
    // The output the interval follows is found the way the SDK's samples find it: device -> adapter -> output 0.
    STEP("device to output");
    IDXGIDevice1* dxgi_device = nullptr;
    CHECK(device->QueryInterface(IID_GRAPHICS_PPV_ARGS(&dxgi_device)));
    IDXGIAdapter* dxgi_adapter = nullptr;
    CHECK(dxgi_device->GetAdapter(&dxgi_adapter));
    IDXGIOutput* dxgi_output = nullptr;
    CHECK(dxgi_adapter->EnumOutputs(0, &dxgi_output));
    DXGI_ADAPTER_DESC adapter_desc{};
    dxgi_adapter->GetDesc(&adapter_desc);
    printf("adapter \"%ls\", output %p\n", adapter_desc.Description, (void*)dxgi_output);
    // The display's modes, asked the way titles ask: once for the count, once for the list.
    UINT mode_count = 0;
    HRESULT modes_counted = dxgi_output->GetDisplayModeListX(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &mode_count, nullptr);
    DXGIXBOX_MODE_DESC modes[32]{};
    if (mode_count > 32) {
        mode_count = 32;
    }
    HRESULT modes_listed = dxgi_output->GetDisplayModeListX(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &mode_count, modes);
    printf("GetDisplayModeListX -> %#lx then %#lx, %u modes:", modes_counted, modes_listed, mode_count);
    for (UINT i = 0; i < mode_count; i++) {
        printf(" %ux%u@%u/%u fmt %d flags %#x;", modes[i].Width, modes[i].Height, modes[i].RefreshRate.Numerator,
               modes[i].RefreshRate.Denominator, (int)modes[i].Format, (unsigned)modes[i].Flags);
    }
    printf("\n");
    STEP("SetFrameIntervalX");
    CHECK(device->SetFrameIntervalX(dxgi_output, D3D12XBOX_FRAME_INTERVAL_60_HZ, 1, D3D12XBOX_FRAME_INTERVAL_FLAG_NONE));
    dxgi_output->Release();
    dxgi_adapter->Release();
    dxgi_device->Release();
    STEP("ScheduleFrameEventX");
        CHECK(device->ScheduleFrameEventX(D3D12XBOX_FRAME_EVENT_ORIGIN, 0, nullptr, D3D12XBOX_SCHEDULE_FRAME_EVENT_FLAG_NONE));
    STEP("first Close");
        CHECK(list->Close());
    UINT64 fence_value = 0;
    LARGE_INTEGER frequency, start, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    for (int frame = 0; frame < frames; frame++) {
        D3D12XBOX_FRAME_PIPELINE_TOKEN token = D3D12XBOX_FRAME_PIPELINE_TOKEN_NULL;
        STEP("WaitFrameEventX");
        CHECK(device->WaitFrameEventX(D3D12XBOX_FRAME_EVENT_ORIGIN, INFINITE, nullptr, D3D12XBOX_WAIT_FRAME_EVENT_FLAG_NONE,
                                      &token));
        STEP("allocator Reset");
        CHECK(allocator->Reset());
        STEP("list Reset");
        CHECK(list->Reset(allocator, nullptr));
        const UINT32* packets_from = list->m_Putter.m_pCurrent;   // null with our module: nothing is written inline
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = target;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        list->ResourceBarrier(1, &barrier);
        STEP("barrier done; ClearRenderTargetView");
        list->ClearRenderTargetView(rtv, clear_color, 0, nullptr);
        STEP("OMSetRenderTargets");
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const D3D12_VIEWPORT viewport{0, 0, (float)width, (float)height, 0, 1};
        const D3D12_RECT scissor{0, 0, (LONG)width, (LONG)height};
        STEP("RSSetViewports");
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        STEP("SetGraphicsRootSignature");
        list->SetGraphicsRootSignature(signature);
        STEP("SetDescriptorHeaps");
        list->SetDescriptorHeaps(1, &view_heap);
        STEP("SetGraphicsRootDescriptorTable");
        list->SetGraphicsRootDescriptorTable(0, cbv_gpu);
        STEP("SetPipelineState");
        list->SetPipelineState(pipeline);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VERTEX_BUFFER_VIEW vertex_view{buffer_address, sizeof vertices, sizeof(Vertex)};
        STEP("IASetVertexBuffers");
        list->IASetVertexBuffers(0, 1, &vertex_view);
        if (frame == 0) {
            // Cache synchronisation of the console GPU, as the game issues it on a fresh list.
            STEP("SyncBottomOfPipeX / SyncTopOfPipeX");
            ID3D12GraphicsCommandList6* sync_list = nullptr;
            CHECK(list->QueryInterface(IID_GRAPHICS_PPV_ARGS(&sync_list)));
            sync_list->SyncBottomOfPipeX(D3D12XBOX_SYNC_FLAG_BOP_COMPUTE_MASK, D3D12XBOX_SYNC_CONTROL_FLAG_NONE, 0, 0);
            sync_list->SyncTopOfPipeX(D3D12XBOX_SYNC_FLAG_TOP_COMPUTE_MASK, D3D12XBOX_SYNC_CONTROL_FLAG_NONE, 0, 0);
            sync_list->Release();
        }
        STEP("DrawInstanced");
        list->DrawInstanced(3, 1, 0, 0);
        if (rect_pipeline) {
            list->SetPipelineState(rect_pipeline);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_RECTLIST);
            const D3D12_VERTEX_BUFFER_VIEW rect_view{buffer_address + 512, sizeof rectangle, sizeof(Vertex)};
            list->IASetVertexBuffers(0, 1, &rect_view);
            list->DrawInstanced(3, 1, 0, 0);
        }
        const bool last = frame == frames - 1;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = last ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_PRESENT;
        list->ResourceBarrier(1, &barrier);
        if (last) {
            D3D12_TEXTURE_COPY_LOCATION to{}, from{};
            to.pResource = readback;
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint = footprint;
            from.pResource = target;
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            list->ResourceBarrier(1, &barrier);
        }
        if (dump_packets && frame == 0 && packets_from) {
            // With the console SDK's own driver the list holds the GPU's command stream; show what one frame is.
            const UINT32* packets_to = list->m_Putter.m_pCurrent;
            printf("command buffer of the first frame: %p..%p, %zd dwords\n", (void*)packets_from, (void*)packets_to,
                   packets_to - packets_from);
            for (const UINT32* p = packets_from; p < packets_to && p < packets_from + 400; p++) {
                printf("%08x%s", *p, (p - packets_from) % 12 == 11 ? "\n" : " ");
            }
            printf("\n");
        }
        STEP("Close");
        CHECK(list->Close());
        ID3D12CommandList* lists[1] = {list};
        STEP("ExecuteCommandLists");
        queue->ExecuteCommandLists(1, lists);

        D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
        plane.Token = token;
        plane.ResourceCount = 1;
        plane.ppResources = &target;
        plane.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        STEP("PresentX");
        HRESULT presented = queue->PresentX(1, &plane, nullptr);
        if (frame == 0) {
            printf("first frame: token %llu, PresentX -> %#lx\n", token, presented);
        }
        STEP("Signal");
        CHECK(queue->Signal(fence, ++fence_value));
        if (fence->GetCompletedValue() < fence_value) {
            STEP("SetEventOnCompletion");
        CHECK(fence->SetEventOnCompletion(fence_value, fence_event));
            WaitForSingleObject(fence_event, 5000);
        }
        if (fence->GetCompletedValue() < fence_value) {
            printf("FAILED: the fence did not reach %llu (it is at %llu)\n", fence_value, fence->GetCompletedValue());
            return 1;
        }
    }
    QueryPerformanceCounter(&now);
    double seconds = double(now.QuadPart - start.QuadPart) / frequency.QuadPart;
    printf("%d frames in %.2f s: %.2f ms per frame (asked for 16.667)\n", frames, seconds, seconds * 1000 / frames);

    // The picture: the clear colour in a corner, the triangle's interior in the middle.
    void* pixels = nullptr;
    CHECK(readback->Map(0, nullptr, &pixels));
    auto pixel = [&](UINT x, UINT y) {
        return *(const unsigned*)((const char*)pixels + footprint.Offset + y * footprint.Footprint.RowPitch + x * 4);
    };
    unsigned corner = pixel(4, 4), middle = pixel(width / 2, height / 2), top = pixel(width / 2, height / 2 - 250);
    printf("pixels (ABGR): corner %08x, middle %08x, near the top vertex %08x\n", corner, middle, top);
    bool ok = corner == 0xff402000 && (middle & 0xff000000) == 0xff000000 && middle != corner &&
              (middle & 0xff) > 0x30 && ((middle >> 8) & 0xff) > 0x30 && ((middle >> 16) & 0xff) > 0x30 &&
              (top & 0xff) > 0xa0;
    printf(ok ? "PASS: the triangle is in the picture\n" : "FAIL: the picture is not the triangle on the clear colour\n");
    // The rectangle: x -0.95..-0.55, y -0.95..-0.55 in clip space. Both halves must be yellow: near its bottom-left
    // corner (the triangle of the three vertices) and near its top-right corner (the completed one).
    auto at = [&](float x, float y) { return pixel((UINT)((x + 1) * 0.5f * width), (UINT)((1 - y) * 0.5f * height)); };
    const unsigned given = at(-0.9f, -0.9f), completed = at(-0.6f, -0.6f), outside = at(-0.75f, -0.5f);   // above it, left of the triangle
    printf("rectangle pixels (ABGR): corner of the three vertices %08x, completed corner %08x, outside %08x\n", given,
           completed, outside);
    const bool rect_ok = rect_pipeline && given == 0xff00ffff && completed == 0xff00ffff && outside == corner;
    printf(rect_ok ? "PASS: the rectangle is complete (RECTLIST)\n" : "FAIL: the rectangle is not complete\n");
    ok = ok && rect_ok;
    const int memory_values = memory_value_tests(device, queue, pipeline, (unsigned char*)mapped, buffer_address);

    pipeline->Release();
    if (rect_pipeline) {
        rect_pipeline->Release();
    }
    signature->Release();
    signature_blob->Release();
    readback->Release();
    buffer->Release();
    target->Release();
    if (cpu_heap) {
        CHECK(!memcmp((const char*)cbv_cpu.ptr + 24, &live_link, sizeof(live_link)) ? S_OK : E_FAIL);
        printf("title copy: adjacent CBV link preserved through creation, copy and draw\n");
        cpu_heap->Release();
    }
    view_heap->Release();
    rtv_heap->Release();
    fence->Release();
    list->Release();
    allocator->Release();
    queue->Release();
    device11->Release();
    device->Release();
    if (memory_values) {
        return memory_values;
    }
    return ok || !check_picture ? 0 : 2;
}
