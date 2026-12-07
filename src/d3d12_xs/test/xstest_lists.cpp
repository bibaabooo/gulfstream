// xstest --lists: what the title does with its command lists and allocators that the host forbids, and the copy between
// GPU addresses (src\d3d12_xs\README.md, "The device removal while the world loads"). With the host's debug layer on
// (XL_D3D_DEBUG=1, set here before the device is made). Checks:
//   1. A list reset and executed again while its previous execution is still in flight (behind 48 copies of 4 MiB):
//      both executions do their work, and the debug layer says nothing. (The host
//      allows this, as the console does; measured with this check: no #553. What #553 forbids is the same recording
//      executed again before its previous execution has completed: see check 4.)
//   2. An allocator reset while a list it was given is still open (the title abandons that recording): the list is
//      reset and recorded again and its work is done; no #543 from the debug layer (counter allocator_reset_under_list).
//   3. CopyMemoryToMemoryX between two places of title memory (a SHARED_CACHED pool: one host buffer for both ends),
//      64 KiB: the destination holds the source's bytes, the bytes after it are untouched; an end outside title memory
//      of ours is left out (counted, no host call).
//   4. An empty recording executed twice while its first execution waits: left out (the host forbids executing a
//      recording again before its previous execution has completed, #553; the game does exactly this every frame).
//   5. A closed list executed after its allocator was reset (no bind-ring copy in it, so no mark of the ring's): the
//      host removes the device for it (DXGI_ERROR_INVALID_CALL; its debug layer: #541), so the execution is left out
//      (counter lists_allocator_reset_left_out), the device lives, and the list works again after its next Reset.
// Controls (build.cmd): XL_LIST_CLOSE_ON_RESET=0 must fail check 2, XL_COPY_MEMORY=0 check 3, XL_EMPTY_LISTS=1 check 4,
// XL_LIST_HOST_STATE=0 check 5 (the host device is removed there and the process ends with 0x887a0001).
#include <d3d12_xs.h>
#include <xmem.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "xs_test.h"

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

template <class F> F export_of(const char* name) {
    return (F)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), name);
}
uint64_t counter(const char* name) {
    static auto fn = export_of<decltype(&XsTestCounter)>("XsTestCounter");
    return fn ? fn(name) : ~0ull;
}
// Debug-layer messages with this id since `from` (index into the module's list).
uint32_t messages(int id, uint32_t from) {
    static auto count = export_of<decltype(&XsTestMessageCount)>("XsTestMessageCount");
    static auto message = export_of<decltype(&XsTestMessage)>("XsTestMessage");
    uint32_t n = 0;
    for (uint32_t i = from, end = count ? count() : 0; i < end; i++) {
        char text[512];
        if (message(i, text, sizeof text) == id) {
            n++;
            printf("   debug layer #%d: %.200s\n", id, text);
        }
    }
    return n;
}
uint32_t message_mark() {
    static auto count = export_of<decltype(&XsTestMessageCount)>("XsTestMessageCount");
    return count ? count() : 0;
}

bool wait(ID3D12Fence* fence, UINT64 value, HANDLE event) {
    if (fence->GetCompletedValue() < value) {
        fence->SetEventOnCompletion(value, event);
        WaitForSingleObject(event, 10000);
    }
    return fence->GetCompletedValue() >= value;
}
bool all(const unsigned char* p, size_t n, unsigned char v) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != v) {
            return false;
        }
    }
    return true;
}

}  // namespace

int lists_tests() {
    char control[64] = {};
    const char* which = GetEnvironmentVariableA("XL_LIST_CLOSE_ON_RESET", control, 8) && control[0] == '0' ? "XL_LIST_CLOSE_ON_RESET=0"
                        : GetEnvironmentVariableA("XL_COPY_MEMORY", control, 8) && control[0] == '0'         ? "XL_COPY_MEMORY=0"
                        : GetEnvironmentVariableA("XL_EMPTY_LISTS", control, 8) && control[0] == '1'         ? "XL_EMPTY_LISTS=1"
                        : GetEnvironmentVariableA("XL_LIST_HOST_STATE", control, 8) && control[0] == '0'     ? "XL_LIST_HOST_STATE=0"
                                                                                                              : nullptr;
    printf("xstest --lists%s%s%s\n", which ? " (control: " : "", which ? which : "", which ? ", expected to FAIL)" : "");
    SetEnvironmentVariableW(L"XL_D3D_DEBUG", L"1");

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
    ID3D12CommandAllocator* allocator[3]{};
    for (auto& a : allocator) {
        HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&a)));
    }
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12GraphicsCommandList8* list = nullptr;
    HR(device->CreateCommandListX(&ld, allocator[0], nullptr, IID_GRAPHICS_PPV_ARGS(&list)));
    HR(list->Close());
    ID3D12Fence* done = nullptr;   // the queue's progress
    HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&done)));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 value = 0;

    // Title memory: a SHARED_CACHED pool (the CPU reads it back). Sources at 0 and 1 MiB, destinations at 4 and 5 MiB.
    unsigned char* pool = (unsigned char*)XMemVirtualAlloc(nullptr, 16 * M, 0x20003000, 0x183, 0x22004);
    EXPECT(pool != nullptr);
    if (!pool) {
        return 2;
    }
    Sleep(300);   // the pool's heap is opened on the module's worker
    const size_t K64 = 64 << 10;
    unsigned char *src1 = pool, *src2 = pool + M, *dst1 = pool + 4 * M, *dst2 = pool + 5 * M;
    for (size_t i = 0; i < K64; i++) {
        src1[i] = (unsigned char)(i * 7 + 1);
        src2[i] = (unsigned char)(i * 13 + 5);
    }
    memset(dst1, 0xEE, K64 + 4096);
    memset(dst2, 0xEE, K64 + 4096);
    const D3D12_GPU_VIRTUAL_ADDRESS a_src1 = (UINT64)src1, a_src2 = (UINT64)src2, a_dst1 = (UINT64)dst1,
                                    a_dst2 = (UINT64)dst2;

    // Work that keeps the GPU busy for a while (48 copies of 4 MiB in title memory across the bus, ~10-20 ms): what is
    // executed behind it is really still in flight when the next call comes (a queue waiting for an unsignalled fence
    // would not do: the host holds such submissions back on the CPU, nothing is in flight then).
    ID3D12GraphicsCommandList8* busy = nullptr;
    HR(device->CreateCommandListX(&ld, allocator[2], nullptr, IID_GRAPHICS_PPV_ARGS(&busy)));
    for (int i = 0; i < 48; i++) {
        busy->CopyMemoryToMemoryX((UINT64)(pool + 12 * M), (UINT64)(pool + 8 * M), 4 * M, D3D12XBOX_COPY_FLAG_NONE);
    }
    HR(busy->Close());
    ID3D12CommandList* lists[2] = {busy, list};

    // 1 and 3. The list's first recording is executed behind the busy work, then the list is reset with another
    // allocator, recorded and executed again at once, while the first execution is still in flight.
    uint32_t mark = message_mark();
    HR(list->Reset(allocator[1], nullptr));
    list->CopyMemoryToMemoryX(a_dst1, a_src1, K64, D3D12XBOX_COPY_FLAG_NONE);
    HR(list->Close());
    queue->ExecuteCommandLists(2, lists);
    HR(list->Reset(allocator[0], nullptr));
    list->CopyMemoryToMemoryX(a_dst2, a_src2, K64, D3D12XBOX_COPY_FLAG_NONE);
    list->CopyMemoryToMemoryX(0x10000, a_src2, 256, D3D12XBOX_COPY_FLAG_NONE);   // no title memory: left out
    HR(list->Close());
    queue->ExecuteCommandLists(1, lists + 1);
    HR(queue->Signal(done, ++value));
    const bool finished = wait(done, value, event);
    EXPECT(finished);
    const bool first = !memcmp(dst1, src1, K64) && all(dst1 + K64, 4096, 0xEE);
    const bool second = !memcmp(dst2, src2, K64) && all(dst2 + K64, 4096, 0xEE);
    const uint32_t m553 = messages(553, mark);
    printf("1. reset and executed again while the first execution is in flight: first copy %s, second copy %s, #553 %u times\n",
           first ? "done" : "NOT done", second ? "done" : "NOT done", m553);
    printf("3. CopyMemoryToMemoryX 64 KiB in a pool (twice): %s\n", first && second ? "bytes right" : "bytes WRONG");
    EXPECT(m553 == 0);
    EXPECT(first);
    EXPECT(second);

    // 2. The allocator reset while a list it was given is still open (a new list is open on creation).
    mark = message_mark();
    const uint64_t under = counter("allocator_reset_under_list");
    HR(allocator[0]->Reset());   // (the list from it is closed: fine)
    ID3D12GraphicsCommandList8* open = nullptr;
    HR(device->CreateCommandListX(&ld, allocator[0], nullptr, IID_GRAPHICS_PPV_ARGS(&open)));
    const HRESULT reset_hr = allocator[0]->Reset();   // `open` still records into it
    memset(dst1, 0xEE, K64);
    const HRESULT list_hr = open->Reset(allocator[0], nullptr);
    open->CopyMemoryToMemoryX(a_dst1, a_src2, K64, D3D12XBOX_COPY_FLAG_NONE);
    const HRESULT close_hr = open->Close();
    ID3D12CommandList* one[1] = {open};
    queue->ExecuteCommandLists(1, one);
    HR(queue->Signal(done, ++value));
    EXPECT(wait(done, value, event));
    const bool third = !memcmp(dst1, src2, K64);
    const uint32_t m543 = messages(543, mark);
    printf("2. allocator reset under an open list: reset %#lx, list reset %#lx, close %#lx, its copy %s, #543 %u times, "
           "lists closed first %llu\n",
           reset_hr, list_hr, close_hr, third ? "done" : "NOT done", m543, counter("allocator_reset_under_list") - under);
    EXPECT(SUCCEEDED(reset_hr) && SUCCEEDED(list_hr) && SUCCEEDED(close_hr));
    EXPECT(m543 == 0);
    EXPECT(third);

    // 4. An empty recording (the game executes one every frame without resetting it) executed behind the busy work and
    // at once again, while the first execution is still in flight: nothing of it reaches the host (no #553, counter
    // lists_empty_left_out). With XL_EMPTY_LISTS=1 (control) the host gets both and its debug layer says #553.
    mark = message_mark();
    const uint64_t empty = counter("lists_empty_left_out");
    HR(list->Reset(allocator[1], nullptr));
    HR(list->Close());
    queue->ExecuteCommandLists(2, lists);
    queue->ExecuteCommandLists(1, lists + 1);
    HR(queue->Signal(done, ++value));
    EXPECT(wait(done, value, event));
    const uint32_t again553 = messages(553, mark);
    printf("4. an empty list executed again while its first execution is in flight: #553 %u times, executions left out %llu\n", again553,
           counter("lists_empty_left_out") - empty);
    EXPECT(again553 == 0);
    EXPECT(counter("lists_empty_left_out") - empty == 2);

    // 5. Recorded, closed, its allocator reset, then executed: on the host that is a list executed after its allocator
    // was reset (#541, the device removed with DXGI_ERROR_INVALID_CALL). Left out; the list works after its next Reset.
    mark = message_mark();
    const uint64_t gone = counter("lists_allocator_reset_left_out");
    memset(dst1, 0xEE, K64);
    memset(dst2, 0xEE, K64);
    HR(list->Reset(allocator[1], nullptr));
    list->CopyMemoryToMemoryX(a_dst1, a_src1, K64, D3D12XBOX_COPY_FLAG_NONE);
    HR(list->Close());
    HR(allocator[1]->Reset());   // the recording's commands are gone on the host
    queue->ExecuteCommandLists(1, lists + 1);
    HR(queue->Signal(done, ++value));
    const bool alive = wait(done, value, event) && done->GetCompletedValue() != ~0ull;
    HR(list->Reset(allocator[1], nullptr));
    list->CopyMemoryToMemoryX(a_dst2, a_src1, K64, D3D12XBOX_COPY_FLAG_NONE);
    HR(list->Close());
    queue->ExecuteCommandLists(1, lists + 1);
    HR(queue->Signal(done, ++value));
    const bool after = wait(done, value, event) && done->GetCompletedValue() != ~0ull && !memcmp(dst2, src1, K64);
    const uint32_t m541 = messages(541, mark) + messages(232, mark);
    printf("5. a list executed after its allocator was reset: device %s, executions left out %llu, its copy %s, the list "
           "after its next Reset %s, #541/#232 %u times\n",
           alive ? "alive" : "LOST", counter("lists_allocator_reset_left_out") - gone,
           all(dst1, K64, 0xEE) ? "not done (right: the recording is gone)" : "DONE", after ? "works" : "does NOT work", m541);
    EXPECT(alive);
    EXPECT(counter("lists_allocator_reset_left_out") - gone == 1);
    EXPECT(all(dst1, K64, 0xEE));
    EXPECT(after);
    EXPECT(m541 == 0);

    const uint32_t any_errors = messages(553, 0) + messages(543, 0) + messages(1334, 0) + messages(1417, 0);
    printf("debug-layer errors of these kinds in the whole test: %u\n", any_errors);
    EXPECT(any_errors == 0);

    typedef void (*LogFn)();
    if (LogFn log = export_of<LogFn>("XsLogCounters")) {
        log();
    }
    open->Release();
    list->Release();
    for (auto& a : allocator) {
        a->Release();
    }
    busy->Release();
    done->Release();
    queue->Release();
    printf("lists: %d checks, %d failed%s\n", g_checks, g_failed, which ? " (control)" : "");
    return g_failed ? 3 : 0;
}
