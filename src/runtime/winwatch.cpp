// winwatch.exe: did anything show a window while the title ran?
//   winwatch <seconds> [<command line to run>]
// Takes the list of top-level windows of all processes, then (optionally) starts the command and, every 50 ms
// until it ends or <seconds> pass, lists them again. Printed (with the local time, to set beside the log's times):
//   - every window that was not there before (process, class, title, visible or not);
//   - every window of another process that BECOMES visible (a sign-in window left over from an earlier run that the
//     host's account broker shows again is not new, but it is on the user's screen again);
//   - every change of the foreground window; a change to one of Windows' account / sign-in / Xbox hosts counts.
// The game's own windows are expected (process game_scarlett_master, our launcher, its console); everything else
// that shows up is host UI. Exit code 1 when any did. A development check for the "deny UI" rule of the game
// runtime (README.md, "The game runtime: who answers what").
#include <windows.h>
#include <cstdio>
#include <cwchar>
#include <string>
#include <unordered_map>

namespace {

std::unordered_map<HWND, bool> g_windows;  // window -> visible when last seen
bool g_first = true;
unsigned g_new = 0, g_new_visible = 0, g_foreign_shown = 0, g_foreign_foreground = 0;
DWORD g_child = 0;

std::wstring process_name(DWORD pid) {
    wchar_t name[MAX_PATH] = L"?";
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(p, 0, name, &n)) {
            const wchar_t* slash = wcsrchr(name, L'\\');
            std::wstring s = slash ? slash + 1 : name;
            CloseHandle(p);
            return s;
        }
        CloseHandle(p);
    }
    return name;
}

double now_s() {
    static LARGE_INTEGER f, t0;
    if (!f.QuadPart) {
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
    }
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart - t0.QuadPart) / double(f.QuadPart);
}

void stamp() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wprintf(L"%02u:%02u:%02u.%03u %7.2f s ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, now_s());
}

bool title_process(DWORD pid, const std::wstring& name) {
    return pid == g_child || !_wcsicmp(name.c_str(), L"game_scarlett_master.exe") || !_wcsicmp(name.c_str(), L"xlaunch.exe") ||
           !_wcsicmp(name.c_str(), L"conhost.exe") || !_wcsicmp(name.c_str(), L"winwatch.exe");
}

// Hosts of Windows' account, sign-in, store and Xbox UI.
bool account_ui(const std::wstring& name, const wchar_t* title) {
    for (const wchar_t* n : {L"AccountsControlHost.exe", L"PickerHost.exe", L"CredentialUIBroker.exe", L"XboxPcApp.exe", L"XboxPcAppFT.exe",
                             L"GamingServicesUI.exe", L"GameBar.exe", L"WinStore.App.exe", L"Microsoft.AAD.BrokerPlugin.exe", L"XboxIdp.exe"})
        if (!_wcsicmp(name.c_str(), n)) return true;
    return !_wcsicmp(name.c_str(), L"explorer.exe") && title && (!wcscmp(title, L"Anmelden") || !wcscmp(title, L"Sign in"));
}

BOOL CALLBACK each(HWND h, LPARAM) {
    bool visible = IsWindowVisible(h) != FALSE;
    auto it = g_windows.find(h);
    bool is_new = it == g_windows.end();
    bool shown = !is_new && !it->second && visible;
    g_windows[h] = visible;
    if (g_first || (!is_new && !shown)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    std::wstring name = process_name(pid);
    wchar_t cls[128] = L"", title[256] = L"";
    GetClassNameW(h, cls, 128);
    GetWindowTextW(h, title, 256);
    bool ours = title_process(pid, name);
    if (is_new) {
        g_new++;
        if (visible) g_new_visible++;
    }
    if (visible && !ours) g_foreign_shown++;
    stamp();
    wprintf(L"%s %s window %p process %s (%lu) class '%s' title '%s'%s\n", is_new ? L"NEW" : L"SHOWN", visible ? L"VISIBLE" : L"hidden", h,
            name.c_str(), pid, cls, title, ours ? L"" : visible ? L"  <-- HOST UI, not the title's" : L"  (not the title's, hidden)");
    return TRUE;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    double seconds = argc > 1 ? _wtof(argv[1]) : 40;
    now_s();
    EnumWindows(each, 0);
    g_first = false;
    wprintf(L"winwatch: %zu top-level windows before\n", g_windows.size());
    PROCESS_INFORMATION pi{};
    if (argc > 2) {
        std::wstring cmd;
        for (int i = 2; i < argc; i++) {
            if (i > 2) cmd += L' ';
            cmd += argv[i];
        }
        STARTUPINFOW si{sizeof si};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            wprintf(L"winwatch: cannot start '%s' (error %lu)\n", cmd.c_str(), GetLastError());
            return 2;
        }
        g_child = pi.dwProcessId;
    }
    HWND foreground = GetForegroundWindow();
    auto look = [&] {
        EnumWindows(each, 0);
        HWND f = GetForegroundWindow();
        if (f == foreground) return;
        foreground = f;
        DWORD pid = 0;
        GetWindowThreadProcessId(f, &pid);
        wchar_t title[256] = L"";
        GetWindowTextW(f, title, 256);
        std::wstring name = process_name(pid);
        bool account = account_ui(name, title);
        if (account) g_foreign_foreground++;
        stamp();
        wprintf(L"FOREGROUND -> %p process %s (%lu) title '%s'%s\n", f, name.c_str(), pid, title,
                account ? L"  <-- HOST ACCOUNT UI took the focus" : L"");
    };
    while (now_s() < seconds) {
        look();
        if (pi.hProcess && WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) break;
        if (!pi.hProcess) Sleep(50);
    }
    // A window that comes late (a sign-in dialog after the title is gone) is still caught for two seconds.
    for (int i = 0; i < 40; i++) {
        look();
        Sleep(50);
    }
    DWORD code = 0;
    if (pi.hProcess) {
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    wprintf(L"winwatch: %u new windows (%u visible); %u windows of other processes shown; %u times the focus went to account UI; "
            L"command exit %#lx\n",
            g_new, g_new_visible, g_foreign_shown, g_foreign_foreground, code);
    return g_foreign_shown || g_foreign_foreground ? 1 : 0;
}
