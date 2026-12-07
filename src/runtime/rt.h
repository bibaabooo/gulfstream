// Inside xgameruntime.dll (ours): what the pieces that answer the title themselves share.
//
// Asynchronous calls: the title's XAsyncBlock, its task queues and XAsyncGetStatus/GetResult stay the HOST's
// (interface 073b7dcb..., in-process code, no account, no UI). Our providers are plain XAsyncProvider callbacks
// handed to the host's XAsyncBegin, the documented way for any library to complete a title's async block
// (XAsyncProvider.h). So the title waits, polls, dispatches its queues and gets its completion callbacks exactly as
// it would with the host's own providers, and there is no second async machinery to keep consistent with the first.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <XAsync.h>
#include <XAsyncProvider.h>
#include <XTaskQueue.h>

namespace rt {

// The host's object for an interface (nullptr when the host has none). Not counted, not traced; kept for the run.
void* host_interface(const GUID& iid);

// The host's XAsync functions (slots of interface 073b7dcb..., as the title's runtime library calls them).
HRESULT async_begin(XAsyncBlock* async, void* context, const void* identity, const char* name, XAsyncProvider* provider);
HRESULT async_schedule(XAsyncBlock* async, uint32_t delay_ms);
void async_complete(XAsyncBlock* async, HRESULT result, size_t required_size);
HRESULT async_get_result(XAsyncBlock* async, const void* identity, size_t size, void* buffer, size_t* used);
HRESULT async_get_status(XAsyncBlock* async, bool wait);
HRESULT async_get_result_size(XAsyncBlock* async, size_t* size);

// The common case of ours: the answer is known at the call. Starts the title's async block on the host with a
// provider that holds a copy of `result` (size bytes) and completes it at once with `hr` (the title's completion
// callback runs on its queue as usual). The copy is freed when the host cleans the block up (counter `live`).
HRESULT async_done(XAsyncBlock* async, const void* identity, const char* name, HRESULT hr, const void* result, size_t size);

// Work that takes time (file I/O of saves): `work` runs on the title's queue's worker port (DoWork) and returns the
// result code and size; `result` copies the result into the title's buffer (GetResult); `cleanup` frees context.
struct Work {
    virtual HRESULT run(size_t* result_size) = 0;    // DoWork
    virtual void result(void* buffer, size_t size) {}  // GetResult
    virtual ~Work() = default;
};
HRESULT async_run(XAsyncBlock* async, const void* identity, const char* name, Work* work);  // takes ownership
// The same with `work` run at the call (its result() still runs when the title asks for the result).
HRESULT async_now(XAsyncBlock* async, const void* identity, const char* name, Work* work);

struct Counters {
    std::atomic<long> async_live{0}, async_started{0}, async_failed_begin{0};
};
Counters& counters();

// Our one local user (rt_user.cpp). Handles other interfaces receive (saves, store) are checked here.
struct User;
bool is_our_user(const void* handle);
uint64_t user_xuid();
const char* user_gamertag();
long user_handles_open();          // handles the title holds (back to 0 when it closed all)
long user_registrations_open();    // change-event registrations still in place

// Our objects for an interface of the user family, or nullptr.
void* user_interface(const GUID& provider, const GUID& iid, bool* family);
void user_summary();
// Our objects for XGame / XSystem / XLauncher (rt_system.cpp), or nullptr.
void* system_interface(const GUID& provider, const GUID& iid, bool* family);
// XPackage (rt_package.cpp); install monitors and registrations open.
void* package_interface(const GUID& provider, const GUID& iid, bool* family);
long package_handles_open();
const char* package_identifier();    // from the title's MicrosoftGame.config
const char* package_store_id();
const char* package_display_name();
// XStore, XGameUi, XGameEvent, XGameInvite, XGameActivation, XAppBroadcast (rt_offline.cpp).
void* offline_interface(const GUID& provider, const GUID& iid, bool* family);
long offline_handles_open();
void offline_summary();
// XGameSave / XGameSaveFiles (rt_save.cpp).
void* save_interface(const GUID& provider, const GUID& iid, bool* family);
long save_handles_open();
void save_test_fail_before_rename(bool on);
void save_summary();

}  // namespace rt
