// xapu.dll: the console's audio processing unit client (SDK mf_x/xapu.h; docs reference\audio\xapu and
// features\console\audio\overviews\xapu-overview*.md): Opus packets in, 48 kHz float PCM out, per stream.
//
// What the title does (seen in its code): XApuConnect(DecodeOpus, 256 streams, 2 queued commands per stream,
// 0x104000 bytes of workspace = 320 B input + 3840 B output per stream), then per voice Activate, a Process per
// 20 ms packet, Deactivate, polling XApuGetResultCount / XApuDequeueResult.
//
// Design:
//   - XApuEnqueueCommand copies the command (its size by type) into the client's ring under a lock held for the
//     copy, and wakes the client's worker with WakeByAddressSingle (no system call while the worker runs). A
//     stream may have at most maxQueuedCommandsPerStream commands whose results are not dequeued yet
//     (XAPU_E_QUEUE_FULL), so the result ring, sized like the command ring, never overflows.
//   - One worker thread per connection plays the hardware: it takes commands in order (results come out in the
//     order of the commands: the default FIFO ordering), decodes with Windows' own Opus decoder (opus_mf.cpp), writes
//     the PCM straight into the title's output buffer and queues the result. The game thread never decodes.
//   - Decoders are pooled by channel count: Activate takes one (or makes one on the worker), Deactivate resets it
//     and gives it back. At most as many exist as streams are active at once.
//   - Disconnect joins the worker before it returns: nothing of ours touches title memory afterwards.
//   Revenge decodes in the caller's thread and XCL decodes inline in XApuEnqueueCommand; both cost the game thread
//   the decode. Process types other than DecodeOpus are refused at Connect with a TODO line (E_NOTIMPL).
#define WIN32_LEAN_AND_MEAN
#include "xl.h"
#include "opus_mf.h"

#include <objbase.h>
#include <mf_x/xapu.h>
#include <synchapi.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>

#pragma comment(lib, "synchronization.lib")
#pragma comment(lib, "ole32.lib")

namespace {

using Count = std::atomic<uint64_t>;
struct Counters {
    Count clients_live, streams_active, commands, rejected, queue_full, results, decode_errors;
    Count packets, frames_out, decode_ticks, decode_ticks_max, workspace_bytes, decoders_made;
} g_n;
void add(Count& c, uint64_t v) { c.fetch_add(v, std::memory_order_relaxed); }
double g_ns_per_tick = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1e9 / double(f.QuadPart);
}();
uint64_t ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return uint64_t(t.QuadPart);
}

constexpr uint32_t kMaxCommandBytes = sizeof(XApuDecodeConvertCommand);
static_assert(sizeof(XApuCommandId) == 24 && sizeof(XApuDecodeConvertActivateCommand) == 56 &&
              sizeof(XApuDecodeConvertCommand) == 64 && sizeof(XApuResult) == 80, "xapu.h layout");

struct Command {
    uint8_t bytes[kMaxCommandBytes];
    const XApuCommandId& id() const { return *(const XApuCommandId*)bytes; }
};

struct Stream {
    bool active = false;
    uint32_t channels = 0;
    uint32_t pending = 0;            // commands whose results are not dequeued yet
    xapu::OpusDecoder* decoder = nullptr;
};

}  // namespace

struct XAPU {
    XApuConnectInputParameters params{};
    void* workspace = nullptr;
    HANDLE event = nullptr;
    Stream* streams = nullptr;
    SRWLOCK lock = SRWLOCK_INIT;     // the rings and the pending counts
    Command* commands = nullptr;
    XApuResult* results = nullptr;
    uint32_t capacity = 0;
    uint32_t cmd_head = 0, cmd_count = 0, res_head = 0, res_count = 0;
    uint32_t total_commands = 0, total_results = 0;
    std::atomic<uint32_t> wake{0};
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> idle{0};
    HANDLE thread = nullptr;
    xapu::OpusDecoder* pool[2][64] = {};   // free decoders by channel count (1, 2)
    uint32_t pool_count[2] = {};
    float* scratch = nullptr;              // one packet's PCM before frames are dropped / deinterleaved
    xapu::OpusOutput output;               // the decoders' shared output sample (worker thread only)
    uint32_t output_bytes = 0;
};

namespace {

uint32_t command_size(XApuCommandType t) {
    switch (t) {
    case XApuCommandType::Activate: return sizeof(XApuDecodeConvertActivateCommand);
    case XApuCommandType::Process: return sizeof(XApuDecodeConvertCommand);
    case XApuCommandType::Deactivate:
    case XApuCommandType::Reset: return sizeof(XApuCommandId);
    default: return 0;   // None, Notify ("not used"): refused
    }
}

xapu::OpusDecoder* take_decoder(XAPU* c, uint32_t channels) {
    uint32_t k = channels - 1;
    if (c->pool_count[k]) return c->pool[k][--c->pool_count[k]];
    auto* d = new (std::nothrow) xapu::OpusDecoder();
    if (!d) return nullptr;
    if (!d->open(channels)) {
        delete d;
        return nullptr;
    }
    add(g_n.decoders_made, 1);
    if (d->output_bytes() > c->output_bytes) {   // the first decoder (or a bigger demand): (re)make the shared output
        if (!c->output.open(d->output_bytes())) {
            d->close();
            delete d;
            return nullptr;
        }
        c->output_bytes = d->output_bytes();
    }
    return d;
}
void give_decoder(XAPU* c, xapu::OpusDecoder* d) {
    uint32_t k = d->channels() - 1;
    if (c->pool_count[k] < 64 && d->reset()) {
        c->pool[k][c->pool_count[k]++] = d;
    } else {
        d->close();
        delete d;
    }
}

// GULFSTREAM_XAPU_DUMP=<file>: every command of every stream, as the worker runs it, for measurements (decode
// continuity, timing): records of {u32 magic 'XAPD', u32 type, u32 stream, u32 first, u32 count, u32 in bytes,
// u32 out frames, u32 channels, i64 time in us since the first record, i32 error} + packet bytes + output floats.
// Written on the worker thread (a measurement switch: it costs the worker a file write per command).
FILE* g_dump = nullptr;
uint64_t g_dump_t0 = 0;
void dump(const XApuCommandId& id, const XApuDecodeConvertCommand* p, uint32_t channels, const XApuResult& r) {
    if (!g_dump) return;
    uint64_t now = ticks();
    if (!g_dump_t0) g_dump_t0 = now;
    struct {
        uint32_t magic, type, stream, first, count, in_bytes, out_frames, channels;
        int64_t us;
        int32_t error;
    } h{0x44504158, uint32_t(id.type), id.streamIndex, p ? p->firstFrameIndex : 0, p ? p->frameCount : 0,
        p ? p->inputDataLength : 0, r.outputFrameCount, channels, int64_t(double(now - g_dump_t0) * g_ns_per_tick / 1000.0),
        int32_t(r.errorCode)};
    fwrite(&h, sizeof h, 1, g_dump);
    if (p) {
        fwrite(p->inputData, 1, p->inputDataLength, g_dump);
        fwrite(p->outputData, 1, size_t(r.outputFrameCount) * channels * sizeof(float), g_dump);
    }
    fflush(g_dump);
}

// The worker: one command -> one result.
void execute(XAPU* c, const Command& cmd, XApuResult& r) {
    const XApuCommandId& id = cmd.id();
    memset(&r, 0, sizeof r);
    r.id = id;
    r.errorCode = S_OK;
    Stream& s = c->streams[id.streamIndex];
    uint64_t t0 = ticks();
    static long logged[6];
    uint32_t type = uint32_t(id.type);
    if (type < 6 && _InterlockedIncrement(&logged[type]) <= 3) {
        const uint32_t* w = (const uint32_t*)cmd.bytes;
        xl::log("xapu: command type %u stream %u seq %u options %#x: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
                type, id.streamIndex, id.sequence, uint32_t(id.options), w[6], w[7], w[8], w[9], w[10], w[11], w[12],
                w[13], w[14], w[15]);
    }
    switch (id.type) {
    case XApuCommandType::Activate: {
        const auto& a = *(const XApuDecodeConvertActivateCommand*)cmd.bytes;
        if (s.active) { r.errorCode = XAPU_E_ALREADY_ACTIVE; break; }
        if (a.channelCount != 1 && a.channelCount != 2) { r.errorCode = E_INVALIDARG; break; }
        s.decoder = take_decoder(c, a.channelCount);
        if (!s.decoder) { r.errorCode = XAPU_E_NO_DEVICE_RESOURCES; break; }
        s.active = true;
        s.channels = a.channelCount;
        add(g_n.streams_active, 1);
        break;
    }
    case XApuCommandType::Deactivate:
        if (!s.active) break;   // nothing to release
        give_decoder(c, s.decoder);
        s.decoder = nullptr;
        s.active = false;
        g_n.streams_active.fetch_sub(1, std::memory_order_relaxed);
        break;
    case XApuCommandType::Reset:
        if (s.active && !s.decoder->reset()) r.errorCode = XAPU_E_PROCESSING_ERROR;
        break;
    case XApuCommandType::Process: {
        const auto& p = *(const XApuDecodeConvertCommand*)cmd.bytes;
        r.inputData = p.inputData;
        r.inputDataLength = p.inputDataLength;
        r.outputData = p.outputData;
        if (!s.active) { r.errorCode = XAPU_E_INVALID_COMMAND; break; }
        int frames = s.decoder->decode((const uint8_t*)p.inputData, p.inputDataLength, c->scratch,
                                       xapu::OpusDecoder::kMaxFrames, c->output);
        add(g_n.packets, 1);
        if (frames < 0) {
            r.errorCode = XAPU_E_BAD_OPUS_PACKET;
            add(g_n.decode_errors, 1);
            break;
        }
        uint32_t first = p.firstFrameIndex < uint32_t(frames) ? p.firstFrameIndex : uint32_t(frames);
        uint32_t n = uint32_t(frames) - first;
        if (n > p.frameCount) n = p.frameCount;
        uint32_t bytes = n * s.channels * sizeof(float);
        if (bytes > p.maxOutputDataLength) {
            r.errorCode = XAPU_E_BUFFER_TOO_SMALL;
            n = p.maxOutputDataLength / (s.channels * sizeof(float));
            bytes = n * s.channels * sizeof(float);
        }
        const float* src = c->scratch + size_t(first) * s.channels;
        float* dst = (float*)p.outputData;
        if (s.channels == 2 && (uint32_t(c->params.options) & uint32_t(XApuConnectOptions::DeinterleavedOutput))) {
            for (uint32_t i = 0; i < n; i++) {
                dst[i] = src[2 * i];
                dst[n + i] = src[2 * i + 1];
            }
        } else {
            memcpy(dst, src, bytes);
        }
        r.outputFrameCount = n;
        r.outputDataLength = bytes;
        r.state = XApuStateOptions::None;
        add(g_n.frames_out, n);
        break;
    }
    default:
        r.errorCode = XAPU_E_INVALID_COMMAND;
        break;
    }
    dump(id, id.type == XApuCommandType::Process ? (const XApuDecodeConvertCommand*)cmd.bytes : nullptr, s.channels, r);
    uint64_t dt = ticks() - t0;
    r.totalExecutionTime = uint64_t(double(dt) * g_ns_per_tick / 1000.0);
    if (id.type == XApuCommandType::Process) {
        add(g_n.decode_ticks, dt);
        if (dt > g_n.decode_ticks_max.load(std::memory_order_relaxed)) g_n.decode_ticks_max.store(dt);
    }
}

DWORD WINAPI worker_main(void* arg) {
    XAPU* c = (XAPU*)arg;
    SetThreadDescription(GetCurrentThread(), L"gulfstream xapu");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (!c->stop.load(std::memory_order_acquire)) {
        uint32_t seen = c->wake.load(std::memory_order_acquire);
        for (;;) {
            Command cmd;
            AcquireSRWLockExclusive(&c->lock);
            bool have = c->cmd_count != 0;
            if (have) {
                cmd = c->commands[c->cmd_head];
                c->cmd_head = (c->cmd_head + 1) % c->capacity;
                c->cmd_count--;
            }
            ReleaseSRWLockExclusive(&c->lock);
            if (!have) break;
            XApuResult r;
            execute(c, cmd, r);
            AcquireSRWLockExclusive(&c->lock);
            c->results[(c->res_head + c->res_count) % c->capacity] = r;
            c->res_count++;
            c->total_results++;
            ReleaseSRWLockExclusive(&c->lock);
            add(g_n.results, 1);
            if (c->event && (uint32_t(cmd.id().options) & uint32_t(XApuCommandOptions::SignalOnCompletion)))
                SetEvent(c->event);
        }
        c->idle.store(1, std::memory_order_release);
        if (c->wake.load(std::memory_order_acquire) == seen && !c->stop.load(std::memory_order_acquire))
            WaitOnAddress(&c->wake, &seen, sizeof seen, INFINITE);
        c->idle.store(0, std::memory_order_release);
    }
    CoUninitialize();
    return 0;
}

void destroy(XAPU* c) {
    if (c->thread) {
        c->stop.store(true, std::memory_order_release);
        c->wake.fetch_add(1);
        WakeByAddressAll(&c->wake);
        WaitForSingleObject(c->thread, INFINITE);
        CloseHandle(c->thread);
    }
    if (c->streams) {
        for (uint32_t i = 0; i < c->params.maxStreamCount; i++) {
            if (c->streams[i].decoder) {
                c->streams[i].decoder->close();
                delete c->streams[i].decoder;
                g_n.streams_active.fetch_sub(1);
            }
        }
    }
    for (uint32_t k = 0; k < 2; k++) {
        for (uint32_t i = 0; i < c->pool_count[k]; i++) {
            c->pool[k][i]->close();
            delete c->pool[k][i];
        }
    }
    c->output.close();
    if (c->workspace) {
        VirtualFree(c->workspace, 0, MEM_RELEASE);
        g_n.workspace_bytes.fetch_sub(c->params.baseDataLength);
    }
    if (c->event) CloseHandle(c->event);
    delete[] c->streams;
    delete[] c->commands;
    delete[] c->results;
    delete[] c->scratch;
    delete c;
}

void report(const char* when) {
    auto v = [](const Count& c) { return (unsigned long long)c.load(std::memory_order_relaxed); };
    if (!v(g_n.commands) && !v(g_n.clients_live)) return;
    xl::log("xapu counters (%s): clients %llu, streams active %llu, decoders made %llu (live %ld), commands %llu "
            "(%llu rejected, %llu queue full), results %llu; packets %llu (%llu bad), %llu frames out; decode %.2f us "
            "per packet (max %.1f us); workspace %llu KiB",
            when, v(g_n.clients_live), v(g_n.streams_active), v(g_n.decoders_made), xapu::g_decoders_live,
            v(g_n.commands), v(g_n.rejected), v(g_n.queue_full), v(g_n.results), v(g_n.packets), v(g_n.decode_errors),
            v(g_n.frames_out), v(g_n.packets) ? double(v(g_n.decode_ticks)) * g_ns_per_tick / 1e3 / double(v(g_n.packets)) : 0.0,
            double(v(g_n.decode_ticks_max)) * g_ns_per_tick / 1e3, v(g_n.workspace_bytes) >> 10);
}

}  // namespace

STDAPI XApuConnect(XApuConnectInputParameters* params, XApuConnectOutputParameters* data, XApuHandle* handle) {
    if (handle) *handle = nullptr;
    if (data) *data = XApuConnectOutputParameters{};
    if (!params || !data || !handle) return E_INVALIDARG;
    xl::log("xapu!XApuConnect(type %u, %u streams, %u commands each, workspace %#x, max frames %u, options %#x)",
            uint32_t(params->processType), params->maxStreamCount, params->maxQueuedCommandsPerStream,
            params->baseDataLength, params->maxFrameCountPerOutput, uint32_t(params->options));
    if (params->maxStreamCount < 1 || params->maxStreamCount > 500 || params->maxQueuedCommandsPerStream < 1 ||
        params->maxQueuedCommandsPerStream > 16) {
        return E_INVALIDARG;
    }
    if (params->processType != XApuProcessType::DecodeOpus) {
        // TODO: DecodeConvertOpus and ConvertPCM (sample-rate conversion with pitch ramps) are not written.
        xl::log("TODO xapu: process type %u (sample-rate conversion) not written: E_NOTIMPL", uint32_t(params->processType));
        return params->processType == XApuProcessType::None ? E_INVALIDARG : E_NOTIMPL;
    }
    static bool mf = xapu::OpusDecoder::startup();
    static bool dump_opened = [] {
        wchar_t path[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"GULFSTREAM_XAPU_DUMP", path, MAX_PATH);
        if (n && n < MAX_PATH) {
            g_dump = _wfsopen(path, L"wb", 0x40 /* _SH_DENYNO */);
            xl::log("xapu: MEASUREMENT every command dumped to '%ls'%s", path, g_dump ? "" : " (cannot be written)");
        }
        return true;
    }();
    (void)dump_opened;
    if (!mf) return XAPU_E_NO_DEVICE_RESOURCES;
    XAPU* c = new (std::nothrow) XAPU();
    if (!c) return E_OUTOFMEMORY;
    c->params = *params;
    c->capacity = params->maxStreamCount * params->maxQueuedCommandsPerStream;
    c->streams = new (std::nothrow) Stream[params->maxStreamCount];
    c->commands = new (std::nothrow) Command[c->capacity];
    c->results = new (std::nothrow) XApuResult[c->capacity];
    c->scratch = new (std::nothrow) float[xapu::OpusDecoder::kMaxFrames * 2];
    if (params->baseDataLength) {
        c->workspace = VirtualAlloc(nullptr, params->baseDataLength, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (c->workspace) add(g_n.workspace_bytes, params->baseDataLength);
    }
    if (uint32_t(params->options) & uint32_t(XApuConnectOptions::EnableResultReadyEvent))
        c->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!c->streams || !c->commands || !c->results || !c->scratch || (params->baseDataLength && !c->workspace)) {
        destroy(c);
        return E_OUTOFMEMORY;
    }
    c->thread = CreateThread(nullptr, 0, worker_main, c, 0, nullptr);
    if (!c->thread) {
        destroy(c);
        return E_OUTOFMEMORY;
    }
    add(g_n.clients_live, 1);
    data->baseData = c->workspace;
    data->resultReadyEvent = c->event;
    *handle = c;
    xl::log("xapu: connected %p, workspace %p", c, c->workspace);
    return S_OK;
}

STDAPI XApuDisconnect(XApuHandle handle) {
    if (!handle) return E_INVALIDARG;
    xl::log("xapu!XApuDisconnect(%p)", handle);
    destroy(handle);
    g_n.clients_live.fetch_sub(1);
    report("disconnect");
    return S_OK;
}

STDAPI XApuEnqueueCommand(XApuHandle c, XApuCommandId* command, uint32_t* totalCommandCount) {
    if (!c || !command) return E_INVALIDARG;
    uint32_t bytes = command_size(command->type);
    if (!bytes) {
        add(g_n.rejected, 1);
        return XAPU_E_INVALID_COMMAND;
    }
    if (command->streamIndex >= c->params.maxStreamCount) {
        add(g_n.rejected, 1);
        return XAPU_E_INVALID_STREAM_INDEX;
    }
    AcquireSRWLockExclusive(&c->lock);
    Stream& s = c->streams[command->streamIndex];
    if (s.pending >= c->params.maxQueuedCommandsPerStream) {
        ReleaseSRWLockExclusive(&c->lock);
        add(g_n.queue_full, 1);
        return XAPU_E_QUEUE_FULL;
    }
    Command& slot = c->commands[(c->cmd_head + c->cmd_count) % c->capacity];
    memcpy(slot.bytes, command, bytes);
    if (bytes < kMaxCommandBytes) memset(slot.bytes + bytes, 0, kMaxCommandBytes - bytes);
    c->cmd_count++;
    s.pending++;
    uint32_t total = ++c->total_commands;
    ReleaseSRWLockExclusive(&c->lock);
    if (totalCommandCount) *totalCommandCount = total;
    add(g_n.commands, 1);
    c->wake.fetch_add(1, std::memory_order_acq_rel);
    if (c->idle.load(std::memory_order_acquire)) WakeByAddressSingle(&c->wake);
    return S_OK;
}

STDAPI XApuDequeueResult(XApuHandle c, XApuResult* result) {
    if (!c || !result) return E_INVALIDARG;
    AcquireSRWLockExclusive(&c->lock);
    if (!c->res_count) {
        ReleaseSRWLockExclusive(&c->lock);
        return XAPU_E_PENDING_RESULTS;
    }
    *result = c->results[c->res_head];
    c->res_head = (c->res_head + 1) % c->capacity;
    c->res_count--;
    c->streams[result->id.streamIndex].pending--;
    ReleaseSRWLockExclusive(&c->lock);
    return S_OK;
}

STDAPI_(uint32_t) XApuGetResultCount(XApuHandle c, uint32_t* totalResultCount) {
    if (!c) {
        if (totalResultCount) *totalResultCount = 0;
        return 0;
    }
    uint32_t n = *(volatile uint32_t*)&c->res_count;
    if (totalResultCount) *totalResultCount = *(volatile uint32_t*)&c->total_results;
    return n;
}

STDAPI XApuGetUtilization(XApuProcessType processType, uint32_t channelCount, XApuUtilization* u) {
    if (!u || processType == XApuProcessType::None || (channelCount != 1 && channelCount != 2)) return E_INVALIDARG;
    // The host has no fixed number of decoder engines; report the console's documented maximum of 500 streams.
    uint64_t active = g_n.streams_active.load();
    u->maximumStreamCount = 500;
    u->availableStreamCount = active >= 500 ? 0 : uint32_t(500 - active);
    return S_OK;
}

// For xapu_test.exe.
extern "C" __declspec(dllexport) void XlApuCounters(uint64_t out[8]) {
    out[0] = g_n.clients_live.load();
    out[1] = g_n.streams_active.load();
    out[2] = uint64_t(xapu::g_decoders_live);
    out[3] = g_n.workspace_bytes.load();
    out[4] = g_n.packets.load();
    out[5] = g_n.decode_ticks.load();
    out[6] = g_n.decode_errors.load();
    out[7] = uint64_t(g_ns_per_tick * 1000.0);
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) report("at exit");
    return TRUE;
}
