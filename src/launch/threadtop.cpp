// threadtop: which threads of a running process use the CPU, how often they switch, at what priority, where they
// started. A development tool for the title's threads (audio mixer, render, our workers), run beside xlaunch:
//   threadtop <process name or pid> [seconds per sample = 2] [samples = 1] [top = 40] [stacks]
// `stacks`: each listed thread is held for a moment and the return addresses on its stack that lie in loaded modules
// are printed (the first 8): where it waits, and who called that.
// Per sample: CPU % of one core, context switches per second, current/base priority, state and wait reason now,
// affinity, start address (module+offset; the title's image as title+offset) and the thread's description.
// All from NtQuerySystemInformation(SystemProcessInformation) plus NtQueryInformationThread per thread.
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <winternl.h>
#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#pragma comment(lib, "ntdll.lib")

namespace {

struct SysThread {  // SYSTEM_THREAD_INFORMATION
    LARGE_INTEGER kernel, user, create;
    ULONG wait_time;
    PVOID start;
    CLIENT_ID id;
    LONG priority, base_priority;
    ULONG switches, state, wait_reason;
};
struct SysProcess {  // the head of SYSTEM_PROCESS_INFORMATION (as far as needed)
    ULONG next, threads;
    BYTE reserved1[48];
    UNICODE_STRING name;
    LONG base_priority;
    HANDLE pid;
    BYTE rest[0x100 - 0x50 - sizeof(HANDLE)];
};

struct Sample {
    unsigned long long cpu;  // 100 ns
    ULONG switches;
    LONG priority, base;
    ULONG state, wait;
};


std::vector<BYTE> snapshot() {
    std::vector<BYTE> buffer(1 << 20);
    for (;;) {
        ULONG need = 0;
        NTSTATUS s = NtQuerySystemInformation(SystemProcessInformation, buffer.data(), ULONG(buffer.size()), &need);
        if (s == 0) return buffer;
        buffer.resize(std::max<size_t>(buffer.size() * 2, need + 65536));
    }
}

bool threads_of(DWORD pid, std::map<DWORD, Sample>& out) {
    std::vector<BYTE> b = snapshot();
    for (size_t at = 0;;) {
        auto* p = reinterpret_cast<SysProcess*>(&b[at]);
        if (DWORD(ULONG_PTR(p->pid)) == pid) {
            auto* t = reinterpret_cast<SysThread*>(&b[at] + 0x100);
            for (ULONG i = 0; i < p->threads; i++) {
                out[DWORD(ULONG_PTR(t[i].id.UniqueThread))] = {ULONGLONG(t[i].kernel.QuadPart + t[i].user.QuadPart), t[i].switches,
                                                              t[i].priority, t[i].base_priority, t[i].state, t[i].wait_reason};
            }
            return true;
        }
        if (!p->next) return false;
        at += p->next;
    }
}

struct Module {
    ULONG_PTR base, size;
    std::wstring name;
};

std::wstring where(ULONG_PTR address, const std::vector<Module>& modules, ULONG_PTR title) {
    for (const Module& m : modules) {
        if (address >= m.base && address < m.base + m.size) {
            wchar_t text[128];
            swprintf_s(text, L"%s+%#zx", m.base == title ? L"title" : m.name.c_str(), address - m.base);
            return text;
        }
    }
    wchar_t text[32];
    swprintf_s(text, L"%#zx", address);
    return text;
}

const wchar_t* wait_reason(ULONG state, ULONG reason) {
    if (state == 2) return L"running";
    if (state == 1) return L"ready";
    if (state != 5) return L"other";
    static const wchar_t* names[] = {L"Executive", L"FreePage", L"PageIn", L"PoolAlloc", L"DelayExec", L"Suspended", L"UserRequest",
                                     L"WrExecutive", L"WrFreePage", L"WrPageIn", L"WrPoolAlloc", L"WrDelayExec(sleep)", L"WrSuspended",
                                     L"WrUserRequest(wait)", L"WrEventPair", L"WrQueue", L"WrLpcReceive", L"WrLpcReply",
                                     L"WrVirtualMemory", L"WrPageOut", L"WrRendezvous", L"WrKeyedEvent", L"WrTerminated",
                                     L"WrProcessInSwap", L"WrCpuRateControl", L"WrCalloutStack", L"WrKernel", L"WrResource",
                                     L"WrPushLock", L"WrMutex", L"WrQuantumEnd", L"WrDispatchInt", L"WrPreempted", L"WrYieldExecution",
                                     L"WrFastMutex", L"WrGuardedMutex", L"WrRundown", L"WrAlertByThreadId", L"WrDeferredPreempt"};
    return reason < sizeof names / sizeof names[0] ? names[reason] : L"?";
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        wprintf(L"threadtop <process name or pid> [seconds per sample] [samples] [top]\n");
        return 2;
    }
    double seconds = argc > 2 ? _wtof(argv[2]) : 2.0;
    int samples = argc > 3 ? _wtoi(argv[3]) : 1;
    int top = argc > 4 ? _wtoi(argv[4]) : 40;
    bool stacks = argc > 5 && !_wcsicmp(argv[5], L"stacks");
    DWORD pid = wcstoul(argv[1], nullptr, 10);
    if (!pid) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        PROCESSENTRY32W e{sizeof e};
        for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
            if (!_wcsicmp(e.szExeFile, argv[1])) pid = e.th32ProcessID;
        }
        CloseHandle(snap);
    }
    HANDLE process = pid ? OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid) : nullptr;
    if (!process) {
        wprintf(L"no process %s\n", argv[1]);
        return 1;
    }
    std::vector<Module> modules;
    ULONG_PTR title = 0;
    {
        HMODULE list[1024];
        DWORD need = 0;
        EnumProcessModules(process, list, sizeof list, &need);
        for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; i++) {
            MODULEINFO mi{};
            wchar_t name[MAX_PATH] = L"?";
            GetModuleInformation(process, list[i], &mi, sizeof mi);
            GetModuleBaseNameW(process, list[i], name, MAX_PATH);
            modules.push_back({ULONG_PTR(mi.lpBaseOfDll), mi.SizeOfImage, name});
            if (i == 0) title = ULONG_PTR(mi.lpBaseOfDll);
        }
    }
    for (int round = 0; round < samples; round++) {
        std::map<DWORD, Sample> a, b;
        LARGE_INTEGER f, t0, t1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        if (!threads_of(pid, a)) return 1;
        Sleep(DWORD(seconds * 1000));
        QueryPerformanceCounter(&t1);
        if (!threads_of(pid, b)) {
            wprintf(L"the process ended\n");
            return 0;
        }
        double wall = double(t1.QuadPart - t0.QuadPart) / f.QuadPart;
        struct Row {
            DWORD id;
            double cpu, switches;
            Sample now;
        };
        std::vector<Row> rows;
        double total = 0;
        for (auto& [id, s] : b) {
            auto old = a.find(id);
            double cpu = double(s.cpu - (old != a.end() ? old->second.cpu : 0)) / 1e7 / wall * 100.0;
            double sw = double(s.switches - (old != a.end() ? old->second.switches : 0)) / wall;
            total += cpu;
            rows.push_back({id, cpu, sw, s});
        }
        std::sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) { return x.cpu + x.switches * 1e-4 > y.cpu + y.switches * 1e-4; });
        wprintf(L"--- %.1f s: %zu threads, %.0f %% of one core in all\n", wall, rows.size(), total);
        wprintf(L"  tid    cpu%%   sw/s  pri base  affinity  state                start / description\n");
        int shown = 0;
        for (const Row& r : rows) {
            if (shown++ >= top) break;
            HANDLE t = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, r.id);
            std::wstring trace;
            if (t && stacks && SuspendThread(t) != DWORD(-1)) {
                CONTEXT c{};
                c.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(t, &c)) {
                    trace = L"  at " + where(c.Rip, modules, title) + L" <-";
                    ULONG_PTR words[1024];
                    SIZE_T got = 0;
                    ReadProcessMemory(process, LPCVOID(c.Rsp), words, sizeof words, &got);
                    int found = 0;
                    for (SIZE_T i = 0; i < got / 8 && found < 8; i++) {
                        std::wstring w = where(words[i], modules, title);
                        if (w[0] == L'0') continue;  // not in a module
                        trace += L" " + w;
                        found++;
                    }
                }
                ResumeThread(t);
            }
            ULONG_PTR start = 0;
            struct {
                NTSTATUS exit;
                PVOID teb;
                CLIENT_ID id;
                KAFFINITY affinity;
                LONG priority, base;
            } basic{};
            PWSTR description = nullptr;
            if (t) {
                NtQueryInformationThread(t, THREADINFOCLASS(9), &start, sizeof start, nullptr);  // ThreadQuerySetWin32StartAddress
                NtQueryInformationThread(t, THREADINFOCLASS(0), &basic, sizeof basic, nullptr);  // ThreadBasicInformation
                GetThreadDescription(t, &description);
                CloseHandle(t);
            }
            wprintf(L"%6lu %6.1f %6.0f %4ld %4ld %9llx  %-20s %s %s\n", r.id, r.cpu, r.switches, r.now.priority, r.now.base,
                    (unsigned long long)basic.affinity, wait_reason(r.now.state, r.now.wait), where(start, modules, title).c_str(),
                    description && *description ? description : L"");
            if (description) LocalFree(description);
            if (!trace.empty()) wprintf(L"%s\n", trace.c_str());
        }
        fflush(stdout);
    }
    return 0;
}
