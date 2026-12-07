// chad.dll: XDSP, the console's audio DSP (SDK mf_x/xdspaudio.h; docs reference\audio\xdspaudio and
// features\console\audio\overviews\xdsp-overview*.md; samples SimpleXDSPConv / SimpleXDSPFFT).
//
// What the title does (seen in its code): XDspConnectWithMaximumStreamLimit(its buffer, 0x60000 bytes, 30 s of
// impulse responses, 128 streams, 1 channel), then XDspActivate / XDspSubmitCommand per stream and polls each
// stream's XDspStatus.
//
// Design:
//   - XDspSubmitCommand copies the command into the stream's ring (64 commands; XDSP_E_QUEUE_FULL when full) and
//     wakes the connection's worker (WakeByAddressSingle). One worker thread per connection runs the commands of
//     all its streams in submission order and then advances the stream's lastProcessedCommandSequence (release
//     store): the title's polling sees a block only when its output is complete. The game thread never computes.
//   - Convolution: uniform partitioned overlap-save. The impulse response is cut into partitions of blockFrameCount
//     samples, each transformed once at activation (FFT of 2 x block); per block: one forward FFT of the input, a
//     complex multiply-add per partition over a frequency-domain delay line, one inverse FFT. Cost per block grows
//     with the impulse response length / block, not with its square. The impulse response is taken as time-domain
//     float samples, as the SDK's convolution sample passes it (the reference page speaks of complex values).
//   - Forward / inverse FFT streams: blockFrameCount real samples <-> blockFrameCount complex bins (re, im pairs,
//     or magnitude, phase with EnablePolarFormat); the forward transform is not scaled, the inverse by 1/N.
//   - XDspDeactivate answers XDSP_E_PENDING_RESULTS while commands of the stream are not processed;
//     XDspDisconnect answers XDSP_E_NOT_ALL_HANDLES_DEACTIVATED while streams are active, and joins the worker:
//     nothing of ours touches title memory after it returns.
#define WIN32_LEAN_AND_MEAN
#include "xl.h"
#include "fft.h"

#include <mf_x/xdspaudio.h>
#include <synchapi.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <new>

#pragma comment(lib, "synchronization.lib")

namespace {

using Count = std::atomic<uint64_t>;
struct Counters {
    Count clients_live, streams_live, commands, rejected, queue_full, blocks, block_ticks, block_ticks_max, bytes_live;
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

constexpr uint32_t kQueue = 64;

float* alloc_floats(size_t n) {
    float* p = (float*)_aligned_malloc(n * sizeof(float), 64);
    if (p) {
        memset(p, 0, n * sizeof(float));
        add(g_n.bytes_live, n * sizeof(float));
    }
    return p;
}
void free_floats(float*& p, size_t n) {
    if (p) {
        _aligned_free(p);
        g_n.bytes_live.fetch_sub(n * sizeof(float));
    }
    p = nullptr;
}

}  // namespace

struct XDSPStream {
    XDSPClient* client = nullptr;
    XDspActivationParameters params{};
    XDspStatus status{};
    XDspCommand ring[kQueue];
    uint32_t head = 0, count = 0;        // under the client's lock
    std::atomic<uint32_t> submitted{0};  // sequence numbers start at 1
    // Convolution state: per IR channel P partitions of 2B complex bins; per input channel a delay line of P
    // spectra and the previous input block.
    uint32_t block = 0, partitions = 0, ir_channels = 0, in_channels = 0;
    float* ir = nullptr;      // [ir_channels][P][2B complex]
    float* fdl = nullptr;     // [in_channels][P][2B complex]
    float* prev = nullptr;    // [in_channels][B]
    uint32_t fdl_pos = 0;
    size_t ir_floats = 0, fdl_floats = 0, prev_floats = 0;
    xdsp::Fft fft;
};

struct XDSPClient {
    float* base = nullptr;
    uint32_t base_bytes = 0, aggregate_seconds = 0, max_streams = 0, max_channels = 0;
    uint64_t ir_frames_live = 0;          // against aggregate_seconds * 48000
    SRWLOCK lock = SRWLOCK_INIT;
    XDSPStream** streams = nullptr;       // active streams (max_streams slots)
    uint32_t stream_count = 0;
    std::atomic<uint32_t> wake{0};
    std::atomic<uint32_t> idle{0};
    std::atomic<bool> stop{false};
    HANDLE thread = nullptr;
    float* work = nullptr;                // worker scratch: 2 x 2B complex
    uint32_t work_floats = 0;
};

namespace {

bool in_base(const XDSPClient* c, const float* p, uint32_t floats) {
    return p && p >= c->base && (const uint8_t*)(p + floats) <= (const uint8_t*)c->base + c->base_bytes &&
           (uintptr_t(p) & 15) == 0;
}

// One convolution block for one channel pair (input channel ic, IR channel rc) -> out (B samples, stride ostride).
void convolve_channel(XDSPStream* s, float* work, const float* in, uint32_t istride, uint32_t ic, uint32_t rc,
                      float* out, uint32_t ostride, bool new_input) {
    const uint32_t B = s->block, N = 2 * B, P = s->partitions;
    float* X = work;            // 2B complex
    float* Y = work + 2 * N;    // 2B complex
    float* fdl = s->fdl + size_t(ic) * P * 2 * N;
    if (new_input) {
        // Overlap-save: [previous block | this block], transformed into the delay line's newest slot.
        float* prev = s->prev + size_t(ic) * B;
        for (uint32_t i = 0; i < B; i++) {
            X[2 * i] = prev[i];
            X[2 * i + 1] = 0;
            float v = in[size_t(i) * istride];
            X[2 * (B + i)] = v;
            X[2 * (B + i) + 1] = 0;
            prev[i] = v;
        }
        s->fft.forward(X);
        memcpy(fdl + size_t(s->fdl_pos) * 2 * N, X, sizeof(float) * 2 * N);
    }
    memset(Y, 0, sizeof(float) * 2 * N);
    const float* ir = s->ir + size_t(rc) * P * 2 * N;
    for (uint32_t p = 0; p < P; p++) {
        uint32_t slot = (s->fdl_pos + P - p) % P;   // input p blocks ago meets partition p
        const float* a = fdl + size_t(slot) * 2 * N;
        const float* h = ir + size_t(p) * 2 * N;
        for (uint32_t k = 0; k < N; k++) {
            float ar = a[2 * k], ai = a[2 * k + 1], hr = h[2 * k], hi = h[2 * k + 1];
            Y[2 * k] += ar * hr - ai * hi;
            Y[2 * k + 1] += ar * hi + ai * hr;
        }
    }
    s->fft.inverse(Y);   // scaled by 1/N
    for (uint32_t i = 0; i < B; i++) out[size_t(i) * ostride] = Y[2 * (B + i)];
}

void run_convolution(XDSPStream* s, const XDspCommand& c, float* work) {
    const uint32_t B = s->block;
    const bool deint = (uint32_t(s->params.options) & uint32_t(XDspActivationOptions::Deinterleaved)) != 0;
    const uint32_t ch = s->in_channels;
    for (uint32_t ic = 0; ic < ch; ic++) {
        const float* in = c.inputBlockBuffer + (deint ? size_t(ic) * B : ic);
        float* out = c.outputBlockBuffer + (deint ? size_t(ic) * B : ic);
        uint32_t stride = deint ? 1 : ch;
        convolve_channel(s, work, in, stride, ic, s->ir_channels == 2 ? ic : 0, out, stride, true);
    }
    s->fdl_pos = (s->fdl_pos + 1) % s->partitions;
    if (c.beginScale != 1.0f || c.endScale != 1.0f) {
        float step = (c.endScale - c.beginScale) / float(B);
        for (uint32_t ic = 0; ic < ch; ic++) {
            float* out = c.outputBlockBuffer + (deint ? size_t(ic) * B : ic);
            uint32_t stride = deint ? 1 : ch;
            for (uint32_t i = 0; i < B; i++) out[size_t(i) * stride] *= c.beginScale + float(i) * step;
        }
    }
}

void run_fft(XDSPStream* s, const XDspCommand& c, float* work) {
    const uint32_t N = s->block;
    const bool polar = (uint32_t(s->params.options) & uint32_t(XDspActivationOptions::EnablePolarFormat)) != 0;
    if (s->params.type == XDspProcessType::ForwardFourierTransform) {
        for (uint32_t i = 0; i < N; i++) {
            float v = c.inputBlockBuffer[i];
            if (c.blockBufferMultiplier) v *= c.blockBufferMultiplier[i];
            work[2 * i] = v;
            work[2 * i + 1] = 0;
        }
        s->fft.forward(work);
        for (uint32_t k = 0; k < N; k++) {
            float re = work[2 * k], im = work[2 * k + 1];
            if (polar) {
                c.outputBlockBuffer[2 * k] = sqrtf(re * re + im * im);
                c.outputBlockBuffer[2 * k + 1] = atan2f(im, re);
            } else {
                c.outputBlockBuffer[2 * k] = re;
                c.outputBlockBuffer[2 * k + 1] = im;
            }
        }
    } else {
        for (uint32_t k = 0; k < N; k++) {
            float a = c.inputBlockBuffer[2 * k], b = c.inputBlockBuffer[2 * k + 1];
            work[2 * k] = polar ? a * cosf(b) : a;
            work[2 * k + 1] = polar ? a * sinf(b) : b;
        }
        s->fft.inverse(work);
        for (uint32_t i = 0; i < N; i++) c.outputBlockBuffer[i] = work[2 * i];
    }
}

DWORD WINAPI worker_main(void* arg) {
    XDSPClient* c = (XDSPClient*)arg;
    SetThreadDescription(GetCurrentThread(), L"gulfstream xdsp");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    while (!c->stop.load(std::memory_order_acquire)) {
        uint32_t seen = c->wake.load(std::memory_order_acquire);
        bool any = true;
        while (any) {
            any = false;
            for (uint32_t i = 0;; i++) {
                AcquireSRWLockShared(&c->lock);
                XDSPStream* s = i < c->stream_count ? c->streams[i] : nullptr;
                bool have = s && s->count;
                XDspCommand cmd{};
                if (have) cmd = s->ring[s->head];
                ReleaseSRWLockShared(&c->lock);
                if (!s) break;
                if (!have) continue;
                uint64_t t0 = ticks();
                if (s->params.type == XDspProcessType::Convolution) run_convolution(s, cmd, c->work);
                else run_fft(s, cmd, c->work);
                uint64_t dt = ticks() - t0;
                add(g_n.blocks, 1);
                add(g_n.block_ticks, dt);
                if (dt > g_n.block_ticks_max.load(std::memory_order_relaxed)) g_n.block_ticks_max.store(dt);
                AcquireSRWLockExclusive(&c->lock);
                s->head = (s->head + 1) % kQueue;
                s->count--;
                // Release: the output is written before the title can see the sequence. Inside the lock: once the
                // count is 0 XDspDeactivate may free the stream.
                std::atomic_ref<uint32_t>(s->status.lastProcessedCommandSequence).fetch_add(1, std::memory_order_release);
                ReleaseSRWLockExclusive(&c->lock);
                any = true;
            }
        }
        c->idle.store(1, std::memory_order_release);
        if (c->wake.load(std::memory_order_acquire) == seen && !c->stop.load(std::memory_order_acquire))
            WaitOnAddress(&c->wake, &seen, sizeof seen, INFINITE);
        c->idle.store(0, std::memory_order_release);
    }
    return 0;
}

void free_stream(XDSPStream* s) {
    free_floats(s->ir, s->ir_floats);
    free_floats(s->fdl, s->fdl_floats);
    free_floats(s->prev, s->prev_floats);
    s->fft.close();
    delete s;
    g_n.streams_live.fetch_sub(1);
}

void report(const char* when) {
    auto v = [](const Count& c) { return (unsigned long long)c.load(std::memory_order_relaxed); };
    if (!v(g_n.commands) && !v(g_n.clients_live)) return;
    xl::log("xdsp counters (%s): clients %llu, streams %llu, commands %llu (%llu rejected, %llu queue full), blocks "
            "%llu at %.2f us each (max %.1f us), memory %llu KiB + FFT tables %lld KiB",
            when, v(g_n.clients_live), v(g_n.streams_live), v(g_n.commands), v(g_n.rejected), v(g_n.queue_full),
            v(g_n.blocks), v(g_n.blocks) ? double(v(g_n.block_ticks)) * g_ns_per_tick / 1e3 / double(v(g_n.blocks)) : 0.0,
            double(v(g_n.block_ticks_max)) * g_ns_per_tick / 1e3, v(g_n.bytes_live) >> 10, (long long)xdsp::g_fft_bytes >> 10);
}

}  // namespace

STDAPI XDspConnectWithMaximumStreamLimit(float* baseBuffer, uint32_t baseBufferLength,
                                         uint32_t aggregateImpulseResponseInSeconds, uint32_t maximumStreamCount,
                                         uint32_t maximumChannelCount, XDspClientHandle* handle) {
    if (handle) *handle = nullptr;
    xl::log("chad!XDspConnectWithMaximumStreamLimit(%p, %#x bytes, %u s of impulse responses, %u streams, %u channels)",
            baseBuffer, baseBufferLength, aggregateImpulseResponseInSeconds, maximumStreamCount, maximumChannelCount);
    if (!baseBuffer || !handle || baseBufferLength < 65536 || baseBufferLength > 500u * 1024 * 1024 ||
        !maximumStreamCount || maximumChannelCount < 1 || maximumChannelCount > 2) {
        return E_INVALIDARG;
    }
    XDSPClient* c = new (std::nothrow) XDSPClient();
    if (!c) return E_OUTOFMEMORY;
    c->base = baseBuffer;
    c->base_bytes = baseBufferLength;
    c->aggregate_seconds = aggregateImpulseResponseInSeconds;
    c->max_streams = maximumStreamCount;
    c->max_channels = maximumChannelCount;
    c->streams = new (std::nothrow) XDSPStream*[maximumStreamCount]();
    c->work_floats = 4 * 2 * 4096;   // two 2B-complex buffers for B up to 2048 (FFT streams: N up to 2048)
    c->work = alloc_floats(c->work_floats);
    if (c->streams && c->work) c->thread = CreateThread(nullptr, 0, worker_main, c, 0, nullptr);
    if (!c->thread) {
        free_floats(c->work, c->work_floats);
        delete[] c->streams;
        delete c;
        return E_OUTOFMEMORY;
    }
    add(g_n.clients_live, 1);
    *handle = c;
    return S_OK;
}

STDAPI XDspConnect(float* baseBuffer, uint32_t baseBufferLength, uint32_t aggregateImpulseResponseInSeconds,
                   XDspClientHandle* handle) {
    return XDspConnectWithMaximumStreamLimit(baseBuffer, baseBufferLength, aggregateImpulseResponseInSeconds, 64, 2,
                                             handle);
}

STDAPI XDspDisconnect(XDspClientHandle c) {
    if (!c) return E_INVALIDARG;
    if (c->stream_count) return XDSP_E_NOT_ALL_HANDLES_DEACTIVATED;
    c->stop.store(true, std::memory_order_release);
    c->wake.fetch_add(1);
    WakeByAddressAll(&c->wake);
    WaitForSingleObject(c->thread, INFINITE);
    CloseHandle(c->thread);
    free_floats(c->work, c->work_floats);
    delete[] c->streams;
    delete c;
    g_n.clients_live.fetch_sub(1);
    report("disconnect");
    return S_OK;
}

STDAPI XDspActivate(XDspClientHandle c, XDspActivationParameters* p, XDspStatus** status, XDspStreamHandle* handle) {
    if (status) *status = nullptr;
    if (handle) *handle = nullptr;
    if (!c || !p || !status || !handle) return E_INVALIDARG;
    static long logged;
    if (_InterlockedIncrement(&logged) <= 8) {
        xl::log("chad!XDspActivate(type %u, options %#x, block %u, %u channels, impulse response %u floats at %p)",
                uint32_t(p->type), uint32_t(p->options), p->blockFrameCount, p->channelCount,
                p->impulseResponseLengthInFloats, p->impulseResponse);
    }
    const uint32_t B = p->blockFrameCount;
    const bool conv = p->type == XDspProcessType::Convolution;
    const bool fft = p->type == XDspProcessType::ForwardFourierTransform || p->type == XDspProcessType::InverseFourierTransform;
    if (!conv && !fft) return E_INVALIDARG;
    if (conv && B != 512 && B != 1024) return E_INVALIDARG;
    if (fft && B != 512 && B != 1024 && B != 2048) return E_INVALIDARG;
    if (p->channelCount < 1 || p->channelCount > 2 || (fft && p->channelCount != 1)) return E_INVALIDARG;
    if (p->channelCount > c->max_channels) return E_INVALIDARG;
    const bool stereo_ir = conv && p->channelCount == 2 &&
                           (uint32_t(p->options) & uint32_t(XDspActivationOptions::StereoImpulseResponse));
    if (conv && (!p->impulseResponse || !p->impulseResponseLengthInFloats)) return XDSP_E_INVALID_IMPULSE_RESPONSE_LENGTH;
    if (fft && p->impulseResponseLengthInFloats) return XDSP_E_INVALID_IMPULSE_RESPONSE_LENGTH;
    XDSPStream* s = new (std::nothrow) XDSPStream();
    if (!s) return E_OUTOFMEMORY;
    add(g_n.streams_live, 1);
    s->client = c;
    s->params = *p;
    s->block = B;
    uint64_t ir_frames = 0;
    bool ok = s->fft.open(conv ? 2 * B : B);
    if (ok && conv) {
        const uint32_t N = 2 * B;
        // The length is per channel (with a stereo impulse response the buffer holds both, one after the other).
        uint32_t len = p->impulseResponseLengthInFloats;
        ir_frames = len;
        s->ir_channels = stereo_ir ? 2 : 1;
        s->in_channels = p->channelCount;
        s->partitions = (len + B - 1) / B;
        s->ir_floats = size_t(s->ir_channels) * s->partitions * 2 * N;
        s->fdl_floats = size_t(s->in_channels) * s->partitions * 2 * N;
        s->prev_floats = size_t(s->in_channels) * B;
        s->ir = alloc_floats(s->ir_floats);
        s->fdl = alloc_floats(s->fdl_floats);
        s->prev = alloc_floats(s->prev_floats);
        ok = s->ir && s->fdl && s->prev;
        AcquireSRWLockExclusive(&c->lock);
        if (ok && c->ir_frames_live + ir_frames > uint64_t(c->aggregate_seconds) * 48000) ok = false, s->partitions = 0;
        else if (ok) c->ir_frames_live += ir_frames;
        ReleaseSRWLockExclusive(&c->lock);
        if (!ok && !s->partitions) {
            free_stream(s);
            return XDSP_E_MAX_AGGREGATE_IMPULSE_RESPONSE_EXCEEDED;
        }
        for (uint32_t rc = 0; ok && rc < s->ir_channels; rc++) {
            const float* src = p->impulseResponse + size_t(rc) * len;
            for (uint32_t part = 0; part < s->partitions; part++) {
                float* H = s->ir + (size_t(rc) * s->partitions + part) * 2 * N;   // zeroed: the second half stays 0
                uint32_t n = len - part * B < B ? len - part * B : B;
                for (uint32_t i = 0; i < n; i++) H[2 * i] = src[part * B + i];
                s->fft.forward(H);
            }
        }
    }
    if (!ok) {
        free_stream(s);
        return E_OUTOFMEMORY;
    }
    AcquireSRWLockExclusive(&c->lock);
    if (c->stream_count == c->max_streams) {
        c->ir_frames_live -= ir_frames;
        ReleaseSRWLockExclusive(&c->lock);
        free_stream(s);
        return XDSP_E_NO_DEVICE_RESOURCES;
    }
    c->streams[c->stream_count++] = s;
    ReleaseSRWLockExclusive(&c->lock);
    *status = &s->status;
    *handle = s;
    return S_OK;
}

STDAPI XDspDeactivate(XDspStreamHandle s) {
    if (!s) return E_INVALIDARG;
    XDSPClient* c = s->client;
    AcquireSRWLockExclusive(&c->lock);
    if (s->count) {
        ReleaseSRWLockExclusive(&c->lock);
        return XDSP_E_PENDING_RESULTS;
    }
    for (uint32_t i = 0; i < c->stream_count; i++) {
        if (c->streams[i] == s) {
            memmove(&c->streams[i], &c->streams[i + 1], (c->stream_count - i - 1) * sizeof(XDSPStream*));
            c->stream_count--;
            break;
        }
    }
    if (s->params.type == XDspProcessType::Convolution) c->ir_frames_live -= s->params.impulseResponseLengthInFloats;
    // The worker reads a stream pointer only under the shared lock and a stream with no command is never touched
    // outside it, so the stream can go once it is out of the list.
    ReleaseSRWLockExclusive(&c->lock);
    free_stream(s);
    return S_OK;
}

static HRESULT submit(XDspStreamHandle s, XDspCommand* command, uint32_t* sequence) {
    if (sequence) *sequence = 0;
    if (!s || !command || !sequence) return E_INVALIDARG;
    XDSPClient* c = s->client;
    const uint32_t B = s->block;
    const bool conv = s->params.type == XDspProcessType::Convolution;
    const bool inverse = s->params.type == XDspProcessType::InverseFourierTransform;
    uint32_t in_floats = conv ? B * s->in_channels : inverse ? 2 * B : B;
    uint32_t out_floats = conv ? B * s->in_channels : inverse ? B : 2 * B;
    if (!in_base(c, command->inputBlockBuffer, in_floats) || !in_base(c, command->outputBlockBuffer, out_floats) ||
        (command->blockBufferMultiplier && (s->params.type != XDspProcessType::ForwardFourierTransform ||
                                            !in_base(c, command->blockBufferMultiplier, B)))) {
        add(g_n.rejected, 1);
        return E_INVALIDARG;
    }
    AcquireSRWLockExclusive(&c->lock);
    if (s->count == kQueue) {
        ReleaseSRWLockExclusive(&c->lock);
        add(g_n.queue_full, 1);
        return XDSP_E_QUEUE_FULL;
    }
    s->ring[(s->head + s->count) % kQueue] = *command;
    s->count++;
    uint32_t seq = s->submitted.fetch_add(1) + 1;
    s->status.lastSubmittedCommandSequence = seq;
    ReleaseSRWLockExclusive(&c->lock);
    *sequence = seq;
    add(g_n.commands, 1);
    c->wake.fetch_add(1, std::memory_order_acq_rel);
    if (c->idle.load(std::memory_order_acquire)) WakeByAddressSingle(&c->wake);
    return S_OK;
}

STDAPI XDspSubmitCommand(XDspStreamHandle s, XDspCommand* command, uint32_t* commandSequence) {
    return submit(s, command, commandSequence);
}

STDAPI XDspSubmitCommandWithEnvelope(XDspStreamHandle s, XDspCommand* command, float* envelopeBuffer,
                                     uint32_t* commandSequence) {
    if (envelopeBuffer) {
        // TODO: the envelope (xdsp-overview-enveloping.md) is not written; refused rather than ignored.
        static long told;
        if (!_InterlockedExchange(&told, 1)) xl::log("TODO chad: XDspSubmitCommandWithEnvelope with an envelope: E_NOTIMPL");
        return E_NOTIMPL;
    }
    return submit(s, command, commandSequence);
}

extern "C" __declspec(dllexport) void XlDspCounters(uint64_t out[6]) {
    out[0] = g_n.clients_live.load();
    out[1] = g_n.streams_live.load();
    out[2] = g_n.bytes_live.load() + uint64_t(xdsp::g_fft_bytes);
    out[3] = g_n.blocks.load();
    out[4] = g_n.block_ticks.load();
    out[5] = uint64_t(g_ns_per_tick * 1000.0);
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) report("at exit");
    return TRUE;
}
