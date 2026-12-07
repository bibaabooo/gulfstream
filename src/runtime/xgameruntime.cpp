// xgameruntime.dll, ours, in front of the host's.
//
// The runtime library linked into the title looks for `xgameruntime.dll` beside the executable before it takes the
// installed one, and talks to it through seven exports; every runtime function (XUser..., XPackage..., XStore...)
// is "ask QueryApiImpl for an interface, call one method, release". So this module is the place where it is
// decided, per interface, who answers the title:
//   - the host's own runtime (the PC GDK's, part of Windows' Gaming Services): the default; no code of ours in the
//     path except the hand-over of the interface pointer;
//   - an object of ours, where the host's answer is wrong for a console title (see `ours` below and README.md).
// With GULFSTREAM_RT_TRACE=1 the host's interfaces are handed out behind a counting proxy: the log then names every
// method the title calls for the first time (interface, slot) and, at the end, how often.
#include "xl.h"
#include "xlrt.h"
#include "rt.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <XPersistentLocalStorage.h>

namespace {

using QueryFn = HRESULT (*)(const GUID&, const GUID&, void**);
using Init2Fn = HRESULT (*)(uint64_t, uint64_t);
using Init3Fn = HRESULT (*)(uint64_t, uint64_t, uint64_t);
using Init4Fn = HRESULT (*)(uint64_t, uint64_t, uint64_t, void*);
using ReportFn = void (*)(HRESULT, const char*);
using VoidFn = void (*)();

struct Host {
    HMODULE module = nullptr;
    QueryFn query = nullptr;
    Init2Fn init = nullptr;
    Init3Fn init_ex = nullptr;
    Init4Fn init_ex2 = nullptr;
    ReportFn report = nullptr;
    VoidFn uninit = nullptr;
    HRESULT (*can_unload)() = nullptr;
};

Host& host() {
    static Host h = [] {
        Host h;
        wchar_t path[MAX_PATH];
        GetSystemDirectoryW(path, MAX_PATH);
        lstrcatW(path, L"\\xgameruntime.dll");
        h.module = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!h.module) {
            xl::log("runtime: the host has no game runtime at '%ls' (error %lu): every interface must be ours", path, GetLastError());
            return h;
        }
        h.query = reinterpret_cast<QueryFn>(GetProcAddress(h.module, "QueryApiImpl"));
        h.init = reinterpret_cast<Init2Fn>(GetProcAddress(h.module, "InitializeApiImpl"));
        h.init_ex = reinterpret_cast<Init3Fn>(GetProcAddress(h.module, "InitializeApiImplEx"));
        h.init_ex2 = reinterpret_cast<Init4Fn>(GetProcAddress(h.module, "InitializeApiImplEx2"));
        h.report = reinterpret_cast<ReportFn>(GetProcAddress(h.module, "XErrorReport"));
        h.uninit = reinterpret_cast<VoidFn>(GetProcAddress(h.module, "UninitializeApiImpl"));
        h.can_unload = reinterpret_cast<HRESULT (*)()>(GetProcAddress(h.module, "DllCanUnloadNow"));
        xl::log("runtime: ours in front of the host's '%ls'", path);
        return h;
    }();
    return h;
}

// Seconds since this module was loaded (the title loads it at its start): when a call came, to set it beside
// what else happened on the desktop at that time (winwatch.exe).
double seconds() {
    static LARGE_INTEGER frequency, start = [] {
        LARGE_INTEGER t;
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&t);
        return t;
    }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart - start.QuadPart) / double(frequency.QuadPart);
}

void guid_text(const GUID& g, char* out) {  // 37 bytes
    sprintf_s(out, 37, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1],
              g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
}

// --- interfaces the title has asked for: counters, and the proxies of the trace ------------------------------

constexpr unsigned kSlots = 192;      // more methods than any interface of the runtime has
constexpr unsigned kInterfaces = 64;  // the runtime has about thirty

struct Interface {
    GUID iid;
    std::atomic<long> queries{0}, failures{0};
    std::atomic<long> calls[kSlots];
    std::atomic<void*> real{nullptr};  // the host's object this proxy stands for
    bool ours = false;
};
Interface g_interfaces[kInterfaces];
std::atomic<unsigned> g_interface_count{0};
std::mutex g_interface_mutex;
bool g_trace = false;

Interface* interface_for(const GUID& iid) {
    unsigned n = g_interface_count.load(std::memory_order_acquire);
    for (unsigned i = 0; i < n; i++) {
        if (!memcmp(&g_interfaces[i].iid, &iid, sizeof(GUID))) return &g_interfaces[i];
    }
    std::lock_guard lock(g_interface_mutex);
    n = g_interface_count.load();
    for (unsigned i = 0; i < n; i++) {
        if (!memcmp(&g_interfaces[i].iid, &iid, sizeof(GUID))) return &g_interfaces[i];
    }
    if (n == kInterfaces) return nullptr;
    g_interfaces[n].iid = iid;
    g_interface_count.store(n + 1, std::memory_order_release);
    return &g_interfaces[n];
}

// A proxy is what the title gets instead of the host's object when the trace is on: an object whose every method
// counts the call and goes on into the host's method of the same slot. One per (interface, host object); the host
// hands out one object per interface, so these are a handful, made once and kept.
struct Proxy {
    void** vtable;
    void* real;
    Interface* info;
};
Proxy g_proxies[kInterfaces * 2];
std::atomic<unsigned> g_proxy_count{0};
void** g_thunks = nullptr;  // kSlots entry points, shared by all proxies

// Called by a thunk: counts, says the first call of a method, and gives the host's object back.
void* trace_call(Proxy* p, unsigned slot) {
    if (p->info->calls[slot]++ == 0 && slot > 2) {
        char iid[37];
        guid_text(p->info->iid, iid);
        xl::log("runtime: %.3f s first call of %s slot %u (%s)", seconds(), iid, slot, p->info->ours ? "ours" : "host's");
    }
    return p->real;
}

// The thunks are machine code written once at start (nothing is generated later): save the four argument
// registers (and the float arguments 2..4), call trace_call(this, slot), restore, replace `this` by the host's
// object and jump into the host's method.
void make_thunks() {
    constexpr size_t kEach = 96;
    BYTE* code = static_cast<BYTE*>(VirtualAlloc(nullptr, kEach * kSlots, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    g_thunks = new void*[kSlots];
    for (unsigned slot = 0; slot < kSlots; slot++) {
        BYTE* p = code + kEach * slot;
        g_thunks[slot] = p;
        auto put = [&p](std::initializer_list<BYTE> bytes) { for (BYTE b : bytes) *p++ = b; };
        put({0x51, 0x52, 0x41, 0x50, 0x41, 0x51});                   // push rcx, rdx, r8, r9
        put({0x48, 0x83, 0xEC, 0x48});                               // sub rsp, 48h
        put({0xF2, 0x0F, 0x11, 0x4C, 0x24, 0x20});                   // movsd [rsp+20h], xmm1
        put({0xF2, 0x0F, 0x11, 0x54, 0x24, 0x28});                   // movsd [rsp+28h], xmm2
        put({0xF2, 0x0F, 0x11, 0x5C, 0x24, 0x30});                   // movsd [rsp+30h], xmm3
        put({0xBA});                                                 // mov edx, slot
        memcpy(p, &slot, 4); p += 4;
        put({0x48, 0xB8});                                           // mov rax, trace_call
        void* target = reinterpret_cast<void*>(&trace_call);
        memcpy(p, &target, 8); p += 8;
        put({0xFF, 0xD0});                                           // call rax
        put({0xF2, 0x0F, 0x10, 0x4C, 0x24, 0x20});                   // movsd xmm1, [rsp+20h]
        put({0xF2, 0x0F, 0x10, 0x54, 0x24, 0x28});                   // movsd xmm2, [rsp+28h]
        put({0xF2, 0x0F, 0x10, 0x5C, 0x24, 0x30});                   // movsd xmm3, [rsp+30h]
        put({0x48, 0x83, 0xC4, 0x48});                               // add rsp, 48h
        put({0x41, 0x59, 0x41, 0x58, 0x5A, 0x59});                   // pop r9, r8, rdx, rcx
        put({0x48, 0x89, 0xC1});                                     // mov rcx, rax
        put({0x48, 0x8B, 0x00});                                     // mov rax, [rax]
        put({0xFF, 0xA0});                                           // jmp [rax + slot*8]
        unsigned offset = slot * 8;
        memcpy(p, &offset, 4); p += 4;
    }
    DWORD old;
    VirtualProtect(code, kEach * kSlots, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), code, kEach * kSlots);
}

void* proxy_for(Interface* info, void* real) {
    unsigned n = g_proxy_count.load(std::memory_order_acquire);
    for (unsigned i = 0; i < n; i++) {
        if (g_proxies[i].real == real && g_proxies[i].info == info) return &g_proxies[i];
    }
    std::lock_guard lock(g_interface_mutex);
    n = g_proxy_count.load();
    for (unsigned i = 0; i < n; i++) {
        if (g_proxies[i].real == real && g_proxies[i].info == info) return &g_proxies[i];
    }
    if (n == kInterfaces * 2) return real;  // no room: the host's object itself, uncounted
    g_proxies[n] = {g_thunks, real, info};
    g_proxy_count.store(n + 1, std::memory_order_release);
    return &g_proxies[n];
}

// --- ours: the title's persistent local storage ------------------------------------------------------------------
//
// The host's runtime answers with a folder in the user's profile that belongs to whatever package identity it
// derives for this process. Ours answers with a folder in the layer's data folder: what the title keeps there
// stays where the user expects the layer's data, and survives a change of the launcher or of the host's runtime.
// The size is the one the title's MicrosoftGame.config asks for (2048 MB for this title; GULFSTREAM_PLS_MB changes it).
// Method order as the runtime library calls it: slots 3..8.
class LocalStorage {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    virtual HRESULT GetPathSize(size_t* size) {
        if (!size) return E_INVALIDARG;
        *size = path().size() + 1;
        return S_OK;
    }
    virtual HRESULT GetPath(size_t size, char* out, size_t* used) {
        const std::string& p = path();
        if (!out) return E_INVALIDARG;
        if (size < p.size() + 1) return E_FAIL;  // the console's answer (a PC's runtime says ERROR_INSUFFICIENT_BUFFER)
        memcpy(out, p.c_str(), p.size() + 1);
        if (used) *used = p.size() + 1;
        if (asked_++ == 0) xl::log("runtime: local storage path (ours) is '%s'", p.c_str());
        return S_OK;
    }
    virtual HRESULT GetSpaceInfo(XPersistentLocalStorageSpaceInfo* info) {
        if (!info) return E_INVALIDARG;
        uint64_t used = folder_bytes(wide_);
        info->totalBytes = total_;
        info->usedBytes = used;
        info->totalFreeBytes = used < total_ ? total_ - used : 0;
        info->availableFreeBytes = info->totalFreeBytes;
        ULARGE_INTEGER free_on_disk{};
        if (GetDiskFreeSpaceExW(wide_.c_str(), &free_on_disk, nullptr, nullptr) && free_on_disk.QuadPart < info->availableFreeBytes) {
            info->availableFreeBytes = free_on_disk.QuadPart;
        }
        return S_OK;
    }
    virtual HRESULT PromptUserForSpaceAsync(uint64_t bytes, XAsyncBlock*) {
        xl::log("TODO runtime: XPersistentLocalStoragePromptUserForSpaceAsync(%llu bytes): no prompt here", bytes);
        return E_NOTIMPL;
    }
    virtual HRESULT PromptUserForSpaceResult(XAsyncBlock*) { return E_NOTIMPL; }
    virtual HRESULT MountForPackage(const char* package, XPackageMountHandle* handle) {
        xl::log("TODO runtime: XPersistentLocalStorageMountForPackage('%s')", package ? package : "");
        if (handle) *handle = nullptr;
        return E_NOTIMPL;
    }

private:
    const std::string& path() {
        std::call_once(once_, [this] {
            wide_ = std::wstring(XlrtFolder(1)) + L"\\local-storage";
            for (size_t at = wide_.find(L'\\', 3);; at = wide_.find(L'\\', at + 1)) {
                CreateDirectoryW(wide_.substr(0, at).c_str(), nullptr);
                if (at == std::wstring::npos) break;
            }
            char narrow[1024] = {};
            WideCharToMultiByte(CP_UTF8, 0, wide_.c_str(), -1, narrow, sizeof narrow, nullptr, nullptr);
            // The title gets the folder WITH its closing separator, as the console hands out its storage (the root
            // of a drive of its own, "X:\"): the title appends its own names directly (it asks for
            // "<path>cloudcache", "<path>cloudpers", "<path>settings\settings.xml"); without the separator those
            // landed beside the storage as "local-storagecloudcache" etc., outside what the quota counts.
            narrow_ = std::string(narrow) + "\\";
            wchar_t mb[16];
            if (GetEnvironmentVariableW(L"GULFSTREAM_PLS_MB", mb, 16)) total_ = uint64_t(wcstoul(mb, nullptr, 10)) << 20;
        });
        return narrow_;
    }
    static uint64_t folder_bytes(const std::wstring& folder) {
        uint64_t sum = 0;
        WIN32_FIND_DATAW f;
        HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &f);
        if (find == INVALID_HANDLE_VALUE) return 0;
        do {
            if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L"..")) continue;
            if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) sum += folder_bytes(folder + L"\\" + f.cFileName);
            else sum += (uint64_t(f.nFileSizeHigh) << 32) | f.nFileSizeLow;
        } while (FindNextFileW(find, &f));
        FindClose(find);
        return sum;
    }
    std::once_flag once_;
    std::wstring wide_;
    std::string narrow_;
    uint64_t total_ = uint64_t(2048) << 20;
    std::atomic<long> asked_{0};
};
LocalStorage g_local_storage;
constexpr GUID kLocalStorage = {0x41a4e10c, 0x5a7e, 0x41d9, {0x8c, 0x37, 0x37, 0xbd, 0xe6, 0x2a, 0x07, 0xd6}};

// Interfaces that take our user's handle or would show the host's UI, and that a test layer has no use for: refused
// (E_NOINTERFACE, as the host answers an interface it does not have; the title's runtime library then returns that
// to the title) rather than handed to the host. Everything else of the kind is ours (rt_*.cpp).
struct Refused {
    GUID provider;
    const char* what;
};
constexpr Refused kRefused[] = {
    // XAppCapture: screenshots and clips through the host's Game Bar (its UI, the user's capture folder).
    {{0xa4f1aee2, 0x4bf1, 0x4485, {0xb0, 0x08, 0xa7, 0xc2, 0x6d, 0x52, 0xac, 0x27}}, "XAppCapture (host's capture UI)"},
    // XGameStreaming: cloud streaming; there is no stream and no client here.
    {{0x0a2192aa, 0xb2d5, 0x4d58, {0x83, 0xbe, 0x38, 0x3b, 0x6d, 0x80, 0x79, 0x9e}}, "XGameStreaming (no stream here)"},
};

// Who answers an interface: ours (an object), refused (nullptr, *refused set), or the host's (nullptr).
void* ours(const GUID& provider, const GUID& iid, const char** refused) {
    *refused = nullptr;
    if (!memcmp(&iid, &kLocalStorage, sizeof(GUID))) return &g_local_storage;
    bool family = false;
    if (void* user = rt::user_interface(provider, iid, &family)) return user;
    if (family) {
        *refused = "user interface not known to us";
        return nullptr;
    }
    if (void* system = rt::system_interface(provider, iid, &family)) return system;
    if (family) {
        *refused = "system interface not known to us";
        return nullptr;
    }
    if (void* saves = rt::save_interface(provider, iid, &family)) return saves;
    if (family) {
        *refused = "save interface not known to us (PFXGameSave: cloud saves)";
        return nullptr;
    }
    if (void* offline = rt::offline_interface(provider, iid, &family)) return offline;
    if (family) {
        *refused = "store/UI/event/invite interface not known to us";
        return nullptr;
    }
    if (void* package = rt::package_interface(provider, iid, &family)) return package;
    if (family) {
        *refused = "package interface not known to us";
        return nullptr;
    }
    for (const Refused& r : kRefused)
        if (!memcmp(&provider, &r.provider, sizeof(GUID))) {
            *refused = r.what;
            return nullptr;
        }
    return nullptr;
}

void summary() {
    unsigned n = g_interface_count.load();
    for (unsigned i = 0; i < n; i++) {
        Interface& f = g_interfaces[i];
        char iid[37], line[900];
        guid_text(f.iid, iid);
        int at = sprintf_s(line, "runtime: %s %s: %ld queries (%ld failed)", iid, f.ours ? "ours" : "host's", f.queries.load(),
                           f.failures.load());
        for (unsigned slot = 3; slot < kSlots && at < 840; slot++) {
            long calls = f.calls[slot].load();
            if (calls) at += sprintf_s(line + at, sizeof line - at, ", slot %u x%ld", slot, calls);
        }
        xl::log("%s", line);
    }
    rt::user_summary();
    rt::save_summary();
    rt::offline_summary();
    rt::Counters& c = rt::counters();
    xl::log("runtime: our async operations: %ld started, %ld still held by the host (0 when the title took every result), %ld refused by XAsyncBegin",
            c.async_started.load(), c.async_live.load(), c.async_failed_begin.load());
}

}  // namespace

void* rt::host_interface(const GUID& iid) {
    void* object = nullptr;
    if (!host().query || FAILED(host().query(iid, iid, &object))) return nullptr;
    return object;
}

extern "C" {

__declspec(dllexport) HRESULT QueryApiImpl(const GUID& provider, const GUID& iid, void** out) {
    Interface* info = interface_for(iid);
    bool first = info && info->queries++ == 0;
    HRESULT hr;
    const char* who = "host's";
    const char* refused = nullptr;
    if (void* mine = ours(provider, iid, &refused)) {
        *out = mine;
        hr = S_OK;
        who = "ours";
        if (info) info->ours = true;
        if (g_trace && info) *out = proxy_for(info, mine);
    } else if (refused) {
        *out = nullptr;
        hr = E_NOINTERFACE;
        who = refused;
    } else {
        hr = host().query ? host().query(provider, iid, out) : E_NOINTERFACE;
        if (SUCCEEDED(hr) && g_trace && info && *out) *out = proxy_for(info, *out);
    }
    if (FAILED(hr) && info) ++info->failures;
    if (first || (FAILED(hr) && info && info->failures <= 2)) {
        char a[37], b[37];
        guid_text(provider, a);
        guid_text(iid, b);
        xl::log("runtime: %.3f s QueryApiImpl(provider %s, interface %s) -> %#lx (%s)", seconds(), a, b, hr, who);
    }
    return hr;
}

__declspec(dllexport) HRESULT InitializeApiImpl(uint64_t a, uint64_t b) {
    HRESULT hr = host().init ? host().init(a, b) : E_FAIL;
    xl::log("runtime: InitializeApiImpl(%#llx, %#llx) -> %#lx", a, b, hr);
    return hr;
}

__declspec(dllexport) HRESULT InitializeApiImplEx(uint64_t a, uint64_t b, uint64_t c) {
    HRESULT hr = host().init_ex ? host().init_ex(a, b, c) : E_FAIL;
    xl::log("runtime: InitializeApiImplEx(%#llx, %#llx, %#llx) -> %#lx", a, b, c, hr);
    return hr;
}

__declspec(dllexport) HRESULT InitializeApiImplEx2(uint64_t a, uint64_t b, uint64_t c, void* options) {
    HRESULT hr = host().init_ex2 ? host().init_ex2(a, b, c, options) : E_FAIL;
    xl::log("runtime: InitializeApiImplEx2(%#llx, %#llx, flags %#llx, options %p) -> %#lx", a, b, c, options, hr);
    return hr;
}

__declspec(dllexport) void UninitializeApiImpl() {
    summary();
    if (host().uninit) host().uninit();
}

__declspec(dllexport) void XErrorReport(HRESULT hr, const char* message) {
    static std::atomic<long> said{0};
    if (++said <= 64) xl::log("runtime: the title reports error %#lx: %s", hr, message ? message : "");
    if (host().report) host().report(hr, message);
}

}  // extern "C"

// Declared by the host's headers already (without the export): exported by the linker line below.
#pragma comment(linker, "/EXPORT:DllCanUnloadNow,PRIVATE")
STDAPI DllCanUnloadNow() {
    return S_FALSE;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        wchar_t value[8];
        g_trace = GetEnvironmentVariableW(L"GULFSTREAM_RT_TRACE", value, 8) && value[0] == L'1';
        seconds();
        SYSTEMTIME t;
        GetLocalTime(&t);
        xl::log("runtime: loaded at %02u:%02u:%02u.%03u (the times of this module's lines count from here)", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        if (g_trace) make_thunks();
    } else if (reason == DLL_PROCESS_DETACH) {
        summary();
    }
    return TRUE;
}

// For rt_test.exe: the counters that must be back at zero once the title (or the test) closed what it got.
// [0] user handles open, [1] event registrations open, [2] our async operations still held by the host,
// [3] package monitors and registrations open, [4] save providers, containers and updates open, [5] store contexts,
// queries, licences and offline registrations open.
extern "C" __declspec(dllexport) void XlRuntimeCounters(long* out, unsigned count) {
    long all[6] = {rt::user_handles_open(), rt::user_registrations_open(), rt::counters().async_live.load(), rt::package_handles_open(),
                   rt::save_handles_open(), rt::offline_handles_open()};
    for (unsigned i = 0; i < count && i < 6; i++) out[i] = all[i];
}

// For rt_test.exe: the next save updates stop after the temporary manifest, before the rename (a crash there).
extern "C" __declspec(dllexport) void XlRuntimeTestSaveCrash(bool on) {
    rt::save_test_fail_before_rename(on);
}
