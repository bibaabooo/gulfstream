// xlaunch_test: xlaunch lets go of the run lock only when the title's process has ended and returned its memory
// (audit 17).
//
// A stand-in title (this executable, copied as xl_dummy_title.exe into a scratch folder and started by xlaunch with
// --game/--exe) writes its process id, starts a holder (this executable again) that attaches to it as its debugger,
// commits 64 MiB and sleeps. xlaunch ends it after --seconds 2; the holder keeps the title's exit waiting for 7 s
// (an exit held in the kernel, as a GPU driver held the game's). When xlaunch returns (its lock is gone with it), the
// title must have ended. Before: xlaunch returned 5 s after TerminateProcess while the title still lived. The lock has
// a name of its own here (GULFSTREAM_RUN_LOCK): the test never waits for, or holds up, a real game run.
// Before that, the memory guard end to end (memguard.h): with a commit limit no machine meets, `--mem-check` and a run
// both exit 5 and the title is never started; without limits `--mem-check` exits 0.
//   xlaunch_test [<folder of xlaunch.exe>]          exit code 0: passed
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <cstdio>
#include <string>

static int title() {
    wchar_t data[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"GULFSTREAM_DATA", data, MAX_PATH);
    std::wstring file = std::wstring(data) + L"\\xlaunch_test_pid.txt";
    if (FILE* f = _wfopen(file.c_str(), L"w")) {
        fprintf(f, "%lu\n", GetCurrentProcessId());
        fclose(f);
    }
    wchar_t self[MAX_PATH], pid[16];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    swprintf_s(pid, L"%lu", GetCurrentProcessId());
    SetEnvironmentVariableW(L"XLAUNCH_TEST_ROLE", L"holder");
    SetEnvironmentVariableW(L"XLAUNCH_TEST_PID", pid);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    std::wstring command = L"\"" + std::wstring(self) + L"\"";
    if (CreateProcessW(self, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    // Memory that is the title's until its exit is complete; then the holder's signal that it is attached.
    if (void* m = VirtualAlloc(nullptr, 64 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
        memset(m, 1, 64 << 20);
    }
    for (int i = 0; i < 500 && !IsDebuggerPresent(); i++) {
        Sleep(10);   // the holder attaches
    }
    Sleep(60000);   // xlaunch ends it long before
    return 0;
}

static int holder() {
    wchar_t pid[16] = L"";
    GetEnvironmentVariableW(L"XLAUNCH_TEST_PID", pid, 16);
    const DWORD id = wcstoul(pid, nullptr, 10);
    if (!DebugActiveProcess(id)) {
        return 1;
    }
    DebugSetProcessKillOnExit(FALSE);
    // The title's debugger: every event is continued at once, except its exit, which waits 7 s (the process is not
    // signalled and keeps its memory until then).
    const ULONGLONG until = GetTickCount64() + 60000;
    DEBUG_EVENT e{};
    while (GetTickCount64() < until) {
        if (!WaitForDebugEvent(&e, 1000)) {
            continue;
        }
        if (e.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT && e.u.CreateProcessInfo.hFile) {
            CloseHandle(e.u.CreateProcessInfo.hFile);
        }
        if (e.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT && e.u.LoadDll.hFile) {
            CloseHandle(e.u.LoadDll.hFile);
        }
        const bool exit = e.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT;
        if (exit) {
            Sleep(7000);
        }
        ContinueDebugEvent(e.dwProcessId, e.dwThreadId,
                           e.dwDebugEventCode == EXCEPTION_DEBUG_EVENT ? DBG_EXCEPTION_NOT_HANDLED : DBG_CONTINUE);
        e = {};
        if (exit) {
            break;
        }
    }
    DebugActiveProcessStop(id);
    return 0;
}

// Runs `command` (output to NUL) and returns its exit code (0xffffffff: did not start or did not end in 60 s).
static DWORD run_quiet(std::wstring command, const std::wstring& dir) {
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    PROCESS_INFORMATION pi{};
    DWORD code = 0xffffffff;
    if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, dir.c_str(), &si, &pi)) {
        if (WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
        else TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(si.hStdOutput);
    return code;
}

int wmain(int argc, wchar_t** argv) {
    wchar_t role[16] = L"";
    GetEnvironmentVariableW(L"XLAUNCH_TEST_ROLE", role, 16);
    if (!wcscmp(role, L"title")) {
        return title();
    }
    if (!wcscmp(role, L"holder")) {
        return holder();
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring run = argc > 1 ? argv[1] : std::wstring(self).substr(0, std::wstring(self).find_last_of(L'\\'));
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const std::wstring dir = std::wstring(temp) + L"xlaunch_test_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring dummy = dir + L"\\xl_dummy_title.exe", pid_file = dir + L"\\xlaunch_test_pid.txt";
    DeleteFileW(pid_file.c_str());
    if (!CopyFileW(self, dummy.c_str(), FALSE)) {
        printf("FAILED: copy to %ls (%lu)\n", dummy.c_str(), GetLastError());
        return 1;
    }
    wchar_t lock[64];
    swprintf_s(lock, L"Local\\xlaunch-test-%lu", GetCurrentProcessId());
    SetEnvironmentVariableW(L"GULFSTREAM_RUN_LOCK", lock);
    SetEnvironmentVariableW(L"XLAUNCH_TEST_ROLE", L"title");
    // The memory guard (memguard.h), end to end: a limit no machine meets (1,000,000 GiB of commit headroom) and no wait
    // must refuse with exit code 5 and never start the title (no pid file); --mem-check says the same without a run,
    // and 0 without limits.
    SetEnvironmentVariableW(L"XL_MEM_ABORT", nullptr);
    SetEnvironmentVariableW(L"XL_MIN_VRAM_BUDGET_GB", L"0");
    SetEnvironmentVariableW(L"XL_MEM_WAIT_SECONDS", L"0");
    SetEnvironmentVariableW(L"XL_MIN_COMMIT_HEADROOM_GB", L"1000000");
    const std::wstring xlaunch = L"\"" + run + L"\\xlaunch.exe\"";
    const DWORD check_short = run_quiet(xlaunch + L" --mem-check", run);
    const DWORD run_short = run_quiet(xlaunch + L" --game \"" + dir + L"\" --exe xl_dummy_title.exe --data \"" + dir +
                                          L"\" --seconds 2 --log \"" + dir + L"\\gulfstream.log\"",
                                      run);
    const bool refused_started = GetFileAttributesW(pid_file.c_str()) != INVALID_FILE_ATTRIBUTES;
    SetEnvironmentVariableW(L"XL_MIN_COMMIT_HEADROOM_GB", L"0");
    const DWORD check_off = run_quiet(xlaunch + L" --mem-check", run);
    const bool guard_ok = check_short == 5 && run_short == 5 && !refused_started && check_off == 0;
    printf("xlaunch_test: memory guard: --mem-check short %lu (5), refused run %lu (5), title %s, no limits %lu (0): %s\n",
           check_short, run_short, refused_started ? "STARTED" : "not started", check_off, guard_ok ? "ok" : "FAILED");
    DeleteFileW(pid_file.c_str());
    // The rest of the test is not about the memory guard: no limits, so a full machine never makes it wait.
    SetEnvironmentVariableW(L"XL_MIN_COMMIT_HEADROOM_GB", L"0");
    SetEnvironmentVariableW(L"XL_MIN_VRAM_BUDGET_GB", L"0");
    std::wstring command = L"\"" + run + L"\\xlaunch.exe\" --game \"" + dir + L"\" --exe xl_dummy_title.exe --data \"" + dir +
                           L"\" --seconds 2 --log \"" + dir + L"\\gulfstream.log\"";
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, run.c_str(), &si, &pi)) {
        printf("FAILED: xlaunch did not start (%lu)\n", GetLastError());
        return 1;
    }
    const ULONGLONG from = GetTickCount64();
    const bool ended = WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0;
    const double seconds = (GetTickCount64() - from) / 1000.0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(si.hStdOutput);
    unsigned long title_pid = 0;
    if (FILE* f = _wfopen(pid_file.c_str(), L"r")) {
        fscanf_s(f, "%lu", &title_pid);
        fclose(f);
    }
    bool alive = false;
    if (title_pid) {
        if (HANDLE t = OpenProcess(SYNCHRONIZE, FALSE, title_pid)) {
            alive = WaitForSingleObject(t, 0) == WAIT_TIMEOUT;   // not ended yet: xlaunch let go too early
            CloseHandle(t);
        }
    }
    printf("xlaunch_test: xlaunch ended%s after %.1f s; the title (pid %lu) %s\n", ended ? "" : " NOT", seconds, title_pid,
           !title_pid ? "never started" : alive ? "had not ended then" : "had ended");
    Sleep(alive ? 7500 : 500);   // the holder lets go; then the scratch folder goes
    DeleteFileW(dummy.c_str());
    DeleteFileW((run + L"\\xl_dummy_title.exe").c_str());
    DeleteFileW(pid_file.c_str());
    DeleteFileW((dir + L"\\gulfstream.log").c_str());
    RemoveDirectoryW(dir.c_str());
    const bool ok = ended && title_pid && !alive && guard_ok;
    printf(ok           ? "xlaunch_test: passed\n"
           : !guard_ok ? "xlaunch_test: FAILED (memory guard, see above)\n"
                       : "xlaunch_test: FAILED (the run lock was let go before the title had ended)\n");
    return ok ? 0 : 1;
}
