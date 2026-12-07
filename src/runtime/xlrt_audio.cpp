// xlrt.dll, part 4: the title's sound on the host, muted for test runs and recorded exactly as the title submits it.
//
// The title plays through the host's WASAPI itself (it creates the MMDeviceEnumerator, title+0x43AEA6A): our audio
// modules only decode into its buffers. Test runs happen on a PC someone works on, so by default the title's
// output is SILENT for the user and RECORDED; `xlaunch --sound` (GULFSTREAM_SOUND=1) lets it play.
//
//   GULFSTREAM_SOUND=1                 play normally (default: muted)
//   GULFSTREAM_SOUND_CAPTURE=0         no recording
//   GULFSTREAM_SOUND_CAPTURE=<path>    recording to <path>.s<N>.wav / .csv (default <data>\sound\<tree>, e.g.
//                                  xl-scratch\sound\xl-sound.s0.wav: <tree> is the folder that holds run\)
//
// How. The title's CoCreateInstance import is replaced; when it creates the device enumerator, the method tables
// of the host's IMMDevice, IAudioClient and (at its first GetService) IAudioRenderClient get a few entries of ours.
// The tables belong to the host's audio modules and are shared by every object of the class in this process, so
// every render stream of the process (the title's, and Media Foundation's or a video library's if they play) is
// seen, whichever thread or device created it. Muting = the title's ReleaseBuffer is passed on with
// AUDCLNT_BUFFERFLAGS_SILENT: the device consumes the buffer at the same pace (GetCurrentPadding, events and clock
// behave exactly as when playing), only the samples are not mixed. Nothing persistent is changed (the session
// volume and mute that Windows remembers per application are not touched).
//
// Why not process loopback capture: that records the mix after the engine (resampled, with the engine's own
// silence when the title is late) and needs the output to be audible to the engine. Here each buffer is copied at
// ReleaseBuffer, before the host sees it: the recording IS what the title submitted, and every buffer gets a row
// with its timestamps and the queue depth, so underruns can be counted from the rows.
//
// Cost on the title's audio thread per buffer: one GetCurrentPadding of ours, one memcpy into a ring of ours under a
// slim lock (no file I/O, no allocation); a writer thread of ours empties the ring every 20 ms. A full ring drops the
// copy and counts it, it never blocks the title.
#define XLRT_BUILD
#include "xlrt.h"
#include "xl.h"
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <spatialaudioclient.h>
#include <atomic>
#include <cstdio>
#include <share.h>
#include <string>

namespace {

bool g_play = false;
bool g_capture = true;
std::wstring g_base;  // capture path without the stream suffix
LARGE_INTEGER g_freq{}, g_t0{};

long long now_us() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (t.QuadPart - g_t0.QuadPart) * 1000000 / g_freq.QuadPart;
}

// --- method-table patching ---------------------------------------------------------------------------------------
// Slots: IMMDevice 3 Activate. IAudioClient 3 Initialize, 4 GetBufferSize, 6 GetCurrentPadding, 10 Start, 11 Stop,
// 12 Reset, 13 SetEventHandle, 14 GetService; IAudioClient3 20 InitializeSharedAudioStream.
// IAudioRenderClient 3 GetBuffer, 4 ReleaseBuffer.
using Activate_t = HRESULT(STDMETHODCALLTYPE*)(IMMDevice*, REFIID, DWORD, PROPVARIANT*, void**);
using Initialize_t = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME, REFERENCE_TIME,
                                                 const WAVEFORMATEX*, LPCGUID);
using InitShared_t = HRESULT(STDMETHODCALLTYPE*)(IAudioClient3*, DWORD, UINT32, const WAVEFORMATEX*, LPCGUID);
using GetBufferSize_t = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, UINT32*);
using GetPadding_t = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, UINT32*);
using Plain_t = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*);
using SetEvent_t = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, HANDLE);
using GetService_t = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, REFIID, void**);
using GetBuffer_t = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, BYTE**);
using ReleaseBuffer_t = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, DWORD);

Activate_t o_Activate;
Initialize_t o_Initialize;
InitShared_t o_InitShared;
GetBufferSize_t o_GetBufferSize;
GetPadding_t o_GetPadding;
Plain_t o_Start, o_Stop, o_Reset;
SetEvent_t o_SetEvent;
GetService_t o_GetService;
GetBuffer_t o_GetBuffer;
ReleaseBuffer_t o_ReleaseBuffer;

SRWLOCK g_patch_lock = SRWLOCK_INIT;
void* g_tables[8];
int g_table_count = 0;
std::atomic<long> g_foreign_tables{0};

// Puts `hook` into slot `slot` of the method table `table`, saving the original in *original. A second table of the
// same kind is only patched when its entry is the same function (one implementation); otherwise it is left alone
// and counted (its streams are then neither muted nor recorded: the log says so).
template <class F>
bool patch(void** table, int slot, F* original, void* hook) {
    void* current = table[slot];
    if (current == hook) return true;
    if (*original && reinterpret_cast<void*>(*original) != current) {
        if (++g_foreign_tables <= 4) xl::log("sound: TODO a second implementation of an audio interface (slot %d): not watched", slot);
        return false;
    }
    *original = reinterpret_cast<F>(current);
    DWORD old = 0;
    if (!VirtualProtect(&table[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    table[slot] = hook;
    VirtualProtect(&table[slot], sizeof(void*), old, &old);
    return true;
}

bool seen_table(void** table) {
    for (int i = 0; i < g_table_count; i++) {
        if (g_tables[i] == table) return true;
    }
    if (g_table_count < 8) g_tables[g_table_count++] = table;
    return false;
}

// --- streams -----------------------------------------------------------------------------------------------------

struct Stream {
    IAudioClient* client = nullptr;  // the title's; not referenced by us (identity only)
    IAudioRenderClient* render = nullptr;
    int number = -1;
    BYTE format[sizeof(WAVEFORMATEXTENSIBLE) + 32] = {};
    UINT32 format_size = 0, block = 0, rate = 0;
    UINT32 buffer_frames = 0;
    bool event_driven = false, started = false;
    // the buffer in flight
    BYTE* pointer = nullptr;
    UINT32 asked = 0, queued_at_get = 0;
    long long t_get = 0;
    // the title's own last padding query
    UINT32 title_padding = 0;
    long long t_title_padding = -1;
    // counters (since start)
    unsigned long long buffers = 0, frames = 0, silent_by_title = 0, empty_at_get = 0, drops = 0;
    long long t_first = -1, t_last_release = -1, max_gap = 0;
};
constexpr int kStreams = 8;
Stream g_streams[kStreams];
int g_stream_count = 0;  // streams ever initialised (numbers are not reused)
std::atomic<long> g_unwatched{0};
SRWLOCK g_stream_lock = SRWLOCK_INIT;

Stream* by_client(IAudioClient* c) {
    for (Stream& s : g_streams) {
        if (s.number >= 0 && s.client == c) return &s;
    }
    return nullptr;
}
Stream* by_render(IAudioRenderClient* r) {
    for (Stream& s : g_streams) {
        if (s.number >= 0 && s.render == r) return &s;
    }
    return nullptr;
}

// --- the ring the writer thread empties ------------------------------------------------------------------------

struct Row {  // one submitted buffer, as written to <base>.s<N>.csv
    long long t_get, t_release;
    UINT32 asked, released, flags, queued_at_get, queued_after, title_padding;
    long long title_padding_age;
};
struct SpatialRow {  // one update pass of a spatial stream (Begin ... End)
    long long t_begin, t_begin_done, t_end;
    UINT32 frames, available, static_objects, dynamic_objects;
    HRESULT begin_result;
};
struct Entry {
    int stream;
    UINT32 kind;   // 0 samples (payload = bytes), 1 row (Row), 2 format (WAVEFORMAT bytes), 3 spatial row, 4 spatial format
    UINT32 size;   // payload bytes
};
constexpr size_t kRing = 16u << 20;
BYTE* g_ring = nullptr;
// Bytes written / read, modulo kRing at use. Producers (the title's audio threads, in our hooks) serialise among
// themselves with a TRY-lock and never wait: a producer that finds the lock taken drops its copy and counts it. The
// writer takes no lock at all (it reads head, publishes tail). So a title thread that is suspended inside our hook
// (the title suspends threads of its own) can stall neither the writer nor another title thread.
std::atomic<size_t> g_head{0}, g_tail{0};
SRWLOCK g_ring_lock = SRWLOCK_INIT;
HANDLE g_writer_wake = nullptr;
std::atomic<unsigned long long> g_ring_drops{0};

void ring_copy_in(size_t at, const void* from, size_t n, bool zero) {
    size_t p = at % kRing, first = n < kRing - p ? n : kRing - p;
    if (zero) {
        memset(g_ring + p, 0, first);
        memset(g_ring, 0, n - first);
    } else {
        memcpy(g_ring + p, from, first);
        memcpy(g_ring, static_cast<const BYTE*>(from) + first, n - first);
    }
}
void ring_copy_out(size_t at, void* to, size_t n) {
    size_t p = at % kRing, first = n < kRing - p ? n : kRing - p;
    memcpy(to, g_ring + p, first);
    memcpy(static_cast<BYTE*>(to) + first, g_ring, n - first);
}

// Puts one entry in; `zero` writes zeros instead of copying (a buffer the title marked silent). False when full.
bool ring_put(int stream, UINT32 kind, const void* payload, UINT32 size, bool zero = false) {
    if (!g_ring) return false;
    Entry e{stream, kind, size};
    size_t need = sizeof e + ((size + 7) & ~7u);
    if (!TryAcquireSRWLockExclusive(&g_ring_lock)) {
        g_ring_drops++;
        return false;
    }
    size_t head = g_head.load(std::memory_order_relaxed);
    bool fits = head - g_tail.load(std::memory_order_acquire) + need <= kRing;
    if (fits) {
        ring_copy_in(head, &e, sizeof e, false);
        ring_copy_in(head + sizeof e, payload, size, zero);
        g_head.store(head + need, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_ring_lock);
    if (!fits) g_ring_drops++;
    return fits;
}

// --- the writer --------------------------------------------------------------------------------------------------

struct Output {
    HANDLE wav = INVALID_HANDLE_VALUE;
    FILE* csv = nullptr;
    unsigned long long data_bytes = 0;
    DWORD data_size_at = 0;
};
Output g_out[kStreams];
SRWLOCK g_write_lock = SRWLOCK_INIT;  // one drain at a time (writer thread, or a flush)

void open_output(int n, const BYTE* format, UINT32 size, bool spatial) {
    Output& o = g_out[n];
    wchar_t suffix[16];
    swprintf_s(suffix, L".s%d", n);
    std::wstring wav = g_base + suffix + L".wav", csv = g_base + suffix + L".csv";
    o.wav = CreateFileW(wav.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (o.wav == INVALID_HANDLE_VALUE) {
        xl::log("sound: capture file '%ls' cannot be written (error %lu): stream %d not recorded", wav.c_str(), GetLastError(), n);
        return;
    }
    // RIFF header; the sizes are written again after every drain, so a process that is killed leaves a valid file.
    BYTE header[128];
    DWORD at = 0;
    auto put = [&](const void* p, DWORD k) { memcpy(header + at, p, k); at += k; };
    DWORD zero = 0, fmt_size = size;
    put("RIFF", 4); put(&zero, 4); put("WAVE", 4);
    put("fmt ", 4); put(&fmt_size, 4); put(format, size);
    if (size & 1) put(&zero, 1);
    put("data", 4);
    o.data_size_at = at;
    put(&zero, 4);
    DWORD w = 0;
    WriteFile(o.wav, header, at, &w, nullptr);
    o.csv = _wfsopen(csv.c_str(), L"w", _SH_DENYNO);  // readable while the run goes on
    if (o.csv && !spatial) {
        fprintf(o.csv, "index,t_get_us,t_release_us,frames_asked,frames_released,flags,queued_at_get,queued_after_release,"
                       "title_padding,title_padding_age_us\n");
    } else if (o.csv) {
        fprintf(o.csv, "index,t_begin_us,t_begin_done_us,t_end_us,frames,begin_result,available_dynamic,static_objects,"
                       "dynamic_objects\n");
    }
    xl::log("sound: stream %d recorded to '%ls' (+ .csv, one row per buffer)", n, wav.c_str());
}

void fix_header(Output& o) {
    if (o.wav == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER end{}, zero{};
    SetFilePointerEx(o.wav, zero, &end, FILE_CURRENT);
    DWORD riff = DWORD(end.QuadPart - 8), data = DWORD(o.data_bytes), w = 0;
    LARGE_INTEGER at{};
    at.QuadPart = 4;
    SetFilePointerEx(o.wav, at, nullptr, FILE_BEGIN);
    WriteFile(o.wav, &riff, 4, &w, nullptr);
    at.QuadPart = o.data_size_at;
    SetFilePointerEx(o.wav, at, nullptr, FILE_BEGIN);
    WriteFile(o.wav, &data, 4, &w, nullptr);
    SetFilePointerEx(o.wav, end, nullptr, FILE_BEGIN);
}

unsigned long long g_rows_written[kStreams];

void drain() {
    AcquireSRWLockExclusive(&g_write_lock);
    static BYTE* chunk = static_cast<BYTE*>(VirtualAlloc(nullptr, 1u << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    bool touched[kStreams] = {};
    for (;;) {
        size_t head = g_head.load(std::memory_order_acquire), tail = g_tail.load(std::memory_order_relaxed);
        if (head == tail) break;
        while (tail != head) {
            Entry e;
            ring_copy_out(tail, &e, sizeof e);
            size_t step = sizeof e + ((e.size + 7) & ~7u);
            Output& o = g_out[e.stream];
            if (e.kind == 2 || e.kind == 4) {
                BYTE format[sizeof(WAVEFORMATEXTENSIBLE) + 32];
                ring_copy_out(tail + sizeof e, format, e.size);
                if (o.wav == INVALID_HANDLE_VALUE) open_output(e.stream, format, e.size, e.kind == 4);
            } else if (e.kind == 3 && o.csv) {
                SpatialRow r;
                ring_copy_out(tail + sizeof e, &r, sizeof r);
                fprintf(o.csv, "%llu,%lld,%lld,%lld,%u,%#lx,%u,%u,%u\n", g_rows_written[e.stream]++, r.t_begin, r.t_begin_done, r.t_end,
                        r.frames, r.begin_result, r.available, r.static_objects, r.dynamic_objects);
            } else if (e.kind == 1 && o.csv) {
                Row r;
                ring_copy_out(tail + sizeof e, &r, sizeof r);
                fprintf(o.csv, "%llu,%lld,%lld,%u,%u,%u,%u,%u,%u,%lld\n", g_rows_written[e.stream]++, r.t_get, r.t_release, r.asked,
                        r.released, r.flags, r.queued_at_get, r.queued_after, r.title_padding, r.title_padding_age);
            } else if (e.kind == 0 && o.wav != INVALID_HANDLE_VALUE) {
                for (UINT32 done = 0; done < e.size;) {
                    UINT32 n = e.size - done < (1u << 20) ? e.size - done : (1u << 20);
                    ring_copy_out(tail + sizeof e + done, chunk, n);
                    DWORD w = 0;
                    WriteFile(o.wav, chunk, n, &w, nullptr);
                    done += n;
                }
                o.data_bytes += e.size;
                touched[e.stream] = true;
            }
            tail += step;
        }
        g_tail.store(tail, std::memory_order_release);
    }
    for (int i = 0; i < kStreams; i++) {
        if (touched[i]) fix_header(g_out[i]);
        if (g_out[i].csv) fflush(g_out[i].csv);
    }
    ReleaseSRWLockExclusive(&g_write_lock);
}

void report_spatial(const char* when);

void report(const char* when) {
    AcquireSRWLockShared(&g_stream_lock);
    for (Stream& s : g_streams) {
        if (s.number < 0 || !s.buffers) continue;
        double seconds = s.t_last_release > s.t_first ? double(s.t_last_release - s.t_first) / 1e6 : 0;
        xl::log("sound (%s): stream %d: %llu buffers, %llu frames (%.1f s of audio in %.1f s, %.0f frames/s for %u), "
                "%llu found the queue EMPTY at GetBuffer, longest gap between submissions %.2f ms, %llu silent by the title, "
                "%llu not recorded (ring full); %s",
                when, s.number, s.buffers, s.frames, s.rate ? double(s.frames) / s.rate : 0.0, seconds,
                seconds > 0 ? double(s.frames) / seconds : 0.0, s.rate, s.empty_at_get, double(s.max_gap) / 1000.0, s.silent_by_title,
                s.drops, g_play ? "played" : "MUTED for the user");
    }
    ReleaseSRWLockShared(&g_stream_lock);
    report_spatial(when);
}

DWORD WINAPI writer(void*) {
    long long next_report = 10000000;
    for (;;) {
        WaitForSingleObject(g_writer_wake, 20);
        drain();
        if (now_us() >= next_report) {
            report("every 10 s");
            next_report += 10000000;
        }
    }
}

void start_writer() {
    static std::atomic<bool> once{false};
    if (once.exchange(true) || !g_capture) return;
    g_ring = static_cast<BYTE*>(VirtualAlloc(nullptr, kRing, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_writer_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE t = CreateThread(nullptr, 0, writer, nullptr, 0, nullptr);
    if (t) {
        SetThreadDescription(t, L"xlrt sound capture");
        CloseHandle(t);
    }
}

// --- the hooks ---------------------------------------------------------------------------------------------------

void format_text(const WAVEFORMATEX* f, char* out, size_t n) {
    if (!f) {
        _snprintf_s(out, n, _TRUNCATE, "(none)");
        return;
    }
    const char* kind = f->wFormatTag == WAVE_FORMAT_PCM ? "PCM" : f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ? "float" : "?";
    DWORD mask = 0;
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22) {
        auto* x = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f);
        kind = x->SubFormat.Data1 == WAVE_FORMAT_PCM ? "PCM (extensible)" : x->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT ? "float (extensible)" : "? (extensible)";
        mask = x->dwChannelMask;
    }
    _snprintf_s(out, n, _TRUNCATE, "%s, %u channels (mask %#lx), %lu Hz, %u bits, block %u", kind, f->nChannels, mask, f->nSamplesPerSec,
                f->wBitsPerSample, f->nBlockAlign);
}

void watch_client(IAudioClient* client);

void begin_stream(IAudioClient* client, const WAVEFORMATEX* f, DWORD flags, const char* how) {
    // A client is initialised once; every initialised client is a new stream (numbers are not reused, so that each
    // file set is one stream). The first kStreams streams of a run are watched.
    AcquireSRWLockExclusive(&g_stream_lock);
    Stream* s = g_stream_count < kStreams ? &g_streams[g_stream_count] : nullptr;
    int number = -1;
    if (s && f) {
        Stream* old = by_client(client);  // the same object again (released and made anew at this address)
        if (old) old->client = nullptr, old->render = nullptr;
        *s = Stream{};
        s->client = client;
        s->number = number = g_stream_count++;
        s->format_size = sizeof(WAVEFORMATEX) + f->cbSize;
        if (s->format_size > sizeof s->format) s->format_size = sizeof s->format;
        memcpy(s->format, f, s->format_size);
        s->block = f->nBlockAlign;
        s->rate = f->nSamplesPerSec;
        s->event_driven = (flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0;
    }
    ReleaseSRWLockExclusive(&g_stream_lock);
    char text[160];
    format_text(f, text, sizeof text);
    if (number < 0) {
        if (++g_unwatched <= 4) xl::log("sound: TODO a render stream beyond the %d recorded ones (%s): neither muted nor recorded", kStreams, text);
        return;
    }
    if (g_capture) ring_put(number, 2, s->format, s->format_size);
    xl::log("sound: stream %d: %s, %s, flags %#lx%s", number, how, text, flags, flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK ? " (event-driven)" : "");
}

HRESULT STDMETHODCALLTYPE hook_Initialize(IAudioClient* c, AUDCLNT_SHAREMODE mode, DWORD flags, REFERENCE_TIME duration,
                                          REFERENCE_TIME period, const WAVEFORMATEX* f, LPCGUID session) {
    HRESULT hr = o_Initialize(c, mode, flags, duration, period, f, session);
    char how[160];
    _snprintf_s(how, sizeof how, _TRUNCATE, "Initialize(%s, buffer %.2f ms, period %.2f ms) -> %#lx", mode == AUDCLNT_SHAREMODE_SHARED ? "shared" : "EXCLUSIVE",
                duration / 1e4, period / 1e4, hr);
    if (SUCCEEDED(hr)) begin_stream(c, f, flags, how);
    else xl::log("sound: %s", how);
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_InitShared(IAudioClient3* c, DWORD flags, UINT32 period_frames, const WAVEFORMATEX* f, LPCGUID session) {
    HRESULT hr = o_InitShared(c, flags, period_frames, f, session);
    char how[160];
    _snprintf_s(how, sizeof how, _TRUNCATE, "InitializeSharedAudioStream(period %u frames) -> %#lx", period_frames, hr);
    if (SUCCEEDED(hr)) begin_stream(reinterpret_cast<IAudioClient*>(c), f, flags, how);
    else xl::log("sound: %s", how);
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_GetBufferSize(IAudioClient* c, UINT32* frames) {
    HRESULT hr = o_GetBufferSize(c, frames);
    if (SUCCEEDED(hr) && frames) {
        AcquireSRWLockExclusive(&g_stream_lock);
        Stream* s = by_client(c);
        bool first = s && !s->buffer_frames;
        int number = s ? s->number : -1;
        if (s) s->buffer_frames = *frames;
        ReleaseSRWLockExclusive(&g_stream_lock);
        if (first) xl::log("sound: stream %d: buffer of %u frames", number, *frames);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_GetPadding(IAudioClient* c, UINT32* frames) {
    HRESULT hr = o_GetPadding(c, frames);
    if (SUCCEEDED(hr) && frames) {
        AcquireSRWLockShared(&g_stream_lock);  // the fields written are the calling thread's stream's own
        Stream* s = by_client(c);
        if (s) {
            s->title_padding = *frames;
            s->t_title_padding = now_us();
        }
        ReleaseSRWLockShared(&g_stream_lock);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_Start(IAudioClient* c) {
    HRESULT hr = o_Start(c);
    AcquireSRWLockExclusive(&g_stream_lock);
    Stream* s = by_client(c);
    int number = s ? s->number : -1;
    if (s && SUCCEEDED(hr)) s->started = true;
    ReleaseSRWLockExclusive(&g_stream_lock);
    if (number >= 0) xl::log("sound: stream %d: Start -> %#lx at %.3f s", number, hr, now_us() / 1e6);
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_Stop(IAudioClient* c) {
    HRESULT hr = o_Stop(c);
    AcquireSRWLockExclusive(&g_stream_lock);
    Stream* s = by_client(c);
    int number = s ? s->number : -1;
    if (s) s->started = false;
    ReleaseSRWLockExclusive(&g_stream_lock);
    if (number >= 0) xl::log("sound: stream %d: Stop -> %#lx at %.3f s", number, hr, now_us() / 1e6);
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_Reset(IAudioClient* c) {
    HRESULT hr = o_Reset(c);
    AcquireSRWLockShared(&g_stream_lock);
    Stream* s = by_client(c);
    int number = s ? s->number : -1;
    ReleaseSRWLockShared(&g_stream_lock);
    if (number >= 0) xl::log("sound: stream %d: Reset -> %#lx at %.3f s", number, hr, now_us() / 1e6);
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_SetEvent(IAudioClient* c, HANDLE event) {
    HRESULT hr = o_SetEvent(c, event);
    AcquireSRWLockShared(&g_stream_lock);
    Stream* s = by_client(c);
    int number = s ? s->number : -1;
    ReleaseSRWLockShared(&g_stream_lock);
    if (number >= 0) xl::log("sound: stream %d: SetEventHandle(%p) -> %#lx", number, event, hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_GetBuffer(IAudioRenderClient* r, UINT32 frames, BYTE** data);
HRESULT STDMETHODCALLTYPE hook_ReleaseBuffer(IAudioRenderClient* r, UINT32 frames, DWORD flags);

HRESULT STDMETHODCALLTYPE hook_GetService(IAudioClient* c, REFIID iid, void** out) {
    HRESULT hr = o_GetService(c, iid, out);
    if (SUCCEEDED(hr) && out && *out && iid == __uuidof(IAudioRenderClient)) {
        void** table = *reinterpret_cast<void***>(*out);
        AcquireSRWLockExclusive(&g_patch_lock);
        if (!seen_table(table)) {
            bool ok = patch(table, 3, &o_GetBuffer, reinterpret_cast<void*>(hook_GetBuffer)) &&
                      patch(table, 4, &o_ReleaseBuffer, reinterpret_cast<void*>(hook_ReleaseBuffer));
            xl::log("sound: render client methods %s", ok ? "watched" : "NOT watched");
        }
        ReleaseSRWLockExclusive(&g_patch_lock);
        AcquireSRWLockExclusive(&g_stream_lock);
        Stream* s = by_client(c);
        if (s) s->render = static_cast<IAudioRenderClient*>(*out);
        ReleaseSRWLockExclusive(&g_stream_lock);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_GetBuffer(IAudioRenderClient* r, UINT32 frames, BYTE** data) {
    long long t = now_us();
    AcquireSRWLockShared(&g_stream_lock);
    Stream* s = by_render(r);
    UINT32 queued = 0;
    if (s && s->client) o_GetPadding(s->client, &queued);
    ReleaseSRWLockShared(&g_stream_lock);
    HRESULT hr = o_GetBuffer(r, frames, data);
    if (s && SUCCEEDED(hr)) {
        s->pointer = data ? *data : nullptr;
        s->asked = frames;
        s->queued_at_get = queued;
        s->t_get = t;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_ReleaseBuffer(IAudioRenderClient* r, UINT32 frames, DWORD flags) {
    AcquireSRWLockShared(&g_stream_lock);
    Stream* s = by_render(r);
    ReleaseSRWLockShared(&g_stream_lock);
    if (!s) return o_ReleaseBuffer(r, frames, g_play ? flags : flags | AUDCLNT_BUFFERFLAGS_SILENT);
    // The copy is taken before the host sees the buffer (it is the title's until ReleaseBuffer returns).
    bool recorded = true;
    if (g_capture && frames && s->pointer) {
        recorded = ring_put(s->number, 0, s->pointer, frames * s->block, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0);
    }
    HRESULT hr = o_ReleaseBuffer(r, frames, g_play ? flags : flags | AUDCLNT_BUFFERFLAGS_SILENT);
    long long t = now_us();
    UINT32 after = 0;
    if (s->client) o_GetPadding(s->client, &after);
    // Counters: only this stream's thread writes them (the title renders each stream from one thread).
    s->buffers++;
    s->frames += frames;
    if (!recorded) s->drops++;
    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) s->silent_by_title++;
    if (s->buffers > 1 && s->queued_at_get == 0) s->empty_at_get++;
    if (s->t_first < 0) s->t_first = t;
    if (s->t_last_release >= 0 && t - s->t_last_release > s->max_gap) s->max_gap = t - s->t_last_release;
    s->t_last_release = t;
    if (g_capture) {
        Row row{s->t_get, t, s->asked, frames, flags, s->queued_at_get, after, s->title_padding,
                s->t_title_padding >= 0 ? s->t_get - s->t_title_padding : -1};
        ring_put(s->number, 1, &row, sizeof row);
    }
    s->pointer = nullptr;
    return hr;
}

void watch_client(IAudioClient* client) {
    void** table = *reinterpret_cast<void***>(client);
    AcquireSRWLockExclusive(&g_patch_lock);
    if (!seen_table(table)) {
        bool ok = patch(table, 3, &o_Initialize, reinterpret_cast<void*>(hook_Initialize)) &&
                  patch(table, 4, &o_GetBufferSize, reinterpret_cast<void*>(hook_GetBufferSize)) &&
                  patch(table, 6, &o_GetPadding, reinterpret_cast<void*>(hook_GetPadding)) &&
                  patch(table, 10, &o_Start, reinterpret_cast<void*>(hook_Start)) &&
                  patch(table, 11, &o_Stop, reinterpret_cast<void*>(hook_Stop)) &&
                  patch(table, 12, &o_Reset, reinterpret_cast<void*>(hook_Reset)) &&
                  patch(table, 13, &o_SetEvent, reinterpret_cast<void*>(hook_SetEvent)) &&
                  patch(table, 14, &o_GetService, reinterpret_cast<void*>(hook_GetService));
        // IAudioClient3 shares the table when the host's object answers it with the same pointer.
        IAudioClient3* three = nullptr;
        bool shared = false;
        if (SUCCEEDED(client->QueryInterface(__uuidof(IAudioClient3), reinterpret_cast<void**>(&three))) && three) {
            shared = *reinterpret_cast<void***>(three) == table;
            if (shared) ok = patch(table, 20, &o_InitShared, reinterpret_cast<void*>(hook_InitShared)) && ok;
            three->Release();
        }
        xl::log("sound: audio client methods %s (IAudioClient3 %s)", ok ? "watched" : "NOT all watched",
                shared ? "in the same table" : "TODO separate table, not watched");
    }
    ReleaseSRWLockExclusive(&g_patch_lock);
}

// --- spatial audio (ISpatialAudioClient: what the title actually renders with) ------------------------------------
// Slots: ISpatialAudioClient 10 ActivateSpatialAudioStream. ISpatialAudioObjectRenderStream 5 Start, 6 Stop,
// 8 BeginUpdatingAudioObjects, 9 EndUpdatingAudioObjects, 10 ActivateSpatialAudioObject. ISpatialAudioObject
// 3 GetBuffer, 8 SetVolume.
// Recording: one WAV per stream, 32-bit float, one channel per static object type of the stream's mask (in bit
// order) and, when the stream has dynamic objects, one more channel with all dynamic objects summed (each times its
// SetVolume). Every pass Begin..End is one CSV row. Muting: at End each object buffer the title wrote is copied and
// then zeroed before the host's End reads it.
using ActivateStream_t = HRESULT(STDMETHODCALLTYPE*)(ISpatialAudioClient*, const PROPVARIANT*, REFIID, void**);
using StreamPlain_t = HRESULT(STDMETHODCALLTYPE*)(ISpatialAudioObjectRenderStream*);
using Begin_t = HRESULT(STDMETHODCALLTYPE*)(ISpatialAudioObjectRenderStream*, UINT32*, UINT32*);
using ActivateObject_t = HRESULT(STDMETHODCALLTYPE*)(ISpatialAudioObjectRenderStream*, AudioObjectType, ISpatialAudioObject**);
using ObjGetBuffer_t = HRESULT(STDMETHODCALLTYPE*)(ISpatialAudioObject*, BYTE**, UINT32*);
using ObjSetVolume_t = HRESULT(STDMETHODCALLTYPE*)(ISpatialAudioObject*, float);
using ObjRelease_t = ULONG(STDMETHODCALLTYPE*)(ISpatialAudioObject*);

ActivateStream_t o_ActivateStream;
StreamPlain_t o_SStart, o_SStop, o_SEnd;
Begin_t o_SBegin;
ActivateObject_t o_ActivateObject;
ObjGetBuffer_t o_ObjGetBuffer;
ObjSetVolume_t o_ObjSetVolume;
ObjRelease_t o_ObjRelease;

struct SpatialObject {
    ISpatialAudioObject* object = nullptr;  // identity only
    int stream = -1;                        // index into g_spatial
    int channel = -1;                       // the WAV channel it adds into
    bool dynamic = false;
    float volume = 1.0f;
    BYTE* buffer = nullptr;                 // this pass's buffer, null when the title did not ask for it
    UINT32 bytes = 0;
};
struct SpatialStream {
    ISpatialAudioObjectRenderStream* stream = nullptr;
    int number = -1;
    UINT32 mask = 0, channels = 0, rate = 0, max_dynamic = 0;
    bool is_float = true;
    int type_channel[32];
    // this pass
    long long t_begin = 0, t_begin_done = 0;
    UINT32 frames = 0, available = 0;
    HRESULT begin_result = 0;
    // counters
    unsigned long long passes = 0, frames_total = 0, begin_failures = 0, late = 0, drops = 0, objects = 0;
    long long t_start = -1, t_first = -1, t_last_begin = -1, max_gap = 0;
    float* mix = nullptr;  // frames x channels, allocated at the first pass of this size
    UINT32 mix_frames = 0;
};
constexpr int kSpatialStreams = 4, kObjects = 2048;
SpatialStream g_spatial[kSpatialStreams];
int g_spatial_count = 0;
SpatialObject g_objects[kObjects];
std::atomic<long> g_object_count{0}, g_objects_unwatched{0};  // high-water mark of g_objects; objects beyond the table
// Buffers of objects beyond the table: still muted (zeroed at the next End), not recorded.
struct Loose {
    BYTE* buffer;
    UINT32 bytes;
};
Loose g_loose[256];
std::atomic<long> g_loose_count{0};
SRWLOCK g_spatial_lock = SRWLOCK_INIT;

SpatialStream* spatial_by_stream(ISpatialAudioObjectRenderStream* p) {
    for (int i = 0; i < g_spatial_count; i++) {
        if (g_spatial[i].stream == p) return &g_spatial[i];
    }
    return nullptr;
}
SpatialObject* object_by_pointer(ISpatialAudioObject* p) {
    long n = g_object_count.load();
    for (long i = n - 1; i >= 0; i--) {  // newest first: the title's live objects are the recent ones
        if (g_objects[i].object == p) return &g_objects[i];
    }
    return nullptr;
}

HRESULT STDMETHODCALLTYPE hook_ObjGetBuffer(ISpatialAudioObject* o, BYTE** buffer, UINT32* bytes) {
    HRESULT hr = o_ObjGetBuffer(o, buffer, bytes);
    if (SUCCEEDED(hr) && buffer && bytes) {
        SpatialObject* so = object_by_pointer(o);
        if (so) {
            so->buffer = *buffer;
            so->bytes = *bytes;
        } else if (!g_play) {
            long i = g_loose_count++;
            if (i < 256) g_loose[i] = {*buffer, *bytes};
        }
    }
    return hr;
}

// The title's last Release of an object frees its slot (the host may give the next object the same address).
ULONG STDMETHODCALLTYPE hook_ObjRelease(ISpatialAudioObject* o) {
    ULONG left = o_ObjRelease(o);
    if (left == 0) {
        AcquireSRWLockExclusive(&g_spatial_lock);
        SpatialObject* so = object_by_pointer(o);
        if (so) *so = SpatialObject{};
        ReleaseSRWLockExclusive(&g_spatial_lock);
    }
    return left;
}

HRESULT STDMETHODCALLTYPE hook_ObjSetVolume(ISpatialAudioObject* o, float volume) {
    HRESULT hr = o_ObjSetVolume(o, volume);
    if (SUCCEEDED(hr)) {
        SpatialObject* so = object_by_pointer(o);
        if (so) so->volume = volume;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_ActivateObject(ISpatialAudioObjectRenderStream* st, AudioObjectType type, ISpatialAudioObject** out) {
    HRESULT hr = o_ActivateObject(st, type, out);
    if (FAILED(hr) || !out || !*out) return hr;
    void** table = *reinterpret_cast<void***>(*out);
    AcquireSRWLockExclusive(&g_patch_lock);
    if (!seen_table(table)) {
        bool ok = patch(table, 2, &o_ObjRelease, reinterpret_cast<void*>(hook_ObjRelease)) &&
                  patch(table, 3, &o_ObjGetBuffer, reinterpret_cast<void*>(hook_ObjGetBuffer)) &&
                  patch(table, 8, &o_ObjSetVolume, reinterpret_cast<void*>(hook_ObjSetVolume));
        xl::log("sound: spatial audio object methods %s", ok ? "watched" : "NOT watched");
    }
    ReleaseSRWLockExclusive(&g_patch_lock);
    AcquireSRWLockExclusive(&g_spatial_lock);
    SpatialStream* s = spatial_by_stream(st);
    // An object the title released and the host made anew at the same address is the same slot again.
    SpatialObject* so = object_by_pointer(*out);
    for (long i = 0; !so && i < g_object_count; i++) {
        if (!g_objects[i].object) so = &g_objects[i];  // a slot freed by Release
    }
    if (!so && g_object_count < kObjects) so = &g_objects[g_object_count];
    if (so && s) {
        bool fresh = g_object_count < kObjects && so == &g_objects[g_object_count];
        *so = SpatialObject{};
        so->object = *out;
        so->stream = int(s - g_spatial);
        so->dynamic = type == AudioObjectType_Dynamic;
        unsigned long bit = 0;
        _BitScanForward(&bit, DWORD(type));
        so->channel = so->dynamic ? int(s->channels) - 1 : s->type_channel[bit];
        if (fresh) g_object_count++;
        s->objects++;
    } else if (!so) {
        g_objects_unwatched++;
    }
    long n = s ? long(s->objects) : 0;
    ReleaseSRWLockExclusive(&g_spatial_lock);
    if (n <= 24 || (n & (n - 1)) == 0) {
        xl::log("sound: spatial stream %d: object #%ld of type %#x%s", s ? s->number : -1, n, unsigned(type),
                so ? "" : " (TODO beyond the objects recorded: neither muted nor recorded)");
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_SBegin(ISpatialAudioObjectRenderStream* st, UINT32* available, UINT32* frames) {
    long long t = now_us();
    HRESULT hr = o_SBegin(st, available, frames);
    SpatialStream* s = spatial_by_stream(st);
    if (s && !s->passes && s->t_last_begin < 0) {
        HMODULE title = GetModuleHandleW(nullptr);
        xl::log("sound: spatial stream %d: first pass on thread %lu (priority %d), called from title+%#llx", s->number, GetCurrentThreadId(),
                GetThreadPriority(GetCurrentThread()), (unsigned long long)(ULONG_PTR(_ReturnAddress()) - ULONG_PTR(title)));
    }
    if (s) {
        s->t_begin = t;
        s->t_begin_done = now_us();
        s->begin_result = hr;
        s->frames = SUCCEEDED(hr) && frames ? *frames : 0;
        s->available = SUCCEEDED(hr) && available ? *available : 0;
        if (FAILED(hr)) s->begin_failures++;
        if (s->t_last_begin >= 0) {
            long long gap = t - s->t_last_begin;
            if (gap > s->max_gap) s->max_gap = gap;
            // later than one and a half periods after the last pass: the device ran without this stream's data
            if (s->frames && s->rate && gap * s->rate > 1500000LL * s->frames) s->late++;
        }
        s->t_last_begin = t;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_SEnd(ISpatialAudioObjectRenderStream* st) {
    SpatialStream* s = spatial_by_stream(st);
    if (s && s->frames) {
        UINT32 frames = s->frames, channels = s->channels;
        if (g_capture && (!s->mix || s->mix_frames < frames)) {
            if (s->mix) VirtualFree(s->mix, 0, MEM_RELEASE);
            s->mix = static_cast<float*>(VirtualAlloc(nullptr, size_t(frames) * channels * 4, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            s->mix_frames = s->mix ? frames : 0;
        }
        if (g_capture && s->mix) memset(s->mix, 0, size_t(frames) * channels * 4);
        UINT32 statics = 0, dynamics = 0;
        int index = int(s - g_spatial);
        long n = g_object_count.load();
        for (long i = 0; i < n; i++) {
            SpatialObject& o = g_objects[i];
            if (o.stream != index || !o.buffer) continue;
            if (o.dynamic) dynamics++;
            else statics++;
            UINT32 have = s->is_float ? o.bytes / 4 : o.bytes / 2;
            if (have > frames) have = frames;
            if (g_capture && s->mix && o.channel >= 0) {
                float* out = s->mix + o.channel;
                float v = o.volume;
                if (s->is_float) {
                    const float* in = reinterpret_cast<const float*>(o.buffer);
                    for (UINT32 f = 0; f < have; f++) out[size_t(f) * channels] += in[f] * v;
                } else {
                    const short* in = reinterpret_cast<const short*>(o.buffer);
                    for (UINT32 f = 0; f < have; f++) out[size_t(f) * channels] += in[f] * (v / 32768.0f);
                }
            }
            if (!g_play) memset(o.buffer, 0, o.bytes);
            o.buffer = nullptr;
        }
        long loose = g_loose_count.exchange(0);
        for (long i = 0; i < loose && i < 256; i++) memset(g_loose[i].buffer, 0, g_loose[i].bytes);
        bool recorded = !g_capture || (s->mix && ring_put(s->number, 0, s->mix, frames * channels * 4));
        if (!recorded) s->drops++;
        s->passes++;
        s->frames_total += frames;
        if (s->t_first < 0) s->t_first = s->t_begin;
        if (g_capture) {
            SpatialRow row{s->t_begin, s->t_begin_done, now_us(), frames, s->available, statics, dynamics, s->begin_result};
            ring_put(s->number, 3, &row, sizeof row);
        }
        s->frames = 0;
    }
    return o_SEnd(st);
}

HRESULT STDMETHODCALLTYPE hook_SStart(ISpatialAudioObjectRenderStream* st) {
    HRESULT hr = o_SStart(st);
    SpatialStream* s = spatial_by_stream(st);
    if (s) s->t_start = now_us();
    xl::log("sound: spatial stream %d: Start -> %#lx at %.3f s", s ? s->number : -1, hr, now_us() / 1e6);
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_SStop(ISpatialAudioObjectRenderStream* st) {
    HRESULT hr = o_SStop(st);
    SpatialStream* s = spatial_by_stream(st);
    xl::log("sound: spatial stream %d: Stop -> %#lx at %.3f s", s ? s->number : -1, hr, now_us() / 1e6);
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_ActivateStream(ISpatialAudioClient* c, const PROPVARIANT* params, REFIID iid, void** out) {
    HRESULT hr = o_ActivateStream(c, params, iid, out);
    wchar_t name[64] = L"?";
    StringFromGUID2(iid, name, 64);
    const SpatialAudioObjectRenderStreamActivationParams* p = nullptr;
    if (params && params->vt == VT_BLOB && params->blob.cbSize >= sizeof *p) {
        p = reinterpret_cast<const SpatialAudioObjectRenderStreamActivationParams*>(params->blob.pBlobData);
    }
    char text[160] = "(no parameters)";
    if (p) format_text(p->ObjectFormat, text, sizeof text);
    xl::log("sound: ISpatialAudioClient::ActivateSpatialAudioStream(%ls, objects %s, static mask %#x, dynamic %u..%u, category %d, "
            "event %p, notify %p) -> %#lx",
            name, text, p ? unsigned(p->StaticObjectTypeMask) : 0, p ? p->MinDynamicObjectCount : 0, p ? p->MaxDynamicObjectCount : 0,
            p ? int(p->Category) : -1, p ? p->EventHandle : nullptr, p ? (void*)p->NotifyObject : nullptr, hr);
    if (FAILED(hr) || !out || !*out || !p || !p->ObjectFormat) return hr;
    if (iid != __uuidof(ISpatialAudioObjectRenderStream)) {
        xl::log("sound: TODO a spatial stream of another kind (%ls): neither muted nor recorded", name);
        return hr;
    }
    auto* st = static_cast<ISpatialAudioObjectRenderStream*>(*out);
    void** table = *reinterpret_cast<void***>(st);
    AcquireSRWLockExclusive(&g_patch_lock);
    if (!seen_table(table)) {
        bool ok = patch(table, 5, &o_SStart, reinterpret_cast<void*>(hook_SStart)) &&
                  patch(table, 6, &o_SStop, reinterpret_cast<void*>(hook_SStop)) &&
                  patch(table, 8, &o_SBegin, reinterpret_cast<void*>(hook_SBegin)) &&
                  patch(table, 9, &o_SEnd, reinterpret_cast<void*>(hook_SEnd)) &&
                  patch(table, 10, &o_ActivateObject, reinterpret_cast<void*>(hook_ActivateObject));
        xl::log("sound: spatial stream methods %s", ok ? "watched" : "NOT watched");
    }
    ReleaseSRWLockExclusive(&g_patch_lock);
    AcquireSRWLockExclusive(&g_stream_lock);
    int number = g_stream_count < kStreams && g_spatial_count < kSpatialStreams ? g_stream_count++ : -1;
    ReleaseSRWLockExclusive(&g_stream_lock);
    if (number < 0) {
        xl::log("sound: TODO a spatial stream beyond the ones recorded: neither muted nor recorded");
        return hr;
    }
    AcquireSRWLockExclusive(&g_spatial_lock);
    SpatialStream& s = g_spatial[g_spatial_count];
    s = SpatialStream{};
    s.stream = st;
    s.number = number;
    s.mask = UINT32(p->StaticObjectTypeMask) & ~UINT32(AudioObjectType_Dynamic);
    s.max_dynamic = p->MaxDynamicObjectCount;
    s.rate = p->ObjectFormat->nSamplesPerSec;
    s.is_float = p->ObjectFormat->wBitsPerSample == 32;
    for (int& c : s.type_channel) c = -1;
    std::string order;
    for (int bit = 1; bit < 32; bit++) {
        if (s.mask & (1u << bit)) {
            s.type_channel[bit] = int(s.channels++);
            order += order.empty() ? "" : " ";
            order += std::to_string(bit);
        }
    }
    if (s.max_dynamic || (UINT32(p->StaticObjectTypeMask) & AudioObjectType_Dynamic)) {
        s.channels++;
        order += " dynamic-sum";
    }
    if (!s.channels) s.channels = 1;
    g_spatial_count++;
    ReleaseSRWLockExclusive(&g_spatial_lock);
    // the recording's format: float, one channel per object type (channel mask 0: the order is in the log)
    WAVEFORMATEXTENSIBLE x{};
    x.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    x.Format.nChannels = WORD(s.channels);
    x.Format.nSamplesPerSec = s.rate;
    x.Format.wBitsPerSample = 32;
    x.Format.nBlockAlign = WORD(4 * s.channels);
    x.Format.nAvgBytesPerSec = s.rate * x.Format.nBlockAlign;
    x.Format.cbSize = 22;
    x.Samples.wValidBitsPerSample = 32;
    x.dwChannelMask = 0;
    x.SubFormat = {WAVE_FORMAT_IEEE_FLOAT, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};  // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
    if (g_capture) ring_put(number, 4, &x, sizeof x);
    xl::log("sound: stream %d = spatial stream: %u channels recorded (object type bits %s)", number, s.channels, order.c_str());
    return hr;
}

void watch_spatial(ISpatialAudioClient* c) {
    void** table = *reinterpret_cast<void***>(c);
    AcquireSRWLockExclusive(&g_patch_lock);
    if (!seen_table(table)) {
        bool ok = patch(table, 10, &o_ActivateStream, reinterpret_cast<void*>(hook_ActivateStream));
        xl::log("sound: spatial audio client methods %s", ok ? "watched" : "NOT watched");
    }
    ReleaseSRWLockExclusive(&g_patch_lock);
}

void report_spatial(const char* when) {
    for (int i = 0; i < g_spatial_count; i++) {
        SpatialStream& s = g_spatial[i];
        if (!s.passes) continue;
        double seconds = s.t_last_begin > s.t_first ? double(s.t_last_begin - s.t_first) / 1e6 : 0;
        xl::log("sound (%s): spatial stream %d: %llu passes, %llu frames (%.2f s of audio in %.2f s), %llu passes LATE (> 1.5 periods "
                "after the one before), longest gap %.2f ms, %llu Begin failures, %llu objects activated, %llu not recorded; %s",
                when, s.number, s.passes, s.frames_total, s.rate ? double(s.frames_total) / s.rate : 0.0, seconds, s.late,
                double(s.max_gap) / 1000.0, s.begin_failures, s.objects, s.drops, g_play ? "played" : "MUTED for the user");
    }
}

std::atomic<long> g_activations{0};

HRESULT STDMETHODCALLTYPE hook_Activate(IMMDevice* device, REFIID iid, DWORD context, PROPVARIANT* params, void** out) {
    HRESULT hr = o_Activate(device, iid, context, params, out);
    bool client = iid == __uuidof(IAudioClient) || iid == __uuidof(IAudioClient2) || iid == __uuidof(IAudioClient3);
    if (++g_activations <= 16) {
        wchar_t name[64] = L"?";
        StringFromGUID2(iid, name, 64);
        xl::log("sound: IMMDevice::Activate(%ls%s) -> %#lx", name, client ? " = an audio client" : "", hr);
    }
    if (SUCCEEDED(hr) && out && *out && client) watch_client(static_cast<IAudioClient*>(*out));
    if (SUCCEEDED(hr) && out && *out && iid == __uuidof(ISpatialAudioClient)) watch_spatial(static_cast<ISpatialAudioClient*>(*out));
    return hr;
}

// The enumerator gives the device class; one device of ours is enough to find its table.
void watch_enumerator(IMMDeviceEnumerator* enumerator) {
    static std::atomic<bool> once{false};
    if (once.exchange(true)) return;
    IMMDevice* device = nullptr;
    HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr) || !device) {
        xl::log("sound: no default render device (%#lx): nothing to mute or record", hr);
        return;
    }
    void** table = *reinterpret_cast<void***>(device);
    AcquireSRWLockExclusive(&g_patch_lock);
    bool ok = patch(table, 3, &o_Activate, reinterpret_cast<void*>(hook_Activate));
    ReleaseSRWLockExclusive(&g_patch_lock);
    // Patch the client class now as well, so that a client the title activates in any way is seen.
    IAudioClient* probe = nullptr;
    if (ok && SUCCEEDED(o_Activate(device, __uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&probe))) && probe) {
        watch_client(probe);
        probe->Release();
    }
    device->Release();
    xl::log("sound: watching the host's audio devices (%s); output %s, %s", ok ? "ok" : "FAILED",
            g_play ? "PLAYED (GULFSTREAM_SOUND=1)" : "MUTED for the user (xlaunch --sound plays it)",
            g_capture ? "recorded (GULFSTREAM_SOUND_CAPTURE)" : "not recorded");
}

HRESULT WINAPI hook_CoCreateInstance(REFCLSID clsid, LPUNKNOWN outer, DWORD context, REFIID iid, LPVOID* out) {
    HRESULT hr = CoCreateInstance(clsid, outer, context, iid, out);
    if (SUCCEEDED(hr) && out && *out && clsid == __uuidof(MMDeviceEnumerator)) {
        IMMDeviceEnumerator* enumerator = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(__uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator)))) {
            start_writer();
            watch_enumerator(enumerator);
            enumerator->Release();
        }
    }
    return hr;
}

}  // namespace

// Called by XlrtStart: reads the switches. Returns the replacement of the title's CoCreateInstance.
void* xlrt_sound_start() {
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_t0);
    wchar_t value[MAX_PATH] = L"";
    if (GetEnvironmentVariableW(L"GULFSTREAM_SOUND", value, MAX_PATH) && value[0] == L'1') g_play = true;
    value[0] = 0;
    DWORD n = GetEnvironmentVariableW(L"GULFSTREAM_SOUND_CAPTURE", value, MAX_PATH);
    if (n && n < MAX_PATH && value[0] == L'0' && value[1] == 0) {
        g_capture = false;
    } else if (n && n < MAX_PATH) {
        g_base = value;
    } else {
        // <data>\sound\<tree>: the tree is the folder above run\ (one file set per worktree, overwritten per run).
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring run = exe;
        run.erase(run.find_last_of(L'\\'));
        std::wstring tree = run.substr(0, run.find_last_of(L'\\'));
        tree = tree.substr(tree.find_last_of(L'\\') + 1);
        std::wstring folder = std::wstring(XlrtFolder(1)) + L"\\sound";
        CreateDirectoryW(folder.c_str(), nullptr);
        g_base = folder + L"\\" + tree;
    }
    xl::log("sound: the title's output will be %s%s%ls", g_play ? "PLAYED" : "MUTED for the user",
            g_capture ? " and recorded to " : " and not recorded", g_capture ? (g_base + L".s<N>.wav").c_str() : L"");
    return reinterpret_cast<void*>(hook_CoCreateInstance);
}

void xlrt_sound_report() {
    if (!g_ring) return;
    drain();
    report("at exit");
}

XLRT_API void XlrtSoundFlush() {
    if (!g_ring) return;
    drain();
    report("flush");
}
