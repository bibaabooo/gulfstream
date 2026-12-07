// acphal_test.exe: checks acphal.dll against the SDK's contract (apu.h, acphal.h) without the title.
//   APU heaps: create once, alignment in APU and CPU space, conversions both ways, validity, a random alloc/free run
//   against a model; SHAPE context arrays as the title asks for them (350 XMA contexts); IAcpHal: messages the
//   title registers, command completion messages and notification words, scheduling by audio frame, a full
//   queue, XMA context updates by mask, errors; then everything released and every counter back to zero.
// Prints the engine's cost per audio frame. Exit code = number of failed checks.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <acphal.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>
#include "acphal_internal.h"

extern "C" __declspec(dllimport) void XlAcpCounters(XlAcpStats* s);
extern "C" __declspec(dllimport) HRESULT XlAcpDestroyHeaps();
extern "C" __declspec(dllimport) void XlAcpReport();

static int g_failed, g_checks;
#define CHECK(c)                                                                     \
    do {                                                                             \
        g_checks++;                                                                  \
        if (!(c)) {                                                                  \
            g_failed++;                                                              \
            printf("FAILED line %d: %s\n", __LINE__, #c);                           \
        }                                                                            \
    } while (0)

static XlAcpStats stats() {
    XlAcpStats s{};
    XlAcpCounters(&s);
    return s;
}

static void heap_tests() {
    // Before ApuCreateHeap nothing is valid.
    CHECK(ApuMapApuAddress(0x10000000) == nullptr);
    CHECK(ApuCreateHeap(0, 0) == E_INVALIDARG);
    CHECK(ApuCreateHeap(0x1c700000, 0x226e00) == S_OK);   // what the title asks
    CHECK(ApuCreateHeap(0x1000000, 0) == APU_E_HEAP_ALREADY_ALLOCATED);

    void* va = (void*)1;
    APU_ADDRESS apu = 1;
    CHECK(ApuAlloc(&va, &apu, 0, 4, APU_ALLOC_CACHED) == E_INVALIDARG && va == nullptr && apu == 0);
    CHECK(ApuAlloc(&va, &apu, 16, 6, APU_ALLOC_CACHED) == E_INVALIDARG);
    CHECK(ApuAlloc(&va, &apu, 16, 2, APU_ALLOC_CACHED) == E_INVALIDARG);
    CHECK(ApuAlloc(&va, &apu, 16, 4, 3) == E_INVALIDARG);
    CHECK(ApuAlloc(nullptr, &apu, 16, 4, APU_ALLOC_CACHED) == E_INVALIDARG);

    // The title's own sequence: 0x222E00 non-cached at 2 KiB, then 0x1913AFA0 cached at 2 KiB.
    void *nc = nullptr, *big = nullptr;
    APU_ADDRESS nc_apu = 0, big_apu = 0;
    CHECK(ApuAlloc(&nc, &nc_apu, 0x222E00, 0x800, APU_ALLOC_NONCACHED) == S_OK);
    CHECK(ApuAlloc(&big, &big_apu, 0x1913AFA0, 0x800, APU_ALLOC_CACHED) == S_OK);
    CHECK(nc && big && nc_apu && big_apu && (nc_apu & 0x7ff) == 0 && (big_apu & 0x7ff) == 0);
    CHECK(ApuMapVirtualAddress(nc) == nc_apu && ApuMapApuAddress(nc_apu) == nc);
    CHECK(ApuMapVirtualAddress((char*)big + 0x12345) == big_apu + 0x12345);
    CHECK(ApuMapApuAddress(big_apu + 0x1000) == (char*)big + 0x1000);
    CHECK(ApuIsVirtualAddressValid(nc, 0x800) && ApuIsVirtualAddressValid((char*)nc + 0x40, 0x40) &&
          !ApuIsVirtualAddressValid((char*)nc + 0x40, 0x80));
    CHECK(!ApuIsVirtualAddressValid(&va, 4) && ApuMapVirtualAddress(&va) == 0);
    memset(nc, 0x5a, 0x222E00);   // committed and writable, every byte
    ((char*)big)[0x1913AFA0 - 1] = 1;
    // Too big for what is left: fails cleanly.
    void* none = (void*)1;
    CHECK(ApuAlloc(&none, nullptr, 0x10000000, 4, APU_ALLOC_CACHED) == E_OUTOFMEMORY && none == nullptr);
    ApuHeapState st{};
    CHECK(ApuHeapGetState(&st, APU_ALLOC_NONCACHED) == S_OK && st.allocationCount == 1 &&
          st.bytesAllocated == 0x222E00);
    ApuFree(big);
    ApuFree(nc);
    CHECK(ApuMapVirtualAddress(nc) == 0 && !ApuIsVirtualAddressValid(big, 4));
    CHECK(ApuHeapGetState(&st, APU_ALLOC_CACHED) == S_OK && st.allocationCount == 0 &&
          st.maximumBlockSizeAvailable >= 0x1c700000 - 0x10000);

    // Random allocations against a model: no overlap, alignment in APU space, contents stay put.
    struct Block { char* va; APU_ADDRESS apu; uint32_t size; uint8_t tag; };
    std::vector<Block> live;
    std::mt19937 rng(7);
    uint32_t failures = 0;
    for (int step = 0; step < 20000; step++) {
        if (live.size() < 300 && (live.empty() || rng() % 3)) {
            uint32_t flags = rng() % 4 ? APU_ALLOC_CACHED : APU_ALLOC_NONCACHED;
            // the non-cached heap is the title's 2.2 MiB: small blocks there
            uint32_t size = 1 + rng() % (flags == APU_ALLOC_NONCACHED || rng() % 8 ? 4096 : 300000);
            uint32_t align = 4u << (rng() % 12);
            void* p;
            APU_ADDRESS a;
            if (ApuAlloc(&p, &a, size, align, flags) != S_OK) { failures++; continue; }
            if (a % align || ApuMapApuAddress(a) != p) { g_failed++; printf("FAILED alignment/map\n"); }
            uint8_t tag = uint8_t(rng());
            memset(p, tag, size);
            live.push_back({(char*)p, a, size, tag});
        } else {
            size_t i = rng() % live.size();
            Block b = live[i];
            for (uint32_t k = 0; k < b.size; k += 97) {
                if ((uint8_t)b.va[k] != b.tag) { g_failed++; printf("FAILED contents\n"); break; }
            }
            ApuFree(b.va);
            live[i] = live.back();
            live.pop_back();
        }
    }
    g_checks++;
    for (size_t i = 0; i < live.size(); i++) {
        for (size_t j = i + 1; j < live.size(); j++) {
            const Block &a = live[i], &b = live[j];
            if (a.va < b.va + b.size && b.va < a.va + a.size) { g_failed++; printf("FAILED overlap\n"); }
        }
    }
    for (Block& b : live) ApuFree(b.va);
    if (failures) printf("random run: %u allocations failed\n", failures);
    CHECK(failures == 0);
    CHECK(stats().blocks_live == 0 && stats().bytes_live == 0);
    printf("heaps: %d checks so far, %d failed\n", g_checks, g_failed);
}

static void context_tests() {
    SHAPE_CONTEXTS c{};
    c.numXmaContexts = 350;   // the title's request
    CHECK(offsetof(SHAPE_CONTEXTS, xmaContextArray) == 0x38);   // the title reads it at +0x38
    SHAPE_CONTEXTS bad{};
    bad.numPcmContexts = 2;
    bad.numXmaContexts = 3;
    bad.numSrcContexts = 4;   // must be 3 + 2
    CHECK(AcpHalAllocateShapeContexts(&bad) == E_INVALIDARG);
    bad = SHAPE_CONTEXTS{};
    bad.numXmaContexts = ACP_MAX_NUM_XMA_CONTEXTS + 1;
    CHECK(AcpHalAllocateShapeContexts(&bad) == E_INVALIDARG);
    CHECK(AcpHalAllocateShapeContexts(nullptr) == E_INVALIDARG);
    CHECK(AcpHalAllocateShapeContexts(&c) == S_OK);
    CHECK(c.xmaContextArray && c.apuXmaContextArray && ApuMapApuAddress(c.apuXmaContextArray) == c.xmaContextArray);
    CHECK(ApuMapVirtualAddress(&c.xmaContextArray[349]) == c.apuXmaContextArray + 349 * 64);
    CHECK(!c.srcContextArray && !c.apuSrcContextArray && !c.pcmContextArray && !c.dmaContextArray);
    bool zero = true;
    for (uint32_t i = 0; i < 350 * 64; i++) zero = zero && ((uint8_t*)c.xmaContextArray)[i] == 0;
    CHECK(zero);
    memset(c.xmaContextArray, 0, 350 * 64);   // what the title does next (it crashed here on the placeholder)
    SHAPE_CONTEXTS again{};
    again.numXmaContexts = 1;
    CHECK(AcpHalAllocateShapeContexts(&again) == ACP_E_ALREADY_ALLOCATED);
}

static bool wait_message(IAcpHal* hal, uint32_t type, ACP_MESSAGE* out, int ms = 500) {
    for (int i = 0; i < ms; i++) {
        ACP_MESSAGE m;
        while (hal->PopMessage(&m)) {
            if (m.type == type) { *out = m; return true; }
        }
        Sleep(1);
    }
    return false;
}

static void hal_tests() {
    SHAPE_CONTEXTS c{};
    c.numXmaContexts = 350;
    // already allocated by context_tests; read the arrays back through the APU address of the first one
    IAcpHal* hal = nullptr;
    CHECK(AcpHalCreate(&hal) == S_OK && hal);
    CHECK(hal->SubmitCommand(ACP_COMMAND_TYPE_START_FLOWGRAPH, 0, ACP_SUBMIT_PROCESS_COMMAND_ASAP) == ACP_E_NOT_CONNECTED);
    CHECK(hal->Connect(0, 16) == E_INVALIDARG);
    CHECK(hal->Connect(0x1000, 0x1000) == S_OK);   // the title's numbers
    CHECK(hal->Connect(0x1000, 0x1000) == ACP_E_ALREADY_CONNECTED);
    CHECK(AcpHalReleaseShapeContexts() == ACP_E_STILL_CONNECTED);

    // As the title: register error + disconnected, id 0xF0F0F0F0, ASAP, no notification.
    ACP_COMMAND_MESSAGE reg{ACP_MESSAGE_TYPE_ERROR | ACP_MESSAGE_TYPE_DISCONNECTED};
    CHECK(hal->SubmitCommand(ACP_COMMAND_TYPE_REGISTER_MESSAGE, 0xF0F0F0F0, ACP_SUBMIT_PROCESS_COMMAND_ASAP, &reg) == S_OK);
    // Completion messages and a notification word.
    void* note;
    APU_ADDRESS note_apu;
    CHECK(ApuAlloc(&note, &note_apu, 4, 4, APU_ALLOC_NONCACHED) == S_OK);
    *(volatile UINT32*)note = 0;
    ACP_COMMAND_MESSAGE reg2{ACP_MESSAGE_TYPE_COMMAND_COMPLETED};
    CHECK(hal->SubmitCommand(ACP_COMMAND_TYPE_REGISTER_MESSAGE, 0, ACP_SUBMIT_PROCESS_COMMAND_ASAP, &reg2, note_apu) == S_OK);
    for (int i = 0; i < 500 && !*(volatile UINT32*)note; i++) Sleep(1);
    CHECK(*(volatile UINT32*)note != 0);
    ACP_COMMAND_ENABLE_OR_DISABLE_XMA_CONTEXT en{5};
    CHECK(hal->SubmitCommand(ACP_COMMAND_TYPE_ENABLE_XMA_CONTEXT, 0xF6F6F6F6, ACP_SUBMIT_PROCESS_COMMAND_ASAP, &en) == S_OK);
    ACP_MESSAGE m{};
    CHECK(wait_message(hal, ACP_MESSAGE_TYPE_COMMAND_COMPLETED, &m) && m.commandCompleted.commandId == 0xF6F6F6F6 &&
          m.commandCompleted.commandType == ACP_COMMAND_TYPE_ENABLE_XMA_CONTEXT);
    CHECK(sizeof(ACP_MESSAGE) == 28 && offsetof(ACP_MESSAGE, commandCompleted.commandId) == 16);

    // An invalid context index gives an error message (registered by the first command).
    ACP_COMMAND_ENABLE_OR_DISABLE_XMA_CONTEXT bad{400};
    CHECK(hal->SubmitCommand(ACP_COMMAND_TYPE_ENABLE_XMA_CONTEXT, 0, ACP_SUBMIT_PROCESS_COMMAND_ASAP, &bad) == S_OK);
    CHECK(wait_message(hal, ACP_MESSAGE_TYPE_ERROR, &m) && m.error.errorCode == ACP_E_INVALID_XMA_CONTEXT);
    CHECK(hal->SubmitCommand((ACP_COMMAND_TYPE)99, 0, ACP_SUBMIT_PROCESS_COMMAND_ASAP) == E_INVALIDARG);
    CHECK(hal->SubmitCommand(ACP_COMMAND_TYPE_ENABLE_XMA_CONTEXT, 0, ACP_SUBMIT_PROCESS_COMMAND_ASAP, nullptr) == E_INVALIDARG);

    // UPDATE_XMA_CONTEXT changes exactly the masked fields.
    SHAPE_XMA_CONTEXT* x = (SHAPE_XMA_CONTEXT*)ApuMapApuAddress(ApuMapVirtualAddress(nullptr));   // (null: 0)
    CHECK(x == nullptr);
    void* src_va;
    APU_ADDRESS src_apu;
    CHECK(ApuAlloc(&src_va, &src_apu, sizeof(SHAPE_XMA_CONTEXT), 64, APU_ALLOC_CACHED) == S_OK);
    SHAPE_XMA_CONTEXT* src = (SHAPE_XMA_CONTEXT*)src_va;
    memset(src, 0xff, sizeof *src);
    src->ptrRead0 = 0x12345800;
    src->sizeWrite = 23;
    // Find the context array from the APU heap's context area: AcpHalAllocateShapeContexts gave it to context_tests;
    // ask again through a second allocation attempt is not possible, so use the update and read it back by mapping.
    ACP_COMMAND_UPDATE_XMA_CONTEXT up{7, SHAPE_XMA_UPDATE_PTR_READ0 | SHAPE_XMA_UPDATE_SIZE_WRITE, src_apu};
    CHECK(hal->SubmitCommand(ACP_COMMAND_TYPE_UPDATE_XMA_CONTEXT, 0x77, ACP_SUBMIT_PROCESS_COMMAND_ASAP, &up) == S_OK);
    CHECK(wait_message(hal, ACP_MESSAGE_TYPE_COMMAND_COMPLETED, &m) && m.commandCompleted.commandId == 0x77);
    extern SHAPE_XMA_CONTEXT* g_test_xma;
    SHAPE_XMA_CONTEXT& c7 = g_test_xma[7];
    CHECK(c7.ptrRead0 == 0x12345800 && c7.sizeWrite == 23 && c7.ptrRead1 == 0 && c7.sizeRead0 == 0 &&
          c7.numLoops == 0 && c7.offsetRead == 0);
    // The title's read-side increment: wraps at sizeWrite.
    c7.writeBufferOffsetRead = 20;
    ACP_COMMAND_INCREMENT_XMA_WRITE_BUFFER_OFFSET_READ inc{7, 5};
    CHECK(hal->SubmitCommand(ACP_COMMAND_TYPE_INCREMENT_XMA_WRITE_BUFFER_OFFSET_READ, 0xF1F1F1F1,
                             ACP_SUBMIT_PROCESS_COMMAND_ASAP, &inc) == S_OK);
    CHECK(wait_message(hal, ACP_MESSAGE_TYPE_COMMAND_COMPLETED, &m) && c7.writeBufferOffsetRead == 2);
    ApuFree(src_va);

    // Audio frames: about 375 per second, in order.
    ACP_COMMAND_MESSAGE reg3{ACP_MESSAGE_TYPE_AUDIO_FRAME_START};
    CHECK(hal->SubmitCommand(ACP_COMMAND_TYPE_REGISTER_MESSAGE, 0, ACP_SUBMIT_PROCESS_COMMAND_ASAP, &reg3) == S_OK);
    Sleep(50);
    while (hal->PopMessage(&m)) {}
    Sleep(1000);
    uint32_t frames = 0, last = 0, gaps = 0;
    while (hal->PopMessage(&m)) {
        if (m.type != ACP_MESSAGE_TYPE_AUDIO_FRAME_START) continue;
        if (frames && m.audioFrameStart.audioFrame != last + 1) gaps++;
        last = m.audioFrameStart.audioFrame;
        frames++;
    }
    printf("audio frames in 1 s: %u (gaps %u)\n", frames, gaps);
    CHECK(frames >= 340 && frames <= 400 && gaps == 0);

    // A command scheduled 40 frames ahead runs then, not before.
    ACP_COMMAND_MESSAGE unreg{ACP_MESSAGE_TYPE_AUDIO_FRAME_START};
    uint32_t target = last + 40;
    CHECK(hal->SubmitCommand(ACP_COMMAND_TYPE_UNREGISTER_MESSAGE, 0x99, target, &unreg) == S_OK);
    CHECK(wait_message(hal, ACP_MESSAGE_TYPE_COMMAND_COMPLETED, &m, 1000) && m.commandCompleted.commandId == 0x99);
    CHECK(m.commandCompleted.audioFrame >= target && m.commandCompleted.audioFrame <= target + 2);
    CHECK(hal->Disconnect() == S_OK);
    CHECK(wait_message(hal, ACP_MESSAGE_TYPE_DISCONNECTED, &m));
    CHECK(hal->Disconnect() == ACP_E_NOT_CONNECTED);

    // A full queue: commands for a frame far ahead pile up.
    CHECK(hal->Connect(4, 4) == S_OK);
    HRESULT last_hr = S_OK;
    for (int i = 0; i < 5; i++) last_hr = hal->SubmitCommand(ACP_COMMAND_TYPE_START_FLOWGRAPH, 0, 0x7fffffff);
    CHECK(last_hr == ACP_E_QUEUE_FULL);
    hal->Release();   // disconnects
    CHECK(AcpHalReleaseShapeContexts() == S_OK);
    CHECK(AcpHalReleaseShapeContexts() == ACP_E_NOT_ALLOCATED);
    ApuFree(note);
}

SHAPE_XMA_CONTEXT* g_test_xma;

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    heap_tests();
    // context tests keep the arrays for the HAL tests
    SHAPE_CONTEXTS c{};
    context_tests();
    // The arrays of context_tests: the first allocation in the context area is the XMA array; get it by asking for
    // the CPU address of its APU address, which acphal hands out at a fixed place (start of the area + kinds before).
    {
        // Allocate again after release to learn the address, then release; simpler: release and redo here.
        CHECK(AcpHalReleaseShapeContexts() == S_OK);
        c.numXmaContexts = 350;
        CHECK(AcpHalAllocateShapeContexts(&c) == S_OK);
        g_test_xma = c.xmaContextArray;
    }
    hal_tests();

    // Engine cost with nothing to run: measured by the counters (frames, ticks).
    XlAcpStats s = stats();
    printf("engine: %llu frames run, %.2f us per frame\n", (unsigned long long)s.frames,
           s.frames ? double(s.frame_ticks) * s.ns_per_tick / 1e3 / double(s.frames) : 0.0);
    XlAcpReport();
    CHECK(s.blocks_live == 0 && s.bytes_live == 0 && s.hals_live == 0 && s.context_bytes == 0 && s.engine_threads == 0);
    CHECK(XlAcpDestroyHeaps() == S_OK && stats().reserved_bytes == 0);
    printf("acphal_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed;
}
