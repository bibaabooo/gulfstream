// The runtime's interfaces that would show the host's UI or talk to online services: ours, with the documented
// "offline / nobody chose anything" answers, never any UI (README.md, "The game runtime: who answers what").
//   XStore     (provider 0dd112ac; b09d803c and its extensions 60b09f4e, 2d42fea5, 5c48dedf; slots 3..83):
//              the game's own licence is there (a console title runs only with one): QueryGameLicense = active,
//              full; the game is its one product; no add-ons, durables, consumables, updates; everything that needs
//              the store service fails E_GAMESTORE_NETWORK_ERROR; every *UI call completes E_ABORT (closed).
//   XGameUi    (dfcd4649/eaf669df, slots 3..50): every dialog completes at once without being shown: a message
//              dialog answers its cancel button, every other one E_ABORT; the text the title wanted to show is
//              logged (useful to see what it tried to tell the user).
//   XGameEvent (bbfbdcc7): events and achievements are counted and dropped (no service).
//   XGameInvite, XGameActivation (0651aae2/014d1cc3, 7f0fe8b8/2e4f76fe): registrations kept, no invite ever comes.
//   XAppBroadcast (186d5592): not broadcasting, cannot start; ShowUI shows nothing.
#include "rt.h"
#include "xl.h"
#include <cstring>
#include <string>
#include <vector>
#include <XStore.h>
#include <XGameUI.h>
#include <XGameErr.h>

namespace rt {
namespace {

std::atomic<long> g_contexts{0}, g_queries{0}, g_licenses{0}, g_tokens{0}, g_events{0}, g_dialogs{0};
std::atomic<uint64_t> g_next_token{0x9000};

HRESULT token(XTaskQueueRegistrationToken* t) {
    if (!t) return E_INVALIDARG;
    t->token = g_next_token++;
    ++g_tokens;
    return S_OK;
}
bool untoken(XTaskQueueRegistrationToken t) {
    if (!t.token) return false;
    --g_tokens;
    return true;
}

HRESULT unknown_slot(const char* iface, unsigned slot) {
    static std::atomic<long> said{0};
    if (++said <= 32) xl::log("TODO runtime: %s slot %u (no function of the SDK's library uses it): E_NOTIMPL", iface, slot);
    return E_NOTIMPL;
}

// --- XStore ------------------------------------------------------------------------------------------------------------
struct Context {
    uint32_t magic = 0x58535443;  // 'CTSX'
};
struct License {
    uint32_t magic = 0x5853544C;
};
struct Query {
    uint32_t magic = 0x58535451;
    bool game = false;  // holds the game's own product
};

std::string store_id() { return package_store_id(); }

HRESULT log_store(const char* call, HRESULT hr) {
    static std::atomic<long> said{0};
    if (++said <= 48) xl::log("runtime: %s (ours, offline) -> %#lx", call, hr);
    return hr;
}

struct HandleWork final : Work {  // gives a new handle when the title takes the result
    enum Kind { kQuery, kGameQuery, kLicense } kind;
    explicit HandleWork(Kind k) : kind(k) {}
    HRESULT run(size_t* size) override {
        *size = sizeof(void*);
        return S_OK;
    }
    void result(void* buffer, size_t size) override {
        if (!buffer || size < sizeof(void*)) return;
        void* h;
        if (kind == kLicense) {
            h = new License;
            ++g_licenses;
        } else {
            auto q = new Query;
            q->game = kind == kGameQuery;
            h = q;
            ++g_queries;
        }
        memcpy(buffer, &h, sizeof h);
    }
};

char kIdPort, kIdSecurity;
char kIdQuery, kIdLicense, kIdCan, kIdGameLicense, kIdAddOns, kIdConsumable, kIdText, kIdUi, kIdUpdates, kIdDownload, kIdRate;

class Store {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    // 3
    virtual HRESULT CreateContext(XUserHandle user, XStoreContextHandle* out) {
        if (!out) return E_INVALIDARG;
        if (user && !is_our_user(user)) return E_INVALIDARG;
        *out = reinterpret_cast<XStoreContextHandle>(new Context);
        ++g_contexts;
        log_store("XStoreCreateContext", S_OK);
        return S_OK;
    }
    virtual void CloseContextHandle(XStoreContextHandle h) {
        if (!h) return;
        delete reinterpret_cast<Context*>(h);
        --g_contexts;
    }
    virtual HRESULT QueryAssociatedProductsAsync(XStoreContextHandle, XStoreProductKind, uint32_t, XAsyncBlock* a) { return empty_query(a); }
    virtual HRESULT QueryAssociatedProductsResult(XAsyncBlock* a, XStoreProductQueryHandle* q) { return query_result(a, q); }
    // 7
    virtual HRESULT QueryProductsAsync(XStoreContextHandle, XStoreProductKind kinds, const char** ids, size_t count, const char**, size_t, XAsyncBlock* a) {
        bool game = (kinds & XStoreProductKind::Game) != XStoreProductKind::None;
        bool ours = false;
        for (size_t i = 0; i < count && ids; i++) ours = ours || (ids[i] && store_id() == ids[i]);
        return async_now(a, &kIdQuery, "XStoreQueryProductsAsync", new HandleWork(game && ours ? HandleWork::kGameQuery : HandleWork::kQuery));
    }
    virtual HRESULT QueryProductsResult(XAsyncBlock* a, XStoreProductQueryHandle* q) { return query_result(a, q); }
    virtual HRESULT QueryEntitledProductsAsync(XStoreContextHandle, XStoreProductKind, uint32_t, XAsyncBlock* a) { return empty_query(a); }
    virtual HRESULT QueryEntitledProductsResult(XAsyncBlock* a, XStoreProductQueryHandle* q) { return query_result(a, q); }
    // 11
    virtual HRESULT QueryProductForCurrentGameAsync(XStoreContextHandle, XAsyncBlock* a) {
        log_store("XStoreQueryProductForCurrentGameAsync: the game", S_OK);
        return async_now(a, &kIdQuery, "XStoreQueryProductForCurrentGameAsync", new HandleWork(HandleWork::kGameQuery));
    }
    virtual HRESULT QueryProductForCurrentGameResult(XAsyncBlock* a, XStoreProductQueryHandle* q) { return query_result(a, q); }
    virtual HRESULT QueryProductForPackageAsync(XStoreContextHandle, XStoreProductKind, const char* package, XAsyncBlock* a) {
        bool ours = package && !strcmp(package, package_identifier());
        return async_now(a, &kIdQuery, "XStoreQueryProductForPackageAsync", new HandleWork(ours ? HandleWork::kGameQuery : HandleWork::kQuery));
    }
    virtual HRESULT QueryProductForPackageResult(XAsyncBlock* a, XStoreProductQueryHandle* q) { return query_result(a, q); }
    // 15
    virtual HRESULT EnumerateProductsQuery(XStoreProductQueryHandle h, void* context, XStoreProductQueryCallback* cb) {
        auto q = reinterpret_cast<Query*>(h);
        if (!q || q->magic != 0x58535451 || !cb) return E_INVALIDARG;
        if (!q->game) return S_OK;
        std::string id = store_id();
        XStoreProduct p{};
        p.storeId = id.c_str();
        p.title = package_display_name();
        p.description = "";
        p.language = "";
        p.inAppOfferToken = "";
        static char empty[1] = "";
        p.linkUri = empty;
        p.productKind = XStoreProductKind::Game;
        p.price.currencyCode = "";
        p.hasDigitalDownload = true;
        p.isInUserCollection = true;
        cb(&p, context);
        return S_OK;
    }
    virtual bool ProductsQueryHasMorePages(XStoreProductQueryHandle) { return false; }
    virtual HRESULT ProductsQueryNextPageAsync(XStoreProductQueryHandle, XAsyncBlock*) { return E_INVALIDARG; }  // there is no next page
    virtual HRESULT ProductsQueryNextPageResult(XAsyncBlock* a, XStoreProductQueryHandle* q) { return query_result(a, q); }
    virtual void CloseProductsQueryHandle(XStoreProductQueryHandle h) {
        auto q = reinterpret_cast<Query*>(h);
        if (!q || q->magic != 0x58535451) return;
        q->magic = 0;
        delete q;
        --g_queries;
    }
    // 20
    virtual HRESULT AcquireLicenseForPackageAsync(XStoreContextHandle, const char* package, XAsyncBlock* a) {
        if (!package || strcmp(package, package_identifier()))
            return async_done(a, &kIdLicense, "XStoreAcquireLicenseForPackageAsync", HRESULT_FROM_WIN32(ERROR_NOT_FOUND), nullptr, 0);
        return async_now(a, &kIdLicense, "XStoreAcquireLicenseForPackageAsync", new HandleWork(HandleWork::kLicense));
    }
    virtual HRESULT AcquireLicenseForPackageResult(XAsyncBlock* a, XStoreLicenseHandle* out) {
        if (!out) return E_INVALIDARG;
        *out = nullptr;
        return async_get_result(a, &kIdLicense, sizeof *out, out, nullptr);
    }
    virtual bool IsLicenseValid(XStoreLicenseHandle h) { return h && reinterpret_cast<License*>(h)->magic == 0x5853544C; }
    virtual void CloseLicenseHandle(XStoreLicenseHandle h) {
        if (!IsLicenseValid(h)) return;
        reinterpret_cast<License*>(h)->magic = 0;
        delete reinterpret_cast<License*>(h);
        --g_licenses;
    }
    // 24
    virtual HRESULT CanAcquireLicenseForStoreIdAsync(XStoreContextHandle, const char* id, XAsyncBlock* a) {
        return can_license(a, id && store_id() == id);
    }
    virtual HRESULT CanAcquireLicenseForStoreIdResult(XAsyncBlock* a, XStoreCanAcquireLicenseResult* r) {
        return r ? async_get_result(a, &kIdCan, sizeof *r, r, nullptr) : E_INVALIDARG;
    }
    virtual HRESULT CanAcquireLicenseForPackageAsync(XStoreContextHandle, const char* package, XAsyncBlock* a) {
        return can_license(a, package && !strcmp(package, package_identifier()));
    }
    virtual HRESULT CanAcquireLicenseForPackageResult(XAsyncBlock* a, XStoreCanAcquireLicenseResult* r) {
        return r ? async_get_result(a, &kIdCan, sizeof *r, r, nullptr) : E_INVALIDARG;
    }
    // 28
    virtual HRESULT QueryGameLicenseAsync(XStoreContextHandle, XAsyncBlock* a) {
        XStoreGameLicense l{};
        std::string sku = store_id() + "/0010";
        strncpy_s(l.skuStoreId, sku.c_str(), _TRUNCATE);
        l.isActive = true;
        l.isTrial = false;
        l.isTrialOwnedByThisUser = false;
        l.isDiscLicense = false;
        log_store("XStoreQueryGameLicenseAsync: active, full", S_OK);
        return async_done(a, &kIdGameLicense, "XStoreQueryGameLicenseAsync", S_OK, &l, sizeof l);
    }
    virtual HRESULT QueryGameLicenseResult(XAsyncBlock* a, XStoreGameLicense* l) {
        return l ? async_get_result(a, &kIdGameLicense, sizeof *l, l, nullptr) : E_INVALIDARG;
    }
    virtual HRESULT QueryAddOnLicensesAsync(XStoreContextHandle, XAsyncBlock* a) {
        return async_done(a, &kIdAddOns, "XStoreQueryAddOnLicensesAsync", S_OK, nullptr, 0);
    }
    virtual HRESULT QueryAddOnLicensesResultCount(XAsyncBlock* a, uint32_t* count) { return count_of(a, count, sizeof(XStoreAddonLicense)); }
    virtual HRESULT QueryAddOnLicensesResult(XAsyncBlock* a, uint32_t count, XStoreAddonLicense* out) {
        return count ? async_get_result(a, &kIdAddOns, count * sizeof *out, out, nullptr) : async_get_status(a, false);
    }
    // 33
    virtual HRESULT QueryConsumableBalanceRemainingAsync(XStoreContextHandle, const char*, XAsyncBlock* a) {
        XStoreConsumableResult r{0};
        return async_done(a, &kIdConsumable, "XStoreQueryConsumableBalanceRemainingAsync", S_OK, &r, sizeof r);
    }
    virtual HRESULT QueryConsumableBalanceRemainingResult(XAsyncBlock* a, XStoreConsumableResult* r) {
        return r ? async_get_result(a, &kIdConsumable, sizeof *r, r, nullptr) : E_INVALIDARG;
    }
    virtual HRESULT ReportConsumableFulfillmentAsync(XStoreContextHandle, const char*, uint32_t, GUID, XAsyncBlock* a) { return network(a, &kIdConsumable); }
    virtual HRESULT ReportConsumableFulfillmentResult(XAsyncBlock* a, XStoreConsumableResult* r) {
        return r ? async_get_result(a, &kIdConsumable, sizeof *r, r, nullptr) : E_INVALIDARG;
    }
    // 37
    virtual HRESULT GetUserCollectionsIdAsync(XStoreContextHandle, const char*, const char*, XAsyncBlock* a) { return network(a, &kIdText); }
    virtual HRESULT GetUserCollectionsIdResultSize(XAsyncBlock* a, size_t* size) { return size ? async_get_result_size(a, size) : E_INVALIDARG; }
    virtual HRESULT GetUserCollectionsIdResult(XAsyncBlock* a, size_t size, char* out) { return async_get_result(a, &kIdText, size, out, nullptr); }
    virtual HRESULT GetUserPurchaseIdAsync(XStoreContextHandle, const char*, const char*, XAsyncBlock* a) { return network(a, &kIdText); }
    virtual HRESULT GetUserPurchaseIdResultSize(XAsyncBlock* a, size_t* size) { return size ? async_get_result_size(a, size) : E_INVALIDARG; }
    virtual HRESULT GetUserPurchaseIdResult(XAsyncBlock* a, size_t size, char* out) { return async_get_result(a, &kIdText, size, out, nullptr); }
    // 43
    virtual HRESULT QueryLicenseTokenAsync(XStoreContextHandle, const char**, size_t, const char*, XAsyncBlock* a) { return network(a, &kIdText); }
    virtual HRESULT QueryLicenseTokenResultSize(XAsyncBlock* a, size_t* size) { return size ? async_get_result_size(a, size) : E_INVALIDARG; }
    virtual HRESULT QueryLicenseTokenResult(XAsyncBlock* a, size_t size, char* out) { return async_get_result(a, &kIdText, size, out, nullptr); }
    virtual HRESULT Slot46() { return unknown_slot("XStore", 46); }
    virtual HRESULT Slot47() { return unknown_slot("XStore", 47); }
    virtual HRESULT Slot48() { return unknown_slot("XStore", 48); }
    // 49
    virtual HRESULT ShowPurchaseUIAsync(XStoreContextHandle, const char* id, const char*, const char*, XAsyncBlock* a) { return closed(a, "purchase", id); }
    virtual HRESULT ShowPurchaseUIResult(XAsyncBlock* a) { return async_get_result(a, &kIdUi, 0, nullptr, nullptr); }
    virtual HRESULT ShowRateAndReviewUIAsync(XStoreContextHandle, XAsyncBlock* a) {
        log_store("XStoreShowRateAndReviewUIAsync: not shown", E_ABORT);
        return async_done(a, &kIdRate, "XStoreShowRateAndReviewUIAsync", E_ABORT, nullptr, 0);
    }
    virtual HRESULT ShowRateAndReviewUIResult(XAsyncBlock* a, XStoreRateAndReviewResult* r) {
        if (r) r->wasUpdated = false;
        return async_get_result(a, &kIdRate, 0, nullptr, nullptr);
    }
    virtual HRESULT ShowRedeemTokenUIAsync(XStoreContextHandle, const char*, const char**, size_t, bool, XAsyncBlock* a) { return closed(a, "redeem token", ""); }
    virtual HRESULT ShowRedeemTokenUIResult(XAsyncBlock* a) { return async_get_result(a, &kIdUi, 0, nullptr, nullptr); }
    // 55
    virtual HRESULT QueryGameAndDlcPackageUpdatesAsync(XStoreContextHandle, XAsyncBlock* a) { return no_updates(a); }
    virtual HRESULT QueryGameAndDlcPackageUpdatesResultCount(XAsyncBlock* a, uint32_t* count) { return count_of(a, count, sizeof(XStorePackageUpdate)); }
    virtual HRESULT QueryGameAndDlcPackageUpdatesResult(XAsyncBlock* a, uint32_t count, XStorePackageUpdate* out) {
        return count ? async_get_result(a, &kIdUpdates, count * sizeof *out, out, nullptr) : async_get_status(a, false);
    }
    // 58
    virtual HRESULT DownloadPackageUpdatesAsync(XStoreContextHandle, const char**, size_t, XAsyncBlock* a) { return network(a, &kIdDownload); }
    virtual HRESULT DownloadPackageUpdatesResult(XAsyncBlock* a) { return async_get_result(a, &kIdDownload, 0, nullptr, nullptr); }
    virtual HRESULT DownloadAndInstallPackageUpdatesAsync(XStoreContextHandle, const char**, size_t, XAsyncBlock* a) { return network(a, &kIdDownload); }
    virtual HRESULT DownloadAndInstallPackageUpdatesResult(XAsyncBlock* a) { return async_get_result(a, &kIdDownload, 0, nullptr, nullptr); }
    virtual HRESULT DownloadAndInstallPackagesAsync(XStoreContextHandle, const char**, size_t, XAsyncBlock* a) { return network(a, &kIdDownload); }
    virtual HRESULT DownloadAndInstallPackagesResultCount(XAsyncBlock* a, uint32_t* count) {
        return count_of(a, count, XPACKAGE_IDENTIFIER_MAX_LENGTH);
    }
    virtual HRESULT DownloadAndInstallPackagesResult(XAsyncBlock* a, uint32_t count, char (*out)[XPACKAGE_IDENTIFIER_MAX_LENGTH]) {
        return count ? async_get_result(a, &kIdDownload, count * XPACKAGE_IDENTIFIER_MAX_LENGTH, out, nullptr) : async_get_status(a, false);
    }
    // 65
    virtual HRESULT QueryPackageIdentifier(const char* id, size_t size, char* out) {
        if (!id || store_id() != id) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        size_t n = strlen(package_identifier()) + 1;
        if (!out || size < n) return E_NOT_SUFFICIENT_BUFFER;
        memcpy(out, package_identifier(), n);
        return S_OK;
    }
    virtual HRESULT RegisterGameLicenseChanged(XStoreContextHandle, XTaskQueueHandle, void*, XStoreGameLicenseChangedCallback* cb, XTaskQueueRegistrationToken* t) {
        return cb ? token(t) : E_INVALIDARG;
    }
    virtual bool UnregisterGameLicenseChanged(XStoreContextHandle, XTaskQueueRegistrationToken t, bool) { return untoken(t); }
    virtual HRESULT RegisterPackageLicenseLost(XStoreLicenseHandle, XTaskQueueHandle, void*, XStorePackageLicenseLostCallback* cb, XTaskQueueRegistrationToken* t) {
        return cb ? token(t) : E_INVALIDARG;
    }
    virtual bool UnregisterPackageLicenseLost(XStoreLicenseHandle, XTaskQueueRegistrationToken t, bool) { return untoken(t); }
    // 70 (extension 60b09f4e): the struct comes by address (x64: a by-value struct larger than 8 bytes)
    virtual bool IsAvailabilityPurchasable(const XStoreAvailability*) { return false; }
    // 71 (extension 2d42fea5)
    virtual HRESULT AcquireLicenseForDurablesAsync(XStoreContextHandle, const char*, XAsyncBlock* a) {
        return async_done(a, &kIdLicense, "XStoreAcquireLicenseForDurablesAsync", HRESULT_FROM_WIN32(ERROR_NOT_FOUND), nullptr, 0);
    }
    virtual HRESULT AcquireLicenseForDurablesResult(XAsyncBlock* a, XStoreLicenseHandle* out) {
        if (out) *out = nullptr;
        return async_get_result(a, &kIdLicense, out ? sizeof *out : 0, out, nullptr);
    }
    // 73
    virtual HRESULT ShowAssociatedProductsUIAsync(XStoreContextHandle, const char* id, XStoreProductKind, XAsyncBlock* a) { return closed(a, "associated products", id); }
    virtual HRESULT ShowAssociatedProductsUIResult(XAsyncBlock* a) { return async_get_result(a, &kIdUi, 0, nullptr, nullptr); }
    virtual HRESULT ShowProductPageUIAsync(XStoreContextHandle, const char* id, XAsyncBlock* a) { return closed(a, "product page", id); }
    virtual HRESULT ShowProductPageUIResult(XAsyncBlock* a) { return async_get_result(a, &kIdUi, 0, nullptr, nullptr); }
    // 77 (extension 5c48dedf)
    virtual HRESULT QueryAssociatedProductsForStoreIdAsync(XStoreContextHandle, const char*, XStoreProductKind, uint32_t, XAsyncBlock* a) { return empty_query(a); }
    virtual HRESULT QueryAssociatedProductsForStoreIdResult(XAsyncBlock* a, XStoreProductQueryHandle* q) { return query_result(a, q); }
    virtual HRESULT QueryPackageUpdatesAsync(XStoreContextHandle, const char**, size_t, XAsyncBlock* a) { return no_updates(a); }
    virtual HRESULT QueryPackageUpdatesResultCount(XAsyncBlock* a, uint32_t* count) { return count_of(a, count, sizeof(XStorePackageUpdate)); }
    virtual HRESULT QueryPackageUpdatesResult(XAsyncBlock* a, uint32_t count, XStorePackageUpdate* out) {
        return count ? async_get_result(a, &kIdUpdates, count * sizeof *out, out, nullptr) : async_get_status(a, false);
    }
    // 82
    virtual HRESULT ShowGiftingUIAsync(XStoreContextHandle, const char* id, const char*, const char*, XAsyncBlock* a) { return closed(a, "gifting", id); }
    virtual HRESULT ShowGiftingUIResult(XAsyncBlock* a) { return async_get_result(a, &kIdUi, 0, nullptr, nullptr); }

private:
    static HRESULT empty_query(XAsyncBlock* a) { return async_now(a, &kIdQuery, "XStoreQuery...", new HandleWork(HandleWork::kQuery)); }
    static HRESULT query_result(XAsyncBlock* a, XStoreProductQueryHandle* q) {
        if (!q) return E_INVALIDARG;
        *q = nullptr;
        return async_get_result(a, &kIdQuery, sizeof *q, q, nullptr);
    }
    static HRESULT can_license(XAsyncBlock* a, bool ours) {
        XStoreCanAcquireLicenseResult r{};
        strncpy_s(r.licensableSku, "0010", _TRUNCATE);
        r.status = ours ? XStoreCanLicenseStatus::Licensable : XStoreCanLicenseStatus::NotLicensableToUser;
        return async_done(a, &kIdCan, "XStoreCanAcquireLicense...", S_OK, &r, sizeof r);
    }
    static HRESULT count_of(XAsyncBlock* a, uint32_t* count, size_t each) {
        if (!count) return E_INVALIDARG;
        *count = 0;
        size_t size = 0;
        HRESULT hr = async_get_result_size(a, &size);
        if (SUCCEEDED(hr)) *count = uint32_t(size / each);
        return hr;
    }
    static HRESULT network(XAsyncBlock* a, const void* id) {
        log_store("XStore call that needs the store service", E_GAMESTORE_NETWORK_ERROR);
        return async_done(a, id, "XStore (network)", E_GAMESTORE_NETWORK_ERROR, nullptr, 0);
    }
    static HRESULT closed(XAsyncBlock* a, const char* what, const char* id) {
        xl::log("runtime: XStore %s UI ('%s'): not shown, completed as closed (E_ABORT)", what, id ? id : "");
        return async_done(a, &kIdUi, "XStoreShow...UI", E_ABORT, nullptr, 0);
    }
    static HRESULT no_updates(XAsyncBlock* a) { return async_done(a, &kIdUpdates, "XStoreQuery...PackageUpdates", S_OK, nullptr, 0); }
};

// --- XGameUi ------------------------------------------------------------------------------------------------------------
HRESULT not_shown(XAsyncBlock* a, const char* what, const char* text = nullptr) {
    long n = ++g_dialogs;
    if (n <= 64) xl::log("runtime: XGameUi %s%s%s%s: not shown (no UI), completed as closed (E_ABORT)", what, text ? " '" : "", text ? text : "",
                         text ? "'" : "");
    return async_done(a, &kIdUi, "XGameUi", E_ABORT, nullptr, 0);
}

class GameUi {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    // 3
    virtual HRESULT ShowMessageDialogAsync(XAsyncBlock* a, const char* title, const char* content, const char*, const char*, const char*,
                                           XGameUiMessageDialogButton, XGameUiMessageDialogButton cancel) {
        // As if the user pressed the cancel button at once (the dialog's documented way out).
        long n = ++g_dialogs;
        if (n <= 64) xl::log("runtime: XGameUiShowMessageDialogAsync('%s': '%s'): not shown; answered with the cancel button %u", title ? title : "",
                             content ? content : "", unsigned(cancel));
        return async_done(a, &kIdUi, "XGameUiShowMessageDialogAsync", S_OK, &cancel, sizeof cancel);
    }
    virtual HRESULT ShowMessageDialogResult(XAsyncBlock* a, XGameUiMessageDialogButton* button) {
        return button ? async_get_result(a, &kIdUi, sizeof *button, button, nullptr) : E_INVALIDARG;
    }
    virtual HRESULT ShowSendGameInviteAsync(XAsyncBlock* a) { return not_shown(a, "ShowSendGameInvite"); }
    virtual HRESULT ShowSendGameInviteResult(XAsyncBlock* a) { return result(a); }
    virtual HRESULT ShowPlayerProfileCardAsync(XAsyncBlock* a) { return not_shown(a, "ShowPlayerProfileCard"); }
    virtual HRESULT ShowPlayerProfileCardResult(XAsyncBlock* a) { return result(a); }
    // 9
    virtual HRESULT ShowAchievementsAsync(XAsyncBlock* a) { return not_shown(a, "ShowAchievements"); }
    virtual HRESULT ShowAchievementsResult(XAsyncBlock* a) { return result(a); }
    virtual HRESULT ShowPlayerPickerAsync(XAsyncBlock* a, XUserHandle, const char* prompt) { return not_shown(a, "ShowPlayerPicker", prompt); }
    virtual HRESULT ShowPlayerPickerResultCount(XAsyncBlock* a, uint32_t* count) {
        if (count) *count = 0;
        return result(a);
    }
    virtual HRESULT ShowPlayerPickerResult(XAsyncBlock* a, uint32_t, uint64_t*, uint32_t* used) {
        if (used) *used = 0;
        return result(a);
    }
    // 14
    virtual HRESULT ShowErrorDialogAsync(XAsyncBlock* a, HRESULT error, const char* context) {
        long n = ++g_dialogs;
        if (n <= 64) xl::log("runtime: XGameUiShowErrorDialogAsync(%#lx, '%s'): not shown, completed (S_OK)", error, context ? context : "");
        return async_done(a, &kIdUi, "XGameUiShowErrorDialogAsync", S_OK, nullptr, 0);
    }
    virtual HRESULT ShowErrorDialogResult(XAsyncBlock* a) { return result(a); }
    virtual HRESULT SetNotificationPositionHint(uint32_t) { return S_OK; }
    virtual HRESULT ShowTextEntryAsync(XAsyncBlock* a, const char* title, const char* description) {
        std::string text = std::string(title ? title : "") + " / " + (description ? description : "");
        return not_shown(a, "ShowTextEntry", text.c_str());
    }
    virtual HRESULT ShowTextEntryResultSize(XAsyncBlock* a, uint32_t* size) {
        if (size) *size = 0;
        return result(a);
    }
    virtual HRESULT ShowTextEntryResult(XAsyncBlock* a, uint32_t, char*, uint32_t* used) {
        if (used) *used = 0;
        return result(a);
    }
    virtual HRESULT Slot20() { return unknown_slot("XGameUi", 20); }
    virtual HRESULT Slot21() { return unknown_slot("XGameUi", 21); }
    virtual HRESULT Slot22() { return unknown_slot("XGameUi", 22); }
    virtual HRESULT Slot23() { return unknown_slot("XGameUi", 23); }
    // 24
    virtual HRESULT ShowWebAuthenticationAsync(XAsyncBlock* a, XUserHandle, const char* uri) { return not_shown(a, "ShowWebAuthentication", uri); }
    virtual HRESULT ShowWebAuthenticationResultSize(XAsyncBlock* a, size_t* size) {
        if (size) *size = 0;
        return result(a);
    }
    virtual HRESULT ShowWebAuthenticationResult(XAsyncBlock* a, size_t, void*, void** data, size_t* used) {
        if (data) *data = nullptr;
        if (used) *used = 0;
        return result(a);
    }
    virtual HRESULT ShowWebAuthenticationWithOptionsAsync(XAsyncBlock* a, XUserHandle, const char* uri) {
        return not_shown(a, "ShowWebAuthenticationWithOptions", uri);
    }
    virtual HRESULT ShowManageSpaceAsync(XAsyncBlock* a) { return not_shown(a, "ShowManageSpace"); }
    virtual HRESULT ShowManageSpaceResult(XAsyncBlock* a) { return result(a); }
    // 30
    virtual HRESULT ShowMultiplayerActivityGameInviteAsync(XAsyncBlock* a) { return not_shown(a, "ShowMultiplayerActivityGameInvite"); }
    virtual HRESULT ShowMultiplayerActivityGameInviteResult(XAsyncBlock* a) { return result(a); }
    virtual HRESULT Slot32() { return unknown_slot("XGameUi", 32); }
    virtual HRESULT Slot33() { return unknown_slot("XGameUi", 33); }
    // 34: the in-game text entry (an on-screen keyboard): none here; the title takes keys from its own input
    virtual HRESULT TextEntryOpen(const void*, uint32_t, const char*, uint32_t, void** handle) {
        if (handle) *handle = nullptr;
        static std::atomic<long> said{0};
        if (said++ == 0) xl::log("runtime: XGameUiTextEntryOpen: no on-screen keyboard here (E_NOTIMPL)");
        return E_NOTIMPL;
    }
    virtual void TextEntryClose(void*) {}
    virtual HRESULT TextEntryGetState(void*) { return E_INVALIDARG; }
    virtual HRESULT TextEntryGetExtents(void*) { return E_INVALIDARG; }
    virtual HRESULT TextEntryUpdatePositionHint(void*) { return E_INVALIDARG; }
    virtual HRESULT TextEntryUpdateVisibility(void*) { return E_INVALIDARG; }
    // 40
    virtual HRESULT ShowStateShareAsync(XAsyncBlock* a) { return not_shown(a, "ShowStateShare"); }
    virtual HRESULT ShowStateShareResult(XAsyncBlock* a) { return result(a); }
    // 42: the PC's hooks for a title's own UI: accepted; nothing ever calls them (no system UI is raised)
    virtual HRESULT SetUiCallbacks(const void*, bool) { return S_OK; }
    virtual HRESULT SetMessageDialogUiResponse(void*, uint32_t) { return E_INVALIDARG; }
    virtual HRESULT SetPlayerPickerUiResponse(void*, uint32_t, const uint64_t*) { return E_INVALIDARG; }
    virtual HRESULT SetTextEntryUiResponse(void*, const char*) { return E_INVALIDARG; }
    virtual HRESULT SetPlayerProfileCardUiResponse(void*) { return E_INVALIDARG; }
    virtual HRESULT SetSendGameInviteUiResponse(void*) { return E_INVALIDARG; }
    virtual HRESULT SetAchievementsUiResponse(void*) { return E_INVALIDARG; }
    virtual HRESULT SetMultiplayerActivityGameInviteUiResponse(void*) { return E_INVALIDARG; }
    virtual HRESULT SetErrorDialogUiResponse(void*) { return E_INVALIDARG; }

private:
    static HRESULT result(XAsyncBlock* a) { return async_get_result(a, &kIdUi, 0, nullptr, nullptr); }
};

// --- events, invites, activation, broadcast ----------------------------------------------------------------------------
class GameEvents {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    virtual HRESULT Write(XUserHandle, const char*, const char*, const char* name, const char*, const char*) {
        long n = ++g_events;
        if (n <= 16) xl::log("runtime: XGameEventWrite('%s'): counted, dropped (no service)%s", name ? name : "", n == 16 ? "; further ones only counted" : "");
        return S_OK;
    }
};

class Invites {  // 0651aae2 (slots 3, 4) and its extension 014d1cc3 (5..7)
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    virtual HRESULT RegisterForEvent(XTaskQueueHandle, void*, void* cb, XTaskQueueRegistrationToken* t) { return cb ? token(t) : E_INVALIDARG; }
    virtual bool UnregisterForEvent(XTaskQueueRegistrationToken t, bool) { return untoken(t); }
    virtual HRESULT RegisterForPendingEvent(XTaskQueueHandle, void*, void* cb, XTaskQueueRegistrationToken* t) { return cb ? token(t) : E_INVALIDARG; }
    virtual bool UnregisterForPendingEvent(XTaskQueueRegistrationToken t, bool) { return untoken(t); }
    virtual HRESULT AcceptPendingInvite(const char*) { return E_INVALIDARG; }  // there is none
};

class Activation {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    virtual HRESULT RegisterForEvent(XTaskQueueHandle, void*, void* cb, XTaskQueueRegistrationToken* t) { return cb ? token(t) : E_INVALIDARG; }
    virtual bool UnregisterForEvent(XTaskQueueRegistrationToken t, bool) { return untoken(t); }
    virtual HRESULT AcceptPendingInvite(const char*) { return E_INVALIDARG; }
};

class Broadcast {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    virtual bool IsAppBroadcasting() { return false; }
    virtual HRESULT ShowUI(XUserHandle) {
        xl::log("runtime: XAppBroadcastShowUI: not shown (no UI)");
        return S_OK;
    }
    virtual HRESULT GetStatus(XUserHandle, void* status) {
        if (!status) return E_INVALIDARG;
        memset(status, 0, 9);            // XAppBroadcastStatus: nine bools, all false ...
        static_cast<bool*>(status)[8] = true;  // ... except isDisabledBySystem
        return S_OK;
    }
    virtual HRESULT RegisterIsAppBroadcastingChanged(XTaskQueueHandle, void*, void* cb, XTaskQueueRegistrationToken* t) { return cb ? token(t) : E_INVALIDARG; }
    virtual bool UnregisterIsAppBroadcastingChanged(XTaskQueueRegistrationToken t, bool) { return untoken(t); }
    // 8..18: capture metadata (markers in recorded clips): accepted and dropped, nothing records here
    virtual HRESULT MetadataAddStringEvent() { return S_OK; }
    virtual HRESULT MetadataAddInt32Event() { return S_OK; }
    virtual HRESULT MetadataAddDoubleEvent() { return S_OK; }
    virtual HRESULT MetadataStartStringState() { return S_OK; }
    virtual HRESULT MetadataStartInt32State() { return S_OK; }
    virtual HRESULT MetadataStartDoubleState() { return S_OK; }
    virtual HRESULT MetadataStopState() { return S_OK; }
    virtual HRESULT MetadataStopAllStates() { return S_OK; }
    virtual HRESULT MetadataRemainingStorageBytesAvailable(uint64_t* bytes) {
        if (!bytes) return E_INVALIDARG;
        *bytes = 1u << 20;
        return S_OK;
    }
    virtual HRESULT RegisterMetadataPurged(XTaskQueueHandle, void*, void* cb, XTaskQueueRegistrationToken* t) { return cb ? token(t) : E_INVALIDARG; }
    virtual bool UnregisterMetadataPurged(XTaskQueueRegistrationToken t, bool) { return untoken(t); }
};

// XNetworking (37e56907/bf2346b2, slots 3..20): the offline console's answers. The host's would report this PC's real
// internet access, and a title that is told "internet" goes on to its own online services through its own HTTP
// stack (the host's winhttp) with a user that has no token. Offline: the network is initialised, no connectivity.
// GULFSTREAM_NETWORK=host gives the host's interface instead (for a run that is meant to see the real network).
class Networking {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    // 3: the console's preferred port for multiplayer traffic
    virtual HRESULT QueryPreferredLocalUdpMultiplayerPort(uint16_t* port) {
        if (!port) return E_INVALIDARG;
        *port = 3074;
        return S_OK;
    }
    virtual HRESULT QueryPreferredLocalUdpMultiplayerPortAsync(XAsyncBlock* a) {
        uint16_t port = 3074;
        return async_done(a, &kIdPort, "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync", S_OK, &port, sizeof port);
    }
    virtual HRESULT QueryPreferredLocalUdpMultiplayerPortAsyncResult(XAsyncBlock* a, uint16_t* port) {
        return port ? async_get_result(a, &kIdPort, sizeof *port, port, nullptr) : E_INVALIDARG;
    }
    virtual HRESULT RegisterPreferredLocalUdpMultiplayerPortChanged(XTaskQueueHandle, void*, void* cb, XTaskQueueRegistrationToken* t) {
        return cb ? token(t) : E_INVALIDARG;
    }
    virtual bool UnregisterPreferredLocalUdpMultiplayerPortChanged(XTaskQueueRegistrationToken t, bool) { return untoken(t); }
    // 8
    virtual HRESULT QuerySecurityInformationForUrlAsync(const char* url, XAsyncBlock* a) { return unreachable(a, url); }
    virtual HRESULT QuerySecurityInformationForUrlAsyncResultSize(XAsyncBlock* a, size_t* size) { return size ? async_get_result_size(a, size) : E_INVALIDARG; }
    virtual HRESULT QuerySecurityInformationForUrlAsyncResult(XAsyncBlock* a, size_t, size_t* used, uint8_t*, void** info) {
        if (used) *used = 0;
        if (info) *info = nullptr;
        return async_get_result(a, &kIdSecurity, 0, nullptr, nullptr);
    }
    virtual HRESULT QuerySecurityInformationForUrlUtf16Async(const wchar_t*, XAsyncBlock* a) { return unreachable(a, "(utf-16)"); }
    virtual HRESULT QuerySecurityInformationForUrlUtf16AsyncResultSize(XAsyncBlock* a, size_t* size) {
        return size ? async_get_result_size(a, size) : E_INVALIDARG;
    }
    virtual HRESULT QuerySecurityInformationForUrlUtf16AsyncResult(XAsyncBlock* a, size_t, size_t* used, uint8_t*, void** info) {
        if (used) *used = 0;
        if (info) *info = nullptr;
        return async_get_result(a, &kIdSecurity, 0, nullptr, nullptr);
    }
    virtual HRESULT VerifyServerCertificate(void*, const void*) { return HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE); }
    // 15
    virtual HRESULT GetConnectivityHint(void* out) {
        if (!out) return E_INVALIDARG;
        struct Hint {
            uint32_t level, cost, iana;
            bool initialized, approaching, over, roaming;
        } hint{1 /* None */, 0 /* Unknown */, 0, true, false, false, false};
        static std::atomic<long> said{0};
        if (said++ == 0) xl::log("runtime: XNetworkingGetConnectivityHint (ours) -> initialised, no connectivity (offline; GULFSTREAM_NETWORK=host for the real one)");
        memcpy(out, &hint, sizeof hint);
        return S_OK;
    }
    virtual HRESULT RegisterConnectivityHintChanged(XTaskQueueHandle, void*, void* cb, XTaskQueueRegistrationToken* t) { return cb ? token(t) : E_INVALIDARG; }
    virtual bool UnregisterConnectivityHintChanged(XTaskQueueRegistrationToken t, bool) { return untoken(t); }
    virtual HRESULT QueryConfigurationSetting(uint32_t setting, uint64_t* value) {
        if (!value) return E_INVALIDARG;
        *value = 0;
        static std::atomic<long> said{0};
        if (said++ < 4) xl::log("TODO runtime: XNetworkingQueryConfigurationSetting(%u): no settings kept (E_NOTIMPL)", setting);
        return E_NOTIMPL;
    }
    virtual HRESULT SetConfigurationSetting(uint32_t, uint64_t) { return S_OK; }
    virtual HRESULT QueryStatistics(uint32_t, void*) { return E_NOTIMPL; }

private:
    static HRESULT unreachable(XAsyncBlock* a, const char* url) {
        static std::atomic<long> said{0};
        if (said++ < 4) xl::log("runtime: XNetworkingQuerySecurityInformationForUrlAsync('%s') -> network unreachable (offline)", url ? url : "");
        return async_done(a, &kIdSecurity, "XNetworkingQuerySecurityInformationForUrlAsync", HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE), nullptr, 0);
    }
};

Networking g_networking;
Store g_store;
GameUi g_game_ui;
GameEvents g_game_events;
Invites g_invites;
Activation g_activation;
Broadcast g_broadcast;

bool same(const GUID& a, const GUID& b) { return !memcmp(&a, &b, sizeof(GUID)); }

struct Entry {
    GUID provider;
    GUID iid;
    void* object;
};
const Entry kEntries[] = {
    {{0x0dd112ac, 0x7c24, 0x448c, {0xb9, 0x2b, 0x39, 0x60, 0xfb, 0x5b, 0xd3, 0x0c}}, {0xb09d803c, 0x2414, 0x4a05, {0x82, 0xc6, 0x66, 0xdf, 0xdc, 0x9e, 0x9a, 0x44}}, &g_store},
    {{0x0dd112ac, 0x7c24, 0x448c, {0xb9, 0x2b, 0x39, 0x60, 0xfb, 0x5b, 0xd3, 0x0c}}, {0x60b09f4e, 0x1b85, 0x45b1, {0x82, 0x6c, 0x16, 0x91, 0x18, 0xe2, 0x30, 0xe1}}, &g_store},
    {{0x0dd112ac, 0x7c24, 0x448c, {0xb9, 0x2b, 0x39, 0x60, 0xfb, 0x5b, 0xd3, 0x0c}}, {0x2d42fea5, 0xe71d, 0x4b76, {0x97, 0xcd, 0xc5, 0x0a, 0xfb, 0xb3, 0xae, 0x5d}}, &g_store},
    {{0x0dd112ac, 0x7c24, 0x448c, {0xb9, 0x2b, 0x39, 0x60, 0xfb, 0x5b, 0xd3, 0x0c}}, {0x5c48dedf, 0x0b67, 0x4492, {0xa4, 0xb5, 0x68, 0x29, 0xb8, 0xe7, 0x96, 0xe1}}, &g_store},
    {{0xdfcd4649, 0x4ff8, 0x4043, {0xba, 0x07, 0x35, 0xd6, 0x07, 0xdf, 0x98, 0xb0}}, {0xeaf669df, 0x5542, 0x4590, {0x99, 0xa3, 0x8d, 0xc0, 0x61, 0xf8, 0x37, 0xcc}}, &g_game_ui},
    {{0xbbfbdcc7, 0xbfe7, 0x409b, {0xa5, 0xca, 0xed, 0xf0, 0x54, 0x96, 0x0b, 0x4d}}, {0xbbfbdcc7, 0xbfe7, 0x409b, {0xa5, 0xca, 0xed, 0xf0, 0x54, 0x96, 0x0b, 0x4d}}, &g_game_events},
    {{0x0651aae2, 0x4012, 0x4077, {0xbf, 0x84, 0x8b, 0x90, 0x97, 0x09, 0x0e, 0x2c}}, {0x0651aae2, 0x4012, 0x4077, {0xbf, 0x84, 0x8b, 0x90, 0x97, 0x09, 0x0e, 0x2c}}, &g_invites},
    {{0x0651aae2, 0x4012, 0x4077, {0xbf, 0x84, 0x8b, 0x90, 0x97, 0x09, 0x0e, 0x2c}}, {0x014d1cc3, 0xbcfe, 0x41ff, {0xb2, 0xf0, 0xe1, 0xef, 0x07, 0x15, 0x58, 0x28}}, &g_invites},
    {{0x7f0fe8b8, 0xe075, 0x49ab, {0x9a, 0xa7, 0xa1, 0xe0, 0x65, 0x48, 0x9a, 0x9e}}, {0x2e4f76fe, 0x0fc7, 0x461e, {0xab, 0x4a, 0xa4, 0x49, 0x94, 0x34, 0xc3, 0xcf}}, &g_activation},
    {{0x186d5592, 0xa72d, 0x45fb, {0x95, 0x60, 0x11, 0xae, 0xd0, 0xe6, 0x64, 0x7a}}, {0x186d5592, 0xa72d, 0x45fb, {0x95, 0x60, 0x11, 0xae, 0xd0, 0xe6, 0x64, 0x7a}}, &g_broadcast},
};

}  // namespace

void* offline_interface(const GUID& provider, const GUID& iid, bool* family) {
    *family = false;
    static const bool host_network = [] {
        wchar_t v[8] = L"";
        return GetEnvironmentVariableW(L"GULFSTREAM_NETWORK", v, 8) && !_wcsicmp(v, L"host");
    }();
    const GUID net_provider = {0x37e56907, 0x2f10, 0x41e8, {0xb7, 0x2f, 0x36, 0xed, 0xb1, 0x85, 0x33, 0x1a}};
    const GUID net = {0xbf2346b2, 0x39af, 0x4658, {0xb5, 0xea, 0x44, 0x71, 0x3c, 0x7e, 0x83, 0xb3}};
    if (same(provider, net_provider) && !host_network) {
        *family = true;
        return same(iid, net) ? &g_networking : nullptr;
    }
    for (const Entry& e : kEntries) {
        if (!same(provider, e.provider)) continue;
        *family = true;
        if (same(iid, e.iid)) return e.object;
    }
    return nullptr;
}

long offline_handles_open() { return g_contexts.load() + g_queries.load() + g_licenses.load() + g_tokens.load(); }

void offline_summary() {
    xl::log("runtime: offline (ours): store %ld contexts, %ld queries, %ld licences open; %ld registrations open; %ld dialogs not shown; %ld game events dropped",
            g_contexts.load(), g_queries.load(), g_licenses.load(), g_tokens.load(), g_dialogs.load(), g_events.load());
}

}  // namespace rt
