// xlrt.dll, part 3: where the process's windows appear, and that they never take the keyboard focus.
//
// The game is tested on a PC someone is working on. Every top-level window of this process (the title's own window
// and the one our graphics module presents into) is placed on the monitor GULFSTREAM_MONITOR names, and shown without
// activation, so a test run neither covers the user's work nor tabs them out of it.
//
//   GULFSTREAM_MONITOR=DISPLAY2   (default) the monitor with that device name ("\\.\DISPLAY2"), else
//   GULFSTREAM_MONITOR=2          the 2nd monitor in enumeration order, else
//   GULFSTREAM_MONITOR=any        no placement and normal activation (a user playing in front of the window).
// A name that matches no monitor falls back to the first non-primary monitor, and to the primary if there is none.
//
// How: the title's ShowWindow import is replaced (an activating show becomes the same show without activation), and an
// in-context WinEvent hook for this process moves a top-level window onto the chosen monitor when it is first shown.
// Cost: one hook call per window show event of this process; nothing per frame.
//
// The icon: every top-level window of the title gets the game's own store logo (<game>\xbs_logo_store.png) as its
// title-bar and taskbar icon (GULFSTREAM_ICON=<png> names another file, GULFSTREAM_ICON=none keeps Windows' default). The PNG
// is decoded with WIC once, at the first window event (never inside DllMain: XlrtStart runs under the loader lock),
// into one big and one small icon at the system's sizes.
#define XLRT_BUILD
#include "xlrt.h"
#include "xl.h"
#include <atomic>
#include <cwchar>
#include <string>
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "gdi32.lib")

namespace {

std::wstring g_icon_path;
INIT_ONCE g_icon_once = INIT_ONCE_STATIC_INIT;
HICON g_icon_big = nullptr, g_icon_small = nullptr;
std::atomic<long> g_icons_set{0};

// One icon of size x size from the PNG, through WIC (scaled with a high-quality filter, 32-bit BGRA with alpha).
HICON icon_from(IWICImagingFactory* wic, IWICBitmapSource* source, int size) {
    IWICBitmapScaler* scaler = nullptr;
    HICON icon = nullptr;
    if (FAILED(wic->CreateBitmapScaler(&scaler))) return nullptr;
    if (SUCCEEDED(scaler->Initialize(source, size, size, WICBitmapInterpolationModeHighQualityCubic))) {
        BITMAPV5HEADER h{};
        h.bV5Size = sizeof h;
        h.bV5Width = size;
        h.bV5Height = -size;  // top-down
        h.bV5Planes = 1;
        h.bV5BitCount = 32;
        h.bV5Compression = BI_BITFIELDS;
        h.bV5RedMask = 0x00FF0000;
        h.bV5GreenMask = 0x0000FF00;
        h.bV5BlueMask = 0x000000FF;
        h.bV5AlphaMask = 0xFF000000;
        void* bits = nullptr;
        HDC dc = GetDC(nullptr);
        HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&h), DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, dc);
        HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
        if (color && mask && SUCCEEDED(scaler->CopyPixels(nullptr, size * 4, size * size * 4, static_cast<BYTE*>(bits)))) {
            ICONINFO info{TRUE, 0, 0, mask, color};
            icon = CreateIconIndirect(&info);
        }
        if (color) DeleteObject(color);
        if (mask) DeleteObject(mask);
    }
    scaler->Release();
    return icon;
}

BOOL CALLBACK load_icons(PINIT_ONCE, PVOID, PVOID*) {
    if (g_icon_path.empty()) return TRUE;
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // S_FALSE / RPC_E_CHANGED_MODE: COM is there already
    IWICImagingFactory* wic = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* bgra = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (SUCCEEDED(hr)) hr = wic->CreateDecoderFromFilename(g_icon_path.c_str(), nullptr, GENERIC_READ,
                                                           WICDecodeMetadataCacheOnDemand, &decoder);
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&bgra);
    if (SUCCEEDED(hr)) hr = bgra->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                             WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr)) {
        g_icon_big = icon_from(wic, bgra, GetSystemMetrics(SM_CXICON));
        g_icon_small = icon_from(wic, bgra, GetSystemMetrics(SM_CXSMICON));
    }
    if (bgra) bgra->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (wic) wic->Release();
    if (co == S_OK || co == S_FALSE) CoUninitialize();
    xl::log("windows: icon from '%ls': %s (big %p, small %p)", g_icon_path.c_str(),
            g_icon_big && g_icon_small ? "loaded" : "NOT loaded, Windows' default stays", g_icon_big, g_icon_small);
    return TRUE;
}

bool g_enabled = true;
RECT g_target{};
std::atomic<long> g_moved{0}, g_quiet_shows{0};

struct Search {
    wchar_t name[64];
    int index;          // 1-based, 0: by name
    int seen;
    bool found;
    RECT rect;
    RECT first_secondary;
    bool have_secondary;
    RECT primary;
};

BOOL CALLBACK each_monitor(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    auto* s = reinterpret_cast<Search*>(data);
    MONITORINFOEXW info{};
    info.cbSize = sizeof info;
    if (!GetMonitorInfoW(monitor, &info)) return TRUE;
    s->seen++;
    bool primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
    if (primary) s->primary = info.rcWork;
    if (!primary && !s->have_secondary) {
        s->first_secondary = info.rcWork;
        s->have_secondary = true;
    }
    const wchar_t* device = info.szDevice;  // "\\.\DISPLAY2"
    const wchar_t* short_name = wcsrchr(device, L'\\');
    short_name = short_name ? short_name + 1 : device;
    if (!s->found && ((s->index && s->seen == s->index) || (!s->index && (!_wcsicmp(device, s->name) || !_wcsicmp(short_name, s->name))))) {
        s->rect = info.rcWork;
        s->found = true;
    }
    return TRUE;
}

bool is_ours(HWND window) {
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    return pid == GetCurrentProcessId() && !GetParent(window) && !(GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD);
}

// Gives a top-level window of ours the game's icon (title bar: small, taskbar and Alt+Tab: big). Once per window.
void set_icon(HWND window) {
    if (g_icon_path.empty() || !is_ours(window) || GetPropW(window, L"xlrt.icon")) return;
    InitOnceExecuteOnce(&g_icon_once, load_icons, nullptr, nullptr);
    if (!g_icon_big || !g_icon_small) return;
    SetPropW(window, L"xlrt.icon", reinterpret_cast<HANDLE>(1));
    SendMessageW(window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(g_icon_big));
    SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(g_icon_small));
    if (++g_icons_set <= 8) {
        wchar_t cls[64] = {};
        GetClassNameW(window, cls, 64);
        xl::log("windows: window %p ('%ls') given the game's icon", window, cls);
    }
}

// Moves `window` onto the target monitor (centred, shrunk to fit), without activating it. Once per window.
void place(HWND window) {
    set_icon(window);
    if (!g_enabled || !is_ours(window)) return;
    if (GetPropW(window, L"xlrt.placed")) return;
    SetPropW(window, L"xlrt.placed", reinterpret_cast<HANDLE>(1));
    RECT r{};
    GetWindowRect(window, &r);
    LONG w = r.right - r.left, h = r.bottom - r.top;
    LONG tw = g_target.right - g_target.left, th = g_target.bottom - g_target.top;
    if (w > tw) w = tw;
    if (h > th) h = th;
    LONG x = g_target.left + (tw - w) / 2, y = g_target.top + (th - h) / 2;
    SetWindowPos(window, HWND_BOTTOM, x, y, w, h, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (++g_moved <= 8) xl::log("windows: window %p placed at %ld,%ld %ldx%ld without activation", window, x, y, w, h);
}

void CALLBACK on_event(HWINEVENTHOOK, DWORD event, HWND window, LONG object, LONG child, DWORD, DWORD) {
    if (object != OBJID_WINDOW || child != CHILDID_SELF || !window) return;
    if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_CREATE) place(window);
}

BOOL WINAPI hook_ShowWindow(HWND window, int command) {
    if (g_enabled) {
        int quiet = command;
        switch (command) {
        case SW_SHOWNORMAL: case SW_SHOW: case SW_SHOWDEFAULT: case SW_RESTORE: quiet = SW_SHOWNOACTIVATE; break;
        case SW_SHOWMAXIMIZED: quiet = SW_SHOWNOACTIVATE; break;  // maximised would cover the target monitor's work
        case SW_SHOWMINIMIZED: quiet = SW_SHOWMINNOACTIVE; break;
        default: break;
        }
        if (quiet != command) g_quiet_shows++;
        place(window);
        command = quiet;
    }
    return ShowWindow(window, command);
}

}  // namespace

// Called by XlrtStart: reads GULFSTREAM_MONITOR and GULFSTREAM_ICON, finds the monitor, installs the event hook.
void xlrt_windows_start(HMODULE self, const wchar_t* game) {
    wchar_t icon[MAX_PATH] = {};
    DWORD in = GetEnvironmentVariableW(L"GULFSTREAM_ICON", icon, MAX_PATH);
    if (in && in < MAX_PATH) {
        if (_wcsicmp(icon, L"none")) g_icon_path = icon;
    } else if (game && *game) {
        g_icon_path = std::wstring(game) + L"\\xbs_logo_store.png";
    }
    if (!g_icon_path.empty() && GetFileAttributesW(g_icon_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        xl::log("windows: no icon file '%ls': Windows' default icon stays", g_icon_path.c_str());
        g_icon_path.clear();
    }
    wchar_t value[64] = L"DISPLAY2";
    DWORD n = GetEnvironmentVariableW(L"GULFSTREAM_MONITOR", value, 64);
    if (n >= 64) value[0] = 0;
    if (!_wcsicmp(value, L"any")) {
        g_enabled = false;
        xl::log("windows: GULFSTREAM_MONITOR=any: windows appear and activate as the title asks");
        // The event hook still gives the windows their icon.
        SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW, self, on_event, GetCurrentProcessId(), 0,
                        WINEVENT_INCONTEXT);
        return;
    }
    Search s{};
    lstrcpynW(s.name, value, 64);
    s.index = (value[0] >= L'1' && value[0] <= L'9' && value[1] == 0) ? value[0] - L'0' : 0;
    EnumDisplayMonitors(nullptr, nullptr, each_monitor, reinterpret_cast<LPARAM>(&s));
    g_target = s.found ? s.rect : s.have_secondary ? s.first_secondary : s.primary;
    SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW, self, on_event, GetCurrentProcessId(), 0,
                    WINEVENT_INCONTEXT);
    xl::log("windows: monitor '%ls' %s: windows go to %ld,%ld %ldx%ld and are shown without activation", value,
            s.found ? "found" : "not found, first secondary or primary used", g_target.left, g_target.top,
            g_target.right - g_target.left, g_target.bottom - g_target.top);
}

void* xlrt_ShowWindow_hook() { return reinterpret_cast<void*>(hook_ShowWindow); }

void xlrt_windows_report() {
    xl::log("windows: %ld windows placed, %ld activating shows made quiet, %ld given the game's icon", g_moved.load(),
            g_quiet_shows.load(), g_icons_set.load());
}
