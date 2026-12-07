// xlaunch: starts the title's own executable under the host's loader with our modules beside it.
//   xlaunch [--game <folder>] [--data <folder>] [--exe <name>] [--seconds <n>] [--device sdk-null|fail] [--sound] [--log <file>] [--debug [--break <offsets>] [--files]]
//   xlaunch --mem-check     prints the memory line and the start decision of the memory guard (memguard.h) and exits
//                           (0: would start, 5: short); takes no GPU slot, starts nothing.
// Exit codes: 0 run done; 2 no executable / no GPU slot; 3 CreateProcess failed; 4 the title's process did not end and
// give its memory back within 5 minutes; 5 memory short for XL_MEM_WAIT_SECONDS, title not started; 6 the memory guard
// ended the run (XL_MEM_ABORT=1). Memory guard switches: XL_MIN_COMMIT_HEADROOM_GB, XL_MIN_VRAM_BUDGET_GB,
// XL_MEM_WAIT_SECONDS, XL_MEM_ABORT (memguard.h).
// The executable is copied (once) into the folder xlaunch.exe is in, where our xmem.dll, d3d12_xs.dll and the
// others lie: the loader takes them from there. The game folder is the working directory and is never written.
// The title's sound is MUTED for the user and recorded to <data>\sound\<tree>.s<N>.wav (xlrt_audio.cpp); --sound
// (or GULFSTREAM_SOUND=1) plays it.
#include <windows.h>
#include <psapi.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "gpuslots.h"
#include "memguard.h"

// --debug: xlaunch is the title's debugger. It prints the modules the title loads (not the system's own), what
// the title says through OutputDebugString, and every exception with its place (image + offset) and the return
// addresses on the stack that lie in the title's image: where a start-up stops, and who asked for it.
//   --break <offsets>   breakpoints at title offsets (hex, comma separated). Each hit prints the registers and what
//                       rcx, rdx, r8, r9 point at when that is text. An offset followed by `r` is taken as a
//                       function's first instruction: its result (rax, and text behind it) is printed on return.
//                       `:<n>` after an offset limits the hits that are printed (default 8).
//   --files             every file the process opens or asks about (NtCreateFile, NtOpenFile, NtQueryAttributesFile,
//                       NtQueryFullAttributesFile) with the status it got; --files-all includes the system's folders.
// Breakpoints are one byte (int 3) written into the process; a hit restores the byte, steps the one instruction
// with the other threads held, and writes the byte back, so that no thread runs past a breakpoint unseen.
namespace dbg {

struct Break {
    BYTE original = 0;
    enum Kind { Title, File, Return } kind = Title;
    std::wstring name;
    bool want_return = false;
    int name_register = 0;  // File: which argument holds the OBJECT_ATTRIBUTES (0 = rcx, 2 = r8)
    long hits = 0, limit = 8;
    int waiting = 0;  // Return: how many calls are waiting for this address
};
struct Pending {  // a call whose result is to be printed
    ULONG_PTR return_address, stack_after;
    std::wstring what;
};
struct Thread {
    HANDLE handle = nullptr;
    bool stepping = false;
    ULONG_PTR reinsert = 0;
    std::vector<Pending> calls;
};
struct Options {
    std::vector<std::wstring> title_breaks;
    bool files = false;
};

HANDLE process;
ULONG_PTR base, size;
std::map<ULONG_PTR, Break> breaks;
std::map<DWORD, Thread> threads;
bool files_all = false;
ULONGLONG started;

bool read(ULONG_PTR at, void* to, SIZE_T n) {
    SIZE_T got = 0;
    return ReadProcessMemory(process, LPCVOID(at), to, n, &got) && got == n;
}
void poke(ULONG_PTR at, BYTE value) {
    WriteProcessMemory(process, LPVOID(at), &value, 1, nullptr);
    FlushInstructionCache(process, LPCVOID(at), 1);
}
Break* insert(ULONG_PTR at, Break::Kind kind) {
    auto found = breaks.find(at);
    if (found != breaks.end()) return &found->second;
    Break b;
    b.kind = kind;
    if (!read(at, &b.original, 1)) return nullptr;
    poke(at, 0xCC);
    return &(breaks[at] = b);
}

// Text behind a pointer, if there is any: at least four printable characters, ASCII or UTF-16.
std::wstring text_at(ULONG_PTR p) {
    BYTE raw[400] = {};
    SIZE_T got = 0;
    if (p < 0x10000) return L"";
    if (!ReadProcessMemory(process, LPCVOID(p), raw, sizeof raw - 2, &got)) {
        // The page may end before 398 bytes: take what is left of it.
        SIZE_T left = 0x1000 - (p & 0xfff);
        if (left >= sizeof raw || !ReadProcessMemory(process, LPCVOID(p), raw, left, &got)) return L"";
    }
    size_t n = 0;
    while (n < got && raw[n] >= 32 && raw[n] < 127) n++;
    if (n >= 4 && n < got && raw[n] == 0) {
        std::wstring out = L"\"";
        for (size_t i = 0; i < n; i++) out += wchar_t(raw[i]);
        return out + L"\"";
    }
    const wchar_t* w = reinterpret_cast<const wchar_t*>(raw);
    n = 0;
    while (n < got / 2 && w[n] >= 32 && w[n] < 0x2000 && w[n] != 127) n++;
    if (n >= 4 && n < got / 2 && w[n] == 0) return L"L\"" + std::wstring(w, n) + L"\"";
    return L"";
}

std::wstring object_name(ULONG_PTR attributes) {
    struct { ULONG length; ULONG pad; ULONG_PTR root; ULONG_PTR name; } oa{};
    struct { USHORT length, maximum; ULONG pad; ULONG_PTR buffer; } us{};
    if (!read(attributes, &oa, sizeof oa) || !read(oa.name, &us, sizeof us) || us.length > 2000) return L"?";
    std::wstring name(us.length / 2, L'\0');
    if (us.length && !read(us.buffer, name.data(), us.length)) return L"?";
    if (oa.root) name = L"<handle " + std::to_wstring(oa.root) + L">\\" + name;
    return name;
}

void callers(const CONTEXT& c, int most) {
    ULONG_PTR stack[512];
    SIZE_T got = 0;
    ReadProcessMemory(process, LPCVOID(c.Rsp), stack, sizeof stack, &got);
    int shown = 0;
    for (SIZE_T i = 0; i < got / sizeof(ULONG_PTR) && shown < most; i++) {
        if (stack[i] >= base && stack[i] < base + size) {
            wprintf(L" +%#zx", stack[i] - base);
            shown++;
        }
    }
}

// A breakpoint of ours was hit by thread `id`. Says what there is to say and arranges the step over it.
void hit(DWORD id, ULONG_PTR at) {
    Thread& t = threads[id];
    CONTEXT c{};
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    GetThreadContext(t.handle, &c);
    Break& b = breaks.find(at)->second;
    double s = double(GetTickCount64() - started) / 1000.0;
    bool erase = false;
    if (b.kind == Break::Return) {
        // Ours if this thread waits for this address at this depth; else another thread passing by.
        for (size_t i = t.calls.size(); i-- > 0;) {
            if (t.calls[i].return_address == at && t.calls[i].stack_after == c.Rsp) {
                wprintf(L"[%7.3f %5lu] %s -> %#llx %s\n", s, id, t.calls[i].what.c_str(), c.Rax, text_at(c.Rax).c_str());
                t.calls.erase(t.calls.begin() + i);
                if (--b.waiting == 0) erase = true;
                break;
            }
        }
    } else {
        long n = ++b.hits;
        std::wstring what;
        bool say = n <= b.limit;
        if (b.kind == Break::File) {
            std::wstring name = object_name(b.name_register == 0 ? c.Rcx : c.R8);
            static const wchar_t* dull[] = {L"\\Windows\\", L"\\WINDOWS\\", L"\\Device\\", L"\\ProgramData\\Microsoft\\Windows",
                                            L"\\REGISTRY\\", L"\\??\\PIPE", L"\\??\\pipe", L"\\??\\MountPointManager", L"\\??\\Nsi",
                                            L"\\??\\C:\\Program Files\\WindowsApps", L"\\AppData\\", L"\\??\\HID#", L"\\??\\hid#",
                                            L"\\??\\XboxGIP", L"VCRUNTIME140", L"ameInputRedist", L"ameinputredist"};
            say = true;
            if (!files_all) {
                for (const wchar_t* d : dull) {
                    if (name.find(d) != std::wstring::npos) say = false;
                }
            }
            what = b.name + L" " + name;
        } else {
            wchar_t line[64];
            swprintf_s(line, L"title+%#zx", at - base);
            what = line;
            if (say) {
                wprintf(L"[%7.3f %5lu] at %s (hit %ld): rcx %#llx %s rdx %#llx %s r8 %#llx %s r9 %#llx %s\n", s, id, line, n, c.Rcx,
                        text_at(c.Rcx).c_str(), c.Rdx, text_at(c.Rdx).c_str(), c.R8, text_at(c.R8).c_str(), c.R9,
                        text_at(c.R9).c_str());
                wprintf(L"    rax %#llx rbx %#llx rsi %#llx rdi %#llx rbp %#llx rsp %#llx; callers:", c.Rax, c.Rbx, c.Rsi, c.Rdi, c.Rbp,
                        c.Rsp);
                callers(c, 6);
                wprintf(L"\n");
            }
        }
        if (say && (b.want_return || b.kind == Break::File)) {
            ULONG_PTR back = 0;
            if (read(c.Rsp, &back, sizeof back)) {
                Break* r = insert(back, Break::Return);
                if (r && r->kind == Break::Return) {
                    r->waiting++;
                    t.calls.push_back({back, c.Rsp + 8, what});
                }
            }
        }
    }
    // Step over: the original byte back, one instruction with the other threads held, then the int 3 again.
    poke(at, breaks[at].original);
    if (erase) breaks.erase(at);
    else t.reinsert = at;
    t.stepping = true;
    c.Rip = at;
    c.EFlags |= 0x100;
    c.ContextFlags = CONTEXT_CONTROL;
    SetThreadContext(t.handle, &c);
    for (auto& [other, thread] : threads) {
        if (other != id) SuspendThread(thread.handle);
    }
}

// The single step after a breakpoint: the int 3 goes back, the other threads run again.
bool stepped(DWORD id) {
    auto found = threads.find(id);
    if (found == threads.end() || !found->second.stepping) return false;
    Thread& t = found->second;
    if (t.reinsert && breaks.count(t.reinsert)) poke(t.reinsert, 0xCC);
    t.reinsert = 0;
    t.stepping = false;
    for (auto& [other, thread] : threads) {
        if (other != id) ResumeThread(thread.handle);
    }
    return true;
}

void arm(const Options& o) {
    for (const std::wstring& spec : o.title_breaks) {
        wchar_t* end = nullptr;
        ULONG_PTR offset = wcstoull(spec.c_str(), &end, 16);
        Break* b = insert(base + offset, Break::Title);
        if (!b) {
            wprintf(L"no breakpoint at title+%#zx\n", offset);
            continue;
        }
        if (*end == L'r') {
            b->want_return = true;
            end++;
        }
        if (*end == L':') b->limit = wcstol(end + 1, nullptr, 10);
    }
    if (o.files) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");  // at the same address in the title's process
        struct { const char* name; int reg; } calls[] = {{"NtCreateFile", 2}, {"NtOpenFile", 2}, {"NtQueryAttributesFile", 0},
                                                         {"NtQueryFullAttributesFile", 0}};
        for (auto& call : calls) {
            Break* b = insert(ULONG_PTR(GetProcAddress(ntdll, call.name)), Break::File);
            if (!b) continue;
            b->name_register = call.reg;
            b->name.assign(call.name, call.name + strlen(call.name));
        }
    }
}

}  // namespace dbg

// `memory_end`: the memory guard's event (MemWatch::ended, XL_MEM_ABORT=1); once set, the run ends as at --seconds.
static void watch(const PROCESS_INFORMATION& pi, DWORD seconds, const dbg::Options& options, HANDLE memory_end) {
    using namespace dbg;
    started = GetTickCount64();
    ULONGLONG until = started + ULONGLONG(seconds) * 1000;
    process = pi.hProcess;
    bool first_break = true;
    std::map<DWORD, long> quiet;  // first-chance exception codes of the system's own, counted
    for (;;) {
        DEBUG_EVENT e{};
        ULONGLONG now = GetTickCount64();
        if (now >= until || (memory_end && WaitForSingleObject(memory_end, 0) == WAIT_OBJECT_0)) break;
        // At most 1 s per wait: a debug event wait cannot also wait for the memory guard's event.
        if (!WaitForDebugEvent(&e, DWORD(until - now < 1000 ? until - now : 1000))) {
            if (GetLastError() == ERROR_SEM_TIMEOUT) continue;
            break;
        }
        DWORD answer = DBG_CONTINUE;
        switch (e.dwDebugEventCode) {
        case CREATE_PROCESS_DEBUG_EVENT: {
            base = ULONG_PTR(e.u.CreateProcessInfo.lpBaseOfImage);
            IMAGE_DOS_HEADER dos{};
            IMAGE_NT_HEADERS64 nt{};
            ReadProcessMemory(pi.hProcess, LPCVOID(base), &dos, sizeof dos, nullptr);
            ReadProcessMemory(pi.hProcess, LPCVOID(base + dos.e_lfanew), &nt, sizeof nt, nullptr);
            size = nt.OptionalHeader.SizeOfImage;
            wprintf(L"image at %p, %zu MiB\n", (void*)base, size >> 20);
            if (e.u.CreateProcessInfo.hFile) CloseHandle(e.u.CreateProcessInfo.hFile);
            threads[e.dwThreadId].handle = e.u.CreateProcessInfo.hThread;
            arm(options);
            break;
        }
        case CREATE_THREAD_DEBUG_EVENT:
            threads[e.dwThreadId].handle = e.u.CreateThread.hThread;
            break;
        case EXIT_THREAD_DEBUG_EVENT:
            threads.erase(e.dwThreadId);
            break;
        case LOAD_DLL_DEBUG_EVENT: {
            wchar_t name[MAX_PATH] = L"?";
            if (e.u.LoadDll.hFile) {
                GetFinalPathNameByHandleW(e.u.LoadDll.hFile, name, MAX_PATH, 0);
                CloseHandle(e.u.LoadDll.hFile);
            }
            if (!wcsstr(name, L"\\Windows\\System32\\") && !wcsstr(name, L"\\Windows\\WinSxS\\")) {
                wprintf(L"  loads %s at %p\n", name, e.u.LoadDll.lpBaseOfDll);
            }
            break;
        }
        case OUTPUT_DEBUG_STRING_EVENT: {
            char text[1024] = {};
            SIZE_T n = e.u.DebugString.nDebugStringLength < sizeof text - 2 ? e.u.DebugString.nDebugStringLength : sizeof text - 2;
            ReadProcessMemory(pi.hProcess, e.u.DebugString.lpDebugStringData, text, n, nullptr);
            if (e.u.DebugString.fUnicode) {
                wchar_t* w = (wchar_t*)text;
                size_t len = wcslen(w);
                while (len && w[len - 1] <= 32) w[--len] = 0;
                wprintf(L"  says: %s\n", w);
            } else {
                size_t len = strlen(text);
                while (len && (unsigned char)text[len - 1] <= 32) text[--len] = 0;
                printf("  says: %s\n", text);
            }
            break;
        }
        case EXCEPTION_DEBUG_EVENT: {
            const EXCEPTION_RECORD& r = e.u.Exception.ExceptionRecord;
            ULONG_PTR at = ULONG_PTR(r.ExceptionAddress);
            if (r.ExceptionCode == EXCEPTION_BREAKPOINT && breaks.count(at)) {
                hit(e.dwThreadId, at);
                break;
            }
            if (r.ExceptionCode == EXCEPTION_SINGLE_STEP && stepped(e.dwThreadId)) break;
            if (r.ExceptionCode == EXCEPTION_BREAKPOINT && first_break) {  // the loader's own
                first_break = false;
                break;
            }
            answer = DBG_EXCEPTION_NOT_HANDLED;
            static const bool quiet_handled = [] {
                wchar_t value[4]{};
                return GetEnvironmentVariableW(L"XL_DEBUG_FAULT_SUMMARY", value, 4) == 1 && value[0] == L'1';
            }();
            if (quiet_handled && e.u.Exception.dwFirstChance && r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION) break;
            bool ours = at >= base && at < base + size;
            // An error a Windows Runtime component reports on its way (code, text): one line, the text matters.
            if (r.ExceptionCode == 0x40080201 && r.NumberParameters >= 3) {
                wchar_t message[300] = {};
                SIZE_T chars = r.ExceptionInformation[1] < 298 ? r.ExceptionInformation[1] : 298;
                ReadProcessMemory(pi.hProcess, LPCVOID(r.ExceptionInformation[2]), message, chars * 2, nullptr);
                if (++quiet[r.ExceptionCode] <= 12) wprintf(L"  runtime error %#010llx: %s\n", r.ExceptionInformation[0], message);
                break;
            }
            if (!ours && e.u.Exception.dwFirstChance && r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION &&
                ++quiet[r.ExceptionCode] > 4) {
                break;
            }
            wprintf(L"EXCEPTION %#010lx (%s chance) on thread %lu at %p", r.ExceptionCode,
                    e.u.Exception.dwFirstChance ? L"first" : L"second", e.dwThreadId, (void*)at);
            if (ours) wprintf(L" = title+%#zx", at - base);
            if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters >= 2) {
                wprintf(L", %s %p", r.ExceptionInformation[0] ? L"writing" : L"reading", (void*)r.ExceptionInformation[1]);
            } else {
                for (DWORD i = 0; i < r.NumberParameters && i < 4; i++) wprintf(L" [%#llx]", r.ExceptionInformation[i]);
            }
            wprintf(L"\n");
            CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            auto thread = threads.find(e.dwThreadId);
            if (thread != threads.end() && GetThreadContext(thread->second.handle, &c)) {
                wprintf(L"  rcx %#llx rdx %#llx r8 %#llx r9 %#llx rax %#llx rsi %#llx rdi %#llx rbx %#llx\n", c.Rcx, c.Rdx, c.R8, c.R9, c.Rax,
                        c.Rsi, c.Rdi, c.Rbx);
                if (!e.u.Exception.dwFirstChance) {
                    wprintf(L"  r10 %#llx r11 %#llx r12 %#llx r13 %#llx r14 %#llx r15 %#llx rbp %#llx rsp %#llx\n",
                            c.R10, c.R11, c.R12, c.R13, c.R14, c.R15, c.Rbp, c.Rsp);
                    // Query the dying process out of process. No locks or callbacks in a faulting title thread.
                    // Optional offline list snapshot while every target thread is stopped at a fatal AV.
                    // Configure the fault RVA and head offset for the observed traversal (owner RDI, cursor R15).
                    wchar_t list_spec[64]{};
                    unsigned long long fault_rva = 0, head_offset = 0;
                    if (ours && r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
                        GetEnvironmentVariableW(L"XL_DEBUG_FAULT_LIST", list_spec, 64) &&
                        swscanf_s(list_spec, L"%llx,%llx", &fault_rva, &head_offset) == 2 &&
                        (!fault_rva || fault_rva == at - base) && head_offset <= 4096 && c.Rdi <= ~ULONG_PTR(0) - head_offset) {
                        ULONG_PTR node = 0, prev = 0;
                        bool readable = !!ReadProcessMemory(pi.hProcess, LPCVOID(c.Rdi + head_offset), &node, sizeof(node), nullptr);
                        wprintf(L"  list owner %p head %p current %p head_read %u\n", (void*)c.Rdi, (void*)node, (void*)c.R15, readable);
                        ULONG_PTR owner_words[10]{};
                        if (ReadProcessMemory(pi.hProcess, LPCVOID(c.Rdi), owner_words, sizeof(owner_words), nullptr)) {
                            wprintf(L"  list owner words");
                            for (auto word : owner_words) wprintf(L" %p", (void*)word);
                            wprintf(L"\n");
                        }
                        unsigned steps = 0;
                        while (readable && node && node != c.R15 && steps < 4096) {
                            prev = node;
                            readable = !!ReadProcessMemory(pi.hProcess, LPCVOID(prev), &node, sizeof(node), nullptr);
                            ++steps;
                            if (node == prev) break;
                        }
                        const bool linked = readable && node == c.R15;
                        wprintf(L"  list reached %u steps %u previous %p cursor %p\n", linked, steps,
                                (void*)(linked ? prev : 0), (void*)node);
                        if (linked && prev) {
                            ULONG_PTR words[3]{};
                            if (ReadProcessMemory(pi.hProcess, LPCVOID(prev), words, sizeof(words), nullptr))
                                wprintf(L"  list previous words %p %p %#llx\n", (void*)words[0], (void*)words[1], words[2]);
                        }
                    }
                    for (ULONG_PTR p : {c.Rax, c.Rbx, c.Rcx, c.Rdx, c.Rsi, c.Rdi, c.R8, c.R9, c.R10, c.R11,
                                        c.R12, c.R13, c.R14, c.R15, c.Rbp, c.Rsp}) {
                        MEMORY_BASIC_INFORMATION m{};
                        if (p && VirtualQueryEx(pi.hProcess, LPCVOID(p), &m, sizeof(m)) && m.State != MEM_FREE)
                            wprintf(L"  fault region %p base %p allocation %p bytes %zu state %#lx protect %#lx type %#lx\n",
                                    (void*)p, m.BaseAddress, m.AllocationBase, m.RegionSize, m.State, m.Protect, m.Type);
                    }
                }
                if (ours) {
                    // What rsi and rbx point at (objects the stopping code was looking at).
                    for (ULONG_PTR p : {ULONG_PTR(c.Rsi), ULONG_PTR(c.Rbx)}) {
                        ULONG32 words[16] = {};
                        if (ReadProcessMemory(pi.hProcess, LPCVOID(p), words, sizeof words, nullptr)) {
                            wprintf(L"  [%p]:", (void*)p);
                            for (ULONG32 w : words) wprintf(L" %08x", w);
                            wprintf(L"\n");
                        }
                    }
                }
                wprintf(L"  callers in the title:");
                callers(c, 12);
                wprintf(L"\n");
            }
            break;
        }
        case EXIT_PROCESS_DEBUG_EVENT:
            wprintf(L"the title exits with %#010lx\n", e.u.ExitProcess.dwExitCode);
            ContinueDebugEvent(e.dwProcessId, e.dwThreadId, DBG_CONTINUE);
            return;
        }
        fflush(stdout);
        ContinueDebugEvent(e.dwProcessId, e.dwThreadId, answer);
    }
    for (auto& [address, b] : breaks) {
        if (b.kind == Break::Return || !b.hits) continue;
        if (address >= base && address < base + size) wprintf(L"breakpoint title+%#zx: %ld hits\n", address - base, b.hits);
        else wprintf(L"breakpoint %s: %ld hits\n", b.name.c_str(), b.hits);
    }
}

// The run lock is let go only when the title's process has ended AND its memory is back, not 5 s after
// TerminateProcess: a title with GPU memory lived on for more than a minute holding ~16 GiB of commit (audit 17), and
// the next run would have started on top of it. Two steps, each bounded (5 minutes) and said every 10 s: the process
// ends (its threads have left the kernel; a process whose exit is held, e.g. by a debugger or a driver, is not
// signalled yet), then its private bytes are below 16 MiB (what it held is the system's again). Who still holds
// a handle of the ended process does not matter: system services keep them for minutes (measured: 1-2 handles for more
// than 5 minutes after a game run) without any memory behind them.
// With --debug, xlaunch stays the title's debugger after watch() has stopped answering: a debuggee's exit is held until
// its debugger continues the exit events, so TerminateProcess left the title unsignalled until xlaunch itself ended
// (the 5-minute teardown wait of every --debug run). Answer every remaining event until the process has ended.
static void drain_debug(const PROCESS_INFORMATION& pi) {
    const ULONGLONG from = GetTickCount64();
    for (;;) {
        DEBUG_EVENT e{};
        if (!WaitForDebugEvent(&e, 1000)) {
            if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0 || GetTickCount64() - from > 300000) return;
            continue;
        }
        if (e.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT && e.u.CreateProcessInfo.hFile) CloseHandle(e.u.CreateProcessInfo.hFile);
        if (e.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT && e.u.LoadDll.hFile) CloseHandle(e.u.LoadDll.hFile);
        // Exceptions are passed back unhandled: the process is being ended, nothing of it is to be resumed.
        ContinueDebugEvent(e.dwProcessId, e.dwThreadId,
                           e.dwDebugEventCode == EXCEPTION_DEBUG_EVENT ? DBG_EXCEPTION_NOT_HANDLED : DBG_CONTINUE);
        if (e.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT && e.dwProcessId == pi.dwProcessId) return;
    }
}

static bool wait_gone(const PROCESS_INFORMATION& pi) {
    const ULONGLONG from = GetTickCount64();
    while (WaitForSingleObject(pi.hProcess, 10000) == WAIT_TIMEOUT) {
        if (GetTickCount64() - from > 300000) {
            wprintf(L"the title's process has not ended 5 minutes after the run: giving up the run lock\n");
            return false;
        }
        wprintf(L"waiting for the title's process to end (%llu s)\n", (GetTickCount64() - from) / 1000);
    }
    const ULONGLONG ended = GetTickCount64();
    PROCESS_MEMORY_COUNTERS_EX m{};
    for (ULONGLONG said = ended;;) {
        m = {};
        m.cb = sizeof m;
        if (!GetProcessMemoryInfo(pi.hProcess, (PROCESS_MEMORY_COUNTERS*)&m, sizeof m) ||
            m.PrivateUsage < (16u << 20)) {   // what an ended process object keeps (measured: 0.1 MiB)
            break;
        }
        const ULONGLONG now = GetTickCount64();
        if (now - ended > 300000) {
            wprintf(L"the title's process still holds %.1f MiB 5 minutes after it ended: giving up the run lock\n",
                    m.PrivateUsage / 1048576.0);
            return false;
        }
        if (now - said >= 10000) {
            said = now;
            wprintf(L"the title's process has ended and still holds %.1f MiB (%llu s): waiting\n", m.PrivateUsage / 1048576.0,
                    (now - ended) / 1000);
        }
        Sleep(50);
    }
    const ULONGLONG took = GetTickCount64() - from;
    if (took > 1000) wprintf(L"the title's process had ended and returned its memory %.1f s after the end of the run\n", took / 1000.0);
    return true;
}

int wmain(int argc, wchar_t** argv) {
    std::wstring game = L"C:\\gulfstream-work\\game";
    std::wstring exe_name = L"game_scarlett_master.exe";
    std::wstring data = L"C:\\gulfstream-work\\xl-scratch";
    std::wstring device;  // --device sdk-null: diagnostic run on the SDK's null-GPU driver; nothing: our d3d12_xs.dll
    std::wstring log_file;  // --log: the modules' log (default: gulfstream.log beside xlaunch.exe)
    std::wstring label;  // --label: shown by gpurun --status (the GPU slot ledger, gpuslots.h)
    DWORD seconds = 30;
    bool debug = false;
    bool mem_check = false;
    dbg::Options options;
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--debug")) debug = true;
        if (!wcscmp(argv[i], L"--mem-check")) mem_check = true;
        if (!wcscmp(argv[i], L"--files")) options.files = true;
        if (!wcscmp(argv[i], L"--files-all")) options.files = dbg::files_all = true;
        if (!wcscmp(argv[i], L"--sound")) SetEnvironmentVariableW(L"GULFSTREAM_SOUND", L"1");
        if (i + 1 >= argc) continue;
        if (!wcscmp(argv[i], L"--game")) game = argv[i + 1];
        if (!wcscmp(argv[i], L"--exe")) exe_name = argv[i + 1];
        if (!wcscmp(argv[i], L"--data")) data = argv[i + 1];
        if (!wcscmp(argv[i], L"--device")) device = argv[i + 1];
        if (!wcscmp(argv[i], L"--log")) log_file = argv[i + 1];
        if (!wcscmp(argv[i], L"--label")) label = argv[i + 1];
        if (!wcscmp(argv[i], L"--seconds")) seconds = wcstoul(argv[i + 1], nullptr, 10);
        if (!wcscmp(argv[i], L"--break")) {
            std::wstring list = argv[i + 1];
            for (size_t from = 0; from < list.size();) {
                size_t comma = list.find(L',', from);
                if (comma == std::wstring::npos) comma = list.size();
                options.title_breaks.push_back(list.substr(from, comma - from));
                from = comma + 1;
            }
        }
    }
    // The memory guard (memguard.h): limits from XL_MIN_COMMIT_HEADROOM_GB, XL_MIN_VRAM_BUDGET_GB, XL_MEM_WAIT_SECONDS,
    // XL_MEM_ABORT (read in mem_limits_from_env).
    MemWatch memory;
    memory.limits = mem_limits_from_env();
    if (mem_check) {
        const MemReading r = mem_read();
        const MemVerdict v = mem_verdict(r, memory.limits);
        wprintf(L"%s\n%s%s (XL_MEM_WAIT_SECONDS %lu, XL_MEM_ABORT %s)\n", mem_line(r, memory.limits).c_str(),
                v.ok ? L"memory guard: would start" : L"memory guard: short: ", v.why.c_str(), memory.limits.wait_seconds,
                memory.limits.abort_on_critical ? L"1" : L"off");
        return v.ok ? 0 : kMemExitShort;
    }
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring run(self);
    run.erase(run.find_last_of(L'\\'));
    std::wstring source = game + L"\\" + exe_name, target = run + L"\\" + exe_name;

    WIN32_FILE_ATTRIBUTE_DATA a{}, b{};
    bool have = GetFileAttributesExW(target.c_str(), GetFileExInfoStandard, &b) != 0;
    if (!GetFileAttributesExW(source.c_str(), GetFileExInfoStandard, &a)) {
        wprintf(L"no executable at %s\n", source.c_str());
        return 2;
    }
    if (!have || a.nFileSizeLow != b.nFileSizeLow || CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) != 0) {
        wprintf(L"copying the executable to %s\n", target.c_str());
        if (!CopyFileW(source.c_str(), target.c_str(), FALSE)) {
            wprintf(L"copy failed: %lu\n", GetLastError());
            return 2;
        }
    }
    // The loader finds the SDK's xg_xs.dll in the child environment; DirectStorage
    // also uses GULFSTREAM_SDK_BIN to load BCPack from the installed SDK.
    wchar_t sdk_bin[MAX_PATH]{};
    const DWORD sdk_len = GetEnvironmentVariableW(L"GULFSTREAM_SDK_BIN", sdk_bin, MAX_PATH);
    if (!sdk_len || sdk_len >= MAX_PATH) {
        wcscpy_s(sdk_bin, L"C:\\gulfstream-work\\gdkx-ref\\sdk\\devpctools");
    }
    SetEnvironmentVariableW(L"GULFSTREAM_SDK_BIN", sdk_bin);
    const DWORD path_len = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    std::wstring path(path_len ? path_len : 1, L'\0');
    const DWORD existing = GetEnvironmentVariableW(L"PATH", path.data(), (DWORD)path.size());
    path.resize(existing < path.size() ? existing : 0);
    path.insert(0, std::wstring(sdk_bin) + L";");
    SetEnvironmentVariableW(L"PATH", path.c_str());
    auto from_sdk = [&](const wchar_t* name, const wchar_t* as) {
        std::wstring from = std::wstring(sdk_bin) + L"\\" + name, to = run + L"\\" + as;
        WIN32_FILE_ATTRIBUTE_DATA s{}, t{};
        if (!GetFileAttributesExW(from.c_str(), GetFileExInfoStandard, &s)) {
            wprintf(L"no %s in %s (GULFSTREAM_SDK_BIN)\n", name, sdk_bin);
            return false;
        }
        if (!GetFileAttributesExW(to.c_str(), GetFileExInfoStandard, &t) || s.nFileSizeLow != t.nFileSizeLow ||
            CompareFileTime(&s.ftLastWriteTime, &t.ftLastWriteTime) != 0) {
            bool ok = CopyFileW(from.c_str(), to.c_str(), FALSE) != 0;
            wprintf(L"copying the SDK's %s to %s: %s\n", name, to.c_str(), ok ? L"ok" : L"FAILED");
            return ok;
        }
        return true;
    };
    // --device sdk-null: the SDK's own device library and user-mode driver (PC builds), run in null-GPU mode by
    // xl_sdk_null.dll (see src\stubs\sdk_null.cpp). The library keeps its name except that d3d12_xs.dll is ours.
    if (!device.empty()) SetEnvironmentVariableW(L"GULFSTREAM_DEVICE", device.c_str());
    wchar_t device_mode[16] = L"";
    GetEnvironmentVariableW(L"GULFSTREAM_DEVICE", device_mode, 16);
    if (!_wcsicmp(device_mode, L"sdk-null")) {
        bool all = from_sdk(L"d3d12_xs.dll", L"d3d12_xs_sdk.dll");
        all = from_sdk(L"xgs12_pc_xs.dll", L"xgs12_pc_xs.dll") && all;
        all = from_sdk(L"xbsc_xs.dll", L"xbsc_xs.dll") && all;
        if (!all) wprintf(L"--device sdk-null: the SDK's driver set is incomplete; our d3d12_xs.dll will answer\n");
    }
    std::wstring log = log_file.empty() ? run + L"\\gulfstream.log" : log_file;
    DeleteFileW(log.c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_LOG", log.c_str());
    // For xlrt.dll: the game folder (the title's drive G:\, never written) and where what the title writes goes.
    SetEnvironmentVariableW(L"GULFSTREAM_GAME", game.c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_DATA", data.c_str());
    // No message boxes of the loader for a missing module or entry: the exit code says it.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX | SEM_NOGPFAULTERRORBOX);

    // One game at a time on this PC, whichever worktree starts it: several at once share one GPU and one desktop,
    // and a GPU hang of one makes the driver reset for all. A run waits here for the one before it (an abandoned
    // lock, left by a run that was killed, counts as free).
    // GULFSTREAM_RUN_LOCK: another name for the lock (xlaunch_test, so that it never waits for a real run).
    wchar_t lock_name[96] = L"Local\\gulfstream-game-run";
    GetEnvironmentVariableW(L"GULFSTREAM_RUN_LOCK", lock_name, 96);
    // A game run is a GPU job: it takes one of the PC's GPU job slots first (gpuslots.h; slot before the game-run lock,
    // the same order as gpurun's children), unless a gpurun around us holds one, or the lock is a test's own name.
    // The slot is held until xlaunch ends (an ended process frees its mutexes).
    GpuSlots slots;
    // The ledger entry (gpurun --status) is deleted when xlaunch ends (atexit) or is left to readers when it is killed.
    // No slot objects (CreateMutex refused, e.g. created by another user without access for us): no run (until gpuq2
    // the result was ignored and the game ran without a slot).
    if (!gpu_slot_inherited() && !wcscmp(lock_name, L"Local\\gulfstream-game-run") &&
        !gpu_slots_acquire(slots, false, L"xlaunch", label.empty() ? nullptr : label.c_str())) {
        fwprintf(stderr, L"xlaunch: no GPU slot (see above): not started\n");
        return 2;
    }
    HANDLE turn = CreateMutexW(nullptr, FALSE, lock_name);
    // Under `gpurun --max-seconds` (GULFSTREAM_GPU_LOCKWAIT set; no-op otherwise) the waits below (game-run lock, then memory)
    // are not GPU work; registered, gpurun's kill clock stands still and its declared end is withdrawn meanwhile
    // (gpuslots.h, "Game-run lock waits"; gpurun counts only processes of its own job). ONE registration spans both waits
    // when both happen: ending it between them (the memory reading takes some 10 ms) could let gpurun's 250 ms poll see
    // no wait, re-declare its end for a moment (a backfill could be admitted against it) and withdraw it again.
    GpuLockWaitMark offclock;
    bool off_clock = false;
    if (turn) {
        DWORD got = WaitForSingleObject(turn, 0);
        if (got == WAIT_TIMEOUT) {
            wprintf(L"another game run is in progress: waiting for it\n");
            gpu_ledger_state(gpu_holding(slots, L"waiting for the game-run lock").c_str());
            offclock = gpu_lockwait_begin();
            off_clock = true;
            got = WaitForSingleObject(turn, INFINITE);
            gpu_ledger_state(gpu_holding(slots).c_str());
        }
        (void)got;  // WAIT_OBJECT_0 or WAIT_ABANDONED: ours now; released when xlaunch ends
    }
    // Memory guard (memguard.h; 2026-12-03, a world run on a full machine: 17 driver resets, the user's game ended).
    // After the game-run lock (a game before us gives its memory back first), with the slot held: the title starts only
    // with enough commit headroom and GPU local budget; else a reading every 10 s, each printed with its reason, for at
    // most XL_MEM_WAIT_SECONDS, then exit 5 without a title. Under `gpurun --max-seconds` the wait is registered like a
    // game-run lock wait (not GPU work: gpurun's kill clock stands still and its declared end is withdrawn meanwhile).
    {
        MemReading r = mem_read();
        MemVerdict v = mem_verdict(r, memory.limits);
        wprintf(L"%s\n", mem_line(r, memory.limits).c_str());
        if (!v.ok) {
            const ULONGLONG from = GetTickCount64();
            gpu_ledger_state(gpu_holding(slots, L"waiting for memory").c_str());
            if (!off_clock) {
                offclock = gpu_lockwait_begin();
                off_clock = true;
            }
            for (;;) {
                const ULONGLONG waited = GetTickCount64() - from;
                if (waited >= ULONGLONG(memory.limits.wait_seconds) * 1000) break;
                wprintf(L"memory short, not starting the title yet (%llu of %lu s): %s\n", waited / 1000, memory.limits.wait_seconds,
                        v.why.c_str());
                fflush(stdout);
                const ULONGLONG left = ULONGLONG(memory.limits.wait_seconds) * 1000 - waited;
                Sleep(DWORD(left < 10000 ? left : 10000));
                r = mem_read();
                v = mem_verdict(r, memory.limits);
                if (v.ok) break;
            }
            gpu_ledger_state(gpu_holding(slots).c_str());
            wprintf(L"%s\n", mem_line(r, memory.limits).c_str());
            if (!v.ok) {
                if (off_clock) gpu_lockwait_end(offclock);
                wprintf(L"MEMORY SHORT for %lu s (XL_MEM_WAIT_SECONDS): the title is not started: %s\n", memory.limits.wait_seconds,
                        v.why.c_str());
                fflush(stdout);
                if (turn) ReleaseMutex(turn);
                return kMemExitShort;
            }
            wprintf(L"memory: enough after %.0f s\n", (GetTickCount64() - from) / 1000.0);
        }
        fflush(stdout);
    }
    if (off_clock) gpu_lockwait_end(offclock);  // back on gpurun's clock: from here on it is the run
    STARTUPINFOW si{sizeof si};
    // The title's first window is shown without activation (xlrt's window part places it on GULFSTREAM_MONITOR).
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNOACTIVATE;
    PROCESS_INFORMATION pi{};
    std::wstring command = L"\"" + target + L"\"";
    // Bottom-up ASLR off for the title's process (GULFSTREAM_ASLR=1 keeps it on): the kernel then places a GPU upload heap's
    // mapping first-fit from low addresses, so d3d12_xs puts the write-combined pool's home (2.2 GiB) where xmem chose
    // it in milliseconds instead of steering it down from the top for seconds (docs\unified-memory-design.md 14.7).
    // Image ASLR stays on; xmem keeps the title's 2..4 GiB window free for its 32-bit graphics memory.
    STARTUPINFOEXW sx{};
    sx.StartupInfo = si;
    sx.StartupInfo.cb = sizeof sx;
    std::vector<char> attributes;
    DWORD64 policy = PROCESS_CREATION_MITIGATION_POLICY_BOTTOM_UP_ASLR_ALWAYS_OFF;
    wchar_t aslr[8] = L"";
    if (!(GetEnvironmentVariableW(L"GULFSTREAM_ASLR", aslr, 8) && aslr[0] == L'1')) {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        attributes.resize(bytes);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
        if (InitializeProcThreadAttributeList(list, 1, 0, &bytes) &&
            UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &policy, sizeof policy, nullptr, nullptr)) {
            sx.lpAttributeList = list;
        }
    }
    if (!CreateProcessW(target.c_str(), command.data(), nullptr, nullptr, FALSE,
                        (debug ? DEBUG_ONLY_THIS_PROCESS : 0) | (sx.lpAttributeList ? EXTENDED_STARTUPINFO_PRESENT : 0), nullptr,
                        game.c_str(), &sx.StartupInfo, &pi)) {
        wprintf(L"CreateProcess failed: %lu\n", GetLastError());
        return 3;
    }
    if (sx.lpAttributeList) DeleteProcThreadAttributeList(sx.lpAttributeList);
    // The title must not outlive its launcher: when xlaunch is killed (an agent's task stopped, a console closed), a
    // title left running kept the GPU and the run lock's promise broken until its device was lost (2026-11-30). A job
    // object that kills its processes when its last handle closes ends it with us; the handle is never closed
    // explicitly, so the job closes exactly when this process ends, however it ends.
    if (HANDLE job = CreateJobObjectW(nullptr, nullptr)) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
            !AssignProcessToJobObject(job, pi.hProcess)) {
            wprintf(L"note: the title is not tied to xlaunch's lifetime (job object: %lu)\n", GetLastError());
        }
    }
    wprintf(L"started pid %lu, waiting up to %lu s%s\n", pi.dwProcessId, seconds,
            sx.lpAttributeList ? L" (bottom-up ASLR off: GULFSTREAM_ASLR=1 keeps it)" : L"");
    // The run: until the title ends, --seconds have passed, or the memory guard ends it (XL_MEM_ABORT=1; commit headroom
    // below 2 GiB for 10 s is said either way). The guard's watch is a thread of xlaunch (memguard.h, MemWatch): one
    // reading of system commit a second, nothing in the title's process, nothing per frame; without XL_MEM_ABORT=1 it
    // only writes, and the wait below is the single wait it always was.
    memory.start();
    if (debug) {
        watch(pi, seconds, options, memory.ended);
    } else {
        const ULONGLONG ms = ULONGLONG(seconds) * 1000;
        HANDLE ends[2] = {pi.hProcess, memory.ended};
        WaitForMultipleObjects(memory.ended ? 2 : 1, ends, FALSE, ms < INFINITE ? DWORD(ms) : INFINITE - 1);
    }
    memory.stop();
    // 6 only when xlaunch ends a title that is still running for the guard (train103 audit M1): a title that ended by
    // itself in the second the watch fired keeps its own result.
    const bool running = WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT;
    const bool memory_ended = running && memory.ended_run();
    if (running) {
        if (memory_ended) wprintf(L"commit stayed critical (XL_MEM_ABORT=1): the run is ended by xlaunch\n");
        else wprintf(L"still running after %lu s: ended by xlaunch\n", seconds);
        // The modules' exit reports (xmem's ledger, census, budget; gameinput's counters and rumble stop) would never
        // run under TerminateProcess: ask for them first (named events of the title's process; at most 3 s; not while
        // a debugger holds the title). The request stays set (no module resets it); each module answers on its own
        // event, and the run ends when all that exist have answered.
        wchar_t name[64];
        swprintf_s(name, L"Local\\gulfstream-report-%lu", pi.dwProcessId);
        HANDLE ask = debug ? nullptr : OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        HANDLE done[3];
        DWORD answers = 0;
        for (const wchar_t* who : {L"", L"-input", L"-d3d"}) {  // xmem's, gameinput's, d3d12_xs's
            swprintf_s(name, L"Local\\gulfstream-reported%s-%lu", who, pi.dwProcessId);
            if (HANDLE h = ask ? OpenEventW(SYNCHRONIZE, FALSE, name) : nullptr) done[answers++] = h;
        }
        if (ask && answers && SetEvent(ask)) {
            wprintf(L"exit reports: %s\n", WaitForMultipleObjects(answers, done, TRUE, 3000) == WAIT_OBJECT_0 ? L"written" : L"not all written in 3 s");
        }
        for (DWORD i = 0; i < answers; i++) CloseHandle(done[i]);
        if (ask) CloseHandle(ask);
        TerminateProcess(pi.hProcess, 0x7fff0001);
    }
    if (debug) drain_debug(pi);
    const bool gone = wait_gone(pi);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    // 0x7fff0002: the game window was closed; d3d12_xs ended the run itself, its exit reports first (xs_queue.cpp end_run).
    wprintf(L"exit code %#010lx%s\n", code, code == 0x7fff0002 ? L": the game window was closed" : L"");
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (turn) ReleaseMutex(turn);  // only now may the next run start
    return !gone ? 4 : memory_ended ? kMemExitAborted : 0;
}
