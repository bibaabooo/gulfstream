// Test of the game runtime's pieces that are ours (run\rt_test.exe, built by build.cmd; exit code 0 = all passed).
// Calls our xgameruntime.dll exactly as the title's runtime library does: QueryApiImpl(provider, interface), then a
// method by its slot. The async blocks go through the HOST's XAsync (as in the title), so this also proves that our
// providers complete on the host's machinery. Uses a temporary data folder; nothing of the real folders is touched.
//   1. users: every sign-in option, ids, gamertag, state, privileges, events, async results and identities, handles;
//      packages and system ids;
//   2. saves: containers and blobs created, read (sync and async), replaced, deleted, enumerated; names checked;
//      quota; an update that "crashes" between its temporary manifest and the rename leaves the old save; files;
//   3. at the end every counter is back at zero (handles, registrations, async operations held by the host).
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <XAsync.h>
#include <XTaskQueue.h>
#include <XUser.h>
#include <XGameErr.h>
#include <XPackage.h>
#include <XGameSave.h>
#include <XStore.h>
#include <XGameUI.h>

extern "C" __declspec(dllimport) HRESULT QueryApiImpl(const GUID& provider, const GUID& iid, void** out);
extern "C" __declspec(dllimport) HRESULT InitializeApiImplEx2(uint64_t, uint64_t, uint64_t, void*);
extern "C" __declspec(dllimport) void UninitializeApiImpl();
extern "C" __declspec(dllimport) void XlRuntimeCounters(long* out, unsigned count);
extern "C" __declspec(dllimport) void XlRuntimeTestSaveCrash(bool on);

namespace {

int g_failed = 0, g_checks = 0;
void check(bool ok, const char* what) {
    g_checks++;
    if (!ok) {
        printf("FAIL  %s\n", what);
        g_failed++;
    } else {
        printf("ok    %s\n", what);
    }
}

template <typename R, typename... A>
R call(void* object, unsigned slot, A... args) {
    using Fn = R (*)(void*, A...);
    return reinterpret_cast<Fn>((*static_cast<void***>(object))[slot])(object, args...);
}

constexpr GUID kUser = {0x01acd177, 0x91f9, 0x4763, {0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0}};
constexpr GUID kUserAddById = {0xeb9bf948, 0x18dc, 0x4d82, {0xbb, 0xcc, 0x40, 0xe0, 0xa8, 0x09, 0xc4, 0xc0}};
constexpr GUID kUserStore = {0x079415e3, 0x6727, 0x437f, {0x8e, 0x9d, 0x8f, 0x8f, 0x9b, 0x24, 0x39, 0xf7}};
constexpr GUID kUserSignOut = {0x5131d685, 0x4394, 0x4ee6, {0x8c, 0x18, 0xbf, 0xb5, 0xd4, 0xae, 0xf1, 0xff}};
constexpr GUID kGamertag = {0xcef4fac0, 0x7676, 0x4a94, {0xa1, 0x19, 0x4c, 0x43, 0xf9, 0xeb, 0x5b, 0x74}};
constexpr GUID kDeviceProvider = {0x7d824997, 0x10dc, 0x45ab, {0x86, 0xb7, 0x27, 0x37, 0x76, 0x7c, 0x0b, 0xf1}};
constexpr GUID kDevices = {0x0cc6a956, 0xe7e1, 0x4fdf, {0x93, 0x41, 0x9d, 0x5d, 0xa6, 0x49, 0xeb, 0xc8}};
constexpr GUID kAsync = {0x073b7dcb, 0x1fcf, 0x4030, {0x94, 0xbe, 0xe3, 0xc9, 0xeb, 0x62, 0x34, 0x28}};
constexpr GUID kSomeUserIid = {0x11111111, 0x2222, 0x3333, {0x44, 0x44, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55}};

void* query(const GUID& provider, const GUID& iid) {
    void* p = nullptr;
    return SUCCEEDED(QueryApiImpl(provider, iid, &p)) ? p : nullptr;
}

bool in_module(void* object, HMODULE module) {
    HMODULE owner = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(*static_cast<void**>(object)), &owner);
    return owner == module;
}

void* g_async = nullptr;
HRESULT wait(XAsyncBlock* a) { return call<HRESULT>(g_async, 3, a, true); }  // XAsyncGetStatus(async, wait)

void CALLBACK on_done(XAsyncBlock* a) { SetEvent(static_cast<HANDLE>(a->context)); }

long counter(unsigned i) {
    long c[6] = {};
    XlRuntimeCounters(c, 6);
    return c[i];
}

bool recovered_save_files(const std::wstring& folder) {
    WIN32_FIND_DATAW f;
    HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &f);
    if (find == INVALID_HANDLE_VALUE) {
        printf("      cannot enumerate '%ls' (error %lu)\n", folder.c_str(), GetLastError());
        return false;
    }
    bool manifest = false, blob = false, unexpected = false;
    do {
        const wchar_t* name = f.cFileName;
        if (!wcscmp(name, L".") || !wcscmp(name, L"..")) continue;
        const bool file = !(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
        if (file && !wcscmp(name, L"manifest")) manifest = true;
        else if (file && !wcscmp(name, L"g2.0.blob")) blob = true;
        else {
            printf("      unexpected save entry '%ls\\%ls'\n", folder.c_str(), name);
            unexpected = true;
        }
    } while (FindNextFileW(find, &f));
    const DWORD error = GetLastError();
    FindClose(find);
    if (error != ERROR_NO_MORE_FILES || !manifest || !blob)
        printf("      recovery directory '%ls' (manifest %d, blob %d, enumeration status %lu)\n",
               folder.c_str(), manifest, blob, error);
    return error == ERROR_NO_MORE_FILES && manifest && blob && !unexpected;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const bool save_stress = argc == 2 && wcscmp(argv[1], L"--save-stress") == 0;
    if (argc != 1 && !save_stress) {
        fprintf(stderr, "usage: rt_test [--save-stress]\n");
        return 2;
    }
    wchar_t temp[MAX_PATH];
    const DWORD temp_length = GetTempPathW(MAX_PATH, temp);
    if (!temp_length || temp_length >= MAX_PATH) {
        fprintf(stderr, "rt_test: cannot get a temporary directory path\n");
        return 1;
    }
    // Windows can reuse a PID while an earlier run's files still exist.
    std::wstring root = std::wstring(temp) + L"rt_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
    if (!CreateDirectoryW(root.c_str(), nullptr)) {
        fprintf(stderr, "rt_test: cannot create fresh directory '%ls' (error %lu)\n", root.c_str(), GetLastError());
        return 1;
    }
    SetEnvironmentVariableW(L"GULFSTREAM_DATA", root.c_str());
    // The game folder is read-only through xlrt.dll (which also hooks this program's file calls): one of its own.
    CreateDirectoryW((root + L"\\game").c_str(), nullptr);
    SetEnvironmentVariableW(L"GULFSTREAM_GAME", (root + L"\\game").c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_LOG", (root + L"\\test.log").c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_GAMERTAG", L"T\u00e9ster with a long modern name");  // 31 bytes in UTF-8

    // The title's initialisation (values as the title passes them).
    HRESULT hr = InitializeApiImplEx2(0x633600002712, 0x65f400001edd, 2, nullptr);
    check(SUCCEEDED(hr), "the host's runtime initialises behind ours");
    HMODULE ours = GetModuleHandleW(L"xgameruntime.dll");
    g_async = query(kAsync, kAsync);
    check(g_async && !in_module(g_async, ours), "XAsync is the host's");
    if (!g_async) return 1;

    // --- 1. users ------------------------------------------------------------------------------------------------
    void* users = query(kUser, kUser);
    check(users && in_module(users, ours), "the user interface is ours");
    void* ext[3] = {query(kUser, kUserAddById), query(kUser, kUserStore), query(kUser, kUserSignOut)};
    check(ext[0] == users && ext[1] == users && ext[2] == users, "its extensions (add by id, store user, sign-out) are the same object");
    void* tags = query(kUser, kGamertag);
    check(tags && in_module(tags, ours), "the gamertag interface is ours");
    void* devices = query(kDeviceProvider, kDevices);
    check(devices && in_module(devices, ours), "the device-association interface is ours");
    void* unknown = &unknown;
    check(FAILED(QueryApiImpl(kUser, kSomeUserIid, &unknown)), "an unknown interface of the user family is refused, never the host's");
    if (!users || !tags || !devices) return 1;

    uint32_t max = 0;
    check(call<HRESULT>(users, 6, &max) == S_OK && max == 1, "XUserGetMaxUsers: 1");

    // Every sign-in form gives the same user, at once, without UI.
    XUserHandle handles[6] = {};
    uint64_t ids[6] = {};
    const XUserAddOptions forms[6] = {XUserAddOptions::None, XUserAddOptions::AddDefaultUserSilently, XUserAddOptions::AllowGuests,
                                      XUserAddOptions::AddDefaultUserAllowingUI,
                                      XUserAddOptions::AddDefaultUserSilently | XUserAddOptions::AllowGuests, XUserAddOptions(0x80)};
    bool all_added = true, all_same = true;
    for (int i = 0; i < 6; i++) {
        XAsyncBlock a{};
        all_added = all_added && call<HRESULT>(users, 7, forms[i], &a) == S_OK && wait(&a) == S_OK &&
                    call<HRESULT>(users, 8, &a, &handles[i]) == S_OK && handles[i];
        all_added = all_added && call<HRESULT>(users, 11, handles[i], &ids[i]) == S_OK;
        all_same = all_same && ids[i] == ids[0] && ids[i] && call<int32_t>(users, 5, handles[i], handles[0]) == 0;
    }
    check(all_added, "XUserAddAsync + XUserAddResult: every option (none, silent, guests, default with UI, combined, unknown) adds");
    check(all_same, "... always the same user (XUserGetId, XUserCompare)");
    check(counter(0) == 6, "six handles open");

    // The completion callback runs on the title's queue (here: the process queue's thread pool).
    {
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        XAsyncBlock a{};
        a.context = event;
        a.callback = on_done;
        hr = call<HRESULT>(users, 7, XUserAddOptions::AddDefaultUserSilently, &a);
        bool called = SUCCEEDED(hr) && WaitForSingleObject(event, 30000) == WAIT_OBJECT_0;   // bounded generously: a loaded PC
        XUserHandle h = nullptr;
        check(called && call<HRESULT>(users, 8, &a, &h) == S_OK && h, "the completion callback is called; the result is there inside it");
        if (h) call<void>(users, 4, h);
        CloseHandle(event);
    }
    // Gamer picture: a PNG of the asked size; a result taken by the wrong function is refused (the identity of the call).
    {
        XAsyncBlock a{};
        hr = call<HRESULT>(users, 16, handles[0], XUserGamerPictureSize::Small, &a);
        HRESULT status = wait(&a);
        size_t size = 0;
        HRESULT sized = call<HRESULT>(users, 17, &a, &size);
        std::string png(size, ' ');
        size_t used = 0;
        HRESULT got = call<HRESULT>(users, 18, &a, size, png.data(), &used);
        printf("      picture: status %#lx, size %#lx %zu, result %#lx used %zu\n", status, sized, size, got, used);
        check(SUCCEEDED(hr) && status == S_OK && sized == S_OK && got == S_OK && used == size && size > 100 &&
                  !memcmp(png.data(), "\x89PNG\r\n\x1a\n", 8),
              "XUserGetGamerPicture*: a PNG");
        XAsyncBlock b{};
        hr = call<HRESULT>(users, 16, handles[0], XUserGamerPictureSize::Small, &b);
        wait(&b);
        XUserHandle h = nullptr;
        HRESULT wrong = call<HRESULT>(users, 8, &b, &h);
        check(SUCCEEDED(hr) && FAILED(wrong) && !h, "XUserAddResult on a picture's async block is refused");
        size_t size2 = 0;
        call<HRESULT>(users, 17, &b, &size2);
        std::string png2(size2, ' ');
        got = call<HRESULT>(users, 18, &b, size2, png2.data(), &used);
        printf("      after the refused call: size %zu, result %#lx\n", size2, got);
    }

    uint64_t id = ids[0];
    check((id >> 48) == 0x0009, "the XUID is in the range of real ones");
    XUserLocalId local{};
    check(call<HRESULT>(users, 9, handles[0], &local) == S_OK && local.value == 1, "XUserGetLocalId: 1");
    XUserHandle found = nullptr;
    check(call<HRESULT>(users, 10, local, &found) == S_OK && found && call<int32_t>(users, 5, found, handles[0]) == 0,
          "XUserFindUserByLocalId finds it");
    if (found) call<void>(users, 4, found);
    found = nullptr;
    check(call<HRESULT>(users, 12, id, &found) == S_OK && found, "XUserFindUserById finds it");
    if (found) call<void>(users, 4, found);
    check(call<HRESULT>(users, 12, id + 1, &found) == E_GAMEUSER_USER_NOT_FOUND, "... and no other id");
    check(call<HRESULT>(users, 10, XUserLocalId{7}, &found) == E_GAMEUSER_USER_NOT_FOUND, "... and no other local id");
    XUserHandle dup = nullptr;
    check(call<HRESULT>(users, 3, handles[0], &dup) == S_OK && dup && counter(0) == 7, "XUserDuplicateHandle: one more handle");
    call<void>(users, 4, dup);
    bool guest = true;
    check(call<HRESULT>(users, 13, handles[0], &guest) == S_OK && !guest, "not a guest");
    XUserState state = XUserState::SignedOut;
    check(call<HRESULT>(users, 14, handles[0], &state) == S_OK && state == XUserState::SignedIn, "signed in");
    XUserAgeGroup age = XUserAgeGroup::Unknown;
    check(call<HRESULT>(users, 19, handles[0], &age) == S_OK && age == XUserAgeGroup::Adult, "adult");
    check(call<HRESULT>(users, 11, reinterpret_cast<XUserHandle>(&age), &id) == E_INVALIDARG, "a handle that is not ours is refused");

    // Gamertag: classic is cut to 15 bytes, modern whole, suffix empty; a small buffer is refused with the size.
    char tag[128];
    size_t used = 0;
    hr = call<HRESULT>(tags, 3, handles[0], XUserGamertagComponent::Modern, sizeof tag, tag, &used);
    printf("      gamertag: %#lx '%s' used %zu\n", hr, tag, used);
    check(hr == S_OK && !strcmp(tag, "T\xc3\xa9ster with a long modern name") && used == strlen(tag) + 1, "modern gamertag from GULFSTREAM_GAMERTAG (UTF-8)");
    hr = call<HRESULT>(tags, 3, handles[0], XUserGamertagComponent::Classic, sizeof tag, tag, &used);
    check(hr == S_OK && strlen(tag) <= 15 && !strncmp(tag, "T\xc3\xa9ster with", 12), "classic gamertag: at most 15 bytes");
    hr = call<HRESULT>(tags, 3, handles[0], XUserGamertagComponent::ModernSuffix, sizeof tag, tag, &used);
    check(hr == S_OK && tag[0] == 0 && used == 1, "no suffix");
    hr = call<HRESULT>(tags, 3, handles[0], XUserGamertagComponent::UniqueModern, size_t(4), tag, &used);
    check(hr == E_NOT_SUFFICIENT_BUFFER && used == 32, "a buffer too small: refused, size given");

    // Privileges: local ones granted, online ones not.
    bool has = true;
    XUserPrivilegeDenyReason reason = XUserPrivilegeDenyReason::None;
    hr = call<HRESULT>(users, 20, handles[0], XUserPrivilegeOptions::None, XUserPrivilege::Multiplayer, &has, &reason);
    check(hr == S_OK && !has && reason == XUserPrivilegeDenyReason::Restricted, "multiplayer: not allowed (restricted)");
    hr = call<HRESULT>(users, 20, handles[0], XUserPrivilegeOptions::None, XUserPrivilege::Communications, &has, nullptr);
    check(hr == S_OK && !has, "communications: not allowed");
    hr = call<HRESULT>(users, 20, handles[0], XUserPrivilegeOptions::None, XUserPrivilege::CloudSavedGames, &has, &reason);
    check(hr == S_OK && has && reason == XUserPrivilegeDenyReason::None, "saved games: granted");
    {
        XAsyncBlock a{};
        hr = call<HRESULT>(users, 21, handles[0], XUserPrivilegeOptions::None, XUserPrivilege::Multiplayer, &a);
        check(hr == S_OK && wait(&a) == S_OK && call<HRESULT>(users, 22, &a) == S_OK, "XUserResolvePrivilegeWithUiAsync completes at once, no UI");
        XAsyncBlock b{};
        hr = call<HRESULT>(users, 29, handles[0], "https://example.invalid", &b);
        check(hr == S_OK && wait(&b) == S_OK && call<HRESULT>(users, 30, &b) == S_OK, "XUserResolveIssueWithUiAsync completes at once, no UI");
    }
    // Tokens: offline.
    {
        XAsyncBlock a{};
        hr = call<HRESULT>(users, 23, handles[0], XUserGetTokenAndSignatureOptions::None, "GET", "https://example.invalid/", size_t(0),
                           static_cast<const XUserGetTokenAndSignatureHttpHeader*>(nullptr), size_t(0), static_cast<const void*>(nullptr), &a);
        size_t size = 1;
        check(hr == S_OK && wait(&a) == HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE) && FAILED(call<HRESULT>(users, 24, &a, &size)),
              "XUserGetTokenAndSignatureAsync: network unreachable");
    }
    // Events and sign-out deferral.
    XTaskQueueRegistrationToken token{};
    hr = call<HRESULT>(users, 33, static_cast<XTaskQueueHandle>(nullptr), static_cast<void*>(nullptr),
                       static_cast<XUserChangeEventCallback*>([](void*, XUserLocalId, XUserChangeEvent) {}), &token);
    check(hr == S_OK && token.token && counter(1) == 1, "XUserRegisterForChangeEvent: a token");
    check(call<bool>(users, 34, token, true) && counter(1) == 0, "XUserUnregisterForChangeEvent");
    XUserSignOutDeferralHandle deferral = reinterpret_cast<XUserSignOutDeferralHandle>(1);
    check(call<HRESULT>(users, 35, &deferral) == E_GAMEUSER_DEFERRAL_NOT_AVAILABLE && !deferral, "no sign-out deferral (no sign-out in progress)");
    check(call<bool>(users, 42, handles[0]), "XUserIsStoreUser");
    check(!call<bool>(users, 47), "XUserIsSignOutPresent: false");
    {
        XAsyncBlock a{};
        XUserHandle h = nullptr;
        hr = call<HRESULT>(users, 37, id, &a);
        check(hr == S_OK && wait(&a) == S_OK && call<HRESULT>(users, 38, &a, &h) == S_OK && h, "XUserAddByIdWithUiAsync: our id, no UI");
        if (h) call<void>(users, 4, h);
        XAsyncBlock b{};
        hr = call<HRESULT>(users, 37, id + 5, &b);
        check(hr == S_OK && wait(&b) == E_GAMEUSER_USER_NOT_FOUND, "... another id: not found");
    }
    // Devices.
    {
        APP_LOCAL_DEVICE_ID device{};
        device.value[0] = 42;
        XUserHandle h = nullptr;
        check(call<HRESULT>(devices, 3, &device, &h) == S_OK && h, "XUserFindForDevice: our user");
        if (h) call<void>(users, 4, h);
        XTaskQueueRegistrationToken t{};
        hr = call<HRESULT>(devices, 4, static_cast<XTaskQueueHandle>(nullptr), static_cast<void*>(nullptr),
                           static_cast<XUserDeviceAssociationChangedCallback*>([](void*, const XUserDeviceAssociationChange*) {}), &t);
        check(hr == S_OK && call<bool>(devices, 5, t, true), "device association: register, unregister");
        wchar_t endpoint[XUserAudioEndpointMaxUtf16Count];
        size_t n = 0;
        check(call<HRESULT>(devices, 6, local, XUserDefaultAudioEndpointKind::CommunicationRender, XUserAudioEndpointMaxUtf16Count, endpoint, &n) ==
                      S_OK && n == 1 && endpoint[0] == 0,
              "no headset of the user's");
        XAsyncBlock a{};
        hr = call<HRESULT>(devices, 9, handles[0], &a);
        check(hr == S_OK && wait(&a) == E_ABORT, "XUserFindControllerForUserWithUiAsync: no UI, cancelled");
    }

    // --- packages and system ---------------------------------------------------------------------------------------
    {
        const GUID provider = {0xaf406016, 0xe850, 0x4aa8, {0xa8, 0x8d, 0x2f, 0x3d, 0xcb, 0x9d, 0xac, 0x7e}};
        const GUID iid = {0x0b9d556e, 0xab70, 0x43f4, {0xba, 0xa0, 0x99, 0x99, 0xac, 0x4c, 0xb0, 0x40}};
        void* packages = query(provider, iid);
        check(packages && in_module(packages, ours), "XPackage is ours");
        if (packages) {
            check(call<bool>(packages, 4), "XPackageIsPackagedProcess: true");
            char id[64] = {};
            check(call<HRESULT>(packages, 3, sizeof id, id) == S_OK && id[0] && strlen(id) < 33, "XPackageGetCurrentProcessPackageIdentifier");
            struct Seen {
                int n = 0;
                std::string id;
            } games, content;
            auto each = [](void* c, const XPackageDetails* d) -> bool {
                Seen* s = static_cast<Seen*>(c);
                s->n++;
                s->id = d->packageIdentifier;
                return true;
            };
            XPackageEnumerationCallback* cb = each;
            check(call<HRESULT>(packages, 39, XPackageKind::Game, XPackageEnumerationScope::ThisAndRelated, static_cast<void*>(&games), cb) == S_OK &&
                      games.n == 1 && games.id == id,
                  "XPackageEnumeratePackages(Game): the one package, by its identifier");
            check(call<HRESULT>(packages, 39, XPackageKind::Content, XPackageEnumerationScope::ThisAndRelated, static_cast<void*>(&content), cb) == S_OK &&
                      content.n == 0,
                  "... no content packages");
            XPackageChunkAvailability a = XPackageChunkAvailability::Unavailable;
            check(call<HRESULT>(packages, 12, static_cast<const char*>(id), 0u, static_cast<XPackageChunkSelector*>(nullptr), &a) == S_OK &&
                      a == XPackageChunkAvailability::Ready,
                  "every chunk ready");
            XAsyncBlock b{};
            XPackageInstallationMonitorHandle m = nullptr;
            hr = call<HRESULT>(packages, 16, static_cast<const char*>(id), 0u, static_cast<XPackageChunkSelector*>(nullptr), 0u, true, &b);
            check(hr == S_OK && wait(&b) == S_OK && call<HRESULT>(packages, 17, &b, &m) == S_OK && m && counter(3) == 1, "XPackageInstallChunksAsync: a monitor");
            XPackageInstallationProgress progress{};
            call<void>(packages, 7, m, &progress);
            check(progress.completed && progress.launchable && progress.installedBytes == progress.totalBytes, "... complete");
            call<void>(packages, 6, m);
            check(counter(3) == 0, "... closed");
        }
        const GUID sp = {0xe349bd1a, 0xfc20, 0x4e40, {0xb9, 0x9c, 0x41, 0x78, 0xcc, 0x6b, 0x40, 0x9f}};
        const GUID si = {0x1861cf2e, 0xe18b, 0x4834, {0xa9, 0xf5, 0xb4, 0xa4, 0xe6, 0xef, 0xb4, 0xcf}};
        void* system = query(sp, si);
        check(system && in_module(system, ours), "XSystem (console id, sandbox) is ours");
        if (system) {
            char text[64] = {};
            size_t n = 0;
            check(call<HRESULT>(system, 4, sizeof text, text, &n) == S_OK && !strcmp(text, "RETAIL") && n == 7, "sandbox RETAIL");
            check(call<HRESULT>(system, 3, sizeof text, text, &n) == S_OK && n == 39, "console id of 38 characters");
            check(call<HRESULT>(system, 5, sizeof text, text, &n) == S_OK && n == 45, "app-specific device id of 44 characters");
        }
    }

    // --- 2. saves ----------------------------------------------------------------------------------------------------
    // Keep the same provider path between passes so the previous pass's XGameSaveFiles data is present on reopen.
    const unsigned save_passes = save_stress ? 200 : 1;
    for (unsigned pass = 1; pass <= save_passes; ++pass) {
        if (save_stress) printf("save pass %u/%u\n", pass, save_passes);
        const GUID sprov = {0x704c3f58, 0xe629, 0x4cc2, {0xb1, 0x97, 0x30, 0x51, 0x1b, 0x99, 0x6f, 0xe2}};
        const GUID siid = {0x1bfff3af, 0xf14a, 0x40a3, {0x8e, 0x35, 0x9a, 0xda, 0x90, 0x65, 0x93, 0xf9}};
        void* saves = query(sprov, siid);
        check(saves && in_module(saves, ours), "XGameSave is ours");
        if (!saves) return 1;
        const char* scid = "00000000-0000-0000-0000-000012345678";
        XGameSaveProviderHandle prov = nullptr;
        check(call<HRESULT>(saves, 3, handles[0], scid, false, &prov) == S_OK && prov, "XGameSaveInitializeProvider (our user)");
        int64_t quota = 0;
        check(call<HRESULT>(saves, 7, prov, &quota) == S_OK && quota == (256ll << 20), "remaining quota: 256 MB, nothing used");

        auto count_containers = [&](XGameSaveProviderHandle p, const char* prefix) {
            int n = 0;
            XGameSaveContainerInfoCallback* cb = [](const XGameSaveContainerInfo*, void* c) -> bool {
                ++*static_cast<int*>(c);
                return true;
            };
            if (prefix) call<HRESULT>(saves, 15, p, prefix, static_cast<void*>(&n), cb);
            else call<HRESULT>(saves, 14, p, static_cast<void*>(&n), cb);
            return n;
        };
        // Invalid names.
        XGameSaveContainerHandle bad = nullptr;
        check(call<HRESULT>(saves, 16, prov, "bad..name", &bad) == E_GS_INVALID_CONTAINER_NAME && !bad &&
                  call<HRESULT>(saves, 16, prov, "a b", &bad) == E_GS_INVALID_CONTAINER_NAME &&
                  call<HRESULT>(saves, 16, prov, "ends.", &bad) == E_GS_INVALID_CONTAINER_NAME &&
                  call<HRESULT>(saves, 16, prov, "pa-th/file", &bad) == E_GS_INVALID_CONTAINER_NAME,
              "container names are checked as documented");
        // A container exists once an update was submitted.
        XGameSaveContainerHandle slot = nullptr;
        check(call<HRESULT>(saves, 16, prov, "profiles/Slot_1.sav", &slot) == S_OK && slot, "XGameSaveCreateContainer");
        check(count_containers(prov, nullptr) == 0, "... not there before its first update");
        std::vector<uint8_t> world(300000), player(1234);
        for (size_t i = 0; i < world.size(); i++) world[i] = uint8_t(i * 7);
        for (size_t i = 0; i < player.size(); i++) player[i] = uint8_t(i * 13 + 1);
        XGameSaveUpdateHandle up = nullptr;
        hr = call<HRESULT>(saves, 23, slot, "Slot one", &up);
        HRESULT w1 = call<HRESULT>(saves, 25, up, "World", world.data(), world.size());
        HRESULT w2 = call<HRESULT>(saves, 25, up, "Player", player.data(), player.size());
        HRESULT twice = call<HRESULT>(saves, 25, up, "World", world.data(), size_t(1));
        HRESULT sub = call<HRESULT>(saves, 27, up);
        call<void>(saves, 24, up);
        check(hr == S_OK && w1 == S_OK && w2 == S_OK && sub == S_OK, "an update with two blobs is submitted");
        check(FAILED(twice), "a second change of the same blob in one update is refused");
        check(count_containers(prov, nullptr) == 1 && count_containers(prov, "profiles/") == 1 && count_containers(prov, "other") == 0,
              "enumerate: the container, by prefix too");
        {
            struct Info {
                std::string name, display;
                uint32_t blobs = 0;
                uint64_t size = 0;
            } info;
            XGameSaveContainerInfoCallback* cb = [](const XGameSaveContainerInfo* i, void* c) -> bool {
                auto* x = static_cast<Info*>(c);
                x->name = i->name;
                x->display = i->displayName;
                x->blobs = i->blobCount;
                x->size = i->totalSize;
                return true;
            };
            call<HRESULT>(saves, 13, prov, "profiles/Slot_1.sav", static_cast<void*>(&info), cb);
            check(info.name == "profiles/Slot_1.sav" && info.display == "Slot one" && info.blobs == 2 && info.size == world.size() + player.size(),
                  "XGameSaveGetContainerInfo: name, display name, 2 blobs, their size");
        }
        check(call<HRESULT>(saves, 7, prov, &quota) == S_OK && quota == (256ll << 20) - int64_t(world.size() + player.size()), "quota counts the blobs");
        // Sync read of all blobs; the buffer as the samples size it.
        size_t need = 2 * sizeof(XGameSaveBlob) + world.size() + 6 + player.size() + 7;
        std::vector<uint8_t> buffer(need);
        uint32_t n = 0;
        HRESULT too_small = call<HRESULT>(saves, 20, slot, static_cast<const char**>(nullptr), &n, need - 1, reinterpret_cast<XGameSaveBlob*>(buffer.data()));
        check(too_small == E_GS_PROVIDED_BUFFER_TOO_SMALL, "a buffer one byte short: E_GS_PROVIDED_BUFFER_TOO_SMALL");
        n = 0;
        hr = call<HRESULT>(saves, 20, slot, static_cast<const char**>(nullptr), &n, need, reinterpret_cast<XGameSaveBlob*>(buffer.data()));
        auto* blobs = reinterpret_cast<XGameSaveBlob*>(buffer.data());
        auto find = [&](XGameSaveBlob* b, uint32_t count, const char* name) -> XGameSaveBlob* {
            for (uint32_t i = 0; i < count; i++)
                if (!strcmp(b[i].info.name, name)) return b + i;
            return nullptr;
        };
        XGameSaveBlob* bw = hr == S_OK ? find(blobs, n, "World") : nullptr;
        XGameSaveBlob* bp = hr == S_OK ? find(blobs, n, "Player") : nullptr;
        check(hr == S_OK && n == 2 && bw && bp && bw->info.size == world.size() && !memcmp(bw->data, world.data(), world.size()) &&
                  !memcmp(bp->data, player.data(), player.size()),
              "XGameSaveReadBlobData (all): both blobs, byte for byte, inside the buffer");
        const char* one[] = {"Player"};
        n = 1;
        hr = call<HRESULT>(saves, 20, slot, one, &n, need, blobs);
        check(hr == S_OK && n == 1 && !strcmp(blobs[0].info.name, "Player") && !memcmp(blobs[0].data, player.data(), player.size()), "read one blob by name");
        const char* missing[] = {"Nope"};
        n = 1;
        check(call<HRESULT>(saves, 20, slot, missing, &n, need, blobs) == E_GS_BLOB_NOT_FOUND, "a missing blob: E_GS_BLOB_NOT_FOUND");
        // Async read.
        {
            XAsyncBlock a{};
            hr = call<HRESULT>(saves, 21, slot, static_cast<const char**>(nullptr), 0u, &a);
            HRESULT status = wait(&a);
            size_t size = 0;
            call<HRESULT>(g_async, 4, &a, &size);
            std::vector<uint8_t> abuf(size);
            uint32_t count = 0;
            HRESULT r = call<HRESULT>(saves, 22, &a, size, reinterpret_cast<XGameSaveBlob*>(abuf.data()), &count);
            auto* ab = reinterpret_cast<XGameSaveBlob*>(abuf.data());
            XGameSaveBlob* aw = r == S_OK ? find(ab, count, "World") : nullptr;
            check(hr == S_OK && status == S_OK && size == need && r == S_OK && count == 2 && aw && !memcmp(aw->data, world.data(), world.size()),
                  "XGameSaveReadBlobDataAsync + Result: same blobs, count from the layout");
        }
        // Async read whose container the title closes before it takes the result (the world load did this; the work
        // then read the provider through the freed Container). The freed block is refilled with garbage so that a
        // use after free crashes here instead of passing by luck (negative control: the old ReadWork faults).
        {
            XGameSaveContainerHandle early = nullptr;
            call<HRESULT>(saves, 16, prov, "profiles/Slot_1.sav", &early);
            XAsyncBlock a{};
            hr = call<HRESULT>(saves, 21, early, static_cast<const char**>(nullptr), 0u, &a);
            HRESULT status = wait(&a);
            call<void>(saves, 17, early);
            std::vector<void*> refill;
            for (int i = 0; i < 4096; i++) {
                void* m = malloc(48);   // sizeof(Container): magic, provider, name
                memset(m, 0xA5, 48);
                refill.push_back(m);
            }
            size_t size = 0;
            call<HRESULT>(g_async, 4, &a, &size);
            std::vector<uint8_t> abuf(size);
            uint32_t count = 0;
            HRESULT r = call<HRESULT>(saves, 22, &a, size, reinterpret_cast<XGameSaveBlob*>(abuf.data()), &count);
            for (void* m : refill) free(m);
            check(hr == S_OK && status == S_OK && r == S_OK && count == 2,
                  "XGameSaveReadBlobDataAsync: container closed before the result, work keeps its own copy");
        }
        // Blob enumeration.
        {
            int blobs_seen = 0;
            XGameSaveBlobInfoCallback* cb = [](const XGameSaveBlobInfo*, void* c) -> bool {
                ++*static_cast<int*>(c);
                return true;
            };
            call<HRESULT>(saves, 18, slot, static_cast<void*>(&blobs_seen), cb);
            int with_prefix = 0;
            call<HRESULT>(saves, 19, slot, "Pl", static_cast<void*>(&with_prefix), cb);
            check(blobs_seen == 2 && with_prefix == 1, "XGameSaveEnumerateBlobInfo(ByName)");
        }
        // Replace one blob, delete the other, asynchronously.
        std::vector<uint8_t> world2(5000, 0x5A);
        {
            XGameSaveUpdateHandle u = nullptr;
            call<HRESULT>(saves, 23, slot, "", &u);
            call<HRESULT>(saves, 25, u, "World", world2.data(), world2.size());
            call<HRESULT>(saves, 26, u, "Player");
            XAsyncBlock a{};
            hr = call<HRESULT>(saves, 28, u, &a);
            HRESULT status = wait(&a);
            check(hr == S_OK && status == S_OK && call<HRESULT>(saves, 29, &a) == S_OK, "XGameSaveSubmitUpdateAsync: write one, delete one");
            call<void>(saves, 24, u);
            n = 0;
            hr = call<HRESULT>(saves, 20, slot, static_cast<const char**>(nullptr), &n, need, blobs);
            check(hr == S_OK && n == 1 && blobs[0].info.size == world2.size() && !memcmp(blobs[0].data, world2.data(), world2.size()),
                  "... the container now holds the new blob only");
        }
        // A crash between the temporary manifest and the rename: the old save stays, the leftovers go.
        {
            XlRuntimeTestSaveCrash(true);
            XGameSaveUpdateHandle u = nullptr;
            call<HRESULT>(saves, 23, slot, "", &u);
            std::vector<uint8_t> world3(777, 0x33);
            call<HRESULT>(saves, 25, u, "World", world3.data(), world3.size());
            call<HRESULT>(saves, 25, u, "Extra", world3.data(), world3.size());
            HRESULT crashed = call<HRESULT>(saves, 27, u);
            call<void>(saves, 24, u);
            XlRuntimeTestSaveCrash(false);

            wchar_t xuid[17];
            swprintf_s(xuid, L"%016llX", ids[0]);
            const std::wstring config_folder = root + L"\\saves\\" + xuid + L"\\" + std::wstring(scid, scid + strlen(scid));
            WIN32_FIND_DATAW dir;
            HANDLE find = FindFirstFileW((config_folder + L"\\c.profiles~Slot_1.sav.*").c_str(), &dir);
            std::wstring folder;
            if (find != INVALID_HANDLE_VALUE) {
                if (dir.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) folder = config_folder + L"\\" + dir.cFileName;
                FindClose(find);
            }
            check(crashed == E_FAIL && !folder.empty() &&
                      GetFileAttributesW((folder + L"\\manifest.tmp").c_str()) != INVALID_FILE_ATTRIBUTES &&
                      GetFileAttributesW((folder + L"\\g3.0.blob").c_str()) != INVALID_FILE_ATTRIBUTES &&
                      GetFileAttributesW((folder + L"\\g3.1.blob").c_str()) != INVALID_FILE_ATTRIBUTES,
                  "the update 'crashes' with both new blobs and its temporary manifest on disk");
            // Reopen as after a restart.
            call<void>(saves, 17, slot);
            call<void>(saves, 6, prov);
            prov = nullptr;
            slot = nullptr;
            check(call<HRESULT>(saves, 3, handles[0], scid, false, &prov) == S_OK, "the provider opens again");
            call<HRESULT>(saves, 16, prov, "profiles/Slot_1.sav", &slot);
            n = 0;
            hr = call<HRESULT>(saves, 20, slot, static_cast<const char**>(nullptr), &n, need, blobs);
            check(hr == S_OK && n == 1 && blobs[0].info.size == world2.size() && !memcmp(blobs[0].data, world2.data(), world2.size()),
                  "... and the container still holds the save from before the crash");
            check(!folder.empty() && recovered_save_files(folder), "... only its manifest and its one blob file are on disk");
        }
        // Quota and size limits.
        {
            XGameSaveUpdateHandle u = nullptr;
            call<HRESULT>(saves, 23, slot, "", &u);
            std::vector<uint8_t> big(9u << 20, 1);
            HRESULT a = call<HRESULT>(saves, 25, u, "A", big.data(), big.size());
            HRESULT b = call<HRESULT>(saves, 25, u, "B", big.data(), big.size());
            call<void>(saves, 24, u);
            check(a == S_OK && b == E_GS_UPDATE_TOO_BIG, "an update of more than 16 MB: E_GS_UPDATE_TOO_BIG");
            SetEnvironmentVariableW(L"GULFSTREAM_SAVE_MB", nullptr);
        }
        // A container name of 255 characters (past MAX_PATH below the data folder).
        {
            std::string longname = "deep/" + std::string(250, 'x');
            XGameSaveContainerHandle c = nullptr;
            XGameSaveUpdateHandle u = nullptr;
            hr = call<HRESULT>(saves, 16, prov, longname.c_str(), &c);
            HRESULT h2 = c ? call<HRESULT>(saves, 23, c, "long", &u) : E_FAIL;
            HRESULT h3 = u ? call<HRESULT>(saves, 25, u, "B", player.data(), player.size()) : E_FAIL;
            HRESULT h4 = u ? call<HRESULT>(saves, 27, u) : E_FAIL;
            if (u) call<void>(saves, 24, u);
            std::vector<uint8_t> lb(sizeof(XGameSaveBlob) + player.size() + 2);
            uint32_t ln = 0;
            HRESULT h5 = c ? call<HRESULT>(saves, 20, c, static_cast<const char**>(nullptr), &ln, lb.size(), reinterpret_cast<XGameSaveBlob*>(lb.data())) : E_FAIL;
            if (h5 != S_OK || ln != 1) printf("      long name: %#lx %#lx %#lx %#lx %#lx, %u blobs\n", hr, h2, h3, h4, h5, ln);
            check(hr == S_OK && h2 == S_OK && h3 == S_OK && h4 == S_OK && h5 == S_OK && ln == 1,"a container name of 255 characters: written and read");
            check(call<HRESULT>(saves, 10, prov, longname.c_str()) == S_OK, "... and deleted");
            if (c) call<void>(saves, 17, c);
        }
        // Delete.
        {
            XAsyncBlock a{};
            hr = call<HRESULT>(saves, 11, prov, "profiles/Slot_1.sav", &a);
            check(hr == S_OK && wait(&a) == S_OK && call<HRESULT>(saves, 12, &a) == S_OK && count_containers(prov, nullptr) == 0,
                  "XGameSaveDeleteContainerAsync: gone");
            check(call<HRESULT>(saves, 7, prov, &quota) == S_OK && quota == (256ll << 20), "the quota is free again");
            check(call<HRESULT>(saves, 10, prov, "profiles/Slot_1.sav") == S_OK, "deleting it again: nothing to do");
        }
        call<void>(saves, 17, slot);
        call<void>(saves, 6, prov);
        // The machine's storage (null user), async initialisation.
        {
            XAsyncBlock a{};
            XGameSaveProviderHandle mp = nullptr;
            hr = call<HRESULT>(saves, 4, static_cast<XUserHandle>(nullptr), scid, true, &a);
            check(hr == S_OK && wait(&a) == S_OK && call<HRESULT>(saves, 5, &a, &mp) == S_OK && mp, "XGameSaveInitializeProviderAsync, null user");
            if (mp) call<void>(saves, 6, mp);
            check(call<HRESULT>(saves, 3, reinterpret_cast<XUserHandle>(&a), scid, false, &mp) == E_INVALIDARG, "a foreign user handle is refused");
        }
        // XGameSaveFiles: a folder, no UI; its quota.
        {
            XAsyncBlock a{};
            hr = call<HRESULT>(saves, 30, handles[0], scid, &a);
            size_t size = 0;
            HRESULT status = wait(&a);
            call<HRESULT>(g_async, 4, &a, &size);
            std::string folder(size, '\0');
            HRESULT r = call<HRESULT>(saves, 31, &a, size, folder.data());
            std::wstring wide(folder.begin(), folder.end());
            check(hr == S_OK && status == S_OK && r == S_OK && size > 10 &&
                      GetFileAttributesW(std::wstring(wide.c_str()).c_str()) != INVALID_FILE_ATTRIBUTES,
                  "XGameSaveFilesGetFolderWithUiAsync: an existing folder, no UI");
            std::wstring file = std::wstring(wide.c_str()) + L"\\a.bin";
            HANDLE f = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            DWORD put = 0, error = f == INVALID_HANDLE_VALUE ? GetLastError() : 0;
            WriteFile(f, world.data(), 4096, &put, nullptr);
            if (!put) printf("      files: create error %lu, write error %lu\n", error, GetLastError());
            CloseHandle(f);
            int64_t left = 0;
            hr = call<HRESULT>(saves, 32, handles[0], scid, &left);
            if (left != (256ll << 20) - 4096) printf("      files quota: %#lx, %lld left, wrote %lu to '%ls'\n", hr, left, put, file.c_str());
            check(hr == S_OK && left == (256ll << 20) - 4096, "XGameSaveFilesGetRemainingQuota");
        }
        check(counter(4) == 0, "every save provider, container and update closed: 0 open");
    }

    // --- store, game UI, events: offline, no UI ------------------------------------------------------------------------
    {
        const GUID stp = {0x0dd112ac, 0x7c24, 0x448c, {0xb9, 0x2b, 0x39, 0x60, 0xfb, 0x5b, 0xd3, 0x0c}};
        const GUID sti = {0xb09d803c, 0x2414, 0x4a05, {0x82, 0xc6, 0x66, 0xdf, 0xdc, 0x9e, 0x9a, 0x44}};
        void* store = query(stp, sti);
        check(store && in_module(store, ours), "XStore is ours");
        if (store) {
            XStoreContextHandle ctx = nullptr;
            check(call<HRESULT>(store, 3, handles[0], &ctx) == S_OK && ctx, "XStoreCreateContext");
            XAsyncBlock a{};
            XStoreGameLicense lic{};
            hr = call<HRESULT>(store, 28, ctx, &a);
            check(hr == S_OK && wait(&a) == S_OK && call<HRESULT>(store, 29, &a, &lic) == S_OK && lic.isActive && !lic.isTrial,
                  "XStoreQueryGameLicense: active, not a trial");
            XAsyncBlock b{};
            XStoreProductQueryHandle q = nullptr;
            hr = call<HRESULT>(store, 11, ctx, &b);
            check(hr == S_OK && wait(&b) == S_OK && call<HRESULT>(store, 12, &b, &q) == S_OK && q, "XStoreQueryProductForCurrentGame: a query");
            int products = 0;
            XStoreProductQueryCallback* pcb = [](const XStoreProduct* p, void* c) -> bool {
                if (p->productKind == XStoreProductKind::Game && p->isInUserCollection) ++*static_cast<int*>(c);
                return true;
            };
            check(call<HRESULT>(store, 15, q, static_cast<void*>(&products), pcb) == S_OK && products == 1 && !call<bool>(store, 16, q),
                  "... holding the game, owned, one page");
            call<void>(store, 19, q);
            XAsyncBlock c{};
            uint32_t addons = 7;
            hr = call<HRESULT>(store, 30, ctx, &c);
            check(hr == S_OK && wait(&c) == S_OK && call<HRESULT>(store, 31, &c, &addons) == S_OK && addons == 0, "no add-on licences");
            XAsyncBlock d{};
            hr = call<HRESULT>(store, 49, ctx, "9XXXXXXXXXXX", static_cast<const char*>(nullptr), static_cast<const char*>(nullptr), &d);
            check(hr == S_OK && wait(&d) == E_ABORT, "XStoreShowPurchaseUIAsync: not shown, closed");
            XAsyncBlock e{};
            hr = call<HRESULT>(store, 37, ctx, "ticket", "id", &e);
            check(hr == S_OK && wait(&e) == E_GAMESTORE_NETWORK_ERROR, "a call that needs the store service: network error");
            call<void>(store, 4, ctx);
            check(counter(5) == 0, "store contexts and queries closed");
        }
        const GUID uip = {0xdfcd4649, 0x4ff8, 0x4043, {0xba, 0x07, 0x35, 0xd6, 0x07, 0xdf, 0x98, 0xb0}};
        const GUID uii = {0xeaf669df, 0x5542, 0x4590, {0x99, 0xa3, 0x8d, 0xc0, 0x61, 0xf8, 0x37, 0xcc}};
        void* ui = query(uip, uii);
        check(ui && in_module(ui, ours), "XGameUi is ours");
        if (ui) {
            XAsyncBlock a{};
            hr = call<HRESULT>(ui, 3, &a, "Title", "Text", "OK", "Cancel", static_cast<const char*>(nullptr), XGameUiMessageDialogButton::First,
                               XGameUiMessageDialogButton::Second);
            XGameUiMessageDialogButton button = XGameUiMessageDialogButton::Third;
            check(hr == S_OK && wait(&a) == S_OK && call<HRESULT>(ui, 4, &a, &button) == S_OK && button == XGameUiMessageDialogButton::Second,
                  "XGameUiShowMessageDialog: not shown, answered with its cancel button");
            XAsyncBlock b{};
            hr = call<HRESULT>(ui, 9, &b, handles[0], 0x12345678u);
            check(hr == S_OK && wait(&b) == E_ABORT, "XGameUiShowAchievements: not shown, closed");
        }
        const GUID ev = {0xbbfbdcc7, 0xbfe7, 0x409b, {0xa5, 0xca, 0xed, 0xf0, 0x54, 0x96, 0x0b, 0x4d}};
        void* events = query(ev, ev);
        check(events && call<HRESULT>(events, 3, handles[0], "scid", "session", "Event", "{}", "{}") == S_OK, "XGameEventWrite: dropped, S_OK");
        const GUID cap = {0xa4f1aee2, 0x4bf1, 0x4485, {0xb0, 0x08, 0xa7, 0xc2, 0x6d, 0x52, 0xac, 0x27}};
        const GUID capi = {0x22e672d7, 0xb4e3, 0x406c, {0xbd, 0x50, 0x8f, 0x0d, 0x25, 0x23, 0x6f, 0x9e}};
        const GUID np = {0x37e56907, 0x2f10, 0x41e8, {0xb7, 0x2f, 0x36, 0xed, 0xb1, 0x85, 0x33, 0x1a}};
        const GUID ni = {0xbf2346b2, 0x39af, 0x4658, {0xb5, 0xea, 0x44, 0x71, 0x3c, 0x7e, 0x83, 0xb3}};
        void* net = query(np, ni);
        uint32_t hint[4] = {9, 9, 9, 0};
        check(net && in_module(net, ours) && call<HRESULT>(net, 15, static_cast<void*>(hint)) == S_OK && hint[0] == 1 && (hint[3] & 0xFF) == 1,
              "XNetworkingGetConnectivityHint: ours, initialised, no connectivity");
        void* capture = &capture;
        check(FAILED(QueryApiImpl(cap, capi, &capture)), "XAppCapture is refused (the host's capture UI)");
    }

    // --- 3. everything back to zero ------------------------------------------------------------------------------
    for (XUserHandle h : handles) call<void>(users, 4, h);
    check(counter(0) == 0, "every user handle closed: 0 open");
    check(counter(1) == 0, "every registration gone: 0 open");
    // The host frees an async block's state when its result was taken (or the block failed): give its pool a moment.
    // Waited for as a state, bounded (10 s; was 50 x 10 ms, which an Idle-priority build on a busy PC overran once).
    for (ULONGLONG until = GetTickCount64() + 10000; counter(2) && GetTickCount64() < until;) Sleep(10);
    printf("      async operations still held by the host: %ld\n", counter(2));
    check(counter(2) == 0, "every async operation of ours cleaned up by the host: 0 held");

    UninitializeApiImpl();
    printf(g_failed ? "rt_test: %d of %d checks FAILED\n" : "rt_test: %d checks, all passed\n", g_failed ? g_failed : g_checks, g_checks);
    return g_failed ? 1 : 0;
}
