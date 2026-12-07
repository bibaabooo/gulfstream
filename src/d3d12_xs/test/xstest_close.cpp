// xstest --window-close: closing the window ends the run promptly, with the exit reports, even while the thread that
// presents is blocked (2026-12-04: the user closed the game's window and the title ran on for minutes, holding its
// memory, its GPU slot and the game-run lock; the picture went into the title's own window, whose close reached only the
// title's window procedure, which passed it to DefWindowProc: the window was destroyed and the title presented on into
// a window that was gone, serve.log).
//
// The parent starts one child per case (`xstest --window-close-child <case>`, its log in run\xstest_window_close_<case>.log)
// and waits for it. A child does what a title does: D3D12ConfigureVirtualMemoryX, a device and a queue, one PresentX of a
// texture of its own; then its presenting thread blocks for good (an infinite wait), and another thread posts the close.
//   own            no title window (XL_OWN_WINDOW=1): the module's own window gets WM_CLOSE
//   title-ansi     a title window made with the ANSI calls whose procedure swallows WM_CLOSE, pumped by a thread of
//                  the title that looks at its messages every 300 ms (slow frames); WM_CLOSE is posted
//   title-unicode  a title window made with the Unicode calls whose procedure passes WM_CLOSE to DefWindowProc (it
//                  destroys the window: the game's behaviour); WM_SYSCOMMAND SC_CLOSE is posted (close button, Alt+F4)
//   title-destroy  title-unicode, but the title destroys its window itself (DestroyWindow on its thread): the module's
//                  WM_DESTROY backstop ends the run
//   control        title-unicode with XL_WINDOW_CLOSE_WATCH=0 (the module leaves the close to the title, the behaviour
//                  before): the window must be destroyed and the child still run 6 s after the close, or the test
//                  proves nothing
// Passes when every child but the control ends within 5 s of the close (3 s bound of the exit reports + margin) with
// exit code 0x7fff0002, and its log has the close, the module's counters with the close as the reason, "exit reports
// written" by both modules that answer here (xmem's governor, started by the child's XMemAllocatePhysicalPages, and the
// graphics module; gameinput is not loaded by xstest) and xmem's exit report.
#include <d3d12_xs.h>
#include <xmem.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "xl.h"

namespace {

const UINT kWindowClosedExit = 0x7fff0002;   // xs_queue.cpp end_run

// --- the child ---------------------------------------------------------------------------------------------------
HWND g_title_window;
HANDLE g_title_ready;
bool g_ansi;

const UINT kDestroyYourself = WM_APP + 1;   // title-destroy: the title's thread destroys its own window
LRESULT CALLBACK title_proc_w(HWND w, UINT m, WPARAM a, LPARAM b) {
    if (m == kDestroyYourself) {
        DestroyWindow(w);
        return 0;
    }
    if (m == WM_DESTROY) xl::log("xstest window-close: the title's window was destroyed");
    return DefWindowProcW(w, m, a, b);   // WM_CLOSE included: DefWindowProc destroys the window (the game's behaviour)
}
LRESULT CALLBACK title_proc_a(HWND w, UINT m, WPARAM a, LPARAM b) {
    if (m == WM_CLOSE) return 0;
    return DefWindowProcA(w, m, a, b);
}

// HMONITOR__*: the console SDK headers declare HMONITOR differently from user32 (as in xs_queue.cpp).
BOOL CALLBACK first_secondary(HMONITOR__* monitor, HDC, LPRECT, LPARAM data) {
    MONITORINFO info{};
    info.cbSize = sizeof info;
    if (GetMonitorInfoW(monitor, &info) && !(info.dwFlags & MONITORINFOF_PRIMARY)) {
        *reinterpret_cast<RECT*>(data) = info.rcWork;
        return FALSE;
    }
    return TRUE;
}

// The title's window thread: makes the window, shows it without activation (on a secondary monitor if there is one), and
// pumps its messages between "frames" of 300 ms.
DWORD WINAPI title_window_thread(void*) {
    RECT where{100, 100, 0, 0};
    EnumDisplayMonitors(nullptr, nullptr, first_secondary, reinterpret_cast<LPARAM>(&where));
    const int x = where.left + 40, y = where.top + 40, w = 480, h = 300;
    if (g_ansi) {
        WNDCLASSA cls{};
        cls.lpfnWndProc = title_proc_a;
        cls.hInstance = GetModuleHandleA(nullptr);
        cls.lpszClassName = "xstestTitleA";
        RegisterClassA(&cls);
        g_title_window = CreateWindowExA(WS_EX_NOACTIVATE, "xstestTitleA", "xstest title (ANSI)", WS_OVERLAPPEDWINDOW, x, y,
                                         w, h, nullptr, nullptr, cls.hInstance, nullptr);
    } else {
        WNDCLASSW cls{};
        cls.lpfnWndProc = title_proc_w;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = L"xstestTitleW";
        RegisterClassW(&cls);
        g_title_window = CreateWindowExW(WS_EX_NOACTIVATE, L"xstestTitleW", L"xstest title (Unicode)", WS_OVERLAPPEDWINDOW,
                                         x, y, w, h, nullptr, nullptr, cls.hInstance, nullptr);
    }
    if (g_title_window) ShowWindow(g_title_window, SW_SHOWNOACTIVATE);
    SetEvent(g_title_ready);
    for (;;) {
        MSG message;
        while (g_ansi ? PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE) : PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            if (g_ansi) DispatchMessageA(&message); else DispatchMessageW(&message);
        }
        Sleep(300);
    }
}

struct FindOwn {
    HWND found;
};
BOOL CALLBACK find_own(HWND window, LPARAM data) {
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    wchar_t cls[32] = {};
    GetClassNameW(window, cls, 32);
    if (pid == GetCurrentProcessId() && !wcscmp(cls, L"gulfstream")) {
        reinterpret_cast<FindOwn*>(data)->found = window;
        return FALSE;
    }
    return TRUE;
}

const char* g_case;
DWORD WINAPI closer_thread(void*) {
    Sleep(500);
    HWND target = g_title_window;
    if (!strcmp(g_case, "own")) {
        FindOwn f{};
        EnumWindows(find_own, reinterpret_cast<LPARAM>(&f));
        target = f.found;
    }
    if (!target) {
        xl::log("xstest window-close: FAILED: no window to close");
        TerminateProcess(GetCurrentProcess(), 0x51);
    }
    const bool syscommand = !strcmp(g_case, "title-unicode") || !strcmp(g_case, "control");
    const bool destroy = !strcmp(g_case, "title-destroy");
    // The line first: the close can end the process before this thread gets to write after the post.
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    xl::log("xstest window-close: %s posted to %p at qpc %lld", destroy ? "DestroyWindow request" : syscommand ? "SC_CLOSE" : "WM_CLOSE",
            target, now.QuadPart);
    if (!(destroy      ? PostMessageW(target, kDestroyYourself, 0, 0)
          : syscommand ? PostMessageW(target, WM_SYSCOMMAND, SC_CLOSE, 0)
                       : PostMessageW(target, WM_CLOSE, 0, 0))) {
        xl::log("xstest window-close: FAILED: PostMessage (%lu)", GetLastError());
    }
    return 0;
}

#define CHILD_CHECK(what)                                                                     \
    do {                                                                                      \
        HRESULT hr_ = (what);                                                                 \
        if (FAILED(hr_)) {                                                                    \
            xl::log("xstest window-close: FAILED %#lx: %s (line %d)", hr_, #what, __LINE__); \
            return 0x52;                                                                      \
        }                                                                                     \
    } while (0)

}  // namespace

int window_close_child(const char* which) {
    g_case = which;
    const bool title = strncmp(which, "title", 5) == 0 || !strcmp(which, "control");
    g_ansi = !strcmp(which, "title-ansi");
    if (title) {
        g_title_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CloseHandle(CreateThread(nullptr, 0, title_window_thread, nullptr, 0, nullptr));
        WaitForSingleObject(g_title_ready, 10000);
        if (!g_title_window) {
            xl::log("xstest window-close: FAILED: the title window was not made (%lu)", GetLastError());
            return 0x53;
        }
    }
    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    D3D12ConfigureVirtualMemoryX(&memory);
    // A title's first memory call starts xmem's governor, which answers the exit-report request (its ledger and budget).
    ULONG_PTR pages[16], count = 16;
    if (!XMemAllocatePhysicalPages(MEM_64K_PAGES, &count, pages) || count != 16) {
        xl::log("xstest window-close: FAILED: XMemAllocatePhysicalPages (%lu)", GetLastError());
        return 0x55;
    }
    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    ID3D12Device* device = nullptr;
    CHILD_CHECK(D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&device)));
    D3D12XBOX_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    CHILD_CHECK(device->CreateCommandQueueX(&queue_desc, IID_GRAPHICS_PPV_ARGS(&queue)));
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 640;
    desc.Height = 360;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource* target = nullptr;
    CHILD_CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_ALLOW_DISPLAY, &desc, D3D12_RESOURCE_STATE_PRESENT,
                                                nullptr, IID_GRAPHICS_PPV_ARGS(&target)));
    D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
    plane.Token = D3D12XBOX_FRAME_PIPELINE_TOKEN_NULL;
    plane.ResourceCount = 1;
    plane.ppResources = &target;
    plane.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    CHILD_CHECK(queue->PresentX(1, &plane, nullptr));
    xl::log("xstest window-close: presented once; the presenting thread blocks now");
    CloseHandle(CreateThread(nullptr, 0, closer_thread, nullptr, 0, nullptr));
    HANDLE never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    WaitForSingleObject(never, INFINITE);   // the render thread, blocked for good
    return 0x54;
}

// --- the parent ----------------------------------------------------------------------------------------------------
namespace {

std::string read_all(const wchar_t* path) {
    std::string text;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return text;
    char buffer[65536];
    DWORD n = 0;
    while (ReadFile(f, buffer, sizeof buffer, &n, nullptr) && n) text.append(buffer, n);
    CloseHandle(f);
    return text;
}

int run_case(const char* which, const wchar_t* folder, const wchar_t* exe) {
    const bool control = !strcmp(which, "control");
    wchar_t wide[32];
    swprintf_s(wide, L"%hs", which);
    wchar_t log_path[MAX_PATH];
    swprintf_s(log_path, L"%s\\xstest_window_close_%s.log", folder, wide);
    DeleteFileW(log_path);
    wchar_t old_log[MAX_PATH] = L"";
    const bool had_log = GetEnvironmentVariableW(L"GULFSTREAM_LOG", old_log, MAX_PATH) > 0;
    SetEnvironmentVariableW(L"GULFSTREAM_LOG", log_path);
    SetEnvironmentVariableW(L"XL_OWN_WINDOW", !strcmp(which, "own") ? L"1" : nullptr);
    SetEnvironmentVariableW(L"XL_WINDOW_CLOSE_WATCH", control ? L"0" : nullptr);
    SetEnvironmentVariableW(L"XL_WINDOW_HIDDEN", nullptr);
    wchar_t command[MAX_PATH + 64];
    swprintf_s(command, L"\"%s\" --window-close-child %s", exe, wide);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(exe, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    SetEnvironmentVariableW(L"GULFSTREAM_LOG", had_log ? old_log : nullptr);
    SetEnvironmentVariableW(L"XL_OWN_WINDOW", nullptr);
    SetEnvironmentVariableW(L"XL_WINDOW_CLOSE_WATCH", nullptr);
    if (!started) {
        printf("FAILED (%s): CreateProcess %lu\n", which, GetLastError());
        return 1;
    }
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    // Until the close is posted (the child's set-up: device, first present), then 5 s for the end (control: 6 s).
    // The child may end between two looks (the close is handled within milliseconds): the time of its end is taken
    // when the wait returns, and the post's time is read from the log afterwards.
    long long posted = 0, ended_at = 0;
    std::string log;
    auto read_posted = [&] {
        log = read_all(log_path);
        size_t at = log.find("posted to ");
        size_t q = at == std::string::npos ? at : log.find("at qpc ", at);
        if (q != std::string::npos) posted = _atoi64(log.c_str() + q + 7);
    };
    auto wait_end = [&](DWORD ms) {
        if (WaitForSingleObject(pi.hProcess, ms) != WAIT_OBJECT_0) return false;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        ended_at = now.QuadPart;
        return true;
    };
    for (int i = 0; i < 600 && !posted && !ended_at; i++) {   // 60 s for the set-up at most (Idle priority, busy PC)
        if (!wait_end(100)) read_posted();
    }
    if (posted && !ended_at) wait_end(control ? 6000 : 5000);
    read_posted();
    DWORD code = STILL_ACTIVE;
    const double after = posted && ended_at ? double(ended_at - posted) / frequency.QuadPart : -1;
    if (WaitForSingleObject(pi.hProcess, 0) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 0x99);
        WaitForSingleObject(pi.hProcess, 5000);
    } else {
        GetExitCodeProcess(pi.hProcess, &code);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    log = read_all(log_path);
    int failed = 0;
    auto expect = [&](bool ok, const char* what) {
        if (!ok) {
            printf("FAILED (%s): %s\n", which, what);
            failed++;
        }
    };
    auto has = [&](const char* text) { return log.find(text) != std::string::npos; };
    expect(posted != 0, "the child posted its close (set-up done; see its log)");
    if (control) {
        expect(code == STILL_ACTIVE, "the control child still ran 6 s after the close (else the test proves nothing)");
        expect(has("XL_WINDOW_CLOSE_WATCH=0"), "the control's log says the close was left to the title");
        expect(has("the title's window was destroyed"), "the control's window was destroyed by DefWindowProc");
        printf("window-close %-13s: %s 6 s after the close (as before the fix)\n", which,
               code == STILL_ACTIVE ? "still running" : "ENDED");
        return failed;
    }
    expect(code == kWindowClosedExit, "exit code 0x7fff0002 (the module ended the run at the close)");
    expect(after >= 0 && after <= 5.0, "the process ended within 5 s of the close");
    const char* how = !strcmp(which, "title-unicode")   ? "the window was closed (SC_CLOSE)"
                      : !strcmp(which, "title-destroy") ? "the window was closed (WM_DESTROY: the window was destroyed)"
                                                        : "the window was closed (WM_CLOSE)";
    expect(has(how), "the log names the close");
    expect(has("exit reports written"), "every module that answers wrote its exit report");
    expect(has("d3d12_xs counters (exit (the window was closed))"), "the graphics module's counters at the end");
    expect(has("exit reports written (2 modules asked)"), "two modules answered (xmem's governor and ours)");
    expect(has("xmem ledger (end (the launcher ends the run)"), "xmem's exit report");
    if (strcmp(which, "own")) expect(has("ends the run (its"), "the title's window procedure was wrapped");
    if (!strcmp(which, "title-unicode")) expect(!has("the title's window was destroyed"), "the close never reached the title");
    printf("window-close %-13s: exit code %#010lx, %.3f s after the close\n", which, code, after);
    return failed;
}

}  // namespace

int window_close_tests(const char* only) {
    wchar_t exe[MAX_PATH], folder[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wcscpy_s(folder, exe);
    if (wchar_t* slash = wcsrchr(folder, L'\\')) *slash = 0;
    int failed = 0;
    for (const char* which : {"own", "title-ansi", "title-unicode", "title-destroy", "control"}) {
        if (only && strcmp(only, which)) continue;
        failed += run_case(which, folder, exe);
    }
    printf("window-close: %s\n", failed ? "FAILED" : "passed");
    return failed ? 1 : 0;
}
