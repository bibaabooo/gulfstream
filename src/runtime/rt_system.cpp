// Small interfaces of the runtime that are ours because the host's answer is about the PC and its Xbox account, or
// may start the host's account machinery (which can show Windows' sign-in window):
//   973a344e/2549f142  XGameGetXboxTitleId (from the title's MicrosoftGame.config), XLaunchNewGame, XLaunchRestartOnCrash
//   e349bd1a/1861cf2e  XSystemGetConsoleId, XSystemGetXboxLiveSandboxId ("RETAIL"), XSystemGetAppSpecificDeviceId,
//                      XSystemHandleTrack, XSystemIsHandleValid, XSystemAllowFullDownloadBandwidth
//   1b339674           XLaunchUri (refused: nothing is opened on the user's desktop), XDisplayAcquireTimeoutDeferral
//   03f0fe74/35f07670  XDisplayTryEnableHdrMode: SDR, the user's display mode is never changed
// The ids are stable per PC and title (derived from the machine GUID and the title id), never the host's account's.
#include "rt.h"
#include "xl.h"
#include "xlrt.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <XSystem.h>
#include <XUser.h>

namespace rt {
namespace {

uint32_t read_title_id() {
    // MicrosoftGame.config beside the executable (the launcher puts the title's copy there), else in the game folder.
    for (int folder : {2, 0}) {
        std::wstring path = std::wstring(XlrtFolder(folder)) + L"\\MicrosoftGame.config";
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) continue;
        char text[65536] = {};
        DWORD got = 0;
        ReadFile(f, text, sizeof text - 1, &got, nullptr);
        CloseHandle(f);
        text[got] = 0;
        if (const char* at = strstr(text, "<TitleId>")) return uint32_t(strtoul(at + 9, nullptr, 16));
    }
    return 0;
}

uint32_t title_id() {
    static uint32_t id = [] {
        uint32_t t = read_title_id();
        xl::log("runtime: title id (ours, from MicrosoftGame.config): %08X", t);
        return t;
    }();
    return id;
}

uint64_t machine_hash() {
    static uint64_t h = [] {
        wchar_t guid[64] = L"gulfstream";
        DWORD size = sizeof guid;
        RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr,
                     guid, &size);
        uint64_t x = 0xcbf29ce484222325ull;
        for (const wchar_t* p = guid; *p; p++) x = (x ^ uint64_t(*p)) * 0x100000001b3ull;
        return x;
    }();
    return h;
}

HRESULT put_text(const std::string& s, size_t size, char* out, size_t* used) {
    if (used) *used = s.size() + 1;
    if (!out || size < s.size() + 1) return E_NOT_SUFFICIENT_BUFFER;
    memcpy(out, s.c_str(), s.size() + 1);
    return S_OK;
}

class Game {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    virtual HRESULT GetXboxTitleId(uint32_t* id) {
        if (!id) return E_INVALIDARG;
        *id = title_id();
        return S_OK;
    }
    virtual void LaunchNewGame(const char* exe, const char* args, XUserHandle) {
        // Documented never to return. A test layer does not start other programs: the title ends here.
        xl::log("runtime: XLaunchNewGame('%s', '%s'): not offered here; the title ends", exe ? exe : "", args ? args : "");
        ExitProcess(0);
    }
    virtual HRESULT LaunchRestartOnCrash(const char* args, uint32_t) {
        xl::log("runtime: XLaunchRestartOnCrash('%s'): noted, no restart here", args ? args : "");
        return S_OK;
    }
};

class System {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    virtual HRESULT GetConsoleId(size_t size, char* out, size_t* used) {
        // 38 characters as the console's: hex digits of a per-PC hash in groups.
        char id[64];
        uint64_t h = machine_hash();
        sprintf_s(id, "%08X.%08X.%08X.%08X.%02X", uint32_t(h >> 32), uint32_t(h), uint32_t(h * 31 >> 32), uint32_t(h * 17), uint32_t(h >> 56));
        return put_text(id, size, out, used);
    }
    virtual HRESULT GetXboxLiveSandboxId(size_t size, char* out, size_t* used) {
        static std::atomic<long> said{0};
        if (said++ == 0) xl::log("runtime: XSystemGetXboxLiveSandboxId (ours) -> RETAIL");
        return put_text("RETAIL", size, out, used);
    }
    virtual HRESULT GetAppSpecificDeviceId(size_t size, char* out, size_t* used) {
        // 44 characters (the console's is base64 of a 32-byte value), per PC and title.
        static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        uint64_t x = machine_hash() ^ (uint64_t(title_id()) * 0x9E3779B97F4A7C15ull);
        std::string id;
        for (int i = 0; i < 43; i++) {
            x ^= x << 13, x ^= x >> 7, x ^= x << 17;
            id += b64[x & 63];
        }
        id += '=';
        return put_text(id, size, out, used);
    }
    virtual HRESULT HandleTrack(XSystemHandleCallback, void*) {
        xl::log("TODO runtime: XSystemHandleTrack: no handle tracking (E_NOTIMPL)");
        return E_NOTIMPL;
    }
    virtual bool IsHandleValid(XSystemHandle handle) { return handle != nullptr; }
    virtual void AllowFullDownloadBandwidth(bool) {}
};

class Launcher {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    virtual HRESULT LaunchUri(XUserHandle, const char* uri) {
        xl::log("runtime: XLaunchUri('%s'): refused, nothing is opened on the user's desktop (E_ACCESSDENIED)", uri ? uri : "");
        return E_ACCESSDENIED;
    }
    virtual HRESULT AcquireTimeoutDeferral(void** handle) {
        // The console keeps the screen on while a deferral is held; the PC's screen is the user's: nothing to do.
        if (!handle) return E_INVALIDARG;
        *handle = &deferrals_;
        ++deferrals_;
        return S_OK;
    }
    virtual void CloseTimeoutDeferralHandle(void* handle) {
        if (handle == &deferrals_ && deferrals_ > 0) --deferrals_;
    }
    std::atomic<long> deferrals_{0};
};

// XDisplay (03f0fe74/35f07670): the console asks the TV for HDR. On the PC the display is the user's: nothing of ours
// changes its mode. SDR ("disabled"), the answer of a console on a display without HDR.
class Display {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    virtual HRESULT Slot3() {
        xl::log("TODO runtime: XDisplay slot 3 (no function of the SDK's library uses it): E_NOTIMPL");
        return E_NOTIMPL;
    }
    virtual uint32_t TryEnableHdrMode(uint32_t preference, float* info) {
        static std::atomic<long> said{0};
        if (said++ == 0) xl::log("runtime: XDisplayTryEnableHdrMode(preference %u) (ours) -> disabled (SDR; the user's display is not changed)", preference);
        if (info) info[0] = info[1] = info[2] = 0.0f;
        return 2;  // XDisplayHdrModeResult::Disabled
    }
};

Game g_game;
System g_system;
Launcher g_launcher;
Display g_display;

constexpr GUID kGameProvider = {0x973a344e, 0x24bf, 0x4d0f, {0x84, 0x57, 0x56, 0xc5, 0x34, 0x89, 0x2b, 0x29}};
constexpr GUID kGame = {0x2549f142, 0x6419, 0x4a06, {0x97, 0xb5, 0x93, 0x1a, 0xab, 0x7c, 0x2f, 0x34}};
constexpr GUID kSystemProvider = {0xe349bd1a, 0xfc20, 0x4e40, {0xb9, 0x9c, 0x41, 0x78, 0xcc, 0x6b, 0x40, 0x9f}};
constexpr GUID kSystem = {0x1861cf2e, 0xe18b, 0x4834, {0xa9, 0xf5, 0xb4, 0xa4, 0xe6, 0xef, 0xb4, 0xcf}};
constexpr GUID kLauncher = {0x1b339674, 0x328d, 0x4283, {0xa2, 0x00, 0x31, 0x71, 0xf1, 0x8d, 0x36, 0x39}};

constexpr GUID kDisplayProvider = {0x03f0fe74, 0xfdd9, 0x4e5c, {0xb6, 0x30, 0xf9, 0x33, 0x9c, 0x47, 0xac, 0xc5}};
constexpr GUID kDisplay = {0x35f07670, 0x706e, 0x4bfb, {0x94, 0x76, 0x09, 0x07, 0x98, 0xc5, 0xeb, 0xf3}};

bool same(const GUID& a, const GUID& b) { return !memcmp(&a, &b, sizeof(GUID)); }

}  // namespace

void* system_interface(const GUID& provider, const GUID& iid, bool* family) {
    *family = false;
    if (same(provider, kGameProvider)) {
        *family = true;
        return same(iid, kGame) ? &g_game : nullptr;
    }
    if (same(provider, kSystemProvider)) {
        *family = true;
        return same(iid, kSystem) ? &g_system : nullptr;
    }
    if (same(provider, kLauncher)) {
        *family = true;
        return same(iid, kLauncher) ? &g_launcher : nullptr;
    }
    if (same(provider, kDisplayProvider)) {
        *family = true;
        return same(iid, kDisplay) ? &g_display : nullptr;
    }
    return nullptr;
}

}  // namespace rt
