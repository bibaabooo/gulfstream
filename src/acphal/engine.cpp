// acphal.dll: IAcpHal and the engine thread that plays the audio control processor.
//
// Commands go into a ring per connection (copied, the title passes them on its stack), each with the audio frame it
// is due in. The engine thread takes them in order when due, applies them, writes the notification word and posts
// the messages the connection registered for. Each audio frame (128 samples at 48 kHz) it also runs the enabled
// XMA contexts (xma.cpp). See acphal.cpp for the overall design.
#define WIN32_LEAN_AND_MEAN
#include "xl.h"
#include "acphal_internal.h"
#include "xma.h"

#include <acphal.h>
#include <synchapi.h>
#include <atomic>
#include <cstring>

namespace acp {
namespace {

constexpr uint32_t kMaxHals = 8;
constexpr uint32_t kMaxCommandData = sizeof(ACP_COMMAND_UPDATE_ALL_CONTEXTS);
constexpr uint32_t kCatchUpFrames = 8;   // frames made up for after a late wake-up; older ones are dropped (counted)

// The data size of each command type (acphal.h, the structure named in the enum's comment).
uint32_t data_size(uint32_t type) {
    switch (type) {
    case ACP_COMMAND_TYPE_LOAD_SHAPE_FLOWGRAPH: return sizeof(ACP_COMMAND_LOAD_SHAPE_FLOWGRAPH);
    case ACP_COMMAND_TYPE_REGISTER_MESSAGE:
    case ACP_COMMAND_TYPE_UNREGISTER_MESSAGE: return sizeof(ACP_COMMAND_MESSAGE);
    case ACP_COMMAND_TYPE_START_FLOWGRAPH: return 0;
    case ACP_COMMAND_TYPE_ENABLE_XMA_CONTEXT:
    case ACP_COMMAND_TYPE_DISABLE_XMA_CONTEXT: return sizeof(ACP_COMMAND_ENABLE_OR_DISABLE_XMA_CONTEXT);
    case ACP_COMMAND_TYPE_ENABLE_XMA_CONTEXTS:
    case ACP_COMMAND_TYPE_DISABLE_XMA_CONTEXTS: return sizeof(ACP_COMMAND_ENABLE_OR_DISABLE_XMA_CONTEXTS);
    case ACP_COMMAND_TYPE_UPDATE_SRC_CONTEXT:
    case ACP_COMMAND_TYPE_UPDATE_EQCOMP_CONTEXT:
    case ACP_COMMAND_TYPE_UPDATE_FILTVOL_CONTEXT:
    case ACP_COMMAND_TYPE_UPDATE_DMA_CONTEXT:
    case ACP_COMMAND_TYPE_UPDATE_PCM_CONTEXT:
    case ACP_COMMAND_TYPE_UPDATE_XMA_CONTEXT: return sizeof(ACP_COMMAND_UPDATE_XMA_CONTEXT);
    case ACP_COMMAND_TYPE_INCREMENT_DMA_WRITE_POINTER:
    case ACP_COMMAND_TYPE_INCREMENT_DMA_READ_POINTER:
    case ACP_COMMAND_TYPE_INCREMENT_PCM_WRITE_POINTER:
    case ACP_COMMAND_TYPE_INCREMENT_XMA_WRITE_BUFFER_OFFSET_READ: return sizeof(ACP_COMMAND_INCREMENT_DMA_POINTER);
    case ACP_COMMAND_TYPE_UPDATE_XMA_READ_BUFFER: return sizeof(ACP_COMMAND_UPDATE_XMA_READ_BUFFER);
    case ACP_COMMAND_TYPE_UPDATE_ALL_CONTEXTS: return sizeof(ACP_COMMAND_UPDATE_ALL_CONTEXTS);
    default:
        if (type >= ACP_COMMAND_TYPE_UPDATE_SRC_CONTEXTS && type <= ACP_COMMAND_TYPE_UPDATE_XMA_CONTEXTS)
            return sizeof(ACP_COMMAND_UPDATE_CONTEXTS);
        return UINT32_MAX;
    }
}

const char* type_name(uint32_t t) {
    static const char* names[] = {"?", "LOAD_SHAPE_FLOWGRAPH", "REGISTER_MESSAGE", "UNREGISTER_MESSAGE",
        "START_FLOWGRAPH", "ENABLE_XMA_CONTEXT", "ENABLE_XMA_CONTEXTS", "DISABLE_XMA_CONTEXT", "DISABLE_XMA_CONTEXTS",
        "UPDATE_SRC_CONTEXT", "UPDATE_EQCOMP_CONTEXT", "UPDATE_FILTVOL_CONTEXT", "UPDATE_DMA_CONTEXT",
        "UPDATE_PCM_CONTEXT", "UPDATE_XMA_CONTEXT", "INCREMENT_DMA_WRITE_POINTER", "INCREMENT_DMA_READ_POINTER",
        "INCREMENT_PCM_WRITE_POINTER", "INCREMENT_XMA_WRITE_BUFFER_OFFSET_READ", "UPDATE_XMA_READ_BUFFER",
        "UPDATE_ALL_CONTEXTS", "UPDATE_SRC_CONTEXTS", "UPDATE_EQCOMP_CONTEXTS", "UPDATE_FILTVOL_CONTEXTS",
        "UPDATE_DMA_READ_CONTEXTS", "UPDATE_DMA_WRITE_CONTEXTS", "UPDATE_PCM_CONTEXTS", "UPDATE_XMA_CONTEXTS"};
    return t < sizeof names / sizeof *names ? names[t] : "?";
}

struct Command {
    uint32_t type;
    uint32_t notification;   // APU address of a UINT32, or 0
    uint64_t id;
    uint64_t due;            // audio frame index it may run in
    uint8_t data[kMaxCommandData];
};

// --- the frame clock --------------------------------------------------------------------------------------------
uint64_t g_t0 = ticks();     // QPC when the module was loaded: audio frame 0
uint64_t g_ticks_per_frame_x128 = [] {   // QPC ticks per audio frame, times 128 (fixed point)
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return uint64_t(f.QuadPart) * 128 * SHAPE_FRAME_SIZE / SHAPE_SAMPLE_RATE;
}();
uint64_t frame_of(uint64_t t) { return (t - g_t0) * 128 / g_ticks_per_frame_x128; }
uint64_t start_of(uint64_t frame) { return g_t0 + frame * g_ticks_per_frame_x128 / 128; }

struct Hal;
SRWLOCK g_engine_lock = SRWLOCK_INIT;   // what the engine thread holds while it runs a frame
Hal* g_hals[kMaxHals];
uint32_t g_connected;
HANDLE g_thread, g_timer;
std::atomic<uint32_t> g_wake{0};         // bumped by SubmitCommand; the idle engine sleeps on it
std::atomic<bool> g_stop{false};
std::atomic<uint32_t> g_engine_idle{0};  // 1 while the engine sleeps on g_wake
uint64_t g_last_frame;                   // last frame the engine ran

// XMA: which contexts are enabled (the engine's own view) and their walking state.
uint32_t g_xma_enabled[ACP_MAX_NUM_XMA_CONTEXTS / 32];
uint32_t g_xma_enabled_count;
XmaState g_xma_state[ACP_MAX_NUM_XMA_CONTEXTS];

uint32_t g_type_seen[32];   // per command type: how many were logged

void post(Hal* h, uint32_t type, const void* body, uint32_t body_bytes);

struct Hal final : IAcpHal {
    SRWLOCK qlock = SRWLOCK_INIT;     // the command ring (SubmitCommand vs. the engine): held for a copy
    SRWLOCK mlock = SRWLOCK_INIT;     // the message ring (the engine vs. PopMessage)
    bool connected = false;
    uint32_t registered = 0;          // ACP_MESSAGE_TYPE bits
    Command* commands = nullptr;      // in the cached APU heap, as the console allocates them
    uint32_t command_capacity = 0, command_head = 0, command_count = 0;
    ACP_MESSAGE* messages = nullptr;
    uint32_t message_capacity = 0, message_head = 0, message_count = 0, dropped = 0;

    HRESULT STDMETHODCALLTYPE Connect(UINT32 numCommands, UINT32 numMessages) override;
    HRESULT STDMETHODCALLTYPE Disconnect() override;
    HRESULT STDMETHODCALLTYPE SubmitCommand(ACP_COMMAND_TYPE command, UINT64 commandId, UINT32 audioFrame,
                                            const void* data, APU_ADDRESS notification) override;
    bool STDMETHODCALLTYPE PopMessage(ACP_MESSAGE* message) override;
    UINT32 STDMETHODCALLTYPE GetNumMessages() override;
    void STDMETHODCALLTYPE Release() override;

    void free_messages() {
        if (messages) ApuFree(messages);
        messages = nullptr;
        message_capacity = message_head = message_count = dropped = 0;
    }
};

uint32_t usec_now() { return uint32_t(double(ticks() - g_t0) * g_ns_per_tick / 1000.0); }

void post(Hal* h, uint32_t type, const void* body, uint32_t body_bytes) {
    if (!(h->registered & type) || !h->message_capacity) return;
    AcquireSRWLockExclusive(&h->mlock);
    if (h->message_count == h->message_capacity) {
        h->dropped++;
        add(g_n.messages_dropped, 1);
    } else {
        ACP_MESSAGE& m = h->messages[(h->message_head + h->message_count) % h->message_capacity];
        memset(&m, 0, sizeof m);
        m.type = type;
        m.droppedMessageCount = h->dropped;
        m.usec = usec_now();
        if (body_bytes) memcpy(&m.audioFrameStart, body, body_bytes);
        h->dropped = 0;
        h->message_count++;
        add(g_n.messages, 1);
    }
    ReleaseSRWLockExclusive(&h->mlock);
}

void post_error(Hal* h, HRESULT code, uint32_t additional) {
    ACP_MESSAGE_ERROR e{code, additional};
    post(h, ACP_MESSAGE_TYPE_ERROR, &e, sizeof e);
    add(g_n.commands_rejected, 1);
}

// --- XMA context updates by mask (ACP_COMMAND_TYPE_UPDATE_XMA_CONTEXT) ------------------------------------------
// Each SHAPE_XMA_UPDATE_* bit names one field: its dword in the context and its bits there (shapexmacontext.h).
struct Field { uint8_t dword, shift, bits; };
const Field kXmaFields[] = {
    {0, 0, 12},   // SIZE_READ0
    {1, 0, 12},   // SIZE_READ1
    {0, 12, 8},   // NUM_LOOPS
    {0, 20, 2},   // VALID_BUFFER
    {0, 20, 1},   // VALID_BUFFER0
    {0, 21, 1},   // VALID_BUFFER1
    {0, 22, 5},   // SIZE_WRITE
    {1, 12, 2},   // LOOP_SUBFRAME_END
    {1, 17, 3},   // LOOP_SUBFRAME_SKIP
    {1, 20, 4},   // NUM_SUBFRAME_TO_DECODE
    {1, 24, 3},   // NUM_SUBFRAMES_TO_SKIP
    {1, 27, 2},   // SAMPLERATE
    {1, 29, 1},   // NUM_CHANNELS
    {1, 31, 1},   // VALID_WRITE
    {2, 0, 26},   // OFFSET_READ
    {3, 0, 26},   // LOOP_START_OFFSET
    {4, 0, 26},   // LOOP_END_OFFSET
    {4, 26, 5},   // PACKET_METADATA
    {4, 31, 1},   // CURRENT_BUFFER
    {5, 0, 32},   // PTR_READ0
    {6, 0, 32},   // PTR_READ1
    {7, 0, 32},   // PTR_WRITE
    {8, 0, 32},   // PTR_OVERLAPADD
    {9, 0, 5},    // WRITE_BUFFER_OFFSET_READ
    {0, 27, 5},   // OFFSET_WRITE
};

void update_fields(uint32_t* dst, const uint32_t* src, uint32_t mask, const Field* fields, uint32_t nfields) {
    for (uint32_t b = 0; b < nfields; b++) {
        if (!(mask & (1u << b))) continue;
        const Field& f = fields[b];
        uint32_t m = f.bits == 32 ? 0xFFFFFFFFu : ((1u << f.bits) - 1) << f.shift;
        dst[f.dword] = (dst[f.dword] & ~m) | (src[f.dword] & m);
    }
}

void enable_xma(Hal* h, uint32_t index, bool on, uint64_t id) {
    if (index >= g_ctx.num_xma) {
        post_error(h, ACP_E_INVALID_XMA_CONTEXT, uint32_t(id));
        return;
    }
    uint32_t& word = g_xma_enabled[index >> 5];
    uint32_t bit = 1u << (index & 31);
    if (on && !(word & bit)) {
        word |= bit;
        g_xma_enabled_count++;
        xma_start(g_xma_state[index], g_ctx.xma[index]);
    } else if (!on && (word & bit)) {
        word &= ~bit;
        g_xma_enabled_count--;
    }
    g_n.xma_enabled.store(g_xma_enabled_count, std::memory_order_relaxed);
}

// Applies one command (engine thread, g_engine_lock held). Returns false when it was rejected.
void apply(Hal* h, const Command& c) {
    if (g_type_seen[c.type & 31] < 4) {
        g_type_seen[c.type & 31]++;
        const uint32_t* d = (const uint32_t*)c.data;
        xl::log("acphal: command %s (%u) id %#llx, due frame %llu, data %08x %08x %08x %08x %08x %08x, notify %#x",
                type_name(c.type), c.type, (unsigned long long)c.id, (unsigned long long)c.due, d[0], d[1], d[2],
                d[3], d[4], d[5], c.notification);
    }
    switch (c.type) {
    case ACP_COMMAND_TYPE_REGISTER_MESSAGE: {
        uint32_t m = ((const ACP_COMMAND_MESSAGE*)c.data)->message & ACP_MESSAGE_TYPE_MASK;
        if (h->registered & m) {
            h->registered |= m;
            post_error(h, ACP_E_MESSAGE_ALREADY_REGISTERED, m);
        }
        h->registered |= m;
        break;
    }
    case ACP_COMMAND_TYPE_UNREGISTER_MESSAGE: {
        uint32_t m = ((const ACP_COMMAND_MESSAGE*)c.data)->message & ACP_MESSAGE_TYPE_MASK;
        if ((h->registered & m) != m) post_error(h, ACP_E_MESSAGE_NOT_REGISTERED, m);
        h->registered &= ~m;
        break;
    }
    case ACP_COMMAND_TYPE_ENABLE_XMA_CONTEXT:
    case ACP_COMMAND_TYPE_DISABLE_XMA_CONTEXT:
        enable_xma(h, ((const ACP_COMMAND_ENABLE_OR_DISABLE_XMA_CONTEXT*)c.data)->contextIndex,
                   c.type == ACP_COMMAND_TYPE_ENABLE_XMA_CONTEXT, c.id);
        break;
    case ACP_COMMAND_TYPE_ENABLE_XMA_CONTEXTS:
    case ACP_COMMAND_TYPE_DISABLE_XMA_CONTEXTS: {
        const auto* b = (const ACP_COMMAND_ENABLE_OR_DISABLE_XMA_CONTEXTS*)c.data;
        for (uint32_t w = 0; w < SHAPE_NUM_XMA_CONTEXT_BITFIELDS; w++) {
            for (uint32_t bits = b->context[w]; bits; bits &= bits - 1) {
                unsigned long i;
                _BitScanForward(&i, bits);
                enable_xma(h, w * 32 + i, c.type == ACP_COMMAND_TYPE_ENABLE_XMA_CONTEXTS, c.id);
            }
        }
        break;
    }
    case ACP_COMMAND_TYPE_UPDATE_XMA_CONTEXT: {
        const auto* u = (const ACP_COMMAND_UPDATE_XMA_CONTEXT*)c.data;
        const uint32_t* src = (const uint32_t*)apu_to_cpu(u->contextData, sizeof(SHAPE_XMA_CONTEXT));
        if (u->contextIndex >= g_ctx.num_xma || !src) {
            post_error(h, ACP_E_INVALID_COMMAND, uint32_t(c.id));
            break;
        }
        update_fields((uint32_t*)&g_ctx.xma[u->contextIndex], src, u->updateMask, kXmaFields,
                      sizeof kXmaFields / sizeof *kXmaFields);
        break;
    }
    case ACP_COMMAND_TYPE_INCREMENT_XMA_WRITE_BUFFER_OFFSET_READ: {
        const auto* u = (const ACP_COMMAND_INCREMENT_XMA_WRITE_BUFFER_OFFSET_READ*)c.data;
        if (u->contextIndex >= g_ctx.num_xma) {
            post_error(h, ACP_E_INVALID_XMA_CONTEXT, uint32_t(c.id));
            break;
        }
        xma_consumed(g_xma_state[u->contextIndex], g_ctx.xma[u->contextIndex], u->increment);
        break;
    }
    case ACP_COMMAND_TYPE_UPDATE_XMA_READ_BUFFER: {
        const auto* u = (const ACP_COMMAND_UPDATE_XMA_READ_BUFFER*)c.data;
        if (u->contextIndex >= g_ctx.num_xma || u->bufferIndex > 1) {
            post_error(h, ACP_E_INVALID_COMMAND, uint32_t(c.id));
            break;
        }
        SHAPE_XMA_CONTEXT& x = g_ctx.xma[u->contextIndex];
        if (u->changeSize) (u->bufferIndex ? x.sizeRead1 : x.sizeRead0) = u->bufferSize;
        if (u->changeAddress) (u->bufferIndex ? x.ptrRead1 : x.ptrRead0) = u->bufferAddress;
        x.validBuffer |= 1u << u->bufferIndex;
        break;
    }
    default: {
        // Flowgraphs, the SHAPE blocks other than XMA, block updates: not used by this title so far (the log says
        // which type came first). TODO when a title sends them. Not success: an error message (if registered), no
        // notification word, no completion message, so that the title does not take it as done.
        static uint32_t told[32];
        if (!told[c.type & 31]++) xl::log("TODO acphal: command %s (%u) not carried out: answered with an error", type_name(c.type), c.type);
        post_error(h, ACP_E_INVALID_COMMAND_TYPE, c.type);
        return;
    }
    }
    if (c.notification) {
        if (auto* p = (volatile UINT32*)apu_to_cpu(c.notification, 4)) *p = 1;
    }
    if (c.id) {
        ACP_MESSAGE_COMMAND_COMPLETED done{};
        done.commandType = c.type;
        done.commandId = c.id;
        done.audioFrame = uint32_t(g_last_frame);
        post(h, ACP_MESSAGE_TYPE_COMMAND_COMPLETED, &done, sizeof done);
    }
}

// Applies every command of `h` that is due by `frame`, in order. Returns true when one waits for a later frame.
bool run_commands(Hal* h, uint64_t frame) {
    for (;;) {
        Command c;
        AcquireSRWLockExclusive(&h->qlock);
        bool have = h->command_count && h->commands[h->command_head].due <= frame;
        bool waiting = h->command_count && !have;
        if (have) {
            c = h->commands[h->command_head];
            h->command_head = (h->command_head + 1) % h->command_capacity;
            h->command_count--;
        }
        ReleaseSRWLockExclusive(&h->qlock);
        if (!have) return waiting;
        apply(h, c);
    }
}

void run_frame(uint64_t frame) {
    for (uint32_t i = 0; i < g_connected; i++) {
        Hal* h = g_hals[i];
        if (h->registered & ACP_MESSAGE_TYPE_AUDIO_FRAME_START) {
            ACP_MESSAGE_AUDIO_FRAME_START s{uint32_t(frame)};
            post(h, ACP_MESSAGE_TYPE_AUDIO_FRAME_START, &s, sizeof s);
        }
    }
    if (g_xma_enabled_count) {
        for (uint32_t w = 0; w < ACP_MAX_NUM_XMA_CONTEXTS / 32; w++) {
            for (uint32_t bits = g_xma_enabled[w]; bits; bits &= bits - 1) {
                unsigned long i;
                _BitScanForward(&i, bits);
                uint32_t index = w * 32 + i;
                if (index < g_ctx.num_xma) xma_run_frame(g_xma_state[index], g_ctx.xma[index]);
            }
        }
    }
    add(g_n.frames, 1);
}

DWORD WINAPI engine_main(void*) {
    SetThreadDescription(GetCurrentThread(), L"gulfstream acp");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    bool clocked = false;
    while (!g_stop.load(std::memory_order_acquire)) {
        uint32_t seen = g_wake.load(std::memory_order_acquire);
        uint64_t t_begin = ticks();
        uint64_t frame = frame_of(t_begin);
        bool need_clock = false;
        AcquireSRWLockExclusive(&g_engine_lock);
        if (!clocked) g_last_frame = frame ? frame - 1 : 0;   // nothing needed the clock: no frames to make up
        if (frame > g_last_frame) {
            uint64_t first = g_last_frame + 1;
            if (frame - first >= kCatchUpFrames) {
                add(g_n.frames_late, frame - first - kCatchUpFrames + 1);
                first = frame - kCatchUpFrames + 1;
            }
            for (uint64_t f = first; f <= frame; f++) {
                uint64_t t0 = ticks();
                g_last_frame = f;
                for (uint32_t i = 0; i < g_connected; i++) run_commands(g_hals[i], f);
                run_frame(f);
                uint64_t dt = ticks() - t0;
                add(g_n.frame_ticks, dt);
                if (dt > g_n.frame_ticks_max.load(std::memory_order_relaxed)) g_n.frame_ticks_max.store(dt);
            }
        } else {
            for (uint32_t i = 0; i < g_connected; i++) run_commands(g_hals[i], frame);  // ASAP ones
        }
        for (uint32_t i = 0; i < g_connected; i++) {
            Hal* h = g_hals[i];
            if (h->registered & ACP_MESSAGE_TYPE_AUDIO_FRAME_START) need_clock = true;
            AcquireSRWLockShared(&h->qlock);
            if (h->command_count) need_clock = true;
            ReleaseSRWLockShared(&h->qlock);
        }
        if (g_xma_enabled_count) need_clock = true;
        ReleaseSRWLockExclusive(&g_engine_lock);
        add(g_n.engine_ticks, ticks() - t_begin);
        clocked = need_clock;
        if (need_clock) {
            // Sleep to the start of the next frame (negative = relative, 100 ns units).
            int64_t wait = int64_t(double(start_of(frame + 1) - ticks()) * g_ns_per_tick / 100.0);
            if (wait > 0) {
                LARGE_INTEGER due;
                due.QuadPart = -wait;
                SetWaitableTimerEx(g_timer, &due, 0, nullptr, nullptr, nullptr, 0);
                WaitForSingleObject(g_timer, INFINITE);
            }
        } else {
            g_engine_idle.store(1, std::memory_order_release);
            if (g_wake.load(std::memory_order_acquire) == seen && !g_stop.load(std::memory_order_acquire))
                WaitOnAddress(&g_wake, &seen, sizeof seen, INFINITE);
            g_engine_idle.store(0, std::memory_order_release);
        }
    }
    return 0;
}

void wake_engine() {
    g_wake.fetch_add(1, std::memory_order_acq_rel);
    if (g_engine_idle.load(std::memory_order_acquire)) WakeByAddressSingle(&g_wake);
}

// Under g_engine_lock.
void start_engine() {
    if (g_thread) return;
    g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    g_stop.store(false);
    g_thread = CreateThread(nullptr, 0, engine_main, nullptr, 0, nullptr);
    add(g_n.engine_threads, 1);
}

void stop_engine() {   // not under g_engine_lock
    if (!g_thread) return;
    g_stop.store(true, std::memory_order_release);
    wake_engine();
    WakeByAddressAll(&g_wake);
    WaitForSingleObject(g_thread, INFINITE);
    CloseHandle(g_thread);
    CloseHandle(g_timer);
    g_thread = g_timer = nullptr;
    g_n.engine_threads.fetch_sub(1);
}

HRESULT Hal::Connect(UINT32 numCommands, UINT32 numMessages) {
    xl::log("acphal: IAcpHal::Connect(%u commands, %u messages)", numCommands, numMessages);
    if (!numCommands) return E_INVALIDARG;
    AcquireSRWLockExclusive(&g_engine_lock);
    HRESULT hr = S_OK;
    if (connected) hr = ACP_E_ALREADY_CONNECTED;
    else if (g_connected == kMaxHals) hr = E_OUTOFMEMORY;
    if (SUCCEEDED(hr)) {
        free_messages();
        void* cmd = nullptr;
        void* msg = nullptr;
        hr = ApuAlloc(&cmd, nullptr, numCommands * sizeof(Command), 16, APU_ALLOC_CACHED);
        if (SUCCEEDED(hr) && numMessages) {
            hr = ApuAlloc(&msg, nullptr, numMessages * sizeof(ACP_MESSAGE), 16, APU_ALLOC_CACHED);
            if (FAILED(hr)) ApuFree(cmd);
        }
        if (SUCCEEDED(hr)) {
            commands = (Command*)cmd;
            command_capacity = numCommands;
            command_head = command_count = 0;
            messages = (ACP_MESSAGE*)msg;
            message_capacity = numMessages;
            registered = 0;
            connected = true;
            g_hals[g_connected++] = this;
            start_engine();
        }
    }
    ReleaseSRWLockExclusive(&g_engine_lock);
    return hr;
}

HRESULT Hal::Disconnect() {
    AcquireSRWLockExclusive(&g_engine_lock);
    if (!connected) {
        ReleaseSRWLockExclusive(&g_engine_lock);
        return ACP_E_NOT_CONNECTED;
    }
    for (uint32_t i = 0; i < g_connected; i++) {
        if (g_hals[i] == this) {
            g_hals[i] = g_hals[--g_connected];
            break;
        }
    }
    connected = false;
    AcquireSRWLockExclusive(&qlock);
    if (command_count) xl::log("acphal: Disconnect drops %u commands not run yet", command_count);
    ApuFree(commands);
    commands = nullptr;
    command_capacity = command_head = command_count = 0;
    ReleaseSRWLockExclusive(&qlock);
    post(this, ACP_MESSAGE_TYPE_DISCONNECTED, nullptr, 0);   // the last message; nothing of ours is used after it
    bool last = g_connected == 0;
    ReleaseSRWLockExclusive(&g_engine_lock);
    if (last) stop_engine();
    xl::log("acphal: IAcpHal::Disconnect -> S_OK");
    report("disconnect");
    return S_OK;
}

HRESULT Hal::SubmitCommand(ACP_COMMAND_TYPE command, UINT64 commandId, UINT32 audioFrame, const void* data,
                           APU_ADDRESS notification) {
    uint32_t bytes = data_size(uint32_t(command));
    if (bytes == UINT32_MAX || (bytes && !data)) {
        add(g_n.commands_rejected, 1);
        xl::log("acphal: SubmitCommand(type %u, id %#llx, frame %#x, data %p): invalid", command,
                (unsigned long long)commandId, audioFrame, data);
        return E_INVALIDARG;
    }
    uint64_t now = frame_of(ticks());
    uint64_t due = audioFrame == ACP_SUBMIT_PROCESS_COMMAND_ASAP ? now
                   : audioFrame == ACP_SUBMIT_PROCESS_COMMAND_NEXT_FRAME ? now + 1
                   : uint64_t(audioFrame);
    AcquireSRWLockExclusive(&qlock);
    if (!connected) {
        ReleaseSRWLockExclusive(&qlock);
        return ACP_E_NOT_CONNECTED;
    }
    if (command_count == command_capacity) {
        ReleaseSRWLockExclusive(&qlock);
        add(g_n.queue_full, 1);
        return ACP_E_QUEUE_FULL;
    }
    Command& c = commands[(command_head + command_count) % command_capacity];
    c.type = uint32_t(command);
    c.id = commandId;
    c.due = due;
    c.notification = notification;
    if (bytes) memcpy(c.data, data, bytes);
    if (bytes < kMaxCommandData) memset(c.data + bytes, 0, kMaxCommandData - bytes);
    command_count++;
    ReleaseSRWLockExclusive(&qlock);
    add(g_n.commands, 1);
    wake_engine();
    return S_OK;
}

bool Hal::PopMessage(ACP_MESSAGE* message) {
    if (!message) return false;
    AcquireSRWLockExclusive(&mlock);
    bool have = message_count != 0;
    if (have) {
        *message = messages[message_head];
        message_head = (message_head + 1) % message_capacity;
        message_count--;
    }
    ReleaseSRWLockExclusive(&mlock);
    return have;
}

UINT32 Hal::GetNumMessages() {
    return *(volatile uint32_t*)&message_count;
}

void Hal::Release() {
    if (connected) Disconnect();
    AcquireSRWLockExclusive(&g_engine_lock);
    free_messages();
    ReleaseSRWLockExclusive(&g_engine_lock);
    g_n.hals_live.fetch_sub(1);
    delete this;
}

}  // namespace

uint32_t engine_connected_count() { return g_connected; }

void engine_forget_contexts() {
    AcquireSRWLockExclusive(&g_engine_lock);
    memset(g_xma_enabled, 0, sizeof g_xma_enabled);
    g_xma_enabled_count = 0;
    g_n.xma_enabled.store(0);
    ReleaseSRWLockExclusive(&g_engine_lock);
}

}  // namespace acp

STDAPI AcpHalCreate(IAcpHal** acp) {
    if (!acp) return E_INVALIDARG;
    *acp = new (std::nothrow) acp::Hal();
    if (!*acp) return E_OUTOFMEMORY;
    acp::add(acp::g_n.hals_live, 1);
    xl::log("acphal!AcpHalCreate -> %p", *acp);
    return S_OK;
}
