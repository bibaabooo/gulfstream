// d3d12_xs: XL_D3D_PROBE's look at the kernel calls of the host's graphics stack (diagnosis of a lost device; nothing
// of this exists without the switch).
//
// A host device that is "removed" without a GPU time-out leaves no trace in user mode: the runtime only says that the
// driver or the kernel reported an error. The calls that carry the error are the system calls of win32u.dll
// (NtGdiDdDDI*: submissions, waits and signals of queues, allocations, residency, GPU address mappings). Every one in
// the list below takes one pointer and returns an NTSTATUS, so one wrapper shape serves them all: the first bytes of
// the stub are replaced by a jump to the wrapper, the stub itself (position independent: it loads the call number and
// enters the kernel) is copied aside and called from there. The wrapper counts, and logs
//   - the first failures of each call with the caller's frames (module+offset: D3D12Core.pdb names the runtime's),
//   - what GetDeviceState answers when it is not "active" (the kernel's own reason for a lost device),
//   - every MarkDeviceAsError (the user-mode side declaring the device lost) with its frames.
// Cost with the switch on: one indirect call and two relaxed increments per kernel call.
#include "xs_todo.h"

#include <array>
#include <utility>

namespace xs {
namespace probe {
namespace {

const char* const kNames[] = {
    "SubmitCommand", "SubmitCommandToHwQueue", "SubmitSignalSyncObjectsToHwQueue", "SubmitWaitForSyncObjectsToHwQueue",
    "SignalSynchronizationObjectFromGpu", "SignalSynchronizationObjectFromGpu2", "WaitForSynchronizationObjectFromGpu",
    "SignalSynchronizationObjectFromCpu", "WaitForSynchronizationObjectFromCpu", "CreateSynchronizationObject",
    "DestroySynchronizationObject", "CreateAllocation", "DestroyAllocation2", "OpenResource", "OpenResourceFromNtHandle",
    "MakeResident", "Evict", "Lock2", "Unlock2", "MapGpuVirtualAddress", "ReserveGpuVirtualAddress", "FreeGpuVirtualAddress",
    "UpdateGpuVirtualAddress", "CreateContextVirtual", "DestroyContext", "CreateHwQueue", "DestroyHwQueue",
    "CreatePagingQueue", "DestroyPagingQueue", "UpdateAllocationProperty", "ReclaimAllocations2", "OfferAllocations",
    "Present", "PresentMultiPlaneOverlay3", "InvalidateCache", "ChangeVideoMemoryReservation", "GetDeviceState",
    "MarkDeviceAsError", "Render", "CreateDevice", "DestroyDevice", "SetContextSchedulingPriority", "FlushHeapTransitions",
    "CreateDoorbell", "NotifyWorkSubmission", "ConnectDoorbell", "SetVidPnSourceOwner", "Escape", "QueryVideoMemoryInfo",
    "GetResourcePresentPrivateDriverData", "QueryAllocationResidency", "QueryStatistics",
};
const uint32_t kCount = sizeof kNames / sizeof kNames[0];
typedef LONG(NTAPI* Stub)(void*, void*, void*, void*);
Stub g_original[kCount];
std::atomic<uint64_t> g_calls[kCount], g_failures[kCount];
uint32_t g_state_index = ~0u, g_mark_index = ~0u;
// The calling thread's latest kernel calls (what the driver did inside the submission that declared the device lost).
struct Recent {
    uint64_t begin, end;
    LONG status;
    uint32_t index;
    uint32_t words[4];   // the first words of the argument after the call
};
thread_local Recent t_recent[48];
thread_local uint32_t t_recent_n;
uint64_t now_ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}
void recent_print() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const uint64_t now = now_ticks();
    const uint32_t n = t_recent_n < 48 ? t_recent_n : 48;
    xl::log("d3d12_xs probe: the latest %u kernel calls of thread %lu (ms before now, name, status, ms inside, the "
            "argument's first words):", n, GetCurrentThreadId());
    for (uint32_t i = t_recent_n - n; i < t_recent_n; i++) {
        const Recent& r = t_recent[i % 48];
        xl::log("d3d12_xs probe:   -%10.3f ms D3DKMT%s -> %#lx, %.3f ms inside, %08x %08x %08x %08x",
                (now - r.begin) * 1000.0 / (double)f.QuadPart, kNames[r.index], r.status,
                (r.end - r.begin) * 1000.0 / (double)f.QuadPart, r.words[0], r.words[1], r.words[2], r.words[3]);
    }
}

void frames_text(char* text, size_t size, USHORT skip) {
    void* frames[24];
    const USHORT n = RtlCaptureStackBackTrace(skip, 24, frames, nullptr);
    size_t at = 0;
    text[0] = 0;
    for (USHORT i = 0; i < n && at + 80 < size; i++) {
        HMODULE module = nullptr;
        wchar_t path[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)frames[i], &module)) {
            GetModuleFileNameW(module, path, MAX_PATH);
        }
        const wchar_t* base = wcsrchr(path, 92);
        at += sprintf_s(text + at, size - at, " %ls+%#llx", base ? base + 1 : path,
                        (unsigned long long)((uintptr_t)frames[i] - (uintptr_t)module));
    }
}

LONG after(uint32_t index, LONG status, void* argument, uint64_t begin) {
    g_calls[index].fetch_add(1, std::memory_order_relaxed);
    Recent& recent = t_recent[t_recent_n++ % 48];
    recent.begin = begin;
    recent.end = now_ticks();
    recent.status = status;
    recent.index = index;
    if (argument && !IsBadReadPtr(argument, 16)) {
        memcpy(recent.words, argument, 16);
    }
    if (status < 0) {
        if (g_failures[index].fetch_add(1, std::memory_order_relaxed) < 6) {
            char text[1800];
            frames_text(text, sizeof text, 2);
            xl::log("d3d12_xs probe: KERNEL CALL FAILED: D3DKMT%s -> %#lx on thread %lu:%s", kNames[index], status,
                    GetCurrentThreadId(), text);
        }
    } else if (index == g_state_index && argument) {
        // D3DKMT_GETDEVICESTATE: the device, the kind of state asked (1: execution), the answer (1: active, 2: reset,
        // 3: hung, 4: stopped, 5: error out of memory, 6: error DMA fault, 7: error DMA page fault).
        const uint32_t* s = (const uint32_t*)argument;
        static std::atomic<long> said;
        if (s[1] == 1 && s[2] != 1 && said.fetch_add(1) < 8) {
            char text[1800];
            frames_text(text, sizeof text, 2);
            xl::log("d3d12_xs probe: THE KERNEL'S DEVICE STATE: execution state %u (2 reset, 3 hung, 4 stopped, 5 out of "
                    "memory, 6 DMA fault, 7 DMA page fault), asked by thread %lu:%s", s[2], GetCurrentThreadId(), text);
        }
    }
    return status;
}

template <uint32_t I> LONG NTAPI wrapper(void* a, void* b, void* c, void* d) {
    if (I == g_mark_index) {
        char text[1800];
        frames_text(text, sizeof text, 1);
        const uint32_t* m = (const uint32_t*)a;   // D3DKMT_MARKDEVICEASERROR: the device, the reason
        xl::log("d3d12_xs probe: D3DKMTMarkDeviceAsError(reason %u) by thread %lu:%s", m ? m[1] : 0, GetCurrentThreadId(), text);
        recent_print();
    }
    const uint64_t begin = now_ticks();
    return after(I, g_original[I](a, b, c, d), a, begin);
}
template <size_t... I> constexpr std::array<Stub, sizeof...(I)> wrappers(std::index_sequence<I...>) {
    return {{&wrapper<(uint32_t)I>...}};
}
const std::array<Stub, 64> kWrappers = wrappers(std::make_index_sequence<64>());

}  // namespace

void kernel_calls_watch() {
    static_assert(kCount <= 64, "more wrappers needed");
    HMODULE win32u = GetModuleHandleW(L"win32u.dll");
    unsigned char* copies = (unsigned char*)VirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!win32u || !copies) {
        xl::log("d3d12_xs probe: the kernel calls are not watched (win32u.dll %p, memory %p)", win32u, copies);
        return;
    }
    uint32_t hooked = 0;
    for (uint32_t i = 0; i < kCount; i++) {
        char name[96];
        sprintf_s(name, "NtGdiDdDDI%s", kNames[i]);
        unsigned char* stub = (unsigned char*)GetProcAddress(win32u, name);
        // mov r10, rcx; mov eax, <number>; ... syscall; ret (the whole stub lies within 32 bytes and ends with a ret).
        if (!stub || stub[0] != 0x4C || stub[1] != 0x8B || stub[2] != 0xD1 || stub[3] != 0xB8) {
            continue;
        }
        bool enters = false;
        for (uint32_t k = 8; k + 2 < 32 && !enters; k++) {
            enters = stub[k] == 0x0F && stub[k + 1] == 0x05 && stub[k + 2] == 0xC3;
        }
        if (!enters) {
            continue;
        }
        unsigned char* copy = copies + i * 32;
        memcpy(copy, stub, 32);
        g_original[i] = (Stub)copy;
        if (!strcmp(kNames[i], "GetDeviceState")) {
            g_state_index = i;
        }
        if (!strcmp(kNames[i], "MarkDeviceAsError")) {
            g_mark_index = i;
        }
        unsigned char jump[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};   // mov rax, <wrapper>; jmp rax
        const void* target = (const void*)kWrappers[i];
        memcpy(jump + 2, &target, 8);
        DWORD old = 0;
        if (VirtualProtect(stub, 12, PAGE_EXECUTE_READWRITE, &old)) {
            memcpy(stub, jump, 12);
            VirtualProtect(stub, 12, old, &old);
            FlushInstructionCache(GetCurrentProcess(), stub, 12);
            hooked++;
        }
    }
    FlushInstructionCache(GetCurrentProcess(), copies, 65536);
    xl::log("d3d12_xs probe: %u of %u kernel calls of the graphics stack are watched (failures, the device state, "
            "MarkDeviceAsError)", hooked, kCount);
}

void kernel_calls_report() {
    char line[1900];
    size_t at = 0;
    line[0] = 0;
    for (uint32_t i = 0; i < kCount && at + 90 < sizeof line; i++) {
        const uint64_t calls = g_calls[i].load(), failures = g_failures[i].load();
        if (calls) {
            at += sprintf_s(line + at, sizeof line - at, " %s %llu%s", kNames[i], (unsigned long long)calls, failures ? "" : "");
            if (failures) {
                at += sprintf_s(line + at, sizeof line - at, " (FAILED %llu)", (unsigned long long)failures);
            }
        }
    }
    xl::log("d3d12_xs probe: kernel calls so far:%s", line);
}

}  // namespace probe
}  // namespace xs
