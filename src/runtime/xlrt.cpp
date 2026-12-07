// xlrt.dll, part 1: the title's drives.
//
// A console title sees its package as drive G:\ (read-only) and gets scratch space on other letters (T:\ temporary,
// D:\ on a development kit). None of these exist here, and the letters that do exist here mean something else.
// So the title's own file calls are led through this module: its import table entries for the 13 calls it uses on
// paths are replaced at load, and each replacement turns the console path into a host path and calls the host.
//
// What this costs: per call, a look at the first three characters, and for a console drive one copy of the path.
// Reads and writes of an open file do not come through here at all (ReadFile, WriteFile and the others that take
// a handle stay the host's own).
//
// What it guarantees: nothing the title does through these calls writes into the game folder. A request that
// would (write access, a creating disposition, delete, rename, attribute change) is refused with
// ERROR_ACCESS_DENIED, as the console refuses writes to a package, and counted.
#define XLRT_BUILD
#include "xlrt.h"
#include "xl.h"
#include <sys/stat.h>
#include <atomic>
#include <cwchar>
#include <string>

namespace {

struct Drive {
    std::wstring root;  // host folder, no trailing backslash; empty: not a console drive
    bool read_only = false;
    std::atomic<long> uses{0};
};
Drive g_drives[26];
std::wstring g_game;  // the game folder: never written
std::wstring g_data;  // where the layer keeps what the title writes (drives\<letter>, saves)
std::wstring g_run;   // where the executable and our modules lie
std::atomic<long> g_refused{0}, g_passed{0}, g_unknown_said{0};
constexpr unsigned kMax = 1024;

bool starts_with(const wchar_t* path, const std::wstring& root) {
    return !root.empty() && _wcsnicmp(path, root.c_str(), root.size()) == 0 &&
           (path[root.size()] == 0 || path[root.size()] == L'\\' || path[root.size()] == L'/');
}

const wchar_t* host_path(const wchar_t* in, wchar_t* buffer, unsigned capacity, int* read_only) {
    if (read_only) *read_only = 0;
    if (!in) return in;
    const wchar_t* p = in;
    if (p[0] == L'\\' && p[1] == L'\\' && p[2] == L'?' && p[3] == L'\\') p += 4;
    wchar_t letter = p[0] | 0x20;
    if (p[1] != L':' || letter < L'a' || letter > L'z') {
        ++g_passed;
        return in;  // relative, or a device: the host's business (writes are checked by the caller)
    }
    // A host path we handed to the title ourselves comes back as it is (the host's D:\ and the console's D:\
    // share a letter: what lies under our own folders is the host's). The game folder is read-only whatever
    // letter it lies on, so that is looked at before the letter is taken for a console drive or not.
    if (!g_game.empty() && letter == (g_game[0] | 0x20) && starts_with(p, g_game)) {
        if (read_only) *read_only = 1;
        ++g_passed;
        return in;
    }
    Drive& d = g_drives[letter - L'a'];
    if (d.root.empty() || (p[2] != 0 && p[2] != L'\\' && p[2] != L'/')) {
        ++g_passed;
        return in;
    }
    if (starts_with(p, g_data) || starts_with(p, g_run)) {
        ++g_passed;
        return in;
    }
    const wchar_t* rest = p + 2;
    size_t need = d.root.size() + wcslen(rest) + 1;
    if (need > capacity) return nullptr;
    wmemcpy(buffer, d.root.c_str(), d.root.size());
    wchar_t* out = buffer + d.root.size();
    for (; *rest; rest++) *out++ = *rest == L'/' ? L'\\' : *rest;
    *out = 0;
    if (read_only) *read_only = d.read_only;
    if (d.uses++ == 0) xl::log("drives: first use of %c:\\ ('%ls' -> '%ls')", letter - 32, in, buffer);
    return buffer;
}

// May the title write what `host` names? Not if it lies in the game folder (the path may be relative: the
// working directory is the game folder).
bool may_write(const wchar_t* host, int read_only, const char* call) {
    bool refuse = read_only != 0;
    if (!refuse && host) {
        wchar_t full[kMax];
        DWORD n = GetFullPathNameW(host, kMax, full, nullptr);
        refuse = n == 0 || n >= kMax || starts_with(full, g_game);
    }
    if (refuse) {
        if (++g_refused <= 32) xl::log("drives: %s refused, the game folder is read-only: '%ls'", call, host ? host : L"(null)");
        SetLastError(ERROR_ACCESS_DENIED);
    }
    return !refuse;
}

std::atomic<long> g_opens{0}, g_open_failures{0};

// --- the replacements -------------------------------------------------------------------------------------------

HANDLE WINAPI hook_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security, DWORD disposition,
                               DWORD flags, HANDLE pattern) {
    wchar_t buffer[kMax];
    int read_only = 0;
    const wchar_t* host = host_path(name, buffer, kMax, &read_only);
    if (!host) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return INVALID_HANDLE_VALUE;
    }
    constexpr DWORD kWrite = GENERIC_WRITE | GENERIC_ALL | DELETE | WRITE_DAC | WRITE_OWNER | FILE_WRITE_DATA | FILE_APPEND_DATA |
                             FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES;
    if (((access & kWrite) || disposition != OPEN_EXISTING || (flags & FILE_FLAG_DELETE_ON_CLOSE)) &&
        !may_write(host, read_only, "CreateFileW")) {
        return INVALID_HANDLE_VALUE;
    }
    HANDLE handle = CreateFileW(host, access, share, security, disposition, flags, pattern);
    long n = ++g_opens;
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (++g_open_failures <= 64) xl::log("drives: open '%ls' FAILED, error %lu (access %#lx, disposition %lu)", name, error, access, disposition);
        SetLastError(error);
    } else if (n <= 48) {
        xl::log("drives: open '%ls' (access %#lx, flags %#lx)", name, access, flags);
    }
    return handle;
}

DWORD WINAPI hook_GetFileAttributesW(LPCWSTR name) {
    wchar_t buffer[kMax];
    const wchar_t* host = host_path(name, buffer, kMax, nullptr);
    if (!host) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return INVALID_FILE_ATTRIBUTES;
    }
    return GetFileAttributesW(host);
}

DWORD WINAPI hook_GetFileAttributesA(LPCSTR name) {
    wchar_t wide[kMax];
    if (!name || !MultiByteToWideChar(CP_ACP, 0, name, -1, wide, kMax)) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return INVALID_FILE_ATTRIBUTES;
    }
    return hook_GetFileAttributesW(wide);
}

BOOL WINAPI hook_GetFileAttributesExW(LPCWSTR name, GET_FILEEX_INFO_LEVELS level, LPVOID info) {
    wchar_t buffer[kMax];
    const wchar_t* host = host_path(name, buffer, kMax, nullptr);
    if (!host) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return FALSE;
    }
    return GetFileAttributesExW(host, level, info);
}

HANDLE WINAPI hook_FindFirstFileW(LPCWSTR name, LPWIN32_FIND_DATAW data) {
    wchar_t buffer[kMax];
    const wchar_t* host = host_path(name, buffer, kMax, nullptr);
    if (!host) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return INVALID_HANDLE_VALUE;
    }
    return FindFirstFileW(host, data);
}

BOOL WINAPI hook_DeleteFileW(LPCWSTR name) {
    wchar_t buffer[kMax];
    int read_only = 0;
    const wchar_t* host = host_path(name, buffer, kMax, &read_only);
    if (!host || !may_write(host, read_only, "DeleteFileW")) return FALSE;
    return DeleteFileW(host);
}

BOOL WINAPI hook_CreateDirectoryW(LPCWSTR name, LPSECURITY_ATTRIBUTES security) {
    wchar_t buffer[kMax];
    int read_only = 0;
    const wchar_t* host = host_path(name, buffer, kMax, &read_only);
    if (!host || !may_write(host, read_only, "CreateDirectoryW")) return FALSE;
    return CreateDirectoryW(host, security);
}

BOOL WINAPI hook_RemoveDirectoryW(LPCWSTR name) {
    wchar_t buffer[kMax];
    int read_only = 0;
    const wchar_t* host = host_path(name, buffer, kMax, &read_only);
    if (!host || !may_write(host, read_only, "RemoveDirectoryW")) return FALSE;
    return RemoveDirectoryW(host);
}

BOOL WINAPI hook_SetFileAttributesW(LPCWSTR name, DWORD attributes) {
    wchar_t buffer[kMax];
    int read_only = 0;
    const wchar_t* host = host_path(name, buffer, kMax, &read_only);
    if (!host || !may_write(host, read_only, "SetFileAttributesW")) return FALSE;
    return SetFileAttributesW(host, attributes);
}

BOOL WINAPI hook_MoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags) {
    wchar_t a[kMax], b[kMax];
    int ro_a = 0, ro_b = 0;
    const wchar_t* host_a = host_path(from, a, kMax, &ro_a);
    const wchar_t* host_b = to ? host_path(to, b, kMax, &ro_b) : nullptr;
    if (!host_a || !may_write(host_a, ro_a, "MoveFileExW")) return FALSE;
    if (to && (!host_b || !may_write(host_b, ro_b, "MoveFileExW"))) return FALSE;
    if (!to && (flags & MOVEFILE_DELAY_UNTIL_REBOOT)) {  // "delete at the next start of the system": not from a title
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    return MoveFileExW(host_a, host_b, flags & ~DWORD(MOVEFILE_DELAY_UNTIL_REBOOT));
}

BOOL WINAPI hook_GetDiskFreeSpaceExW(LPCWSTR name, PULARGE_INTEGER caller, PULARGE_INTEGER total, PULARGE_INTEGER free_) {
    wchar_t buffer[kMax];
    const wchar_t* host = host_path(name, buffer, kMax, nullptr);
    if (!host) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return FALSE;
    }
    return GetDiskFreeSpaceExW(host, caller, total, free_);
}

int __cdecl hook_wstat64(const wchar_t* name, struct _stat64* info) {
    wchar_t buffer[kMax];
    const wchar_t* host = host_path(name, buffer, kMax, nullptr);
    if (!host) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return _wstat64(host, info);
}

int __cdecl hook_remove(const char* name) {
    wchar_t wide[kMax];
    if (!name || !MultiByteToWideChar(CP_ACP, 0, name, -1, wide, kMax)) {
        errno = ENOENT;
        return -1;
    }
    if (hook_DeleteFileW(wide)) return 0;
    errno = GetLastError() == ERROR_ACCESS_DENIED ? EACCES : ENOENT;
    return -1;
}

// --- which console this is --------------------------------------------------------------------------------------
//
// The runtime library linked into a console title answers XSystemGetDeviceType without the game runtime: it reads
// the DWORD `ConsoleMode` under HKLM\Software\Microsoft\Windows NT\CurrentVersion\OEM and, when the key is not
// there, says "PC". The title imports exactly the three registry calls that takes, so they are answered here: that
// one key exists for the title and holds the console's value; every other key is the host's registry as it is.
// Nothing is written to the host's registry. GULFSTREAM_CONSOLE=series-s answers as the smaller console.
constexpr DWORD kModeSeriesS = 0x60, kModeSeriesX = 0x64;
DWORD g_console_mode = kModeSeriesX;
std::atomic<long> g_mode_asked{0};
const HKEY kOemKey = reinterpret_cast<HKEY>(static_cast<LONG_PTR>(0x584C0001));  // not a handle the host gives out

LSTATUS WINAPI hook_RegOpenKeyW(HKEY parent, LPCWSTR name, PHKEY out) {
    if (parent == HKEY_LOCAL_MACHINE && name && out &&
        !_wcsicmp(name, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM")) {
        *out = kOemKey;
        return ERROR_SUCCESS;
    }
    return RegOpenKeyW(parent, name, out);
}

LSTATUS WINAPI hook_RegQueryValueExW(HKEY key, LPCWSTR name, LPDWORD reserved, LPDWORD type, LPBYTE data, LPDWORD size) {
    if (key != kOemKey) return RegQueryValueExW(key, name, reserved, type, data, size);
    if (!name || _wcsicmp(name, L"ConsoleMode") != 0) {
        xl::log("console: the title asks the OEM key for '%ls': not there", name ? name : L"(default)");
        return ERROR_FILE_NOT_FOUND;
    }
    if (type) *type = REG_DWORD;
    if (data && size && *size >= sizeof(DWORD)) memcpy(data, &g_console_mode, sizeof(DWORD));
    if (size) *size = sizeof(DWORD);
    if (g_mode_asked++ == 0) {
        xl::log("console: the title asks what it runs on: ConsoleMode %#lx (%s)", g_console_mode,
                g_console_mode == kModeSeriesX ? "Series X" : "Series S");
    }
    return ERROR_SUCCESS;
}

LSTATUS WINAPI hook_RegCloseKey(HKEY key) {
    return key == kOemKey ? ERROR_SUCCESS : RegCloseKey(key);
}

// --- the game runtime's front -----------------------------------------------------------------------------------
//
// The runtime library linked into the title loads `xgameruntime.dll` from the system's folder whenever the host
// has Gaming Services installed (it takes one beside the executable only on a machine without them). Ours has to
// be in front (see xgameruntime.cpp), so the title's request for that one name is answered with ours; ours loads
// the host's. Every other library the title loads is the host's business.
std::atomic<long> g_runtime_loads{0};

HMODULE WINAPI hook_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    if (name && !_wcsicmp(name, L"xgameruntime.dll")) {
        std::wstring ours = g_run + L"\\xgameruntime.dll";
        HMODULE module = LoadLibraryExW(ours.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (g_runtime_loads++ == 0) {
            xl::log("runtime: the title loads xgameruntime.dll (flags %#lx): %s", flags, module ? "ours, in front of the host's" : "ours is MISSING, the host's directly");
        }
        if (module) return module;
    }
    return LoadLibraryExW(name, file, flags);
}

// --- placing them -----------------------------------------------------------------------------------------------

struct Hook {
    const char* name;
    void* replacement;
};
const Hook kHooks[] = {
    {"LoadLibraryExW", hook_LoadLibraryExW},
    {"RegOpenKeyW", hook_RegOpenKeyW},
    {"RegQueryValueExW", hook_RegQueryValueExW},
    {"RegCloseKey", hook_RegCloseKey},
    {"CreateFileW", hook_CreateFileW},
    {"GetFileAttributesW", hook_GetFileAttributesW},
    {"GetFileAttributesA", hook_GetFileAttributesA},
    {"GetFileAttributesExW", hook_GetFileAttributesExW},
    {"FindFirstFileW", hook_FindFirstFileW},
    {"DeleteFileW", hook_DeleteFileW},
    {"CreateDirectoryW", hook_CreateDirectoryW},
    {"RemoveDirectoryW", hook_RemoveDirectoryW},
    {"SetFileAttributesW", hook_SetFileAttributesW},
    {"MoveFileExW", hook_MoveFileExW},
    {"GetDiskFreeSpaceExW", hook_GetDiskFreeSpaceExW},
    {"_wstat64", hook_wstat64},
    {"remove", hook_remove},
};

// Replaces, in the import table of `module`, every entry whose name is in `hooks`. Returns how many.
int patch_imports(HMODULE module, const Hook* hooks, size_t hook_count) {
    BYTE* base = reinterpret_cast<BYTE*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    int patched = 0;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const char* name = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name;
            for (size_t h = 0; h < hook_count; h++) {
                const Hook& hook = hooks[h];
                if (strcmp(name, hook.name) != 0) continue;
                DWORD old = 0;
                if (VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                    slots->u1.Function = reinterpret_cast<ULONGLONG>(hook.replacement);
                    VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
                    patched++;
                }
            }
        }
    }
    return patched;
}

std::wstring environment(const wchar_t* name) {
    wchar_t value[kMax];
    DWORD n = GetEnvironmentVariableW(name, value, kMax);
    return n && n < kMax ? std::wstring(value, n) : std::wstring();
}

void make_folders(const std::wstring& path) {
    for (size_t at = path.find(L'\\', 3); ; at = path.find(L'\\', at + 1)) {
        CreateDirectoryW(path.substr(0, at).c_str(), nullptr);
        if (at == std::wstring::npos) break;
    }
}

void set_drive(wchar_t letter, const std::wstring& root, bool read_only) {
    Drive& d = g_drives[letter - L'a'];
    d.root = root;
    d.read_only = read_only;
    if (!read_only) make_folders(root);
    xl::log("drives: %c:\\ is '%ls'%s", letter - 32, root.c_str(), read_only ? " (read-only)" : "");
}

std::atomic<bool> g_started{false};
HMODULE g_self = nullptr;

}  // namespace

// xlrt_window.cpp: windows on another monitor, never activated (GULFSTREAM_MONITOR).
void xlrt_windows_start(HMODULE self, const wchar_t* game);
void* xlrt_ShowWindow_hook();
void xlrt_windows_report();
// xlrt_audio.cpp: the title's sound output muted (unless GULFSTREAM_SOUND=1) and recorded.
void* xlrt_sound_start();
void xlrt_sound_report();
// xlrt_sleep.cpp: the title's Sleep(n) with the console's precision.
void* xlrt_sleep_start();
void xlrt_sleep_report();

XLRT_API const wchar_t* XlrtHostPath(const wchar_t* in, wchar_t* buffer, unsigned capacity, int* read_only) {
    return host_path(in, buffer, capacity, read_only);
}

// The title's process ending on a breakpoint, a fast fail or a stack overrun without a debugger (world16 of
// xl-scratch\codex\hang4: process code 0x80000003 after 207 s, and nothing in the log said where). A first-chance
// handler that only looks: for these codes, with no debugger attached, the first 4 are logged with their place
// (module + offset) and the return addresses on the stack, then the search goes on as before. Every other exception
// (xmem's page faults, C++ throws, thread names, debug output) returns at the first compare.
static void fatal_log(EXCEPTION_POINTERS* info);
LONG CALLBACK fatal_watch(EXCEPTION_POINTERS* info) {
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if ((code != 0x80000003u && code != 0xC0000409u && code != 0xC0000374u && code != 0xC0000420u) || IsDebuggerPresent()) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    fatal_log(info);
    return EXCEPTION_CONTINUE_SEARCH;
}
// Any exception nobody handled (an access violation that is not one of xmem's page faults ended the title after 41 s
// in xl-scratch\claude-depthcls\branch, exit 0xc0000005, nothing in the log): the unhandled-exception filter logs it
// the same way, then hands it to the filter the title believes is installed.
//
// The title's C runtime installs its own filter at start (after XlrtStart, which runs in acphal's DllMain), and the
// host's SetUnhandledExceptionFilter replaces, it does not chain: ours was gone before the title's first frame (audit
// S4). So the title's import of SetUnhandledExceptionFilter is replaced too (hook_SetUnhandledExceptionFilter): ours
// stays the process's filter, and what the title installs becomes the filter ours hands on to; the title gets back
// what it would have got (its own previous one, or what was there before ours). Filters installed by other modules
// through their own imports (the host's C runtime DLLs) still replace ours.
//
// A stack overflow (0xC00000FD) is handed on at once with one fixed short line (audit S5): the thread has a few KiB of
// stack left, fatal_log needs several, and a second fault inside a filter ends the process with no report at all.
static LPTOP_LEVEL_EXCEPTION_FILTER g_previous_filter;                     // what was there before ours (at XlrtStart)
static std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_title_filter{nullptr};  // what the title installed last
static std::atomic<bool> g_title_filter_set{false};                        // the title has installed one (null included)
static std::atomic<long> g_filter_calls{0};
static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI hook_SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER filter) {
    LPTOP_LEVEL_EXCEPTION_FILTER before = g_title_filter.exchange(filter);
    if (!g_title_filter_set.exchange(true)) {
        before = g_previous_filter;   // its first call: what it would have found is what was there before ours
    }
    if (g_filter_calls.fetch_add(1) < 4) {
        xl::log("xlrt: the title installs unhandled-exception filter %p (ours stays on top and hands on to it)", (void*)filter);
    }
    return before;
}
// The filter ours hands on to: the title's once it has installed one, else what was there before ours.
static LPTOP_LEVEL_EXCEPTION_FILTER next_filter() {
    return g_title_filter_set.load() ? g_title_filter.load() : g_previous_filter;
}
// Writes `value` as 16 hex digits at `out`.
static void hex16(char* out, unsigned long long value) {
    for (int i = 15; i >= 0; i--, value >>= 4) out[i] = "0123456789abcdef"[value & 15];
}
static LONG WINAPI fatal_unhandled(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode == 0xC00000FDu) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) {
            char line[] = "[ stack] xlrt: FATAL stack overflow (0xc00000fd) at 0x................ on thread 0x................"
                          ", handed to the previous filter\n";
            hex16(strstr(line, "at 0x") + 5, (unsigned long long)info->ExceptionRecord->ExceptionAddress);
            hex16(strstr(line, "thread 0x") + 9, GetCurrentThreadId());
            xl::log_raw(line, sizeof line - 1);
        }
    } else if (!IsDebuggerPresent()) {
        fatal_log(info);
    }
    LPTOP_LEVEL_EXCEPTION_FILTER next = next_filter();
    return next ? next(info) : EXCEPTION_CONTINUE_SEARCH;
}
// Not inlined: its ~3 KiB of locals must not be part of fatal_unhandled's frame (stack overflow path above).
static __declspec(noinline) void fatal_log(EXCEPTION_POINTERS* info) {
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    static std::atomic<long> said{0};
    if (said.fetch_add(1) >= 4) {
        return;
    }
    auto place = [](const void* at, char* out, size_t n) {
        HMODULE m = nullptr;
        wchar_t path[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)at, &m)) {
            GetModuleFileNameW(m, path, MAX_PATH);
        }
        const wchar_t* b = wcsrchr(path, L'\\');
        sprintf_s(out, n, "%ls+%#llx", b ? b + 1 : path, (unsigned long long)((uintptr_t)at - (uintptr_t)m));
    };
    char where[300];
    place(info->ExceptionRecord->ExceptionAddress, where, sizeof where);
    const CONTEXT* c = info->ContextRecord;
    // Return addresses on the stack: every qword in the first 2 KiB above rsp that points into an image's code; 16 at
    // most, written as two lines of 8 (a log line holds 1024 characters: one line cut the list off, audit NIT).
    char stack[2][900];
    int len[2] = {0, 0};
    stack[0][0] = stack[1][0] = 0;
    const uintptr_t* sp = (const uintptr_t*)c->Rsp;
    for (int i = 0, found = 0; i < 256 && found < 16; i++) {
        uintptr_t v = 0;
        __try {
            v = sp[i];
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            break;
        }
        HMODULE m = nullptr;
        if (v > 0x10000 && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                              (LPCWSTR)v, &m)) {
            char one[300];
            place((const void*)v, one, sizeof one);
            const int half = found / 8;
            if (len[half] < 600) {
                len[half] += sprintf_s(stack[half] + len[half], sizeof stack[half] - len[half], " [rsp+%#x] %s", i * 8, one);
            }
            found++;
        }
    }
    xl::log("xlrt: FATAL exception %#lx (%s) at %s on thread %lu (no debugger: the process ends); rax %#llx rcx %#llx "
            "rdx %#llx r8 %#llx r9 %#llx rsp %#llx; return addresses on the next two lines",
            code, code == 0x80000003u ? "breakpoint" : code == 0xC0000409u ? "fast fail / stack buffer overrun"
                  : code == 0xC0000005u ? "access violation, not handled" : "heap, stack or not handled",
            where, GetCurrentThreadId(), c->Rax, c->Rcx, c->Rdx, c->R8, c->R9, c->Rsp);
    xl::log("xlrt: FATAL return addresses 1-8:%s", stack[0]);
    xl::log("xlrt: FATAL return addresses 9-16:%s", stack[1]);
    if (code == 0xC0000005u && info->ExceptionRecord->NumberParameters >= 2) {
        xl::log("xlrt: FATAL access violation %s %#llx", info->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
                (unsigned long long)info->ExceptionRecord->ExceptionInformation[1]);
    }
}

XLRT_API void XlrtStart() {
    if (g_started.exchange(true)) return;
    AddVectoredExceptionHandler(0, fatal_watch);   // last in the first-chance list: after xmem's and the others
    g_previous_filter = SetUnhandledExceptionFilter(fatal_unhandled);   // what nobody handled (logged, then as before)
    // The launcher names the folders; started without it, the game is the working directory.
    g_game = environment(L"GULFSTREAM_GAME");
    if (g_game.empty()) {
        wchar_t here[kMax];
        GetCurrentDirectoryW(kMax, here);
        g_game = here;
    }
    while (!g_game.empty() && g_game.back() == L'\\') g_game.pop_back();
    g_data = environment(L"GULFSTREAM_DATA");
    if (g_data.empty()) g_data = L"C:\\gulfstream-work\\xl-scratch";
    while (!g_data.empty() && g_data.back() == L'\\') g_data.pop_back();

    wchar_t exe[kMax];
    GetModuleFileNameW(nullptr, exe, kMax);
    g_run = exe;
    g_run.erase(g_run.find_last_of(L'\\'));

    set_drive(L'g', g_game, true);                       // the package
    set_drive(L't', g_data + L"\\drives\\T", false);     // temporary space
    set_drive(L'd', g_data + L"\\drives\\D", false);     // a development kit's scratch drive (crash dumps go there)

    if (!_wcsicmp(environment(L"GULFSTREAM_CONSOLE").c_str(), L"series-s")) g_console_mode = kModeSeriesS;

    int patched = patch_imports(GetModuleHandleW(nullptr), kHooks, sizeof kHooks / sizeof kHooks[0]);
    xlrt_windows_start(g_self, g_game.c_str());
    {
        Hook window_hooks[1] = {{"ShowWindow", xlrt_ShowWindow_hook()}};
        patched += patch_imports(GetModuleHandleW(nullptr), window_hooks, 1);
        Hook sound_hooks[2] = {{"CoCreateInstance", xlrt_sound_start()}, {"Sleep", xlrt_sleep_start()}};
        patched += patch_imports(GetModuleHandleW(nullptr), sound_hooks, 2);
        Hook filter_hooks[1] = {{"SetUnhandledExceptionFilter", (void*)hook_SetUnhandledExceptionFilter}};
        patched += patch_imports(GetModuleHandleW(nullptr), filter_hooks, 1);
    }
    xl::log("xlrt: %d entries of the title's import table replaced (13 path calls, 3 registry calls, the runtime's load, ShowWindow, CoCreateInstance, Sleep, SetUnhandledExceptionFilter)", patched);

    // DIAGNOSTIC (xlaunch --device sdk-null): the title's four calls into d3d12_xs.dll go to xl_sdk_null.dll, which
    // runs the console vendor's own driver (PC build) in null-GPU mode: see src\stubs\sdk_null.cpp. Our d3d12_xs.dll
    // stays loaded and is simply not called by the title in such a run.
    if (!_wcsicmp(environment(L"GULFSTREAM_DEVICE").c_str(), L"sdk-null")) {
        HMODULE null_device = LoadLibraryExW((g_run + L"\\xl_sdk_null.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        Hook device_hooks[4] = {
            {"D3D12XboxCreateDevice", null_device ? GetProcAddress(null_device, "XlSdkNull_CreateDevice") : nullptr},
            {"D3D12ConfigureVirtualMemoryX", null_device ? GetProcAddress(null_device, "XlSdkNull_ConfigureVirtualMemory") : nullptr},
            {"D3D12SerializeVersionedRootSignature", null_device ? GetProcAddress(null_device, "XlSdkNull_SerializeVersionedRootSignature") : nullptr},
            {"D3D12CreateRootSignatureDeserializer", null_device ? GetProcAddress(null_device, "XlSdkNull_CreateRootSignatureDeserializer") : nullptr},
        };
        bool all = null_device != nullptr;
        for (const Hook& hook : device_hooks) all = all && hook.replacement != nullptr;
        int led = all ? patch_imports(GetModuleHandleW(nullptr), device_hooks, 4) : 0;
        xl::log("xlrt: DIAGNOSTIC sdk-null: %d of the title's device imports led to xl_sdk_null.dll%s", led,
                all ? "" : " (xl_sdk_null.dll is missing or incomplete: our d3d12_xs.dll answers)");
    }
}

XLRT_API const wchar_t* XlrtFolder(int which) {
    XlrtStart();
    return which == 0 ? g_game.c_str() : which == 1 ? g_data.c_str() : g_run.c_str();
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) g_self = self;
    if (reason == DLL_PROCESS_DETACH) {
        xlrt_windows_report();
        xlrt_sound_report();
        xlrt_sleep_report();
        xl::log("drives: %ld opens (%ld failed), %ld paths passed unchanged, %ld writes to the game folder refused; uses G: %ld, T: %ld, D: %ld",
                g_opens.load(), g_open_failures.load(), g_passed.load(), g_refused.load(), g_drives[6].uses.load(),
                g_drives[19].uses.load(), g_drives[3].uses.load());
    }
    return TRUE;
}
