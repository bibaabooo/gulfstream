// Users: ours. One local offline user, signed in from the start, no UI ever.
//
// The host's runtime answers user calls against the PC's Xbox account and, for XUserAddAsync without a known default
// user, shows its own sign-in window on the user's screen and takes the focus. A test layer must never do that, and a
// console title expects a user that is simply there. So every interface of the user family (provider 01acd177...,
// and the device-association one, provider 7d824997...) is ours:
//   - one user: XUID stable (GULFSTREAM_USER_ID, else derived from the gamertag), local id 1, gamertag GULFSTREAM_GAMERTAG
//     (default "Player"), adult, not a guest, signed in; the same user for every XUserAddAsync option;
//   - privileges: the local ones granted, the online ones (multiplayer, sessions, parties, chat, cross-play, clubs,
//     cloud sessions, broadcast, sharing, friends, user content) "not allowed, restricted", which is how a console
//     with an offline account answers; ResolvePrivilegeWithUi completes at once without UI and changes nothing;
//   - tokens (XUserGetTokenAndSignature*, MSA): "network unreachable"; nothing here talks to a service;
//   - every *WithUi call completes at once, without UI, with the documented result for "nothing to resolve";
//   - change events: registrations are kept and counted; with one user that never changes none is ever raised.
// Handles are references to the one user object: XUserAddResult, Duplicate and the Find calls give one more, Close
// takes one back; the open count is printed at exit and goes back to 0 when the title closed what it got.
// XCL (read-only reference) answers these calls from a fixed table per method; here the slots are the SDK's own and
// the async results go through the host's XAsync, so the title's queues and callbacks behave as with the host.
#include "rt.h"
#include "xl.h"
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <XUser.h>
#include <XGameErr.h>

namespace rt {

struct User {
    uint32_t magic = 0x52455355;  // 'USER'
    std::atomic<long> refs{0};
};

namespace {

User g_user;
std::atomic<long> g_registrations{0};
std::atomic<uint64_t> g_next_token{0x1000};

struct Identity {
    uint64_t xuid = 0;
    std::string gamertag;  // UTF-8, at most 96 bytes (modern); classic is its first 15 bytes
    std::string classic;
};

const Identity& identity() {
    static Identity id = [] {
        Identity i;
        wchar_t text[128] = L"";
        if (!GetEnvironmentVariableW(L"GULFSTREAM_GAMERTAG", text, 128) || !text[0]) lstrcpyW(text, L"Player");
        char utf8[400] = {};
        WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, sizeof utf8 - 1, nullptr, nullptr);
        i.gamertag = utf8;
        auto cut = [](std::string s, size_t max) {  // at most max bytes, never inside a UTF-8 sequence
            if (s.size() <= max) return s;
            size_t n = max;
            while (n && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
            return s.substr(0, n);
        };
        i.gamertag = cut(i.gamertag, XUserGamertagComponentModernMaxBytes - 1);
        i.classic = cut(i.gamertag, XUserGamertagComponentClassicMaxBytes - 1);
        wchar_t id_text[32];
        if (GetEnvironmentVariableW(L"GULFSTREAM_USER_ID", id_text, 32)) i.xuid = wcstoull(id_text, nullptr, 0);
        if (!i.xuid) {
            // FNV-1a of the gamertag, in the range real XUIDs use (0x0009...): the same name gives the same id on every run.
            uint64_t h = 0xcbf29ce484222325ull;
            for (unsigned char c : i.gamertag) h = (h ^ c) * 0x100000001b3ull;
            i.xuid = 0x0009000000000000ull | (h & 0x0000FFFFFFFFFFFFull);
        }
        xl::log("runtime: user (ours): gamertag '%s', XUID %llu, local id 1, signed in, offline", i.gamertag.c_str(), i.xuid);
        return i;
    }();
    return id;
}

constexpr XUserLocalId kLocalId = {1};

XUserHandle new_handle() {
    ++g_user.refs;
    return reinterpret_cast<XUserHandle>(&g_user);
}

std::atomic<long> g_bad_handles{0};
bool check(XUserHandle h, const char* call) {
    if (is_our_user(h)) return true;
    if (++g_bad_handles <= 8) xl::log("runtime: %s with a handle that is not our user's (%p)", call, static_cast<void*>(h));
    return false;
}

HRESULT unknown_slot(const char* iface, unsigned slot) {
    static std::atomic<long> said{0};
    if (++said <= 32) xl::log("TODO runtime: user interface %s slot %u is not known (no SDK function in it): E_NOTIMPL", iface, slot);
    return E_NOTIMPL;
}

// Once per call kind: the log names what the title asked of the user (and the answer), the counters how often.
enum Call { kAdd, kAddResult, kGetId, kGetLocalId, kGamertag, kState, kAgeGroup, kPrivilege, kToken, kResolve, kPicture,
            kRegister, kDeferral, kFind, kOther, kCalls };
std::atomic<long> g_calls[kCalls];
const char* const kCallNames[kCalls] = {"AddAsync", "AddResult", "GetId", "GetLocalId", "GetGamertag", "GetState", "GetAgeGroup",
                                        "CheckPrivilege", "token", "WithUi", "picture", "events", "SignOutDeferral", "Find", "other"};
bool first(Call c) { return g_calls[c]++ == 0; }

bool online_privilege(XUserPrivilege p) {
    switch (p) {
    case XUserPrivilege::ManageProfilePrivacy:
    case XUserPrivilege::GameDvr:          // the console's local capture
    case XUserPrivilege::CloudSavedGames:  // saves are local files here, and a title that is denied this may not save at all
        return false;
    default:
        return true;  // multiplayer, sessions, parties, communications, cross-play, clubs, cloud compute, broadcast, sharing...
    }
}

// --- the result of XUserAddAsync: a new reference, given when the title takes the result ---------------------------
struct AddWork final : Work {
    HRESULT run(size_t* size) override {
        *size = sizeof(XUserHandle);
        return S_OK;
    }
    void result(void* buffer, size_t size) override {
        if (buffer && size >= sizeof(XUserHandle)) {
            XUserHandle h = new_handle();
            memcpy(buffer, &h, sizeof h);
        }
    }
};

// A gamer picture: a plain grey square, a valid PNG of the requested size (stored deflate blocks, no compression).
std::vector<uint8_t> grey_png(uint32_t side) {
    static uint32_t table[256] = {};
    if (!table[1]) {
        for (uint32_t n = 0; n < 256; n++) {
            uint32_t c = n;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[n] = c;
        }
    }
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    auto be32 = [](std::vector<uint8_t>& v, uint32_t x) { for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s)); };
    auto chunk = [&](const char* type, const std::vector<uint8_t>& body) {
        be32(png, uint32_t(body.size()));
        size_t start = png.size();
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), body.begin(), body.end());
        uint32_t c = 0xFFFFFFFFu;
        for (size_t i = start; i < png.size(); i++) c = table[(c ^ png[i]) & 0xFF] ^ (c >> 8);
        be32(png, c ^ 0xFFFFFFFFu);
    };
    std::vector<uint8_t> ihdr;
    be32(ihdr, side);
    be32(ihdr, side);
    ihdr.insert(ihdr.end(), {8, 0, 0, 0, 0});  // 8-bit greyscale
    chunk("IHDR", ihdr);
    std::vector<uint8_t> raw;
    raw.reserve(size_t(side + 1) * side);
    for (uint32_t y = 0; y < side; y++) {
        raw.push_back(0);  // filter: none
        raw.insert(raw.end(), side, uint8_t(0x80));
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    for (size_t at = 0; at < raw.size();) {
        size_t n = raw.size() - at < 65535 ? raw.size() - at : 65535;
        z.push_back(at + n == raw.size() ? 1 : 0);
        z.push_back(uint8_t(n));
        z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n));
        z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + at, raw.begin() + at + n);
        at += n;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t x : raw) {
        a = (a + x) % 65521;
        b = (b + a) % 65521;
    }
    be32(z, (b << 16) | a);
    chunk("IDAT", z);
    chunk("IEND", {});
    return png;
}

// Identities of our async calls (XAsyncGetResult checks that a result is taken by the function that started it).
char kIdAdd, kIdAddById, kIdPicture, kIdPrivilegeUi, kIdToken, kIdToken16, kIdIssueUi, kIdIssueUi16, kIdMsa, kIdSignOut, kIdController;

HRESULT register_token(XTaskQueueRegistrationToken* token, const char* what) {
    if (!token) return E_INVALIDARG;
    token->token = g_next_token++;
    long n = ++g_registrations;
    if (first(kRegister)) xl::log("runtime: user (ours): %s registered (never raised: one user that does not change)", what);
    (void)n;
    return S_OK;
}

bool unregister_token(XTaskQueueRegistrationToken token) {
    if (!token.token) return false;
    if (g_registrations > 0) --g_registrations;
    return true;
}

// --- the user interface: slots 3..49 of 01acd177... and of its extensions (eb9bf948, 079415e3, 26f3c674, 5131d685) --
class Users {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    // 3
    virtual HRESULT DuplicateHandle(XUserHandle h, XUserHandle* out) {
        if (!out) return E_INVALIDARG;
        if (!check(h, "XUserDuplicateHandle")) return E_INVALIDARG;
        *out = new_handle();
        return S_OK;
    }
    virtual void CloseHandle(XUserHandle h) {
        if (!check(h, "XUserCloseHandle")) return;
        long left = --g_user.refs;
        if (left < 0) {
            g_user.refs = 0;
            xl::log("runtime: XUserCloseHandle: more handles closed than given");
        }
    }
    virtual int32_t Compare(XUserHandle a, XUserHandle b) {
        // Both ours or both null: the same user. Otherwise ordered by address, as an opaque comparison may be.
        if (a == b || (is_our_user(a) && is_our_user(b))) return 0;
        return reinterpret_cast<uintptr_t>(a) < reinterpret_cast<uintptr_t>(b) ? -1 : 1;
    }
    virtual HRESULT GetMaxUsers(uint32_t* n) {
        if (!n) return E_INVALIDARG;
        *n = 1;
        return S_OK;
    }
    // 7
    virtual HRESULT AddAsync(XUserAddOptions options, XAsyncBlock* async) {
        identity();
        if (first(kAdd)) xl::log("runtime: XUserAddAsync(options %#x) -> our user, at once, no UI", unsigned(options));
        return async_now(async, &kIdAdd, "XUserAddAsync", new AddWork);
    }
    virtual HRESULT AddResult(XAsyncBlock* async, XUserHandle* out) {
        if (!out) return E_INVALIDARG;
        *out = nullptr;
        HRESULT hr = async_get_result(async, &kIdAdd, sizeof *out, out, nullptr);
        if (first(kAddResult)) xl::log("runtime: XUserAddResult -> %#lx, handle %p", hr, static_cast<void*>(*out));
        return hr;
    }
    virtual HRESULT GetLocalId(XUserHandle h, XUserLocalId* id) {
        if (!id || !check(h, "XUserGetLocalId")) return E_INVALIDARG;
        first(kGetLocalId);
        *id = kLocalId;
        return S_OK;
    }
    virtual HRESULT FindUserByLocalId(XUserLocalId id, XUserHandle* out) {
        if (!out) return E_INVALIDARG;
        first(kFind);
        if (id.value != kLocalId.value) return E_GAMEUSER_USER_NOT_FOUND;
        *out = new_handle();
        return S_OK;
    }
    // 11
    virtual HRESULT GetId(XUserHandle h, uint64_t* id) {
        if (!id || !check(h, "XUserGetId")) return E_INVALIDARG;
        if (first(kGetId)) xl::log("runtime: XUserGetId -> %llu", identity().xuid);
        *id = identity().xuid;
        return S_OK;
    }
    virtual HRESULT FindUserById(uint64_t id, XUserHandle* out) {
        if (!out) return E_INVALIDARG;
        first(kFind);
        if (id != identity().xuid) return E_GAMEUSER_USER_NOT_FOUND;
        *out = new_handle();
        return S_OK;
    }
    virtual HRESULT GetIsGuest(XUserHandle h, bool* guest) {
        if (!guest || !check(h, "XUserGetIsGuest")) return E_INVALIDARG;
        *guest = false;
        return S_OK;
    }
    virtual HRESULT GetState(XUserHandle h, XUserState* state) {
        if (!state || !check(h, "XUserGetState")) return E_INVALIDARG;
        first(kState);
        *state = XUserState::SignedIn;
        return S_OK;
    }
    // 15: no function of the SDK's runtime library uses it (an older gamertag call, by its place)
    virtual HRESULT Slot15() { return unknown_slot("01acd177", 15); }
    virtual HRESULT GetGamerPictureAsync(XUserHandle h, XUserGamerPictureSize size, XAsyncBlock* async) {
        if (!check(h, "XUserGetGamerPictureAsync")) return E_INVALIDARG;
        static const uint32_t sides[4] = {64, 208, 424, 1080};
        uint32_t side = unsigned(size) < 4 ? sides[unsigned(size)] : 64;
        if (first(kPicture)) xl::log("runtime: XUserGetGamerPictureAsync(%u px) -> a grey square (no picture offline)", side);
        std::vector<uint8_t> png = grey_png(side);
        return async_done(async, &kIdPicture, "XUserGetGamerPictureAsync", S_OK, png.data(), png.size());
    }
    virtual HRESULT GetGamerPictureResultSize(XAsyncBlock* async, size_t* size) {
        return result_size(async, size);
    }
    virtual HRESULT GetGamerPictureResult(XAsyncBlock* async, size_t size, void* buffer, size_t* used) {
        return async_get_result(async, &kIdPicture, size, buffer, used);
    }
    virtual HRESULT GetAgeGroup(XUserHandle h, XUserAgeGroup* group) {
        if (!group || !check(h, "XUserGetAgeGroup")) return E_INVALIDARG;
        first(kAgeGroup);
        *group = XUserAgeGroup::Adult;
        return S_OK;
    }
    // 20
    virtual HRESULT CheckPrivilege(XUserHandle h, XUserPrivilegeOptions, XUserPrivilege privilege, bool* has, XUserPrivilegeDenyReason* reason) {
        if (!has) return E_INVALIDARG;
        if (h && !check(h, "XUserCheckPrivilege")) return E_INVALIDARG;
        bool online = online_privilege(privilege);
        *has = !online;
        if (reason) *reason = online ? XUserPrivilegeDenyReason::Restricted : XUserPrivilegeDenyReason::None;
        static std::atomic<uint32_t> said[8];  // once per privilege value (0..255)
        uint32_t v = uint32_t(privilege) & 255, bit = 1u << (v & 31);
        if (!(said[v >> 5].fetch_or(bit) & bit))
            xl::log("runtime: XUserCheckPrivilege(%u) -> %s", unsigned(privilege), online ? "not allowed (online, offline user)" : "granted");
        first(kPrivilege);
        return S_OK;
    }
    virtual HRESULT ResolvePrivilegeWithUiAsync(XUserHandle h, XUserPrivilegeOptions, XUserPrivilege privilege, XAsyncBlock* async) {
        if (h && !check(h, "XUserResolvePrivilegeWithUiAsync")) return E_INVALIDARG;
        if (first(kResolve)) xl::log("runtime: XUser...WithUiAsync (privilege %u): completed at once, no UI", unsigned(privilege));
        return async_done(async, &kIdPrivilegeUi, "XUserResolvePrivilegeWithUiAsync", S_OK, nullptr, 0);
    }
    virtual HRESULT ResolvePrivilegeWithUiResult(XAsyncBlock* async) { return async_get_result(async, &kIdPrivilegeUi, 0, nullptr, nullptr); }
    // 23
    virtual HRESULT GetTokenAndSignatureAsync(XUserHandle h, XUserGetTokenAndSignatureOptions, const char* method, const char* url, size_t,
                                              const XUserGetTokenAndSignatureHttpHeader*, size_t, const void*, XAsyncBlock* async) {
        if (h && !check(h, "XUserGetTokenAndSignatureAsync")) return E_INVALIDARG;
        if (first(kToken)) xl::log("runtime: XUserGetTokenAndSignatureAsync(%s %s) -> network unreachable (offline)", method ? method : "", url ? url : "");
        return async_done(async, &kIdToken, "XUserGetTokenAndSignatureAsync", HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE), nullptr, 0);
    }
    virtual HRESULT GetTokenAndSignatureResultSize(XAsyncBlock* async, size_t* size) { return result_size(async, size); }
    virtual HRESULT GetTokenAndSignatureResult(XAsyncBlock* async, size_t size, void* buffer, XUserGetTokenAndSignatureData** data, size_t* used) {
        if (data) *data = nullptr;
        return async_get_result(async, &kIdToken, size, buffer, used);
    }
    virtual HRESULT GetTokenAndSignatureUtf16Async(XUserHandle h, XUserGetTokenAndSignatureOptions, const wchar_t*, const wchar_t* url, size_t,
                                                   const XUserGetTokenAndSignatureUtf16HttpHeader*, size_t, const void*, XAsyncBlock* async) {
        if (h && !check(h, "XUserGetTokenAndSignatureUtf16Async")) return E_INVALIDARG;
        if (first(kToken)) xl::log("runtime: XUserGetTokenAndSignatureUtf16Async(%ls) -> network unreachable (offline)", url ? url : L"");
        return async_done(async, &kIdToken16, "XUserGetTokenAndSignatureUtf16Async", HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE), nullptr, 0);
    }
    virtual HRESULT GetTokenAndSignatureUtf16ResultSize(XAsyncBlock* async, size_t* size) { return result_size(async, size); }
    virtual HRESULT GetTokenAndSignatureUtf16Result(XAsyncBlock* async, size_t size, void* buffer, XUserGetTokenAndSignatureUtf16Data** data,
                                                    size_t* used) {
        if (data) *data = nullptr;
        return async_get_result(async, &kIdToken16, size, buffer, used);
    }
    // 29
    virtual HRESULT ResolveIssueWithUiAsync(XUserHandle h, const char*, XAsyncBlock* async) {
        if (h && !check(h, "XUserResolveIssueWithUiAsync")) return E_INVALIDARG;
        if (first(kResolve)) xl::log("runtime: XUserResolveIssueWithUiAsync: completed at once, no UI (no issue offline)");
        return async_done(async, &kIdIssueUi, "XUserResolveIssueWithUiAsync", S_OK, nullptr, 0);
    }
    virtual HRESULT ResolveIssueWithUiResult(XAsyncBlock* async) { return async_get_result(async, &kIdIssueUi, 0, nullptr, nullptr); }
    virtual HRESULT ResolveIssueWithUiUtf16Async(XUserHandle h, const wchar_t*, XAsyncBlock* async) {
        if (h && !check(h, "XUserResolveIssueWithUiUtf16Async")) return E_INVALIDARG;
        if (first(kResolve)) xl::log("runtime: XUserResolveIssueWithUiUtf16Async: completed at once, no UI (no issue offline)");
        return async_done(async, &kIdIssueUi16, "XUserResolveIssueWithUiUtf16Async", S_OK, nullptr, 0);
    }
    virtual HRESULT ResolveIssueWithUiUtf16Result(XAsyncBlock* async) { return async_get_result(async, &kIdIssueUi16, 0, nullptr, nullptr); }
    // 33
    virtual HRESULT RegisterForChangeEvent(XTaskQueueHandle, void*, XUserChangeEventCallback* callback, XTaskQueueRegistrationToken* token) {
        if (!callback) return E_INVALIDARG;
        return register_token(token, "XUserRegisterForChangeEvent");
    }
    virtual bool UnregisterForChangeEvent(XTaskQueueRegistrationToken token, bool) { return unregister_token(token); }
    virtual HRESULT GetSignOutDeferral(XUserSignOutDeferralHandle* deferral) {
        // Documented: a deferral exists only while a user is signing out; ours never signs out.
        if (deferral) *deferral = nullptr;
        if (first(kDeferral)) xl::log("runtime: XUserGetSignOutDeferral -> E_GAMEUSER_DEFERRAL_NOT_AVAILABLE (no sign-out in progress)");
        return E_GAMEUSER_DEFERRAL_NOT_AVAILABLE;
    }
    virtual void CloseSignOutDeferralHandle(XUserSignOutDeferralHandle) {}
    // 37 (extension eb9bf948)
    virtual HRESULT AddByIdWithUiAsync(uint64_t id, XAsyncBlock* async) {
        if (first(kResolve)) xl::log("runtime: XUserAddByIdWithUiAsync(%llu): at once, no UI", id);
        if (id != identity().xuid) return async_done(async, &kIdAddById, "XUserAddByIdWithUiAsync", E_GAMEUSER_USER_NOT_FOUND, nullptr, 0);
        return async_now(async, &kIdAddById, "XUserAddByIdWithUiAsync", new AddWork);
    }
    virtual HRESULT AddByIdWithUiResult(XAsyncBlock* async, XUserHandle* out) {
        if (!out) return E_INVALIDARG;
        *out = nullptr;
        return async_get_result(async, &kIdAddById, sizeof *out, out, nullptr);
    }
    // 39..41 (extension 079415e3): by their place the MSA token calls (XUserGetMsaTokenSilently*), not in the SDK's library
    virtual HRESULT Slot39() { return unknown_slot("079415e3", 39); }
    virtual HRESULT Slot40() { return unknown_slot("079415e3", 40); }
    virtual HRESULT Slot41() { return unknown_slot("079415e3", 41); }
    virtual bool IsStoreUser(XUserHandle h) { return is_our_user(h); }
    // 43 (extension 26f3c674): the PC's remote-connect and "sign in on another device" prompts; never raised here
    virtual HRESULT PlatformRemoteConnectSetEventHandlers(XTaskQueueHandle, XUserPlatformRemoteConnectEventHandlers*) { return S_OK; }
    virtual HRESULT PlatformRemoteConnectCancelPrompt(XUserPlatformOperation) { return S_OK; }
    virtual HRESULT PlatformSpopPromptSetEventHandlers(XTaskQueueHandle, XUserPlatformSpopPromptEventHandler*, void*) { return S_OK; }
    virtual HRESULT PlatformSpopPromptComplete(XUserPlatformOperation, XUserPlatformSpopOperationResult) { return S_OK; }
    // 47 (extension 5131d685)
    virtual bool IsSignOutPresent() { return false; }
    virtual HRESULT SignOutAsync(XUserHandle h, XAsyncBlock*) {
        xl::log("runtime: XUserSignOutAsync(%p): not offered (XUserIsSignOutPresent is false): E_NOTIMPL", static_cast<void*>(h));
        return E_NOTIMPL;
    }
    virtual HRESULT SignOutResult(XAsyncBlock* async) { return async_get_result(async, &kIdSignOut, 0, nullptr, nullptr); }

private:
    static HRESULT result_size(XAsyncBlock* async, size_t* size) {
        if (!size) return E_INVALIDARG;
        return async_get_result_size(async, size);
    }
};

// cef4fac0...: XUserGetGamertag (slot 3).
class Gamertags {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    virtual HRESULT GetGamertag(XUserHandle h, XUserGamertagComponent component, size_t size, char* out, size_t* used) {
        if (!check(h, "XUserGetGamertag")) return E_INVALIDARG;
        const Identity& id = identity();
        const std::string& tag = component == XUserGamertagComponent::Classic ? id.classic
                                 : component == XUserGamertagComponent::ModernSuffix ? empty_
                                                                                     : id.gamertag;
        if (first(kGamertag)) xl::log("runtime: XUserGetGamertag(component %u) -> '%s'", unsigned(component), tag.c_str());
        if (used) *used = tag.size() + 1;
        if (!out || size < tag.size() + 1) return E_NOT_SUFFICIENT_BUFFER;
        memcpy(out, tag.c_str(), tag.size() + 1);
        return S_OK;
    }

private:
    std::string empty_;
};

// 0cc6a956... (provider 7d824997): users and input devices.
class Devices {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    // 3: every device belongs to our one user (a console with one signed-in user pairs every pad with it)
    virtual HRESULT FindForDevice(const APP_LOCAL_DEVICE_ID* device, XUserHandle* out) {
        if (!device || !out) return E_INVALIDARG;
        first(kFind);
        *out = new_handle();
        return S_OK;
    }
    virtual HRESULT RegisterForDeviceAssociationChanged(XTaskQueueHandle, void*, XUserDeviceAssociationChangedCallback* callback,
                                                        XTaskQueueRegistrationToken* token) {
        if (!callback) return E_INVALIDARG;
        // TODO: the documented replay of current associations needs the input devices' ids (GameInput is the host's);
        // without it the title learns a pad's user through XUserFindForDevice, which answers every device.
        return register_token(token, "XUserRegisterForDeviceAssociationChanged");
    }
    virtual bool UnregisterForDeviceAssociationChanged(XTaskQueueRegistrationToken token, bool) { return unregister_token(token); }
    virtual HRESULT GetDefaultAudioEndpointUtf16(XUserLocalId, XUserDefaultAudioEndpointKind, size_t count, wchar_t* out, size_t* used) {
        // No headset of the user: an empty id (the title then uses the default device, which is the host's).
        if (used) *used = 1;
        if (!out || count < 1) return E_NOT_SUFFICIENT_BUFFER;
        out[0] = 0;
        return S_OK;
    }
    virtual HRESULT RegisterForDefaultAudioEndpointUtf16Changed(XTaskQueueHandle, void*, XUserDefaultAudioEndpointUtf16ChangedCallback* callback,
                                                                XTaskQueueRegistrationToken* token) {
        if (!callback) return E_INVALIDARG;
        return register_token(token, "XUserRegisterForDefaultAudioEndpointUtf16Changed");
    }
    virtual bool UnregisterForDefaultAudioEndpointUtf16Changed(XTaskQueueRegistrationToken token, bool) { return unregister_token(token); }
    virtual HRESULT FindControllerForUserWithUiAsync(XUserHandle h, XAsyncBlock* async) {
        if (!check(h, "XUserFindControllerForUserWithUiAsync")) return E_INVALIDARG;
        if (first(kResolve)) xl::log("runtime: XUserFindControllerForUserWithUiAsync: no UI; completed as cancelled (E_ABORT)");
        return async_done(async, &kIdController, "XUserFindControllerForUserWithUiAsync", E_ABORT, nullptr, 0);
    }
    virtual HRESULT FindControllerForUserWithUiResult(XAsyncBlock* async, APP_LOCAL_DEVICE_ID* device) {
        if (device) memset(device, 0, sizeof *device);
        return async_get_result(async, &kIdController, 0, nullptr, nullptr);
    }
};

Users g_users;
Gamertags g_gamertags;
Devices g_devices;

constexpr GUID kUserProvider = {0x01acd177, 0x91f9, 0x4763, {0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0}};
constexpr GUID kDeviceProvider = {0x7d824997, 0x10dc, 0x45ab, {0x86, 0xb7, 0x27, 0x37, 0x76, 0x7c, 0x0b, 0xf1}};
constexpr GUID kUserExtensions[] = {
    {0x01acd177, 0x91f9, 0x4763, {0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0}},  // slots 3..36
    {0xeb9bf948, 0x18dc, 0x4d82, {0xbb, 0xcc, 0x40, 0xe0, 0xa8, 0x09, 0xc4, 0xc0}},  // ..38 add by id
    {0x079415e3, 0x6727, 0x437f, {0x8e, 0x9d, 0x8f, 0x8f, 0x9b, 0x24, 0x39, 0xf7}},  // ..42 store user
    {0x26f3c674, 0xa2fe, 0x44fa, {0xb6, 0xc4, 0xa3, 0x23, 0xbc, 0x94, 0xff, 0x53}},  // ..46 platform prompts
    {0x5131d685, 0x4394, 0x4ee6, {0x8c, 0x18, 0xbf, 0xb5, 0xd4, 0xae, 0xf1, 0xff}},  // ..49 sign-out
};
constexpr GUID kGamertagIid = {0xcef4fac0, 0x7676, 0x4a94, {0xa1, 0x19, 0x4c, 0x43, 0xf9, 0xeb, 0x5b, 0x74}};
constexpr GUID kDevices = {0x0cc6a956, 0xe7e1, 0x4fdf, {0x93, 0x41, 0x9d, 0x5d, 0xa6, 0x49, 0xeb, 0xc8}};

bool same(const GUID& a, const GUID& b) { return !memcmp(&a, &b, sizeof(GUID)); }

}  // namespace

bool is_our_user(const void* handle) { return handle == &g_user; }
uint64_t user_xuid() { return identity().xuid; }
const char* user_gamertag() { return identity().gamertag.c_str(); }
long user_handles_open() { return g_user.refs.load(); }
long user_registrations_open() { return g_registrations.load(); }

void* user_interface(const GUID& provider, const GUID& iid, bool* family) {
    *family = false;
    if (same(provider, kUserProvider)) {
        *family = true;
        for (const GUID& g : kUserExtensions)
            if (same(iid, g)) return &g_users;
        if (same(iid, kGamertagIid)) return &g_gamertags;
        return nullptr;
    }
    if (same(provider, kDeviceProvider)) {
        *family = true;
        return same(iid, kDevices) ? &g_devices : nullptr;
    }
    return nullptr;
}

void user_summary() {
    char line[600];
    int at = sprintf_s(line, "runtime: users (ours): %ld handles open, %ld registrations open, %ld foreign handles", g_user.refs.load(),
                       g_registrations.load(), g_bad_handles.load());
    for (int c = 0; c < kCalls; c++)
        if (long n = g_calls[c].load()) at += sprintf_s(line + at, sizeof line - at, ", %s x%ld", kCallNames[c], n);
    xl::log("%s", line);
}

}  // namespace rt
