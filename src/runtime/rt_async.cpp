// Our providers on the host's XAsync (see rt.h for why the async machinery stays the host's).
#include "rt.h"
#include "xl.h"
#include <cstdlib>
#include <cstring>

namespace rt {

Counters& counters() {
    static Counters c;
    return c;
}

namespace {

constexpr GUID kAsync = {0x073b7dcb, 0x1fcf, 0x4030, {0x94, 0xbe, 0xe3, 0xc9, 0xeb, 0x62, 0x34, 0x28}};

// Slots of the host's async interface, as the SDK's runtime library calls them (tools\rtslots.py).
enum : unsigned { kGetStatus = 3, kGetResultSize = 4, kBegin = 7, kSchedule = 9, kComplete = 10, kGetResult = 11 };

void** async_vtable(void** self) {
    static void* object = host_interface(kAsync);
    *self = object;
    return object ? *static_cast<void***>(object) : nullptr;
}

struct Op {
    Work* work;
    bool done_at_start;  // the result was computed at the call (async_done) or on the worker (async_run)
};

HRESULT CALLBACK provider(XAsyncOp op, const XAsyncProviderData* data) {
    Op* o = static_cast<Op*>(data->context);
    switch (op) {
    case XAsyncOp::Begin:
        return o->done_at_start ? S_OK : async_schedule(data->async, 0);
    case XAsyncOp::DoWork: {
        size_t size = 0;
        HRESULT hr = o->work->run(&size);
        async_complete(data->async, hr, SUCCEEDED(hr) ? size : 0);
        return S_OK;
    }
    case XAsyncOp::GetResult:
        o->work->result(data->buffer, data->bufferSize);
        return S_OK;
    case XAsyncOp::Cancel:
        return S_OK;  // nothing of ours runs long enough to be cancelled half-way; the host completes it as aborted
    case XAsyncOp::Cleanup:
        delete o->work;
        delete o;
        --counters().async_live;
        return S_OK;
    }
    return S_OK;
}

struct Bytes final : Work {
    HRESULT hr;
    size_t size;
    unsigned char* bytes;
    Bytes(HRESULT h, const void* p, size_t n) : hr(h), size(n), bytes(n ? static_cast<unsigned char*>(malloc(n)) : nullptr) {
        if (n) memcpy(bytes, p, n);
    }
    ~Bytes() override { free(bytes); }
    HRESULT run(size_t* out) override {
        *out = size;
        return hr;
    }
    void result(void* buffer, size_t n) override {
        if (buffer && bytes) memcpy(buffer, bytes, n < size ? n : size);
    }
};

HRESULT start(XAsyncBlock* async, const void* identity, const char* name, Work* work, bool now) {
    if (!async) {
        delete work;
        return E_INVALIDARG;
    }
    Op* o = new Op{work, now};
    ++counters().async_live;
    ++counters().async_started;
    HRESULT hr = async_begin(async, o, identity, name, provider);
    if (FAILED(hr)) {
        // XAsyncBegin did not take the block: no Cleanup will come.
        ++counters().async_failed_begin;
        --counters().async_live;
        delete work;
        delete o;
        xl::log("runtime: XAsyncBegin for %s failed: %#lx", name ? name : "?", hr);
        return hr;
    }
    if (now) {
        size_t size = 0;
        HRESULT result = work->run(&size);
        async_complete(async, result, SUCCEEDED(result) ? size : 0);
    }
    return S_OK;
}

}  // namespace

HRESULT async_begin(XAsyncBlock* async, void* context, const void* identity, const char* name, XAsyncProvider* p) {
    void* self;
    void** vt = async_vtable(&self);
    if (!vt) return E_NOTIMPL;
    using Fn = HRESULT (*)(void*, XAsyncBlock*, void*, const void*, const char*, XAsyncProvider*);
    return reinterpret_cast<Fn>(vt[kBegin])(self, async, context, identity, name, p);
}

HRESULT async_schedule(XAsyncBlock* async, uint32_t delay_ms) {
    void* self;
    void** vt = async_vtable(&self);
    if (!vt) return E_NOTIMPL;
    using Fn = HRESULT (*)(void*, XAsyncBlock*, uint32_t);
    return reinterpret_cast<Fn>(vt[kSchedule])(self, async, delay_ms);
}

void async_complete(XAsyncBlock* async, HRESULT result, size_t required_size) {
    void* self;
    void** vt = async_vtable(&self);
    if (!vt) return;
    using Fn = void (*)(void*, XAsyncBlock*, HRESULT, size_t);
    reinterpret_cast<Fn>(vt[kComplete])(self, async, result, required_size);
}

HRESULT async_get_result(XAsyncBlock* async, const void* identity, size_t size, void* buffer, size_t* used) {
    void* self;
    void** vt = async_vtable(&self);
    if (!vt) return E_NOTIMPL;
    using Fn = HRESULT (*)(void*, XAsyncBlock*, const void*, size_t, void*, size_t*);
    return reinterpret_cast<Fn>(vt[kGetResult])(self, async, identity, size, buffer, used);
}

HRESULT async_get_result_size(XAsyncBlock* async, size_t* size) {
    void* self;
    void** vt = async_vtable(&self);
    if (!vt) return E_NOTIMPL;
    using Fn = HRESULT (*)(void*, XAsyncBlock*, size_t*);
    return reinterpret_cast<Fn>(vt[kGetResultSize])(self, async, size);
}

HRESULT async_get_status(XAsyncBlock* async, bool wait) {
    void* self;
    void** vt = async_vtable(&self);
    if (!vt) return E_NOTIMPL;
    using Fn = HRESULT (*)(void*, XAsyncBlock*, bool);
    return reinterpret_cast<Fn>(vt[kGetStatus])(self, async, wait);
}

HRESULT async_done(XAsyncBlock* async, const void* identity, const char* name, HRESULT hr, const void* result, size_t size) {
    return start(async, identity, name, new Bytes(hr, result, SUCCEEDED(hr) ? size : 0), true);
}

HRESULT async_run(XAsyncBlock* async, const void* identity, const char* name, Work* work) {
    return start(async, identity, name, work, false);
}

HRESULT async_now(XAsyncBlock* async, const void* identity, const char* name, Work* work) {
    return start(async, identity, name, work, true);
}

}  // namespace rt
