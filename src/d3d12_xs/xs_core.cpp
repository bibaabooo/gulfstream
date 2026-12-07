// d3d12_xs: the module's entry points, the host device, counters, pools, and what every object has in common.
#include <cstdarg>
#include "xs_todo.h"
#include "xs_translate.h"
#include "xs_capture.h"
#include "xs_cost.h"
#include "xs_framedump.h"
#include "xs_gview.h"
#include <tlhelp32.h>

namespace xs {

Counters counters;
Host g_host;
Device g_device;

const char* const kind_names[K_Count] = {"device",   "queue",          "allocator", "list",
                                         "fence",    "descriptor heap", "resource",  "heap",
                                         "root signature", "pipeline", "blob",      "query heap",
                                         "command signature", "dxgi",  "other"};

// ---------------------------------------------------------------------------------------------------------------
// Pools
// ---------------------------------------------------------------------------------------------------------------
void* Pool::take() {
    AcquireSRWLockExclusive(&lock);
    if (!free_list) {
        const size_t slab = 64 * 1024;
        char* memory = (char*)VirtualAlloc(nullptr, slab, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!memory) {
            ReleaseSRWLockExclusive(&lock);
            return nullptr;
        }
        slabs++;
        counters.pool_bytes.fetch_add(slab, std::memory_order_relaxed);
        for (size_t at = 0; at + record <= slab; at += record) {
            *(void**)(memory + at) = free_list;
            free_list = memory + at;
        }
    }
    void* p = free_list;
    free_list = *(void**)p;
    ReleaseSRWLockExclusive(&lock);
    memset(p, 0, record);
    return p;
}

void Pool::give(void* p) {
    AcquireSRWLockExclusive(&lock);
    *(void**)p = free_list;
    free_list = p;
    ReleaseSRWLockExclusive(&lock);
}

// ---------------------------------------------------------------------------------------------------------------
// Counters
// ---------------------------------------------------------------------------------------------------------------
static const char* const call_names[] = {"draws", "dispatches", "pipelines", "root binds", "table binds",
                                         "vertex buffers", "index buffers", "barriers", "render targets",
                                         "clears", "copies", "other", "unresolved addresses",
                                         "draws left out (stand-in pipeline)",
                                         "draws left out (pipeline still being built)",
                                         "indexed draws left out (index buffer not backed)", "rectangle draws",
                                         "root views bound to the zero buffer", "tables bound to null entries",
                                         "draws run with unbacked vertex buffers", "draws run with zero root views",
                                         "dispatches run with zero root views", "resolved addresses",
                                         "tables beyond the host part copied into the bind ring", "mesh draws",
                                         "draws run reading a null root view placeholder",
                                         "dispatches run reading a null root view placeholder",
                                         "draws and dispatches run with an unchecked typed view outside a fixed table",
                                         "draws that set graphics channel classes", "of them with a float view",
                                         "binary32 log2", "binary32 exp2", "binary32 reciprocal", "RTV conversion",
                                         "float typed UNORM store", "PC Radeon volume rounding", "unknown float store format",
                                         "sRGB or BC1-5 decode through a twin",
                                         "root-far binds in an owned region", "root-far binds in a pinned region",
                                         "root-far binds in a paged run", "root-far binds in a BAR region",
                                         "root-far binds unresolved (every read through the directory)",
                                         "root-far binds with less than 64 KiB of room",
                                         "root-far binds with the same values again (not given)"};
static_assert(sizeof call_names / sizeof call_names[0] == sizeof(ListCalls) / 4);

// What DRED recorded (XL_D3D_DRED=1), once, when the host device is found removed.
static void dred_report() {
    static std::atomic<bool> done;
    if (done.exchange(true)) {
        return;
    }
    host::ID3D12DeviceRemovedExtendedData1* dred = nullptr;
    if (FAILED(g_host.device->QueryInterface(__uuidof(host::ID3D12DeviceRemovedExtendedData1), (void**)&dred))) {
        xl::log("d3d12_xs: no DRED data (start with XL_D3D_DRED=1)");
        return;
    }
    host::D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&fault))) {
        // An empty page-fault record supplies no address or allocation identity.
        if (!fault.PageFaultVA && !fault.pHeadExistingAllocationNode && !fault.pHeadRecentFreedAllocationNode) {
            xl::log("d3d12_xs DRED: no GPU page fault was recorded");
        } else {
            xl::log("d3d12_xs DRED: page fault at GPU address %#llx (allocation there: %s; freed lately there: %s)",
                    fault.PageFaultVA, fault.pHeadExistingAllocationNode ? "yes" : "none",
                    fault.pHeadRecentFreedAllocationNode ? "yes" : "none");
        }
        for (auto* a = fault.pHeadExistingAllocationNode; a; a = a->pNext) {
            xl::log("d3d12_xs DRED:   allocation of type %d at the fault: object %p", (int)a->AllocationType, a->pObject);
        }
    }
    host::D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs{};
    const HRESULT crumbs_hr = dred->GetAutoBreadcrumbsOutput1(&crumbs);
    if (FAILED(crumbs_hr) || !crumbs.pHeadAutoBreadcrumbNode) {
        // No list was in flight on the GPU as the driver saw it (or DRED has nothing): the removal did not come from
        // work the GPU was doing.
        xl::log("d3d12_xs DRED: no breadcrumbs (%#lx%s)", crumbs_hr, FAILED(crumbs_hr) ? "" : ", no list recorded any");
    }
    if (SUCCEEDED(crumbs_hr)) {
        // Every list that STOPPED (any number of them), finished ones only among the first 32 (the gates run had its
        // stopped list beyond the first 64 nodes the report printed).
        int nodes = 0;
        for (auto* n = crumbs.pHeadAutoBreadcrumbNode; n; n = n->pNext, nodes++) {
            UINT last = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
            if (last >= n->BreadcrumbCount && nodes >= 32) {
                continue;
            }
            char ops[400] = "";
            for (UINT i = last > 12 ? last - 12 : 0; i < n->BreadcrumbCount && i < last + 12; i++) {
                sprintf_s(ops + strlen(ops), sizeof ops - strlen(ops), i == last ? " [%d]" : " %d", (int)n->pCommandHistory[i]);
            }
            xl::log("d3d12_xs DRED: host list %p on host queue %p %s %u of %u commands: ops%s", n->pCommandList,
                    n->pCommandQueue, last >= n->BreadcrumbCount ? "finished" : "STOPPED after", last,
                    n->BreadcrumbCount, ops);
            if (last < n->BreadcrumbCount) {
                // Our own journal of that recording (xs_list.cpp): one record per marker (SETMARKER, operation 0).
                uint32_t markers = 0, done = 0;
                for (UINT i = 0; i < n->BreadcrumbCount; i++) {
                    markers += n->pCommandHistory[i] == 0;
                    done += n->pCommandHistory[i] == 0 && i < last;
                }
                if (markers) {
                    // `last` commands are finished: the one in flight is command `last`; its marker precedes it.
                    dred_journal_print(n->pCommandList, markers, done ? done - (n->pCommandHistory[last] != 0) : 0, n);
                }
            }
            if (last < n->BreadcrumbCount && n->BreadcrumbContextsCount) {
                // The markers around the command it stopped at (xs_list.cpp dred_marker): the work in flight.
                for (UINT c = 0; c < n->BreadcrumbContextsCount; c++) {
                    const host::D3D12_DRED_BREADCRUMB_CONTEXT& x = n->pBreadcrumbContexts[c];
                    if (x.BreadcrumbIndex + 8 >= last && x.BreadcrumbIndex <= last + 4 && x.pContextString) {
                        xl::log("d3d12_xs DRED:   %s command %u: %ls", x.BreadcrumbIndex == last ? "->" : "  ",
                                x.BreadcrumbIndex, x.pContextString);
                    }
                }
            }
        }
    }
    dred->Release();
}

// The host debug layer's latest messages (XL_D3D_DEBUG=1; kept whatever host_message shows of them): printed when the
// device is lost and when the layer raises its break exception, so that the message that names the cause is in the log
// even when it is the 5th of its number.
static void debug_messages_dump(const char* why);

// ---------------------------------------------------------------------------------------------------------------
// The probe (XL_D3D_PROBE=1, xs.h): a ring of the latest host calls outside command lists.
// ---------------------------------------------------------------------------------------------------------------
namespace probe {
bool on = false;
uint32_t skip_count;
uint64_t skip_keys[8];
std::atomic<uint64_t> skipped;
struct Entry {
    uint64_t ticks;
    const char* site;
    uint64_t a, b;
    uint32_t thread;
};
static const uint32_t kRing = 4096;
static Entry g_ring[kRing];
static std::atomic<uint64_t> g_next;
static std::atomic<bool> g_named;

void note(const char* site, uint64_t a, uint64_t b) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    Entry& e = g_ring[g_next.fetch_add(1, std::memory_order_relaxed) % kRing];
    e.ticks = (uint64_t)now.QuadPart;
    e.site = site;
    e.a = a;
    e.b = b;
    e.thread = GetCurrentThreadId();
    if (g_host.device && !g_named.load(std::memory_order_relaxed)) {
        const HRESULT reason = g_host.device->GetDeviceRemovedReason();
        if (FAILED(reason) && !g_named.exchange(true)) {
            xl::log("d3d12_xs probe: THE FIRST SITE THAT FOUND THE DEVICE REMOVED: %s (a %#llx, b %#llx), reason %#lx",
                    site, (unsigned long long)a, (unsigned long long)b, reason);
            host_device_lost(site, reason);
        }
    }
}

struct LastCall {
    const char* site;
    void* resource;
    uint32_t format, dimension;
    uint64_t extra;
};
static thread_local LastCall t_last;
void last(const char* site, void* resource, uint32_t format, uint32_t dimension, uint64_t extra) {
    t_last = {site, resource, format, dimension, extra};
}
void done() {
    if (!g_host.device || g_named.load(std::memory_order_relaxed)) {
        return;
    }
    const HRESULT reason = g_host.device->GetDeviceRemovedReason();
    if (SUCCEEDED(reason) || g_named.exchange(true)) {
        return;
    }
    const LastCall c = t_last;
    xl::log("d3d12_xs probe: THE DEVICE IS REMOVED RIGHT AFTER THIS THREAD'S DESCRIPTOR CALL (reason %#lx): %s; view format %u, "
            "view dimension (or heap type / window) %u, extra %#llx; host resource %p",
            reason, c.site ? c.site : "?", c.format, c.dimension, (unsigned long long)c.extra, c.resource);
    if (c.resource) {
        const host::D3D12_RESOURCE_DESC d = ((host::ID3D12Resource*)c.resource)->GetDesc();
        host::D3D12_HEAP_PROPERTIES hp{};
        host::D3D12_HEAP_FLAGS hf{};
        const HRESULT heap = ((host::ID3D12Resource*)c.resource)->GetHeapProperties(&hp, &hf);
        xl::log("d3d12_xs probe: that resource: dimension %d, format %d, %llu x %u x %u, %u mips, %u samples, flags %#x, layout %d, "
                "heap %s (type %d)",
                (int)d.Dimension, (int)d.Format, (unsigned long long)d.Width, d.Height, (unsigned)d.DepthOrArraySize,
                (unsigned)d.MipLevels, d.SampleDesc.Count, (unsigned)d.Flags, (int)d.Layout,
                SUCCEEDED(heap) ? "placed or committed" : "none (reserved)", (int)hp.Type);
    }
    host_device_lost(c.site ? c.site : "a descriptor call", reason);
}

// A site that is called too often for the ring (descriptor writes): only asks whether the device is still there.
void check(const char* site, uint64_t a, uint64_t b) {
    if (g_host.device && !g_named.load(std::memory_order_relaxed)) {
        const HRESULT reason = g_host.device->GetDeviceRemovedReason();
        if (FAILED(reason) && !g_named.exchange(true)) {
            xl::log("d3d12_xs probe: THE FIRST SITE THAT FOUND THE DEVICE REMOVED: %s (a %#llx, b %#llx), reason %#lx",
                    site, (unsigned long long)a, (unsigned long long)b, reason);
            host_device_lost(site, reason);
        }
    }
}

void report() {
    if (!on) {
        return;
    }
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    kernel_calls_report();
    if (skip_count) {
        xl::log("d3d12_xs probe: binds of the %u skipped compute program(s) answered as stand-ins: %llu", skip_count, skipped.load());
    }
    const uint64_t end = g_next.load();
    const uint64_t count = end < 700 ? end : 700;
    xl::log("d3d12_xs probe: the last %llu of %llu host calls noted (ms before now, thread, site, a, b):",
            (unsigned long long)count, (unsigned long long)end);
    for (uint64_t i = end - count; i < end; i++) {
        const Entry& e = g_ring[i % kRing];
        xl::log("d3d12_xs probe: -%9.3f ms [%6lu] %s %#llx %#llx",
                ((uint64_t)now.QuadPart - e.ticks) * 1000.0 / (double)frequency.QuadPart, (unsigned long)e.thread,
                e.site ? e.site : "?", (unsigned long long)e.a, (unsigned long long)e.b);
    }
}

// Where every other thread stands. A thread is suspended only while its frames are read (no log call, no allocation
// in that window: the thread may hold the log's or the heap's lock).
static void stacks() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return;
    }
    struct Seen {
        DWORD id;
        USHORT n;
        void* frames[40];
    };
    static Seen seen[512];
    uint32_t count = 0;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof entry;
    const DWORD process = GetCurrentProcessId(), self = GetCurrentThreadId();
    for (BOOL more = Thread32First(snapshot, &entry); more && count < 512; more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != process || entry.th32ThreadID == self) {
            continue;
        }
        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
        if (!thread) {
            continue;
        }
        Seen& s = seen[count];
        s.id = entry.th32ThreadID;
        s.n = 0;
        if (SuspendThread(thread) != (DWORD)-1) {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(thread, &context)) {
                while (s.n < 40 && context.Rip) {
                    s.frames[s.n++] = (void*)context.Rip;
                    DWORD64 base = 0;
                    PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
                    if (!function) {   // a leaf: the return address is at the stack pointer
                        if (IsBadReadPtr((void*)context.Rsp, 8)) {
                            break;
                        }
                        context.Rip = *(DWORD64*)context.Rsp;
                        context.Rsp += 8;
                        continue;
                    }
                    void* handler_data = nullptr;
                    DWORD64 establisher = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler_data, &establisher, nullptr);
                }
            }
            ResumeThread(thread);
            count++;
        }
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
    xl::log("d3d12_xs probe: %u other threads, their frames (innermost first):", count);
    for (uint32_t i = 0; i < count; i++) {
        char text[1900];
        int at = 0;
        HMODULE last = nullptr;
        wchar_t name[MAX_PATH] = L"?";
        const wchar_t* base = name;
        for (USHORT k = 0; k < seen[i].n && at < 1800; k++) {
            HMODULE module = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    (LPCWSTR)seen[i].frames[k], &module)) {
                module = nullptr;
            }
            if (module != last || !k) {
                last = module;
                name[0] = L'?';
                name[1] = 0;
                if (module) {
                    GetModuleFileNameW(module, name, MAX_PATH);
                }
                base = wcsrchr(name, L'\\');
                base = base ? base + 1 : name;
            }
            at += sprintf_s(text + at, sizeof text - at, " %ls+%#llx", base,
                            (unsigned long long)((uintptr_t)seen[i].frames[k] - (uintptr_t)module));
        }
        xl::log("d3d12_xs probe: thread %lu:%s", (unsigned long)seen[i].id, text);
    }
}

// Exceptions raised inside the host's graphics modules (the driver, its compiler, the runtime) or thrown as C++
// exceptions anywhere: a driver that catches its own fault and reports the device removed leaves no other trace.
// First-chance only, nothing is handled here. Faults in title code (the write watch's) are not looked at.
// XL_D3D_PROBE_NV=1 (with XL_D3D_PROBE=1; the user-mode driver nvwgf2umx.dll of 32.0.16.2114 ONLY: the offsets are
// that file's): four points inside the driver's ExecuteCommandLists are watched through the submitting thread's debug
// registers, and the result in EAX at each is logged when it is not "nothing special": which step of the driver's
// submission says no when it reports the device removed.
static uintptr_t g_nv_base;
static const uint32_t kNvPoints[4] = {0x8c3a1c, 0x87ef9f, 0x8812af, 0x87f6f0};
static const char* const kNvNames[4] = {"the submission as a whole", "the driver's look at the lists (1: needs the other context)",
                                        "its check of the other queues of the group (1: one has work pending)",
                                        "(the check's entry)"};
// What the check was given (its entry: the device's scheduler object, the queue, the lists), kept per thread, and what
// it looked at, read when it answers 1: each list's two marks (it used an object another context owns; it holds
// objects others may need), the group's sticky mark, and for every other queue of the group how far its context has
// got against the value the queue wants reached. Offsets of nvwgf2umx.dll 32.0.16.2114, read with care.
static thread_local uintptr_t t_nv_a1, t_nv_queue, t_nv_lists;
static thread_local uint32_t t_nv_count;
template <typename T> static bool nv_read(uintptr_t at, T* out) {
    if (!at || IsBadReadPtr((const void*)at, sizeof(T))) {
        return false;
    }
    memcpy(out, (const void*)at, sizeof(T));
    return true;
}
// The lists of the submission this thread is inside whose counter in the driver is not zero: what they recorded.
static void nv_counted_lists();
static void nv_check_dump() {
    uint32_t group = 0;
    uint8_t group_flags = 0, device_flag = 0;
    nv_read(t_nv_queue + 0x94, &group);
    nv_read(t_nv_a1 + (uintptr_t)group * 160 + 288, &group_flags);
    nv_read(t_nv_a1 + 0x2888, &device_flag);
    xl::log("d3d12_xs probe: NVIDIA check: queue %#llx, group %u (its marks %#x), device mark %#x, %u list(s):",
            (unsigned long long)t_nv_queue, group, group_flags, device_flag, t_nv_count);
    for (uint32_t i = 0; i < t_nv_count && i < 24; i++) {
        uintptr_t list = 0;
        uint32_t used_foreign = 0, flags = 0;
        uint64_t holds = 0;
        if (nv_read(t_nv_lists + (uintptr_t)i * 8, &list)) {
            nv_read(list + 0x2f0, &used_foreign);
            nv_read(list + 0x390, &holds);
            nv_read(list + 0x3a0, &flags);
        }
        xl::log("d3d12_xs probe: NVIDIA check:   list %u (%#llx): used an object of another context %u, holds %#llx, flags %#x",
                i, (unsigned long long)list, used_foreign, (unsigned long long)holds, flags);
    }
    uintptr_t node = 0;
    nv_read(t_nv_a1 + (uintptr_t)group * 160 + 136, &node);
    for (uint32_t n = 0; node && n < 16; n++) {
        uintptr_t queue = 0, next = 0, context_holder = 0, context = 0;
        uint64_t reached = 0, reached2 = 0, wanted = 0;
        uint8_t busy = 0;
        nv_read(node, &queue);
        nv_read(node + 8, &next);
        if (nv_read(queue + 8, &context_holder) && nv_read(context_holder + 0xc938, &context)) {
            nv_read(context + 0x198, &reached);
            nv_read(context + 0x328, &reached2);
        }
        nv_read(queue + 0x108, &wanted);
        nv_read(queue + 0xa1, &busy);
        xl::log("d3d12_xs probe: NVIDIA check:   queue %#llx%s: wanted %llu, its context has reached %llu (seen %llu), mark %u%s",
                (unsigned long long)queue, queue == t_nv_queue ? " (this one)" : "", (unsigned long long)wanted,
                (unsigned long long)reached, (unsigned long long)reached2, busy,
                queue != t_nv_queue && (reached < wanted || busy) ? "  <-- PENDING" : "");
        node = next;
    }
}
static bool g_nv_watch;
static void nv_arm() {
    static thread_local bool armed;
    if (armed || !g_nv_watch) {
        return;
    }
    armed = true;
    if (!g_nv_base) {
        g_nv_base = (uintptr_t)GetModuleHandleW(L"nvwgf2umx.dll");
    }
    if (!g_nv_base) {
        return;
    }
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(GetCurrentThread(), &c)) {
        c.Dr0 = g_nv_base + kNvPoints[0];
        c.Dr1 = g_nv_base + kNvPoints[1];
        c.Dr2 = g_nv_base + kNvPoints[2];
        c.Dr3 = g_nv_base + kNvPoints[3];
        c.Dr7 = (c.Dr7 & ~0xFFFF00FFull) | 0x55;   // the four, local, on execution
        SetThreadContext(GetCurrentThread(), &c);
    }
}
static LONG CALLBACK on_exception(EXCEPTION_POINTERS* info) {
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code == 0x80000004u && g_nv_watch && g_nv_base) {   // single step: one of the four points
        const uintptr_t at = (uintptr_t)info->ExceptionRecord->ExceptionAddress;
        for (int i = 0; i < 4; i++) {
            if (at == g_nv_base + kNvPoints[i]) {
                const int32_t eax = (int32_t)info->ContextRecord->Rax;
                if (i == 3) {   // the check's entry: its arguments
                    t_nv_a1 = (uintptr_t)info->ContextRecord->Rcx;
                    t_nv_queue = (uintptr_t)info->ContextRecord->Rdx;
                    t_nv_count = (uint32_t)info->ContextRecord->R8;
                    t_nv_lists = (uintptr_t)info->ContextRecord->R9;
                    info->ContextRecord->EFlags |= 0x10000;
                    info->ContextRecord->Dr6 = 0;
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
                static std::atomic<long> dumped, all;
                static const long every = [] {   // XL_D3D_PROBE_NV=<n> above 1: the first n checks are shown whatever they say
                    wchar_t v[16];
                    return GetEnvironmentVariableW(L"XL_D3D_PROBE_NV", v, 16) ? _wtol(v) : 0;
                }();
                if (i == 2 && ((eax == 1 && dumped.fetch_add(1) < 3) || (every > 1 && all.fetch_add(1) < every))) {
                    nv_check_dump();
                }
                if (i == 2) {
                    nv_counted_lists();
                }
                static std::atomic<long> said[4], seen[4];
                const bool special = (i == 0 ? eax < 0 : eax != 0) || seen[i].fetch_add(1) < 2;   // (the first two: it works)
                if (special && said[i].fetch_add(1) < 14) {
                    xl::log("d3d12_xs probe: NVIDIA ExecuteCommandLists, thread %lu: %s -> %#x", GetCurrentThreadId(),
                            kNvNames[i], (unsigned)eax);
                }
                info->ContextRecord->EFlags |= 0x10000;   // resume past the point
                info->ContextRecord->Dr6 = 0;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }
    if (code == 0x40010006u && info->ExceptionRecord->NumberParameters >= 2) {
        // Debug output (OutputDebugStringA raises this first, with or without a debugger). The host's runtime says
        // "D3D12: Removing Device." this way on the thread that removes the device, also without its debug layer: the
        // text and that thread's frames name the call that did it (the removal itself calls nothing in the kernel).
        const char* text = (const char*)info->ExceptionRecord->ExceptionInformation[1];
        const size_t length = (size_t)info->ExceptionRecord->ExceptionInformation[0];
        static std::atomic<long> shown;
        if (text && length > 6 && length < 4096 && !IsBadReadPtr(text, length) &&
            shown.fetch_add(1) < 60) {   // (every text: the first 60)
            void* frames[48];
            const USHORT n = RtlCaptureStackBackTrace(0, 48, frames, nullptr);
            char stack[1900];
            int len = 0;
            for (USHORT i = 0; i < n && len < 1800; i++) {
                HMODULE m = nullptr;
                wchar_t path[MAX_PATH] = L"?";
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)frames[i], &m)) {
                    GetModuleFileNameW(m, path, MAX_PATH);
                }
                const wchar_t* b = wcsrchr(path, 92);
                len += sprintf_s(stack + len, sizeof stack - len, " %ls+%#llx", b ? b + 1 : path,
                                 (unsigned long long)((uintptr_t)frames[i] - (uintptr_t)m));
            }
            xl::log("d3d12_xs probe: HOST DEBUG OUTPUT on thread %lu: %.300s", GetCurrentThreadId(), text);
            xl::log("d3d12_xs probe: its frames:%s", stack);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (code == 0x87Du && g_host.debug_layer) {
        // The host debug layer's break on a message (it breaks on the device's removal by default): unhandled it ends
        // the process with exit code 0x87d and nothing in the log (the heap windows' world run of 2026-12-02). Said
        // with the layer's latest messages, then continued: our own check of the device ends the process with the reason.
        static std::atomic<long> breaks;
        if (breaks.fetch_add(1) < 4) {
            const EXCEPTION_RECORD* r = info->ExceptionRecord;
            xl::log("d3d12_xs: the host debug layer raised its break exception 0x87D (%lu parameters: %#llx %#llx %#llx) on "
                    "thread %lu: continued",
                    r->NumberParameters, (unsigned long long)(r->NumberParameters > 0 ? r->ExceptionInformation[0] : 0),
                    (unsigned long long)(r->NumberParameters > 1 ? r->ExceptionInformation[1] : 0),
                    (unsigned long long)(r->NumberParameters > 2 ? r->ExceptionInformation[2] : 0), GetCurrentThreadId());
            debug_messages_dump("the debug layer's break");
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code < 0xC0000000u && code != 0xE06D7363u) {
        return EXCEPTION_CONTINUE_SEARCH;   // debug output, thread names, breakpoints
    }
    void* frames[40];
    const USHORT n = RtlCaptureStackBackTrace(0, 40, frames, nullptr);
    bool graphics = false;
    if (code == 0xE06D7363u) {   // a C++ exception: only one thrown from inside the driver
        for (USHORT i = 0; i < n && i < 14 && !graphics; i++) {
            HMODULE m = nullptr;
            wchar_t path[MAX_PATH] = L"?";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)frames[i], &m)) {
                GetModuleFileNameW(m, path, MAX_PATH);
            }
            const wchar_t* b = wcsrchr(path, 92);
            graphics = !_wcsnicmp(b ? b + 1 : path, L"nv", 2);
        }
    }
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    void* at = info->ExceptionRecord->ExceptionAddress;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)at, &module)) {
        GetModuleFileNameW(module, name, MAX_PATH);
    }
    const wchar_t* base = wcsrchr(name, L'\\');
    base = base ? base + 1 : name;
    if (!_wcsnicmp(base, L"nv", 2) || !_wcsnicmp(base, L"d3d12", 5) || !_wcsnicmp(base, L"dxgi", 4) || !_wcsnicmp(base, L"dxil", 4)) {
        graphics = true;
    }
    static std::atomic<long> said;
    if (!graphics || said.fetch_add(1) >= 24) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    char text[1900];
    int len = 0;
    for (USHORT i = 0; i < n && len < 1800; i++) {
        HMODULE m = nullptr;
        wchar_t path[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)frames[i], &m)) {
            GetModuleFileNameW(m, path, MAX_PATH);
        }
        const wchar_t* b = wcsrchr(path, L'\\');
        len += sprintf_s(text + len, sizeof text - len, " %ls+%#llx", b ? b + 1 : path,
                         (unsigned long long)((uintptr_t)frames[i] - (uintptr_t)m));
    }
    xl::log("d3d12_xs probe: EXCEPTION %#lx at %ls+%#llx (parameters %#llx %#llx) on thread %lu:%s", code, base,
            (unsigned long long)((uintptr_t)at - (uintptr_t)module),
            (unsigned long long)(info->ExceptionRecord->NumberParameters > 0 ? info->ExceptionRecord->ExceptionInformation[0] : 0),
            (unsigned long long)(info->ExceptionRecord->NumberParameters > 1 ? info->ExceptionRecord->ExceptionInformation[1] : 0),
            GetCurrentThreadId(), text);
    return EXCEPTION_CONTINUE_SEARCH;
}
void exceptions_watch() { AddVectoredExceptionHandler(1, on_exception); }

// What recordings do to host resources (list_note).
struct Note {
    const void* list;
    const char* what;
    host::ID3D12Resource *a, *b;
    uint32_t info;
    uint8_t dimension[2], heap[2];   // heap: the host heap type, 0xFF: none (a reserved resource)
    uint16_t format[2];
    uint32_t flags[2], width[2], height[2];
};
static const uint32_t kNotes = 1u << 15;
static Note g_notes[kNotes];
static std::atomic<uint64_t> g_note_next;
void list_note(const void* host_list, const char* what, host::ID3D12Resource* a, host::ID3D12Resource* b, uint32_t info) {
    Note& n = g_notes[g_note_next.fetch_add(1, std::memory_order_relaxed) % kNotes];
    n.list = host_list;
    n.what = what;
    n.a = a;
    n.b = b;
    n.info = info;
    host::ID3D12Resource* r[2] = {a, b};
    for (int i = 0; i < 2; i++) {
        n.dimension[i] = 0;
        if (r[i]) {
            const host::D3D12_RESOURCE_DESC d = r[i]->GetDesc();
            host::D3D12_HEAP_PROPERTIES hp{};
            host::D3D12_HEAP_FLAGS hf{};
            n.heap[i] = SUCCEEDED(r[i]->GetHeapProperties(&hp, &hf)) ? (uint8_t)hp.Type : 0xFF;
            n.dimension[i] = (uint8_t)d.Dimension;
            n.format[i] = (uint16_t)d.Format;
            n.flags[i] = (uint32_t)d.Flags;
            n.width[i] = (uint32_t)d.Width;
            n.height[i] = d.Height;
        }
    }
}
void list_notes_print(const void* host_list) {
    const uint64_t end = g_note_next.load();
    const uint64_t from = end > kNotes ? end - kNotes : 0;
    uint64_t first = end;
    for (uint64_t i = end; i-- > from;) {   // back to the recording's reset
        const Note& n = g_notes[i % kNotes];
        if (n.list == host_list) {
            first = i;
            if (n.what && !strcmp(n.what, "reset")) {
                break;
            }
        }
    }
    uint32_t shown = 0;
    for (uint64_t i = first; i < end && shown < 120; i++) {
        const Note& n = g_notes[i % kNotes];
        if (n.list != host_list) {
            continue;
        }
        shown++;
        char text[2][120] = {"", ""};
        host::ID3D12Resource* r[2] = {n.a, n.b};
        for (int k = 0; k < 2; k++) {
            if (r[k]) {
                sprintf_s(text[k], " %p (dimension %u, %u x %u, format %u, flags %#x, heap type %s%u)", r[k], n.dimension[k],
                          n.width[k], n.height[k], n.format[k], n.flags[k], n.heap[k] == 0xFF ? "none: RESERVED " : "",
                          n.heap[k] == 0xFF ? 0 : n.heap[k]);
            }
        }
        xl::log("d3d12_xs probe:   list %p: %s (%u)%s%s%s", host_list, n.what, n.info, text[0], n.b ? " <-" : "", text[1]);
    }
    if (!shown) {
        xl::log("d3d12_xs probe:   list %p: nothing noted (no copy, clear or target since the ring began)", host_list);
    }
}

// Submissions in flight.
struct InFlight {
    std::atomic<uint32_t> thread;   // 0: free
    const void* queue;
    uint32_t type, count;
    void* lists[8];
    uint64_t ticks;
};
static InFlight g_in_flight[32];
uint32_t execute_begin(const void* queue, uint32_t queue_type, void* const* host_lists, uint32_t count) {
    nv_arm();
    const uint32_t thread = GetCurrentThreadId();
    for (uint32_t i = 0; i < 32; i++) {
        uint32_t none = 0;
        if (g_in_flight[i].thread.compare_exchange_strong(none, thread)) {
            InFlight& f = g_in_flight[i];
            f.queue = queue;
            f.type = queue_type;
            f.count = count;
            for (uint32_t k = 0; k < 8; k++) {
                f.lists[k] = k < count ? host_lists[k] : nullptr;
            }
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            f.ticks = (uint64_t)now.QuadPart;
            return i + 1;
        }
    }
    return 0;
}
// The latest submissions that returned (the driver's check also looks at the submission before, of another queue).
struct Done {
    const void* queue;
    uint32_t type, count;
    void* lists[8];
};
static Done g_done[16];
static std::atomic<uint32_t> g_done_next;
void execute_end(uint32_t slot) {
    if (slot) {
        InFlight& f = g_in_flight[slot - 1];
        Done& d = g_done[g_done_next.fetch_add(1, std::memory_order_relaxed) % 16];
        d.queue = f.queue;
        d.type = f.type;
        d.count = f.count;
        memcpy(d.lists, f.lists, sizeof d.lists);
        f.thread.store(0, std::memory_order_release);
    }
}
// One thread's frames, read while it is suspended (no log call, no allocation in that window).
static USHORT frames_of(DWORD thread_id, void** frames, USHORT most) {
    USHORT n = 0;
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, thread_id);
    if (!thread) {
        return 0;
    }
    if (SuspendThread(thread) != (DWORD)-1) {
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(thread, &context)) {
            while (n < most && context.Rip) {
                frames[n++] = (void*)context.Rip;
                DWORD64 base = 0;
                PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
                if (!function) {
                    if (IsBadReadPtr((void*)context.Rsp, 8)) {
                        break;
                    }
                    context.Rip = *(DWORD64*)context.Rsp;
                    context.Rsp += 8;
                    continue;
                }
                void* handler_data = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler_data, &establisher, nullptr);
            }
        }
        ResumeThread(thread);
    }
    CloseHandle(thread);
    return n;
}
// The sampler: a submission that has been inside the host's ExecuteCommandLists for more than a few milliseconds is
// looked at (its thread's frames, at 4, 12 and 28 ms): what the driver does in a submission that ends with the device
// declared removed. At most 96 samples per run.
static DWORD WINAPI sampler(void*) {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    static uint64_t sampled_ticks[32];
    static uint8_t sampled_count[32];
    uint32_t total = 0;
    while (total < 96) {
        Sleep(2);
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        for (uint32_t i = 0; i < 32 && total < 96; i++) {
            InFlight& f = g_in_flight[i];
            const uint32_t thread = f.thread.load(std::memory_order_acquire);
            if (!thread) {
                continue;
            }
            const uint64_t begun = f.ticks;
            if (sampled_ticks[i] != begun) {
                sampled_ticks[i] = begun;
                sampled_count[i] = 0;
            }
            const double ms = ((uint64_t)now.QuadPart - begun) * 1000.0 / (double)frequency.QuadPart;
            static const double due[3] = {4.0, 12.0, 28.0};
            if (sampled_count[i] >= 3 || ms < due[sampled_count[i]] || ms > 100000.0) {
                continue;
            }
            void* frames[40];
            const USHORT n = frames_of(thread, frames, 40);
            if (f.thread.load(std::memory_order_acquire) != thread || f.ticks != begun) {
                continue;   // it ended meanwhile: the frames are of something else
            }
            sampled_count[i]++;
            total++;
            char text[1900];
            int at = 0;
            for (USHORT k = 0; k < n && at < 1800; k++) {
                HMODULE module = nullptr;
                wchar_t name[MAX_PATH] = L"?";
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       (LPCWSTR)frames[k], &module)) {
                    GetModuleFileNameW(module, name, MAX_PATH);
                }
                const wchar_t* base = wcsrchr(name, 92);
                at += sprintf_s(text + at, sizeof text - at, " %ls+%#llx", base ? base + 1 : name,
                                (unsigned long long)((uintptr_t)frames[k] - (uintptr_t)module));
            }
            xl::log("d3d12_xs probe: SAMPLE: thread %u, %.1f ms inside ExecuteCommandLists of queue %p (type %u, %u lists):%s",
                    thread, ms, f.queue, f.type, f.count, text);
        }
    }
    return 0;
}
void sampler_start() { CloseHandle(CreateThread(nullptr, 0, sampler, nullptr, 0, nullptr)); }

static void in_flight_report() {
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    uint32_t found = 0;
    for (uint32_t i = 0; i < 32; i++) {
        const InFlight& f = g_in_flight[i];
        const uint32_t thread = f.thread.load(std::memory_order_acquire);
        if (!thread) {
            continue;
        }
        found++;
        xl::log("d3d12_xs probe: IN FLIGHT: thread %u has been inside the host's ExecuteCommandLists of queue %p (type %u) "
                "with %u list(s) for %.3f ms; the first lists' recordings follow",
                thread, f.queue, f.type, f.count, ((uint64_t)now.QuadPart - f.ticks) * 1000.0 / (double)frequency.QuadPart);
        for (uint32_t k = 0; k < 8 && k < f.count; k++) {
            dred_journal_print_latest(f.lists[k], 12);
            list_notes_print(f.lists[k]);
        }
    }
    if (!found) {
        xl::log("d3d12_xs probe: no ExecuteCommandLists of title lists is in flight");
    }
    const uint32_t end = g_done_next.load();
    for (uint32_t i = end > 8 ? end - 8 : 0; i < end; i++) {
        const Done& d = g_done[i % 16];
        xl::log("d3d12_xs probe: BEFORE IT (%u back): queue %p (type %u), %u list(s):", end - i, d.queue, d.type, d.count);
        for (uint32_t k = 0; k < 8 && k < d.count; k++) {
            list_notes_print(d.lists[k]);
        }
    }
}

static void nv_counted_lists() {
    static std::atomic<long> shown;
    if (shown.load(std::memory_order_relaxed) >= 40) {
        return;
    }
    const uint32_t me = GetCurrentThreadId();
    const InFlight* mine = nullptr;
    for (uint32_t i = 0; i < 32; i++) {
        if (g_in_flight[i].thread.load(std::memory_order_relaxed) == me) {
            mine = &g_in_flight[i];
        }
    }
    for (uint32_t i = 0; i < t_nv_count && i < 8; i++) {
        uintptr_t list = 0;
        uint32_t counted = 0;
        if (!nv_read(t_nv_lists + (uintptr_t)i * 8, &list) || !nv_read(list + 0x2f0, &counted) || !counted) {
            continue;
        }
        if (shown.fetch_add(1) >= 40) {
            return;
        }
        void* host_list = mine && mine->count == t_nv_count ? mine->lists[i] : nullptr;
        xl::log("d3d12_xs probe: NVIDIA counter %u on list %u of %u (host list %p, queue %p type %u, frame %llu): it recorded:",
                counted, i, t_nv_count, host_list, mine ? mine->queue : nullptr, mine ? mine->type : 0,
                (unsigned long long)counters.frames.load());
        if (host_list) {
            list_notes_print(host_list);
            dred_journal_print_latest(host_list, 6);
        }
    }
}

void stall(const char* what) {
    static std::atomic<bool> once;
    if (!on || once.exchange(true)) {
        return;
    }
    xl::log("d3d12_xs probe: A HOST QUEUE STOPPED (%s): the ring and every thread's frames follow", what);
    report();
    stacks();
}
}  // namespace probe

static std::atomic<uint64_t> g_own_close_failed;
void own_close_failed(const char* site, HRESULT hr, void* list) {
    if (g_own_close_failed.fetch_add(1, std::memory_order_relaxed) < 8) {
        xl::log("d3d12_xs: Close of a list of OURS failed: %s, host list %p: %#lx (frame %llu, thread %lu); the host removes "
                "the device when such a list is executed",
                site, list, hr, (unsigned long long)counters.frames.load(), GetCurrentThreadId());
    }
}

static std::atomic<bool> g_ending;   // host_device_lost / host_fatal: the end runs once
void host_device_lost(const char* where, HRESULT reason) {
    if (g_ending.exchange(true)) {
        return;
    }
    if (probe::on) {
        // First of all, where every thread stands: the thread whose call made the runtime remove the device is most
        // likely still inside that call (the removal is found by whichever thread asks next, microseconds later).
        xl::log("d3d12_xs probe: the device is lost (found in %s, reason %#lx): every thread's frames follow", where, reason);
        probe::stacks();
        xl::log("d3d12_xs probe: the device is lost (found in %s, reason %#lx)", where, reason);
        probe::in_flight_report();
    }
    probe::report();
    xl::log("d3d12_xs: THE HOST DEVICE IS LOST (found in %s): %#lx%s", where, reason,
            reason == (HRESULT)0x887A0006 ? " = DXGI_ERROR_DEVICE_HUNG (the GPU timed out: TDR)"
            : reason == (HRESULT)0x887A0005 ? " = DXGI_ERROR_DEVICE_REMOVED"
            : reason == (HRESULT)0x887A0007 ? " = DXGI_ERROR_DEVICE_RESET"
            : reason == (HRESULT)0x887A0020 ? " = DXGI_ERROR_DRIVER_INTERNAL_ERROR" : "");
    dred_report();
    debug_messages_dump("the device is lost");
    log_counters("host device lost");
    wchar_t value[8];
    if (GetEnvironmentVariableW(L"XL_D3D_LOST_CONTINUE", value, 8) && value[0] == L'1') {
        return;
    }
    xl::log("d3d12_xs: ending the process (exit code %#lx) instead of submitting to a lost device", reason);
    TerminateProcess(GetCurrentProcess(), (UINT)reason);
}

// The same end for a named reason that is not a lost device (xs_sync.cpp: a gate whose wait-for graph closes, or a
// starved gate). Called with no lock of ours held (audit of 5430621, point 3: TerminateProcess under the items' lock
// skipped the counters and the debug messages).
void host_fatal(const char* why, HRESULT code) {
    if (g_ending.exchange(true)) {
        return;
    }
    xl::log("d3d12_xs: ENDING THE PROCESS: %s (exit code %#lx)", why, code);
    // A watchdog first (audit S5): the reports below run on the completion thread and take locks of the layer
    // (counters, queue table); if one of them is held by a thread that waits for this one, the process still ends
    // 5 s later with the same code.
    static HRESULT watchdog_code;
    watchdog_code = code;
    if (HANDLE w = CreateThread(nullptr, 0,
                                [](void*) -> DWORD {
                                    Sleep(5000);
                                    xl::log("d3d12_xs: the end's reports took more than 5 s: ending now");
                                    TerminateProcess(GetCurrentProcess(), (UINT)watchdog_code);
                                    return 0;
                                },
                                nullptr, 0, nullptr)) {
        CloseHandle(w);
    }
    probe::report();
    debug_messages_dump(why);
    log_counters("ending for a named reason");
    xl::log("d3d12_xs: ending the process (exit code %#lx): %s", code, why);
    TerminateProcess(GetCurrentProcess(), (UINT)code);
}

// Appends to a log line; after a truncation (or n < 0) it stops, so later entries cannot overwrite the tail (audit N3).
static int append_line(char* line, int n, size_t size, const char* format, ...) {
    if (n < 0 || (size_t)n >= size) return -1;
    va_list args;
    va_start(args, format);
    int r = _vsnprintf_s(line + n, size - n, _TRUNCATE, format, args);
    va_end(args);
    return r < 0 ? -1 : n + r;
}

void log_counters(const char* why, bool host_alive) {
    char line[2048];  // the calls line has ~40 names; 900 truncated it (audit N3)
    int n = _snprintf_s(line, sizeof line, _TRUNCATE, "d3d12_xs counters (%s): alive", why);
    for (unsigned k = 0; k < K_Count; k++) {
        long alive = counters.alive[k].load(), created = counters.created[k].load();
        if (created && n >= 0) {
            n = append_line(line, n, sizeof line, " %s %ld/%ld", kind_names[k], alive, created);
        }
    }
    xl::log("%s", line);
    xsg::log();   // XL_DEBUG_VIEW's counters since the last report (nothing when unset)
    static const char* const class_names[] = {"gpu", "upload", "readback", "gpu-msaa"};
    n = _snprintf_s(line, sizeof line, _TRUNCATE, "d3d12_xs host heaps:");
    for (unsigned c = 0; c < 4 && n >= 0; c++) {
        n = append_line(line, n, sizeof line, " %s %u heaps %.1f MiB (%.1f MiB used)", class_names[c],
                         counters.host_heaps[c].load(), counters.host_heap_bytes[c].load() / 1048576.0,
                         counters.host_heap_used[c].load() / 1048576.0);
    }
    xl::log("%s", line);
    xl::log("d3d12_xs memory by kind: title memory through XMemAlloc %.2f MiB for descriptor heaps + %.2f MiB for "
            "resources; our records %.2f MiB in pools (resource records in use %.2f MiB); descriptors %llu (title-side "
            "%.2f MiB); swap chain buffers %llu",
            counters.title_heap_bytes.load() / 1048576.0, counters.title_resource_bytes.load() / 1048576.0,
            counters.pool_bytes.load() / 1048576.0, counters.resource_record_bytes.load() / 1048576.0,
            counters.descriptors.load(), counters.descriptor_shadow_bytes.load() / 1048576.0,
            counters.window_buffers.load());
    if (g_host.device && host_alive) {
        HRESULT removed = g_host.device->GetDeviceRemovedReason();
        if (FAILED(removed)) {
            xl::log("d3d12_xs: THE HOST DEVICE IS REMOVED: %#lx", removed);
            dred_report();
            host_device_lost("the counters", removed);
        }
    }
    if (g_host.adapter && host_alive) {
        vram::Budget b = vram::budget();
        xl::log("d3d12_xs video memory: budget %.0f MiB, process usage %.0f MiB, our limit %.0f MiB; descriptors %llu "
                "(title-side %.1f MiB, uses beyond the host heap %llu, mirrored for copies %llu); resource records %.2f MiB",
                b.budget / 1048576.0, b.usage / 1048576.0, vram::limit() / 1048576.0,
                counters.descriptors.load(), counters.descriptor_shadow_bytes.load() / 1048576.0,
                g_descriptors_beyond_host.load(), counters.mirror_descriptors.load(),
                counters.resource_record_bytes.load() / 1048576.0);
    }
    uint64_t frames = counters.frames.load();
    n = _snprintf_s(line, sizeof line, _TRUNCATE,
                    "d3d12_xs calls: frames %llu, lists %llu, submissions %llu, signals %llu, pipelines %llu real + "
                    "%llu stand-in, not written %llu; totals",
                    frames, counters.lists_executed.load(), counters.submissions.load(), counters.signals.load(),
                    counters.real_pipelines.load(), counters.standin_pipelines.load(), counters.todo_calls.load());
    for (unsigned i = 0; i < sizeof(ListCalls) / 4; i++) {
        uint64_t total = counters.total[i].load();
        if (total && n >= 0) {
            n = append_line(line, n, sizeof line, " %s %llu (%.1f/frame)", call_names[i], total,
                             frames ? (double)total / frames : 0.0);
        }
    }
    xl::log("%s", line);
    sync_log();
    list_log();
    pipeline_log();
    target_init_log();
    d16s8_log();
    twin_log();
    placed_census_log();
    views_log();
    frame_log();
    if (host_alive) {
        mem::log();
        texture_log();
    }
    xsc::log();
    log_costs(why);
}

void todo_log(int table, int slot, UINT64 a, UINT64 b, UINT64 c, UINT64 d, void* caller) {
    const TodoTable& t = todo_tables[table];
    xl::log("TODO d3d12_xs %s[%d] %s(%#llx, %#llx, %#llx, %#llx) from %p: not written yet", t.name, slot,
            (size_t)slot < t.count ? t.names[slot] : "?", a, b, c, d, caller);
}

// ---------------------------------------------------------------------------------------------------------------
// What every object has: IGraphicsUnknown, ID3D12Object, ID3D12DeviceChild.
// ---------------------------------------------------------------------------------------------------------------
template <class... T> static bool one_of(REFIID iid) { return ((iid == __uuidof(T)) || ...); }

static bool answers(Kind kind, REFIID iid) {
    if (one_of<IGraphicsUnknown, ID3D12Object>(iid)) {
        return true;
    }
    switch (kind) {
    case K_Device:
        return one_of<ID3D12Device, ID3D12Device1, ID3D12Device2, ID3D12Device3, ID3D12Device4, ID3D12Device5,
                      ID3D12Device6, ID3D12Device7, ID3D12Device8, ID3D12Device9, ID3D12Device10, ID3D12Device11>(iid);
    case K_Queue: return one_of<ID3D12DeviceChild, ID3D12Pageable, ID3D12CommandQueue>(iid);
    case K_Allocator: return one_of<ID3D12DeviceChild, ID3D12Pageable, ID3D12CommandAllocator>(iid);
    case K_List:
        return one_of<ID3D12DeviceChild, ID3D12CommandList, ID3D12GraphicsCommandList, ID3D12GraphicsCommandList1,
                      ID3D12GraphicsCommandList2, ID3D12GraphicsCommandList3, ID3D12GraphicsCommandList4,
                      ID3D12GraphicsCommandList5, ID3D12GraphicsCommandList6, ID3D12GraphicsCommandList7,
                      ID3D12GraphicsCommandList8>(iid);
    case K_Fence: return one_of<ID3D12DeviceChild, ID3D12Pageable, ID3D12Fence, ID3D12Fence1>(iid);
    case K_DescriptorHeap: return one_of<ID3D12DeviceChild, ID3D12Pageable, ID3D12DescriptorHeap>(iid);
    case K_Resource:
        return one_of<ID3D12DeviceChild, ID3D12Pageable, ID3D12Resource, ID3D12Resource1, ID3D12Resource2>(iid);
    case K_Heap: return one_of<ID3D12DeviceChild, ID3D12Pageable, ID3D12Heap>(iid);
    case K_RootSignature: return one_of<ID3D12DeviceChild, ID3D12RootSignature>(iid);
    case K_Pipeline: return one_of<ID3D12DeviceChild, ID3D12Pageable, ID3D12PipelineState>(iid);
    case K_Blob: return one_of<ID3D10Blob>(iid);
    case K_QueryHeap: return one_of<ID3D12DeviceChild, ID3D12Pageable, ID3D12QueryHeap>(iid);
    case K_CommandSignature: return one_of<ID3D12DeviceChild, ID3D12Pageable, ID3D12CommandSignature>(iid);
    default: return false;
    }
}

static HRESULT D3DAPI unknown_query(IGraphicsUnknown* object, REFIID iid, void** out) {
    if (!out) {
        return E_POINTER;
    }
    if (answers(kind_of(object), iid)) {
        object->m_pFunction->AddRef(object);
        *out = object;
        return S_OK;
    }
    if (kind_of(object) == K_Device) {
        if (IGraphicsUnknown* dxgi = dxgi_for(iid)) {   // the device's DXGI side is an object of its own
            dxgi->m_pFunction->AddRef(dxgi);
            *out = dxgi;
            return S_OK;
        }
    }
    *out = nullptr;
    xl::log("d3d12_xs: QueryInterface on a %s for {%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}: not answered",
            kind_names[kind_of(object)], iid.Data1, iid.Data2, iid.Data3, iid.Data4[0], iid.Data4[1], iid.Data4[2],
            iid.Data4[3], iid.Data4[4], iid.Data4[5], iid.Data4[6], iid.Data4[7]);
    return E_NOINTERFACE;
}

static ULONG D3DAPI unknown_addref(IGraphicsUnknown* object) {
    return (ULONG)_InterlockedIncrement((volatile long*)&object->m_RefCount);
}

static ULONG D3DAPI unknown_release(IGraphicsUnknown* object) {
    ULONG left = (ULONG)_InterlockedDecrement((volatile long*)&object->m_RefCount);
    if (left == 0 && kind_of(object) != K_Device) {
        counters.alive[kind_of(object)].fetch_sub(1, std::memory_order_relaxed);
        destroy(object);
    } else if (left == 0) {
        device_idle();
    }
    return left;
}

static HRESULT D3DAPI object_get_private(ID3D12Object*, REFGUID, UINT* size, void*) {
    if (size) {
        *size = 0;
    }
    return DXGI_ERROR_NOT_FOUND;
}
static HRESULT D3DAPI object_set_private(ID3D12Object*, REFGUID, UINT, const void*) { return S_OK; }
static HRESULT D3DAPI object_set_private_interface(ID3D12Object*, REFGUID, const IUnknown*) { return S_OK; }
static HRESULT D3DAPI object_set_name(ID3D12Object*, LPCWSTR) { return S_OK; }  // names are not kept: no bytes per object

static void D3DAPI child_get_device(ID3D12DeviceChild*, REFIID iid, void** out) {
    unknown_query(&g_device, iid, out);
}

void common_fill(void* table, size_t slots, bool device_child) {
    auto* t = (D3D12DeviceChild_Function_Table*)table;
    t->ObjectFunction.UnknownFunction.QueryInterface = unknown_query;
    t->ObjectFunction.UnknownFunction.AddRef = unknown_addref;
    t->ObjectFunction.UnknownFunction.Release = unknown_release;
    if (slots >= 7) {
        t->ObjectFunction.GetPrivateData = object_get_private;
        t->ObjectFunction.SetPrivateData = object_set_private;
        t->ObjectFunction.SetPrivateDataInterface = object_set_private_interface;
        t->ObjectFunction.SetName = object_set_name;
    }
    if (slots >= 8 && device_child) {
        t->GetDevice = child_get_device;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Blobs: one allocation, record and bytes together.
// ---------------------------------------------------------------------------------------------------------------
D3D10Blob_Function_Table blob_table;
static LPVOID D3DAPI blob_pointer(ID3D10Blob* blob) { return blob->m_pBuffer; }
static SIZE_T D3DAPI blob_size(ID3D10Blob* blob) { return blob->m_SizeInBytes; }

Blob* blob_new(const void* data, size_t size) {
    Blob* blob = (Blob*)HeapAlloc(GetProcessHeap(), 0, sizeof(Blob) + size);
    if (!blob) {
        return nullptr;
    }
    object_init(blob, &blob_table, K_Blob);
    blob->m_pBuffer = blob + 1;
    blob->m_SizeInBytes = size;
    if (data) {
        memcpy(blob->m_pBuffer, data, size);
    }
    return blob;
}

// ---------------------------------------------------------------------------------------------------------------
// The host device.
// ---------------------------------------------------------------------------------------------------------------
static bool env_on(const wchar_t* name) {
    wchar_t value[8];
    return GetEnvironmentVariableW(name, value, 8) && value[0] != L'0';
}

struct SeenMessage {
    uint64_t ticks;
    uint32_t thread;
    int id, severity;
    char text[360];
};
static SeenMessage g_seen[128];
static std::atomic<uint64_t> g_seen_next;
static void debug_messages_dump(const char* why) {
    static std::atomic<long> dumps;
    const uint64_t end = g_seen_next.load();
    if (!g_host.debug_layer || !end || dumps.fetch_add(1) >= 2) {
        return;
    }
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    const uint64_t count = end < 128 ? end : 128;
    xl::log("d3d12_xs: the host debug layer's last %llu of %llu messages (%s; ms before now, thread, severity, number):",
            (unsigned long long)count, (unsigned long long)end, why);
    for (uint64_t i = end - count; i < end; i++) {
        const SeenMessage& m = g_seen[i % 128];
        xl::log("d3d12_xs: -%10.3f ms [%6lu] severity %d #%d: %.340s",
                ((uint64_t)now.QuadPart - m.ticks) * 1000.0 / (double)frequency.QuadPart, (unsigned long)m.thread, m.severity,
                m.id, m.text);
    }
}

static void CALLBACK host_message(host::D3D12_MESSAGE_CATEGORY, host::D3D12_MESSAGE_SEVERITY severity,
                                  host::D3D12_MESSAGE_ID id, LPCSTR description, void*) {
    // The first 4 of each message: one frequent message must not hide the others.
    static std::atomic<uint8_t> shown[4096];
    if ((int)id != 1380) {   // (the latest of all but the allocation-info note, which comes thousands of times a minute)
        SeenMessage& m = g_seen[g_seen_next.fetch_add(1, std::memory_order_relaxed) % 128];
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        m.ticks = (uint64_t)now.QuadPart;
        m.thread = GetCurrentThreadId();
        m.id = (int)id;
        m.severity = (int)severity;
        strncpy_s(m.text, description ? description : "", _TRUNCATE);
    }
    if ((int)id >= 232 && (int)id <= 234) {
        // The host runtime removes the device (#232-#234): the whole stack of the thread that does it, every module
        // with its offset (the runtime's own frames too: they name the kernel call that failed; D3D12Core.pdb of the
        // Agility SDK resolves them).
        void* frames[62];
        const USHORT n = RtlCaptureStackBackTrace(0, 62, frames, nullptr);
        xl::log("host D3D12 #%d (the runtime removes the device) on thread %lu, %u frames:", (int)id,
                GetCurrentThreadId(), (unsigned)n);
        for (USHORT i = 0; i < n; i++) {
            HMODULE module = nullptr;
            wchar_t name[MAX_PATH] = L"?";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCWSTR)frames[i], &module)) {
                GetModuleFileNameW(module, name, MAX_PATH);
            }
            const wchar_t* base = wcsrchr(name, L'\\');
            xl::log("host D3D12 #%d frame %2u: %ls+%#llx", (int)id, (unsigned)i, base ? base + 1 : name,
                    (unsigned long long)((uintptr_t)frames[i] - (uintptr_t)module));
        }
    }
    if (severity <= host::D3D12_MESSAGE_SEVERITY_WARNING) {
        test_message((int)id, description);   // the module's tests count them (xs_test.h)
    }
    static std::atomic<long> driver_said;
    if ((int)id == 1506 && driver_said.fetch_add(1) < 200) {
        xl::log("host D3D12 DRIVER MESSAGE (severity %d): %s", (int)severity, description);   // every one (the first 200)
    } else if (shown[(unsigned)id & 4095].fetch_add(1) < 4) {
        xl::log("host D3D12 %s #%d: %s", severity <= host::D3D12_MESSAGE_SEVERITY_ERROR ? "ERROR" : "message", (int)id,
                description);
        if (severity <= host::D3D12_MESSAGE_SEVERITY_ERROR) {
            // Who made the call: the callers outside the host runtime and its debug layer, as module+offset (the
            // message only names host objects; this names our call site, or the title's).
            void* frames[32];
            const USHORT n = RtlCaptureStackBackTrace(1, 32, frames, nullptr);
            char text[600] = "";
            int at = 0, shown_frames = 0;
            for (USHORT i = 0; i < n && shown_frames < 10 && at < 540; i++) {
                HMODULE module = nullptr;
                wchar_t name[MAX_PATH] = L"?";
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       (LPCWSTR)frames[i], &module)) {
                    GetModuleFileNameW(module, name, MAX_PATH);
                }
                const wchar_t* base = wcsrchr(name, L'\\');
                base = base ? base + 1 : name;
                if (!_wcsicmp(base, L"d3d12.dll") || !_wcsicmp(base, L"D3D12Core.dll") ||
                    !_wcsicmp(base, L"d3d12SDKLayers.dll") || !_wcsicmp(base, L"DXGIDebug.dll") ||
                    !_wcsnicmp(base, L"ntdll", 5) || !_wcsnicmp(base, L"kernel", 6)) {
                    continue;
                }
                at += sprintf_s(text + at, sizeof text - at, " %ls+%#llx", base,
                                (unsigned long long)((uintptr_t)frames[i] - (uintptr_t)module));
                shown_frames++;
            }
            xl::log("host D3D12 #%d called from:%s", (int)id, text);
        }
    }
}

bool host_load_library() {
    if (g_host.d3d12) {
        return true;
    }
    wchar_t path[MAX_PATH];
    GetSystemDirectoryW(path, MAX_PATH);
    lstrcatW(path, L"\\d3d12.dll");
    g_host.d3d12 = LoadLibraryW(path);
    if (!g_host.d3d12) {
        xl::log("d3d12_xs: the host's d3d12.dll does not load: %lu", GetLastError());
        return false;
    }
    g_host.serialize_versioned =
        (decltype(g_host.serialize_versioned))GetProcAddress(g_host.d3d12, "D3D12SerializeVersionedRootSignature");
    g_host.create_deserializer =
        (decltype(g_host.create_deserializer))GetProcAddress(g_host.d3d12, "D3D12CreateRootSignatureDeserializer");
    g_host.create_versioned_deserializer = (decltype(g_host.create_versioned_deserializer))GetProcAddress(
        g_host.d3d12, "D3D12CreateVersionedRootSignatureDeserializer");
    return true;
}

HRESULT host_start() {
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    struct Unlock {
        ~Unlock() { ReleaseSRWLockExclusive(&lock); }
    } unlock;
    if (g_host.device) {
        return S_OK;
    }
    if (!host_load_library()) {
        return E_FAIL;
    }
    g_host.debug_layer = env_on(L"XL_D3D_DEBUG");
    probe::on = env_on(L"XL_D3D_PROBE");
    if (g_host.debug_layer && !probe::on) {
        probe::exceptions_watch();   // (the debug layer's break exception: said and continued, see on_exception)
    }
    if (probe::on) {
        probe::g_nv_watch = env_on(L"XL_D3D_PROBE_NV");
        probe::exceptions_watch();
        OutputDebugStringA("d3d12_xs probe: this line shows that the debug-output watch works\n");
        probe::kernel_calls_watch();
        probe::sampler_start();
        wchar_t skip[160];
        if (GetEnvironmentVariableW(L"XL_D3D_PROBE_SKIP", skip, 160)) {
            for (wchar_t* at = skip; *at && probe::skip_count < 8;) {
                wchar_t* end = nullptr;
                const uint64_t key = _wcstoui64(at, &end, 16);
                if (end == at) {
                    break;
                }
                probe::skip_keys[probe::skip_count++] = key;
                xl::log("d3d12_xs probe: XL_D3D_PROBE_SKIP: compute program %016llx is answered as a stand-in", key);
                at = *end ? end + 1 : end;
            }
        }
        xl::log("d3d12_xs probe: XL_D3D_PROBE: host calls outside command lists are noted and the removed reason asked after each");
    }

    XS_HR(host::CreateDXGIFactory2(0, __uuidof(host::IDXGIFactory6), (void**)&g_host.factory));
    // The fastest adapter (this PC also has an integrated GPU and a virtual monitor's adapter). XL_D3D_WARP=1: the
    // software rasterizer instead, for looking at what the title submits without any risk to the display driver
    // (a hang there is the process's own; no TDR of the GPU).
    if (env_on(L"XL_D3D_WARP")) {
        XS_HR(g_host.factory->EnumWarpAdapter(__uuidof(host::IDXGIAdapter3), (void**)&g_host.adapter));
    } else {
        XS_HR(g_host.factory->EnumAdapterByGpuPreference(0, host::DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                         __uuidof(host::IDXGIAdapter3), (void**)&g_host.adapter));
    }
    host::DXGI_ADAPTER_DESC1 adapter{};
    g_host.adapter->GetDesc1(&adapter);
    LARGE_INTEGER umd{};
    if (FAILED(g_host.adapter->CheckInterfaceSupport(__uuidof(host::IDXGIDevice), &umd))) umd.QuadPart = 0;
    xsb::set_shader_adapter(adapter.VendorId, adapter.DeviceId, uint64_t(umd.QuadPart));

    // The Agility SDK's runtime, loaded from the folder D3D12 beside the title's executable, through a device
    // factory (a DLL cannot export D3D12SDKVersion for its process). The system's runtime is the fallback.
    typedef HRESULT(WINAPI * GetInterface)(REFCLSID, REFIID, void**);
    auto get_interface = (GetInterface)GetProcAddress(g_host.d3d12, "D3D12GetInterface");
    host::ID3D12DeviceFactory* device_factory = nullptr;
    if (get_interface && !env_on(L"XL_D3D_SYSTEM_RUNTIME")) {
        host::ID3D12SDKConfiguration1* configuration = nullptr;
        if (SUCCEEDED(get_interface(host::CLSID_D3D12SDKConfiguration, __uuidof(host::ID3D12SDKConfiguration1),
                                    (void**)&configuration))) {
            HRESULT hr = configuration->CreateDeviceFactory(host::SDK_VERSION, ".\\D3D12\\",
                                                            __uuidof(host::ID3D12DeviceFactory),
                                                            (void**)&device_factory);
            if (FAILED(hr)) {
                xl::log("d3d12_xs: Agility SDK %u from .\\D3D12\\ not usable (%#lx); using the system's D3D12",
                        (unsigned)host::SDK_VERSION, hr);
                device_factory = nullptr;
            }
            configuration->Release();
        }
    }
    HRESULT hr = E_FAIL;
    if (device_factory) {
        if (env_on(L"XL_D3D_DRED")) {
            // Device Removed Extended Data: what each list had done when the host device was removed, and the
            // address of a GPU page fault. It costs GPU time per command; only on request.
            host::ID3D12DeviceRemovedExtendedDataSettings* dred = nullptr;
            if (SUCCEEDED(device_factory->GetConfigurationInterface(host::CLSID_D3D12DeviceRemovedExtendedData,
                                                                    __uuidof(host::ID3D12DeviceRemovedExtendedDataSettings),
                                                                    (void**)&dred))) {
                dred->SetAutoBreadcrumbsEnablement(host::D3D12_DRED_ENABLEMENT_FORCED_ON);
                dred->SetPageFaultEnablement(host::D3D12_DRED_ENABLEMENT_FORCED_ON);
                // Breadcrumb contexts: the marker strings xs_list.cpp writes before each draw and dispatch with DRED
                // on (pipeline, how each table was served) come back with the breadcrumbs of a lost device.
                host::ID3D12DeviceRemovedExtendedDataSettings1* dred1 = nullptr;
                if (SUCCEEDED(dred->QueryInterface(__uuidof(host::ID3D12DeviceRemovedExtendedDataSettings1), (void**)&dred1))) {
                    dred1->SetBreadcrumbContextEnablement(host::D3D12_DRED_ENABLEMENT_FORCED_ON);
                    dred1->Release();
                    g_dred_markers = true;
                }
                dred->Release();
                xl::log("d3d12_xs: XL_D3D_DRED: breadcrumbs, page faults%s are recorded",
                        g_dred_markers ? " and a marker per draw and dispatch" : "");
            }
        }
        if (g_host.debug_layer) {
            host::ID3D12Debug* debug = nullptr;
            HRESULT debug_hr = device_factory->GetConfigurationInterface(host::CLSID_D3D12Debug,
                                                                         __uuidof(host::ID3D12Debug), (void**)&debug);
            if (SUCCEEDED(debug_hr)) {
                debug->EnableDebugLayer();
                // The driver's own validation messages (DirectX-Specs "D3D12: Driver Reported Messages"): where the
                // driver implements them they come through the info queue as #1506, first of all one that says so.
                host::ID3D12Debug7* debug7 = nullptr;
                if (SUCCEEDED(debug->QueryInterface(__uuidof(host::ID3D12Debug7), (void**)&debug7))) {
                    debug7->SetEnableDriverReportedMessages(TRUE);
                    debug7->Release();
                    xl::log("d3d12_xs: driver-reported messages asked for (host D3D12 #1506 when the driver has any)");
                }
                // XL_D3D_DEBUG=2: GPU-based validation too (descriptors, resource states as the GPU sees them).
                wchar_t level[8];
                if (GetEnvironmentVariableW(L"XL_D3D_DEBUG", level, 8) && level[0] == L'2') {
                    host::ID3D12Debug1* debug1 = nullptr;
                    if (SUCCEEDED(debug->QueryInterface(__uuidof(host::ID3D12Debug1), (void**)&debug1))) {
                        debug1->SetEnableGPUBasedValidation(TRUE);
                        debug1->Release();
                        xl::log("d3d12_xs: GPU-based validation on");
                    }
                }
                debug->Release();
            } else {
                xl::log("d3d12_xs: no debug interface from the device factory: %#lx", debug_hr);
            }
        }
        hr = device_factory->CreateDevice(g_host.adapter, host::D3D_FEATURE_LEVEL_12_1,
                                          __uuidof(host::ID3D12Device10), (void**)&g_host.device);
        g_host.agility = SUCCEEDED(hr);
        if (FAILED(hr)) {
            xl::log("d3d12_xs: the Agility device factory made no device (%#lx); using the system's D3D12", hr);
        }
        device_factory->Release();
    }
    if (FAILED(hr)) {
        typedef HRESULT(WINAPI * GetDebug)(REFIID, void**);
        typedef HRESULT(WINAPI * Create)(IUnknown*, host::D3D_FEATURE_LEVEL, REFIID, void**);
        if (g_host.debug_layer) {
            host::ID3D12Debug* debug = nullptr;
            auto get_debug = (GetDebug)GetProcAddress(g_host.d3d12, "D3D12GetDebugInterface");
            if (get_debug && SUCCEEDED(get_debug(__uuidof(host::ID3D12Debug), (void**)&debug))) {
                debug->EnableDebugLayer();
                debug->Release();
            }
        }
        auto create = (Create)GetProcAddress(g_host.d3d12, "D3D12CreateDevice");
        XS_HR(create(g_host.adapter, host::D3D_FEATURE_LEVEL_12_1, __uuidof(host::ID3D12Device10),
                     (void**)&g_host.device));
    }
    if (g_host.debug_layer) {
        host::ID3D12InfoQueue1* queue = nullptr;
        if (SUCCEEDED(g_host.device->QueryInterface(__uuidof(host::ID3D12InfoQueue1), (void**)&queue))) {
            DWORD cookie = 0;
            queue->RegisterMessageCallback(host_message, host::D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
            // No break of the layer's own: its messages are in our log, and the device's removal is handled by us.
            for (int severity = 0; severity <= 2; severity++) {
                queue->SetBreakOnSeverity((host::D3D12_MESSAGE_SEVERITY)severity, FALSE);
            }
            for (int number = 232; number <= 234; number++) {
                queue->SetBreakOnID((host::D3D12_MESSAGE_ID)number, FALSE);
            }
            queue->Release();
        } else {
            xl::log("d3d12_xs: XL_D3D_DEBUG is set but the host device has no info queue (debug layer not installed?)");
            g_host.debug_layer = false;
        }
    }
    g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_D3D12_OPTIONS, &g_host.options, sizeof g_host.options);
    host::D3D12_FEATURE_DATA_TIGHT_ALIGNMENT tight{};
    if (SUCCEEDED(g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_D3D12_TIGHT_ALIGNMENT, &tight, sizeof tight))) {
        g_host.tight_alignment = tight.SupportTier != host::D3D12_TIGHT_ALIGNMENT_TIER_NOT_SUPPORTED;
    }
    host::D3D12_FEATURE_DATA_D3D12_OPTIONS6 options6{};
    if (SUCCEEDED(g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_D3D12_OPTIONS6, &options6, sizeof options6))) {
        g_host.shading_rate_tier = (int)options6.VariableShadingRateTier;
    }
    host::D3D12_FEATURE_DATA_D3D12_OPTIONS13 options13{};
    if (SUCCEEDED(g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_D3D12_OPTIONS13, &options13, sizeof options13))) {
        g_host.unrestricted_copy_pitch = options13.UnrestrictedBufferTextureCopyPitchSupported;
    }
    for (int type = 0; type < 4; type++) {
        g_host.increment[type] = g_host.device->GetDescriptorHandleIncrementSize((host::D3D12_DESCRIPTOR_HEAP_TYPE)type);
    }
    vram::start();
    mem::start();   // unified memory: the adapter to xmem, range events, the title's pools opened as host heaps
    census::start();   // the process's commit every 30 s; XL_COMMIT_CENSUS=<s>: by owner (xs_census.cpp)
    vram::Budget budget = vram::budget();
    xl::log("d3d12_xs: host device on \"%ls\" (%.0f MiB dedicated), %s runtime, debug layer %s, resource heap tier %d, "
            "tiled resources tier %d, tight alignment %s, shading rate tier %d, unrestricted copy pitch %s, descriptor sizes %u/%u/%u/%u, video memory budget %.0f MiB "
            "(in use %.0f MiB)",
            adapter.Description, adapter.DedicatedVideoMemory / 1048576.0, g_host.agility ? "Agility SDK" : "system",
            g_host.debug_layer ? "on" : "off", (int)g_host.options.ResourceHeapTier,
            (int)g_host.options.TiledResourcesTier, g_host.tight_alignment ? "yes" : "no", g_host.shading_rate_tier,
            g_host.unrestricted_copy_pitch ? "yes" : "no", g_host.increment[0],
            g_host.increment[1], g_host.increment[2], g_host.increment[3], budget.budget / 1048576.0,
            budget.usage / 1048576.0);
    return S_OK;
}

void device_idle() {
    screen_stop();
    sync_stop();   // the completion thread gives back what it holds and ends
    target_init_stop();
    home::targets_idle();
    vram::trim();
    // What is alive now, beside the device and its DXGI side, was not released by the title (or is a leak of ours).
    long objects = 0;
    for (unsigned k = 0; k < K_Count; k++) {
        if (k != K_Device && k != K_Dxgi) {
            objects += counters.alive[k].load();
        }
    }
    uint64_t heap_bytes = 0, used = 0;
    for (unsigned c = 0; c < 4; c++) {
        heap_bytes += counters.host_heap_bytes[c].load();
        used += counters.host_heap_used[c].load();
    }
    const uint64_t sync_items = sync_counters.items_alive.load(), fence_slots = sync_counters.fence_slots.load();
    xl::log("d3d12_xs: the device was released: %ld objects alive, host heaps %llu bytes (%llu in use), title memory "
            "%llu bytes, descriptors %llu, swap chain buffers %llu, memory-value items %llu, fence values in memory "
            "%llu: %s",
            objects, heap_bytes, used, counters.title_heap_bytes.load() + counters.title_resource_bytes.load(),
            counters.descriptors.load(), counters.window_buffers.load(), sync_items, fence_slots,
            objects || heap_bytes || counters.descriptors.load() || counters.mirror_descriptors.load() || counters.window_buffers.load() ||
                    counters.title_heap_bytes.load() || counters.title_resource_bytes.load() || sync_items || fence_slots
                ? "NOT everything returned"
                : "everything returned");
    log_counters("device released");
}

static void tables_init_once() {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            cost_init();
            XS_TODO_FILL(0, blob_table, D3D10Blob_Function_Table);
            blob_table.GetBufferPointer = blob_pointer;
            blob_table.GetBufferSize = blob_size;
            device_table_init();
            queue_table_init();
            list_table_init();
            gfxpipe_list_table_init();   // DispatchMesh, DispatchMeshX (xs_gfxpipe.cpp)
            resource_tables_init();
            framedump_init();   // XL_FRAME_DUMP: wrappers around the tables' entries (xs_framedump.h); else nothing
            xsg::init();        // XL_DEBUG_VIEW: likewise (xs_gview.h); else nothing
            return TRUE;
        },
        nullptr, nullptr);
}
void tables_init() { tables_init_once(); }

}  // namespace xs

// ---------------------------------------------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------------------------------------------
extern "C" {

void XsLogCounters() { xs::log_counters("requested"); }

HRESULT WINAPI D3D12ConfigureVirtualMemoryX(D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION* configuration) {
    if (!configuration) {
        return E_INVALIDARG;
    }
    // Graphics addresses on the console: the low 1024 GiB, from 2 GiB (1 GiB with the legacy flag) up to what the
    // GPU page table covers, 32 GiB per 4 MiB of table (5 by default). xmem places graphics memory in this range.
    UINT pages = configuration->PageTableMemory4MBPageCount;
    pages = pages == 0 ? 5 : pages > 33 ? 33 : pages;
    configuration->MinimumValidGraphicsAddress =
        (configuration->Flags & D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION_FLAG_ENABLE_LEGACY_LOWER_BOUND) ? 0x40000000ull
                                                                                                        : 0x80000000ull;
    configuration->MaximumValidGraphicsAddress = (UINT64)pages * (32ull << 30);   // the end, as the SDK's driver gives it
    xl::log("d3d12_xs: D3D12ConfigureVirtualMemoryX(flags %#x, page table %u x 4 MiB, preserve %u bytes) -> graphics "
            "addresses %#llx..%#llx",
            (unsigned)configuration->Flags, configuration->PageTableMemory4MBPageCount,
            configuration->FrameBufferPreserveMemorySizeBytes, configuration->MinimumValidGraphicsAddress,
            configuration->MaximumValidGraphicsAddress);
    // The title allocates its graphics pools right after this call, before its device: the host device and xmem's
    // backing provider (write-combined pools in video memory, step B) must exist by then (design D4.5).
    xs::home::configure();
    return S_OK;
}

HRESULT D3DAPI D3D12XboxCreateDevice(IGraphicsUnknown* adapter, const D3D12XBOX_CREATE_DEVICE_PARAMETERS* p, REFIID iid,
                                     void** out) {
    if (p) {
        xl::log("d3d12_xs: D3D12XboxCreateDevice(adapter %p, version %#x, debug flags %#x, ring %u, scratch %u/%u, "
                "no GS %d, no tessellation %d, no DXR %d, flags %#x) from %p",
                adapter, p->Version, (unsigned)p->ProcessDebugFlags, p->GraphicsCommandQueueRingSizeBytes,
                p->GraphicsScratchMemorySizeBytes, p->ComputeScratchMemorySizeBytes,
                p->DisableGeometryShaderAllocations, p->DisableTessellationShaderAllocations, p->DisableDXR,
                (unsigned)p->CreateDeviceFlags, _ReturnAddress());
        if (p->Version != D3D12_SDK_VERSION) {
            xl::log("d3d12_xs: the title was built for interface version %#x, our tables are %#x", p->Version,
                    D3D12_SDK_VERSION);
        }
    }
    xs::tables_init();
    XS_HR(xs::host_start());
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            xs::object_init(&xs::g_device, &xs::device_table, xs::K_Device);
            xs::g_device.m_RefCount = 0;
            xs::g_device.m_NullConstantBufferAddress = 0;
            memset(xs::g_device.m_Reserved, 0, sizeof xs::g_device.m_Reserved);
            // Everything the header would do inline on the device comes to our table instead: the inline code
            // writes the console GPU's descriptor formats.
            xs::g_device.m_OutOfLineFlags = ID3D12Device::OutOfLineFlags_Common;
            return TRUE;
        },
        nullptr, nullptr);
    if (!out) {
        return S_FALSE;
    }
    return xs::g_device.m_pFunction->QueryInterface(&xs::g_device, iid, out);
}

HRESULT D3DAPI D3D12CreateDevice(IGraphicsUnknown* adapter, D3D_FEATURE_LEVEL, REFIID iid, void** out) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS p{};
    p.Version = D3D12_SDK_VERSION;
    p.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    p.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    p.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    return D3D12XboxCreateDevice(adapter, &p, iid, out);
}

// Root signatures are serialised by the host's own serialiser: the blob the title hands back to CreateRootSignature
// is then what the host device takes. The description structs are the PC's.
HRESULT D3DAPI D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc, ID3DBlob** blob,
                                                    ID3DBlob** errors) {
    xs::tables_init();
    if (errors) {
        *errors = nullptr;
    }
    if (!desc || !blob || !xs::host_load_library() || !xs::g_host.serialize_versioned) {
        return E_INVALIDARG;
    }
    static_assert(sizeof(D3D12_VERSIONED_ROOT_SIGNATURE_DESC) == sizeof(host::D3D12_VERSIONED_ROOT_SIGNATURE_DESC));
    static_assert(sizeof(D3D12_ROOT_PARAMETER1) == sizeof(host::D3D12_ROOT_PARAMETER1));
    static_assert(sizeof(D3D12_STATIC_SAMPLER_DESC) == sizeof(host::D3D12_STATIC_SAMPLER_DESC));
    host::ID3DBlob* host_blob = nullptr;
    host::ID3DBlob* host_errors = nullptr;
    // The description without the console's own flags (the first member of every version is the same five fields,
    // the flags last of them); the flags travel in the blob's tail.
    host::D3D12_VERSIONED_ROOT_SIGNATURE_DESC host_desc;
    memcpy(&host_desc, desc, sizeof host_desc);
    const uint32_t console_flags = (uint32_t)host_desc.Desc_1_1.Flags & ~xs::kHostRootFlags;
    host_desc.Desc_1_1.Flags = (host::D3D12_ROOT_SIGNATURE_FLAGS)((uint32_t)host_desc.Desc_1_1.Flags & xs::kHostRootFlags);
    static_assert(offsetof(host::D3D12_ROOT_SIGNATURE_DESC, Flags) == offsetof(host::D3D12_ROOT_SIGNATURE_DESC1, Flags));
    HRESULT hr = xs::g_host.serialize_versioned(&host_desc, &host_blob, &host_errors);
    if (host_errors) {
        xl::log("d3d12_xs: root signature not serialised (%#lx): %.*s", hr, (int)host_errors->GetBufferSize(),
                (const char*)host_errors->GetBufferPointer());
        if (errors) {
            *errors = xs::blob_new(host_errors->GetBufferPointer(), host_errors->GetBufferSize());
        }
        host_errors->Release();
    }
    if (SUCCEEDED(hr)) {
        const size_t host_bytes = host_blob->GetBufferSize();
        xs::Blob* ours = xs::blob_new(nullptr, host_bytes + (console_flags ? sizeof(xs::RootBlobTail) : 0));
        memcpy(ours->m_pBuffer, host_blob->GetBufferPointer(), host_bytes);
        if (console_flags) {
            xs::RootBlobTail tail{{'X', 'L', 'R', 'S', 'T', 'A', 'I', 'L'}, console_flags, (uint32_t)host_bytes};
            memcpy((char*)ours->m_pBuffer + host_bytes, &tail, sizeof tail);
            static std::atomic<long> said;
            if (said.fetch_add(1) < 4) {
                xl::log("d3d12_xs: root signature with console flags %#x (how root arguments reach the native shaders): "
                        "kept in the blob's tail, not given to the host",
                        console_flags);
            }
        }
        *blob = ours;
        host_blob->Release();
    }
    return hr;
}

HRESULT D3DAPI D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* desc, D3D_ROOT_SIGNATURE_VERSION,
                                           ID3DBlob** blob, ID3DBlob** errors) {
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned{};
    versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    versioned.Desc_1_0 = *desc;
    return D3D12SerializeVersionedRootSignature(&versioned, blob, errors);
}

// The deserialiser object: the host's, behind the console's two-method interface.
struct XsDeserializer : ID3D12RootSignatureDeserializer {
    host::ID3D12RootSignatureDeserializer* h;
};
static D3D12RootSignatureDeserializer_Function_Table deserializer_table;

HRESULT D3DAPI D3D12CreateRootSignatureDeserializer(LPCVOID data, SIZE_T size, REFIID iid, void** out) {
    xs::tables_init();
    if (!out || !xs::host_load_library() || !xs::g_host.create_deserializer) {
        return E_INVALIDARG;
    }
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            XS_TODO_FILL(1, deserializer_table, D3D12RootSignatureDeserializer_Function_Table);
            deserializer_table.ObjectFunction.QueryInterface = [](IGraphicsUnknown* object, REFIID iid,
                                                                  void** out) -> HRESULT {
                if (iid == __uuidof(ID3D12RootSignatureDeserializer) || iid == __uuidof(IGraphicsUnknown)) {
                    object->m_pFunction->AddRef(object);
                    *out = object;
                    return S_OK;
                }
                *out = nullptr;
                return E_NOINTERFACE;
            };
            deserializer_table.ObjectFunction.Release = [](IGraphicsUnknown* object) -> ULONG {
                ULONG left = (ULONG)_InterlockedDecrement((volatile long*)&object->m_RefCount);
                if (!left) {
                    xs::counters.alive[xs::K_Other]--;
                    static_cast<XsDeserializer*>(object)->h->Release();
                    xs::pool_delete(static_cast<XsDeserializer*>(object));
                }
                return left;
            };
            deserializer_table.GetRootSignature =
                [](ID3D12RootSignatureDeserializer* object) -> const D3D12_ROOT_SIGNATURE_DESC* {
                return (const D3D12_ROOT_SIGNATURE_DESC*)static_cast<XsDeserializer*>(object)->h->GetRootSignatureDesc();
            };
            return TRUE;
        },
        nullptr, nullptr);
    *out = nullptr;
    if (iid != __uuidof(ID3D12RootSignatureDeserializer)) {
        xl::log("TODO d3d12_xs: D3D12CreateRootSignatureDeserializer for another interface {%08lx-...}", iid.Data1);
        return E_NOINTERFACE;
    }
    host::ID3D12RootSignatureDeserializer* h = nullptr;
    xs::root_blob_strip(data, &size);
    HRESULT hr = xs::g_host.create_deserializer(data, size, __uuidof(host::ID3D12RootSignatureDeserializer), (void**)&h);
    if (FAILED(hr)) {
        xl::log("d3d12_xs: D3D12CreateRootSignatureDeserializer(%p, %zu bytes): the host says %#lx (first bytes "
                "%08x %08x)",
                data, size, hr, size >= 4 ? *(const UINT*)data : 0, size >= 8 ? ((const UINT*)data)[1] : 0);
        return hr;
    }
    XsDeserializer* object = xs::pool_new<XsDeserializer>();
    xs::object_init(object, &deserializer_table, xs::K_Other);
    object->h = h;
    *out = object;
    return S_OK;
}

}  // extern "C"

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_DETACH) {
        // At the end of the process the host's libraries may be gone already: only our own numbers are printed then.
        xs::log_counters(reserved ? "exit" : "unload", reserved == nullptr);
    }
    return TRUE;
}
