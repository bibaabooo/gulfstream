// Test of the runtime pieces without the title: run\xlrt_test.exe (built by build.cmd), exit code 0 = all passed.
// Uses a temporary folder as "game" and "data", so that nothing of the real folders is touched.
//   1. drives: console paths become host paths; the game folder is flagged read-only; host paths pass.
//   2. the runtime's front: loads, hands the host's runtime on, answers local storage itself.
//   3. a breakpoint without a debugger (a child process of this test runs `xlrt_test --breakpoint`): the process ends
//      with 0x80000003 and the log says where (xlrt.cpp fatal_watch).
//   4. the title's SetUnhandledExceptionFilter (xlrt.cpp hook_SetUnhandledExceptionFilter): ours stays on top and
//      chains; children end on an access violation (the log names the place and the address, the title's filter
//      runs), on a stack overflow (one fixed line, the title's filter runs), and a control that bypasses the hook
//      (nothing logged: the failure before the fix).
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include "xlrt.h"

static int g_failed = 0;
static void check(bool ok, const char* what) {
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_failed++;
}

// The "title's" filter of the crash children: ends the process with a code that says it ran.
static LONG WINAPI title_filter(EXCEPTION_POINTERS*) {
    TerminateProcess(GetCurrentProcess(), 0x77);
    return EXCEPTION_EXECUTE_HANDLER;
}
static LONG WINAPI other_filter(EXCEPTION_POINTERS*) {
    return EXCEPTION_CONTINUE_SEARCH;
}
static volatile int* volatile g_bad = (int*)(uintptr_t)0x123456789a0ull;
static __declspec(noinline) int recurse(int depth) {
    volatile char pad[512];
    pad[depth & 511] = (char)depth;
    return recurse(depth + 1) + pad[(depth * 7) & 511];
}

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && !wcscmp(argv[1], L"--breakpoint")) {
        XlrtStart();
        __debugbreak();
        return 0;
    }
    // Crash children (test 4): XlrtStart as in acphal's DllMain, then the C runtime's step that replaced our filter in
    // the title (SetUnhandledExceptionFilter through the import table), then the fault. --av-real calls the host's
    // function directly (not through the import xlrt replaces): the control in which ours is gone, as before.
    if (argc > 1 && (!wcscmp(argv[1], L"--av") || !wcscmp(argv[1], L"--av-real") || !wcscmp(argv[1], L"--stack-overflow"))) {
        XlrtStart();
        if (!wcscmp(argv[1], L"--av-real")) {
            using SetFn = LPTOP_LEVEL_EXCEPTION_FILTER(WINAPI*)(LPTOP_LEVEL_EXCEPTION_FILTER);
            reinterpret_cast<SetFn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetUnhandledExceptionFilter"))(title_filter);
        } else {
            SetUnhandledExceptionFilter(title_filter);
        }
        if (!wcscmp(argv[1], L"--stack-overflow")) return recurse(0);
        *g_bad = 1;
        return 0;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring root = std::wstring(temp) + L"xlrt_test_" + std::to_wstring(GetCurrentProcessId());
    std::wstring game = root + L"\\game", data = root + L"\\data";
    CreateDirectoryW(root.c_str(), nullptr);
    CreateDirectoryW(game.c_str(), nullptr);
    SetEnvironmentVariableW(L"GULFSTREAM_GAME", game.c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_DATA", data.c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_LOG", (root + L"\\test.log").c_str());
    XlrtStart();

    wchar_t buffer[1024];
    int read_only = -1;
    const wchar_t* p = XlrtHostPath(L"G:\\common.pak", buffer, 1024, &read_only);
    check(p && p == buffer && std::wstring(p) == game + L"\\common.pak" && read_only == 1, "G:\\ is the game folder, read-only");
    p = XlrtHostPath(L"g:/data/x.dat", buffer, 1024, &read_only);
    check(p && std::wstring(p) == game + L"\\data\\x.dat", "lower case letter and forward slashes");
    p = XlrtHostPath(L"\\\\?\\G:\\a", buffer, 1024, &read_only);
    check(p && std::wstring(p) == game + L"\\a", "\\\\?\\ prefix");
    p = XlrtHostPath(L"T:\\cache\\a.bin", buffer, 1024, &read_only);
    check(p && std::wstring(p) == data + L"\\drives\\T\\cache\\a.bin" && read_only == 0, "T:\\ is writable space in the data folder");
    std::wstring host = game + L"\\already.host";
    p = XlrtHostPath(host.c_str(), buffer, 1024, &read_only);
    check(p == host.c_str() && read_only == 1, "a host path into the game folder passes unchanged, read-only");
    host = data + L"\\local-storage\\x";
    p = XlrtHostPath(host.c_str(), buffer, 1024, &read_only);
    check(p == host.c_str() && read_only == 0, "a host path into the data folder passes unchanged");
    p = XlrtHostPath(L"relative\\file", buffer, 1024, &read_only);
    check(p && !wcscmp(p, L"relative\\file"), "a relative path passes unchanged");
    p = XlrtHostPath(L"C:\\Windows\\win.ini", buffer, 1024, &read_only);
    check(p && !wcscmp(p, L"C:\\Windows\\win.ini"), "a drive that is not a console drive passes unchanged");
    p = XlrtHostPath(L"G:\\toolong", buffer, 8, &read_only);
    check(p == nullptr, "a result that does not fit is refused");
    check(GetFileAttributesW((data + L"\\drives\\T").c_str()) != INVALID_FILE_ATTRIBUTES, "the writable drive's folder exists");

    // The front, loaded as the title's runtime library is led to it.
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring front(self);
    front.erase(front.find_last_of(L'\\'));
    front += L"\\xgameruntime.dll";
    HMODULE module = LoadLibraryExW(front.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    check(module != nullptr, "our xgameruntime.dll loads");
    if (module) {
        using QueryFn = HRESULT (*)(const GUID&, const GUID&, void**);
        auto query = reinterpret_cast<QueryFn>(GetProcAddress(module, "QueryApiImpl"));
        bool all = query != nullptr;
        for (const char* name : {"InitializeApiImpl", "InitializeApiImplEx", "InitializeApiImplEx2", "UninitializeApiImpl", "XErrorReport",
                                 "DllCanUnloadNow"}) {
            all = all && GetProcAddress(module, name) != nullptr;
        }
        check(all, "it has the seven exports the title's runtime library looks for");
        // Local storage: the interface and the provider as the runtime library names them; methods by slot.
        const GUID provider = {0xf4faf4d4, 0x2d04, 0x4fce, {0xb3, 0xe0, 0x47, 0x4a, 0x71, 0x3a, 0x3e, 0x84}};
        const GUID iid = {0x41a4e10c, 0x5a7e, 0x41d9, {0x8c, 0x37, 0x37, 0xbd, 0xe6, 0x2a, 0x07, 0xd6}};
        void* object = nullptr;
        HRESULT hr = query ? query(provider, iid, &object) : E_FAIL;
        check(SUCCEEDED(hr) && object, "local storage is answered");
        if (SUCCEEDED(hr) && object) {
            void** vtable = *reinterpret_cast<void***>(object);
            size_t size = 0, used = 0;
            hr = reinterpret_cast<HRESULT (*)(void*, size_t*)>(vtable[3])(object, &size);
            char path[1024] = {};
            HRESULT hr2 = reinterpret_cast<HRESULT (*)(void*, size_t, char*, size_t*)>(vtable[4])(object, sizeof path, path, &used);
            wchar_t wide[1024];
            MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 1024);
            check(SUCCEEDED(hr) && SUCCEEDED(hr2) && size == used && std::wstring(wide) == data + L"\\local-storage\\",
                  "its path is the data folder's local-storage with its closing separator (the console's drive-root form), sizes agree");
            check(GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES, "the folder exists");
            hr = reinterpret_cast<HRESULT (*)(void*, size_t, char*, size_t*)>(vtable[4])(object, 4, path, &used);
            check(hr == E_FAIL, "a buffer that is too small is refused with E_FAIL (the console's answer)");
            unsigned long long info[4] = {};
            hr = reinterpret_cast<HRESULT (*)(void*, void*)>(vtable[5])(object, info);
            check(SUCCEEDED(hr) && info[3] == (2048ull << 20) && info[2] == 0 && info[1] == info[3], "space: 2048 MB in all, none used");
        }
    }
    {
        // 3. The child ends on a breakpoint; its log names the place (this executable + an offset) and the stack.
        std::wstring log = root + L"\\breakpoint.log";
        SetEnvironmentVariableW(L"GULFSTREAM_LOG", log.c_str());
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::wstring line = L"\"" + std::wstring(self) + L"\" --breakpoint";
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        DWORD code = 0;
        const UINT before = SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);   // no dialog for the child
        if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 20000);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        SetErrorMode(before);
        std::string text;
        FILE* f = nullptr;
        if (!_wfopen_s(&f, log.c_str(), L"rb") && f) {
            char chunk[4096];
            size_t n;
            while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) text.append(chunk, n);
            fclose(f);
        }
        const size_t at = text.find("FATAL exception 0x80000003 (breakpoint) at xlrt_test.exe+");
        check(code == 0x80000003u, "a breakpoint without a debugger ends the process with 0x80000003");
        check(at != std::string::npos && text.find("return addresses 1-8: [rsp+", at) != std::string::npos,
              "the log names its place in the executable and the return addresses on the stack");
    }
    {
        // 4. The title's SetUnhandledExceptionFilter (audit S4): what it installs is chained, ours stays on top.
        using SetFn = LPTOP_LEVEL_EXCEPTION_FILTER(WINAPI*)(LPTOP_LEVEL_EXCEPTION_FILTER);
        auto real = reinterpret_cast<SetFn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetUnhandledExceptionFilter"));
        LPTOP_LEVEL_EXCEPTION_FILTER first = SetUnhandledExceptionFilter(title_filter);   // through the import table
        LPTOP_LEVEL_EXCEPTION_FILTER second = SetUnhandledExceptionFilter(other_filter);
        LPTOP_LEVEL_EXCEPTION_FILTER top = real(nullptr);
        real(top);
        HMODULE owner = nullptr, xlrt = GetModuleHandleW(L"xlrt.dll");
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)top, &owner);
        check(second == title_filter && first != title_filter && first != other_filter,
              "SetUnhandledExceptionFilter answers the title as the host would (its previous filter)");
        check(xlrt && owner == xlrt, "after the title's calls the process's filter is still ours (in xlrt.dll)");
        SetUnhandledExceptionFilter(first);

        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        auto child = [&](const wchar_t* mode, const std::wstring& log, std::string& text) {
            SetEnvironmentVariableW(L"GULFSTREAM_LOG", log.c_str());
            std::wstring line = L"\"" + std::wstring(self) + L"\" " + mode;
            STARTUPINFOW si{sizeof si};
            PROCESS_INFORMATION pi{};
            DWORD code = 0;
            const UINT before = SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
            if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 20000);
                GetExitCodeProcess(pi.hProcess, &code);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
            SetErrorMode(before);
            FILE* f = nullptr;
            if (!_wfopen_s(&f, log.c_str(), L"rb") && f) {
                char chunk[4096];
                size_t n;
                while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) text.append(chunk, n);
                fclose(f);
            }
            return code;
        };
        std::string text;
        DWORD code = child(L"--av", root + L"\\av.log", text);
        check(code == 0x77, "an access violation after the title installed its filter reaches the title's filter");
        check(text.find("FATAL exception 0xc0000005 (access violation, not handled) at xlrt_test.exe+") != std::string::npos &&
                  text.find("FATAL return addresses 1-8: [rsp+") != std::string::npos &&
                  text.find("FATAL access violation writing 0x123456789a0") != std::string::npos,
              "and the log names the place, the return addresses and the faulting address");
        text.clear();
        code = child(L"--av-real", root + L"\\av-real.log", text);
        check(code == 0x77 && text.find("FATAL") == std::string::npos,
              "control: a filter set past the import table replaces ours and nothing is logged (the old failure)");
        text.clear();
        code = child(L"--stack-overflow", root + L"\\overflow.log", text);
        check(code == 0x77, "a stack overflow still reaches the title's filter");
        check(text.find("xlrt: FATAL stack overflow (0xc00000fd) at 0x") != std::string::npos &&
                  text.find("FATAL exception") == std::string::npos,
              "with one fixed line and nothing else");
    }
    printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    // The temporary folders are left for the system's cleanup of %TEMP% (a few empty folders and a log).
    return g_failed ? 1 : 0;
}
