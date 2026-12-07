// XPackage (provider af406016..., interface 0b9d556e...): ours.
//
// Found 2026-11-29 with winwatch.exe: right after the title's XPackageIsPackagedProcess / XPackageEnumeratePackages on
// the HOST (Gaming Services), Windows' account broker (AccountsControlHost.exe, "Email & accounts", explorer's
// "Anmelden") became active on the user's desktop; the host checks the package's licence against the PC's account
// for a program it does not know as an installed PC title. A console title is always a packaged process, its package
// is the game folder (G:\), and on a console every chunk of a fully installed package is there. So ours answers:
//   - one package, of kind Game: identifier = the Identity Name of the title's MicrosoftGame.config (at most 32
//     characters, as the console's), version from the same line, title id and store id from the config;
//   - no content packages (DLC): enumeration of Content gives none, mounting one fails "not found";
//   - chunks: all Ready, installs complete at once (monitors report 100 %), estimates 0 bytes; nothing downloads;
//   - the user's locale: the PC's (a local setting, no account involved).
// XCL (read-only reference) also answers one Game package; here the identity comes from the config, the slots from
// the SDK's runtime library, and the install monitors are real handles with a count that goes back to zero.
#include "rt.h"
#include "xl.h"
#include "xlrt.h"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <XPackage.h>
#include <XGameErr.h>

namespace rt {
namespace {

struct Package {
    std::string identifier, display_name, publisher, store_id, title_id;
    XVersion version{};
};

std::string attribute(const std::string& text, const char* element, const char* name) {
    size_t at = text.find(element);
    if (at == std::string::npos) return {};
    size_t end = text.find('>', at);
    std::string key = std::string(" ") + name + "=\"";
    size_t a = text.find(key, at);
    if (a == std::string::npos || a > end) return {};
    a += key.size();
    size_t b = text.find('"', a);
    return b == std::string::npos ? std::string() : text.substr(a, b - a);
}

std::string element_text(const std::string& text, const char* element) {
    std::string open = std::string("<") + element + ">";
    size_t a = text.find(open);
    if (a == std::string::npos) return {};
    a += open.size();
    size_t b = text.find('<', a);
    return b == std::string::npos ? std::string() : text.substr(a, b - a);
}

const Package& package() {
    static Package p = [] {
        Package r;
        std::string text;
        for (int folder : {2, 0}) {
            std::wstring path = std::wstring(XlrtFolder(folder)) + L"\\MicrosoftGame.config";
            HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (f == INVALID_HANDLE_VALUE) continue;
            text.resize(1 << 20);
            DWORD got = 0;
            ReadFile(f, text.data(), DWORD(text.size()), &got, nullptr);
            CloseHandle(f);
            text.resize(got);
            break;
        }
        r.identifier = attribute(text, "<Identity ", "Name");
        if (r.identifier.empty()) r.identifier = "gulfstream.title";
        if (r.identifier.size() > XPACKAGE_IDENTIFIER_MAX_LENGTH - 1) r.identifier.resize(XPACKAGE_IDENTIFIER_MAX_LENGTH - 1);
        r.publisher = attribute(text, "<Identity ", "Publisher");
        r.display_name = attribute(text, "<ShellVisuals ", "DefaultDisplayName");
        r.store_id = element_text(text, "StoreId");
        r.title_id = element_text(text, "TitleId");
        unsigned v[4] = {};
        sscanf_s(attribute(text, "<Identity ", "Version").c_str(), "%u.%u.%u.%u", &v[0], &v[1], &v[2], &v[3]);
        r.version.major = uint16_t(v[0]);
        r.version.minor = uint16_t(v[1]);
        r.version.build = uint16_t(v[2]);
        r.version.revision = uint16_t(v[3]);
        xl::log("runtime: package (ours): one Game package '%s' version %u.%u.%u.%u, title id %s, no content packages; every chunk ready",
                r.identifier.c_str(), v[0], v[1], v[2], v[3], r.title_id.c_str());
        return r;
    }();
    return p;
}

bool is_ours(const char* id) { return id && package().identifier == id; }

struct Monitor {
    uint32_t magic = 0x4D504B58;  // 'XKPM'
};
std::atomic<long> g_monitors{0}, g_tokens{0};
std::atomic<uint64_t> g_next_token{0x5000};
char kIdInstall, kIdMount;

HRESULT unknown_slot(unsigned slot) {
    static std::atomic<long> said{0};
    if (++said <= 16) xl::log("TODO runtime: XPackage slot %u (no function of the SDK's library uses it): E_NOTIMPL", slot);
    return E_NOTIMPL;
}

XPackageInstallationMonitorHandle new_monitor() {
    ++g_monitors;
    return reinterpret_cast<XPackageInstallationMonitorHandle>(new Monitor);
}

struct MonitorWork final : Work {
    HRESULT run(size_t* size) override {
        *size = sizeof(XPackageInstallationMonitorHandle);
        return S_OK;
    }
    void result(void* buffer, size_t size) override {
        if (buffer && size >= sizeof(XPackageInstallationMonitorHandle)) {
            XPackageInstallationMonitorHandle h = new_monitor();
            memcpy(buffer, &h, sizeof h);
        }
    }
};

class Packages {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    // 3
    virtual HRESULT GetCurrentProcessPackageIdentifier(size_t size, char* out) {
        const std::string& id = package().identifier;
        if (!out || size < id.size() + 1) return E_NOT_SUFFICIENT_BUFFER;
        memcpy(out, id.c_str(), id.size() + 1);
        return S_OK;
    }
    virtual bool IsPackagedProcess() {
        package();
        return true;
    }
    virtual HRESULT CreateInstallationMonitor(const char*, uint32_t, XPackageChunkSelector*, uint32_t, XTaskQueueHandle,
                                              XPackageInstallationMonitorHandle* out) {
        if (!out) return E_INVALIDARG;
        *out = new_monitor();
        return S_OK;
    }
    virtual void CloseInstallationMonitorHandle(XPackageInstallationMonitorHandle h) {
        if (!h) return;
        delete reinterpret_cast<Monitor*>(h);
        --g_monitors;
    }
    virtual void GetInstallationProgress(XPackageInstallationMonitorHandle, XPackageInstallationProgress* p) {
        if (!p) return;
        p->totalBytes = p->installedBytes = p->launchBytes = 1;
        p->launchable = p->completed = true;
    }
    // 8
    virtual bool UpdateInstallationMonitor(XPackageInstallationMonitorHandle) { return false; }  // nothing changed
    virtual HRESULT RegisterInstallationProgressChanged(XPackageInstallationMonitorHandle, void*, XPackageInstallationProgressCallback* cb,
                                                        XTaskQueueRegistrationToken* token) {
        if (!cb || !token) return E_INVALIDARG;
        token->token = g_next_token++;
        ++g_tokens;
        return S_OK;
    }
    virtual bool UnregisterInstallationProgressChanged(XPackageInstallationMonitorHandle, XTaskQueueRegistrationToken token, bool) {
        if (!token.token) return false;
        --g_tokens;
        return true;
    }
    virtual HRESULT GetUserLocale(size_t size, char* out) {
        wchar_t name[LOCALE_NAME_MAX_LENGTH] = L"en-US";
        GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH);
        char narrow[LOCALE_NAME_MAX_LENGTH * 3] = {};
        WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof narrow, nullptr, nullptr);
        size_t n = strlen(narrow) + 1;
        if (!out || size < n) return E_NOT_SUFFICIENT_BUFFER;
        memcpy(out, narrow, n);
        return S_OK;
    }
    // 12
    virtual HRESULT FindChunkAvailability(const char*, uint32_t, XPackageChunkSelector*, XPackageChunkAvailability* a) {
        if (!a) return E_INVALIDARG;
        *a = XPackageChunkAvailability::Ready;
        return S_OK;
    }
    virtual HRESULT EnumerateChunkAvailability(const char* id, XPackageChunkSelectorType type, void*, XPackageChunkAvailabilityCallback* cb) {
        if (!cb) return E_INVALIDARG;
        // TODO: the package's chunk table (languages, tags, chunk ids) is in its install layout, which the dump does
        // not keep; until it is read, there is nothing to enumerate (every chunk the title asks for is Ready).
        static std::atomic<long> said{0};
        if (said++ == 0) xl::log("TODO runtime: XPackageEnumerateChunkAvailability('%s', type %u): no chunk table, none enumerated", id ? id : "", unsigned(type));
        return S_OK;
    }
    virtual HRESULT ChangeChunkInstallOrder(const char*, uint32_t, XPackageChunkSelector*) { return S_OK; }
    virtual HRESULT InstallChunks(const char*, uint32_t, XPackageChunkSelector*, uint32_t, bool, XTaskQueueHandle,
                                  XPackageInstallationMonitorHandle* out) {
        if (!out) return E_INVALIDARG;
        *out = new_monitor();
        return S_OK;
    }
    // 16
    virtual HRESULT InstallChunksAsync(const char*, uint32_t, XPackageChunkSelector*, uint32_t, bool, XAsyncBlock* async) {
        return async_now(async, &kIdInstall, "XPackageInstallChunksAsync", new MonitorWork);
    }
    virtual HRESULT InstallChunksResult(XAsyncBlock* async, XPackageInstallationMonitorHandle* out) {
        if (!out) return E_INVALIDARG;
        *out = nullptr;
        return async_get_result(async, &kIdInstall, sizeof *out, out, nullptr);
    }
    virtual HRESULT EstimateDownloadSize(const char*, uint32_t, XPackageChunkSelector*, uint64_t* size, bool* confirm) {
        if (!size) return E_INVALIDARG;
        *size = 0;
        if (confirm) *confirm = false;
        return S_OK;
    }
    virtual HRESULT UninstallChunks(const char*, uint32_t, XPackageChunkSelector*) {
        xl::log("runtime: XPackageUninstallChunks: the game folder is never changed; ignored");
        return S_OK;
    }
    virtual HRESULT Slot20() { return unknown_slot(20); }
    virtual HRESULT Slot21() { return unknown_slot(21); }
    // 22
    virtual bool UnregisterPackageInstalled(XTaskQueueRegistrationToken token, bool) {
        if (!token.token) return false;
        --g_tokens;
        return true;
    }
    virtual HRESULT Slot23() { return unknown_slot(23); }
    virtual HRESULT GetMountPathSize(XPackageMountHandle, size_t*) { return E_INVALIDARG; }  // no mount is ever given
    virtual HRESULT GetMountPath(XPackageMountHandle, size_t, char*) { return E_INVALIDARG; }
    virtual void CloseMountHandle(XPackageMountHandle) {}
    virtual HRESULT Slot27() { return unknown_slot(27); }  // "XPackageGetIdentifier" in the library; no header declares it
    virtual HRESULT Slot28() { return unknown_slot(28); }
    virtual HRESULT Slot29() { return unknown_slot(29); }
    // 30
    virtual HRESULT GetWriteStats(XPackageWriteStats* stats) {
        if (!stats) return E_INVALIDARG;
        static std::atomic<long> said{0};
        if (said++ == 0) xl::log("TODO runtime: XPackageGetWriteStats: no write budget kept (E_NOTIMPL)");
        return E_NOTIMPL;
    }
    virtual HRESULT Slot31() { return unknown_slot(31); }
    virtual HRESULT UninstallUWPInstance(const char*) { return E_NOTIMPL; }
    virtual HRESULT EnumerateFeatures(const char*, void*, XPackageFeatureEnumerationCallback* cb) { return cb ? S_OK : E_INVALIDARG; }
    virtual bool UninstallPackage(const char* id) {
        xl::log("runtime: XPackageUninstallPackage('%s'): refused", id ? id : "");
        return false;
    }
    virtual HRESULT Slot35() { return unknown_slot(35); }
    virtual HRESULT Slot36() { return unknown_slot(36); }
    // 37
    virtual HRESULT MountWithUiAsync(const char* id, XAsyncBlock* async) {
        xl::log("runtime: XPackageMountWithUiAsync('%s'): no such content package (no UI)", id ? id : "");
        return async_done(async, &kIdMount, "XPackageMountWithUiAsync", HRESULT_FROM_WIN32(ERROR_NOT_FOUND), nullptr, 0);
    }
    virtual HRESULT MountWithUiResult(XAsyncBlock* async, XPackageMountHandle* out) {
        if (out) *out = nullptr;
        return async_get_result(async, &kIdMount, 0, nullptr, nullptr);
    }
    virtual HRESULT EnumeratePackages(XPackageKind kind, XPackageEnumerationScope scope, void* context, XPackageEnumerationCallback* cb) {
        if (!cb) return E_INVALIDARG;
        static std::atomic<long> said{0};
        if (said++ < 4) xl::log("runtime: XPackageEnumeratePackages(kind %u, scope %u) -> %s", unsigned(kind), unsigned(scope),
                                kind == XPackageKind::Game ? "the game" : "none");
        if (kind != XPackageKind::Game) return S_OK;
        const Package& p = package();
        XPackageDetails d{};
        d.packageIdentifier = p.identifier.c_str();
        d.version = p.version;
        d.kind = XPackageKind::Game;
        d.displayName = p.display_name.c_str();
        d.description = "";
        d.publisher = p.publisher.c_str();
        d.storeId = p.store_id.c_str();
        d.installing = false;
        d.index = 0;
        d.count = 1;
        d.ageRestricted = false;
        d.titleId = p.title_id.c_str();
        cb(context, &d);
        return S_OK;
    }
    virtual HRESULT RegisterPackageInstalled(XTaskQueueHandle, void*, XPackageInstalledCallback* cb, XTaskQueueRegistrationToken* token) {
        if (!cb || !token) return E_INVALIDARG;
        token->token = g_next_token++;
        ++g_tokens;
        return S_OK;
    }
    virtual HRESULT GetPackageKind(const char* id, XPackageKind* kind) {
        if (!kind) return E_INVALIDARG;
        if (!is_ours(id)) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        *kind = XPackageKind::Game;
        return S_OK;
    }
};

Packages g_packages;
constexpr GUID kProvider = {0xaf406016, 0xe850, 0x4aa8, {0xa8, 0x8d, 0x2f, 0x3d, 0xcb, 0x9d, 0xac, 0x7e}};
constexpr GUID kPackages = {0x0b9d556e, 0xab70, 0x43f4, {0xba, 0xa0, 0x99, 0x99, 0xac, 0x4c, 0xb0, 0x40}};

}  // namespace

void* package_interface(const GUID& provider, const GUID& iid, bool* family) {
    *family = !memcmp(&provider, &kProvider, sizeof(GUID));
    return *family && !memcmp(&iid, &kPackages, sizeof(GUID)) ? &g_packages : nullptr;
}

const char* package_identifier() { return package().identifier.c_str(); }
const char* package_store_id() { return package().store_id.c_str(); }
const char* package_display_name() { return package().display_name.c_str(); }

long package_handles_open() { return g_monitors.load() + g_tokens.load(); }

}  // namespace rt
