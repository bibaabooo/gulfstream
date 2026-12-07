// xcrdapi.dll for the title: the console's DirectStorage (factory, queues, files, status arrays) over host file I/O,
// with the console's decompression unit done on the CPU: zlib (our own inflate, inflate.cpp), BCPack (the SDK's PC
// library BCPack.dll, loaded at run time), the swizzle stage (swizzle.cpp). Built against the SDK's dstorage_xs.h.
//
// How a request travels:
//   EnqueueRequest  copies the request into the queue's ring (fixed size = the queue's capacity, made once).
//   Submit          links the submitted requests into the engine's ready lists (one per priority) and wakes a
//                   worker. The title's thread does nothing else (no system call per request).
//   pump            (a worker) takes ready requests while there are flights (256, made once) and staging room
//                   (one buffer of the size the title set with SetStagingBufferSize, 32 MiB by default, handed out
//                   in 16 KiB blocks), and issues an overlapped ReadFile for each: straight into the destination
//                   when nothing is to be done to the bytes, else into staging. All files are bound to one I/O
//                   completion port, so any number of reads are in flight while the workers decode.
//   worker          (4 by default, GULFSTREAM_DSTORAGE_WORKERS) takes completions from the port and runs the stages
//                   zlib -> BCPack -> swizzle, each into a scratch buffer of its own (reserved once, committed as
//                   far as the largest request needed) or, for the last stage, straight into the destination.
//   retire          completions arrive in any order; each queue retires its ring IN ORDER: a status entry, fence
//                   signal or event is carried out only when every request before it is done (the API's rule).
// Destinations and sources in the title's XMem memory are held (the memory module's xl_mem_hold / xl_mem_page_hold)
// when a request starts and reached through the window pointers the holds give, not through the title's views; they
// are let go when the request is done. Every write is reported (xl_mem_wrote by address, xl_mem_pages_wrote for
// physical page lists, DestinationIsPhysicalPages), so that the journal tells the graphics module what changed.
// Fences are the graphics module's console objects: they are signalled through their own function table (for our
// d3d12_xs.dll that signals the host fence it wraps, on the CPU).
//
// Compared with the "Revenge" provider (read, not copied): it inflates into a vector allocated per request and
// copies the result into place, with one thread per queue reading synchronously. Here nothing is allocated per
// request, reads of all queues overlap, decoding of independent requests runs in parallel, and the last stage
// writes into the destination itself.
#include "xl.h"
#include "xl_mem.h"
#include <atomic>
#include <intrin.h>
#include <string>
#include <thread>
#include <vector>
#include <dstorage_xs.h>
#include <d3d12_xs.h>
#include "xlrt.h"  // the title names files on console drives (G:\ ...): XlrtHostPath turns them into host paths
#include "inflate.h"
#include "swizzle.h"

namespace {

// --- time and counters ---------------------------------------------------------------------------------------
double g_ns_per_tick = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1e9 / double(f.QuadPart);
}();
inline uint64_t ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return uint64_t(t.QuadPart);
}

using Count = std::atomic<uint64_t>;

// A distribution of times (or counts) without storing samples: log2 buckets with 4 steps each (values within 19 %
// of each other share a bucket), lock-free; percentiles are read from the buckets. Units are whatever the caller
// adds (microseconds for times, requests for batch sizes).
struct Histo {
    static constexpr unsigned kBuckets = 160;
    std::atomic<uint64_t> b[kBuckets] = {};
    Count n{0}, sum{0}, max{0};
    static unsigned index(uint64_t v) {
        if (v < 4) return unsigned(v);
        unsigned long e;
        _BitScanReverse64(&e, v);
        unsigned i = 4 + (unsigned(e) - 2) * 4 + unsigned((v >> (e - 2)) & 3);
        return i < kBuckets ? i : kBuckets - 1;
    }
    static double value(unsigned i) {  // the middle of bucket i
        if (i < 4) return double(i);
        unsigned e = (i - 4) / 4 + 2, sub = (i - 4) & 3;
        return (double(4 + sub) + 0.5) * double(1ull << (e - 2));
    }
    void add(uint64_t v) {
        b[index(v)].fetch_add(1, std::memory_order_relaxed);
        n.fetch_add(1, std::memory_order_relaxed);
        sum.fetch_add(v, std::memory_order_relaxed);
        uint64_t m = max.load(std::memory_order_relaxed);
        while (v > m && !max.compare_exchange_weak(m, v, std::memory_order_relaxed)) {
        }
    }
    double pct(double p) const {
        uint64_t total = n.load(std::memory_order_relaxed), seen = 0;
        if (!total) return 0;
        uint64_t want = uint64_t(double(total) * p);
        if (want >= total) want = total - 1;
        for (unsigned i = 0; i < kBuckets; ++i) {
            seen += b[i].load(std::memory_order_relaxed);
            if (seen > want) return value(i);
        }
        return double(max.load());
    }
    double mean() const {
        uint64_t k = n.load(std::memory_order_relaxed);
        return k ? double(sum.load(std::memory_order_relaxed)) / double(k) : 0.0;
    }
};

struct Counters {
    Count requests, failed, cancelled, short_out, validation;
    Count file_requests, memory_requests, direct_reads, staged_reads, read_bytes, out_bytes;
    Count io_busy_ticks;                  // wall time with at least one read in flight (issued, completion not yet taken)
    Count zlib_n, zlib_in, zlib_out, zlib_ticks;
    Count bcpack_n, bcpack_in, bcpack_out, bcpack_ticks;
    Count swizzle_n, swizzle_bytes, swizzle_ticks;
    Count copy_bytes, copy_ticks;         // gather / scatter where a stretch is not one piece
    Count status, signals, events, signal_failed;
    Count staging_waits, flight_waits, oversize;
    Count scratch_bytes, staging_bytes, ring_bytes;
    Count queues_now, queues_total, files_now, files_total, get_handle;
    Count remapped_writes; // completed address requests whose held pages moved away from that address
    Count title_writes;                   // xl_mem_wrote / xl_mem_pages_wrote calls
    Count holds, hold_ticks, hold_refused, held_requests; // pages held at request start, the time it took, places refused (nothing there)
    Count faults;                         // access violations caught in a request (title memory gone under it)
    Count first_ticks, last_ticks;        // the first request started, the last one finished (wall-clock span)
    // What the title does with the API (the workload): submissions and their sizes, polls of status arrays.
    Count submits, submits_auto, submits_full, submits_empty;  // Submit calls; auto-submits at half capacity; when full
    Count polls, polls_pending;           // IsComplete / GetHResult calls, of them answered "not yet" (in steps of 4096 per thread)
    Count poll_yields;                    // time slices the title's polling loops gave away (see polled())
    Count boosts, boost_ticks, boost_by_poll, boost_by_age;  // workers raised to normal (Engine::boost): how often, how long, why
    Count cls_n[16], cls_bytes[16];       // requests and destination bytes by the memory class of the destination
    Count bar_n, bar_bytes;               // of them in video memory (BAR): decoded into scratch, copied once
    Count read_issue_ticks;               // time inside ReadFile (issuing), all reads
    Count unbuffered_reads, unbuffered_extra; // reads without the host's file cache, bytes read beyond the request (alignment)
    Histo lat_total, lat_wait, lat_read, lat_decode, lat_status;  // us: enqueue->done, submit->start, read, decode, status visible
    Histo batch;                          // requests per submission
    Histo run_bytes;                      // KiB per request (destination size)
} g_n;
inline void add(Count& c, uint64_t v) { c.fetch_add(v, std::memory_order_relaxed); }
std::atomic<int64_t> g_holds_now{0};   // pages held by requests right now (0 when nothing is in flight)

double mib(uint64_t bytes) { return double(bytes) / 1048576.0; }
double ms_per_mb(uint64_t t, uint64_t bytes) { return bytes ? double(t) * g_ns_per_tick / 1e6 / (double(bytes) / 1e6) : 0.0; }
uint64_t workers_cpu_100ns();   // CPU time of the engine's workers so far (kernel + user)
void trace_write();             // GULFSTREAM_DSTORAGE_CSV: the per-request records so far into the file

void report(const char* when) {
    auto v = [](const Count& c) { return c.load(std::memory_order_relaxed); };
    if (!v(g_n.requests) && !v(g_n.queues_total)) return;
    trace_write();
    {
        uint64_t cpu = workers_cpu_100ns();
        auto h = [](const Histo& x, double scale) {
            struct { double mean, p50, p90, p99, max; } r{x.mean() * scale, x.pct(0.5) * scale, x.pct(0.9) * scale, x.pct(0.99) * scale,
                                                         double(x.max.load()) * scale};
            return r;
        };
        auto tot = h(g_n.lat_total, 1e-3), wait = h(g_n.lat_wait, 1e-3), rd = h(g_n.lat_read, 1e-3), dec = h(g_n.lat_decode, 1e-3),
             st = h(g_n.lat_status, 1e-3), bt = h(g_n.batch, 1.0);
        xl::log("dstorage workload (%s): submissions %llu (%llu automatic at half capacity, %llu because full, %llu empty), "
                "requests per submission mean %.1f p50 %.0f p90 %.0f p99 %.0f max %.0f; polls of status arrays %llu (%llu not yet, %llu slices given away); "
                "workers raised to normal %llu times (%llu by a waiting poller, %llu by a request older than the limit), %.1f ms in all; "
                "workers' CPU %.1f ms = %.2f ms per MiB out; ReadFile issue %.2f us per read; %llu reads without the file cache "
                "(%.1f MiB read beyond requests for alignment)",
                when, v(g_n.submits), v(g_n.submits_auto), v(g_n.submits_full), v(g_n.submits_empty), bt.mean, bt.p50, bt.p90, bt.p99,
                bt.max, v(g_n.polls), v(g_n.polls_pending), v(g_n.poll_yields), v(g_n.boosts), v(g_n.boost_by_poll),
                v(g_n.boost_by_age), double(v(g_n.boost_ticks)) * g_ns_per_tick / 1e6, double(cpu) / 1e4,
                v(g_n.out_bytes) ? double(cpu) / 1e4 / mib(v(g_n.out_bytes)) : 0.0,
                (v(g_n.direct_reads) + v(g_n.staged_reads)) ? double(v(g_n.read_issue_ticks)) * g_ns_per_tick / 1e3 /
                                                                  double(v(g_n.direct_reads) + v(g_n.staged_reads))
                                                            : 0.0,
                v(g_n.unbuffered_reads), mib(v(g_n.unbuffered_extra)));
        xl::log("dstorage latency (%s, ms mean/p50/p90/p99/max): enqueue to done %.2f/%.2f/%.2f/%.2f/%.2f; submit to start "
                "%.2f/%.2f/%.2f/%.2f/%.2f; read %.2f/%.2f/%.2f/%.2f/%.2f; decode %.3f/%.3f/%.3f/%.3f/%.3f; status visible to the "
                "title (enqueue of the status to its result) %.2f/%.2f/%.2f/%.2f/%.2f over %llu",
                when, tot.mean, tot.p50, tot.p90, tot.p99, tot.max, wait.mean, wait.p50, wait.p90, wait.p99, wait.max, rd.mean, rd.p50,
                rd.p90, rd.p99, rd.max, dec.mean, dec.p50, dec.p90, dec.p99, dec.max, st.mean, st.p50, st.p90, st.p99, st.max,
                v(g_n.lat_status.n));
        char by_class[512];
        int at = 0;
        for (uint32_t c = 0; c < 16; ++c) {
            if (!v(g_n.cls_n[c])) continue;
            at += _snprintf_s(by_class + at, sizeof by_class - at, _TRUNCATE, "%s%s %llu (%.1f MiB)", at ? ", " : "",
                              c == 15 ? "not XMem" : c == 14 ? "page list" : xl_mem_class_name(c), v(g_n.cls_n[c]), mib(v(g_n.cls_bytes[c])));
            if (at < 0) break;
        }
        if (at > 0) xl::log("dstorage destinations (%s): %s; in video memory %llu (%.1f MiB, decoded into scratch and copied once)", when,
                            by_class, v(g_n.bar_n), mib(v(g_n.bar_bytes)));
    }
    xl::log("dstorage counters (%s): %llu requests (%llu failed, %llu cancelled, %llu invalid, %llu short), %llu from files, %llu "
            "from memory; read %.1f MiB in %llu direct + %llu staged reads, reads in flight (issue to pick-up) %.2f ms/MB; out %.1f MiB; first to last "
            "request %.0f ms",
            when, v(g_n.requests), v(g_n.failed), v(g_n.cancelled), v(g_n.validation), v(g_n.short_out), v(g_n.file_requests),
            v(g_n.memory_requests), mib(v(g_n.read_bytes)), v(g_n.direct_reads), v(g_n.staged_reads),
            ms_per_mb(v(g_n.io_busy_ticks), v(g_n.read_bytes)), mib(v(g_n.out_bytes)),
            double(v(g_n.last_ticks) - v(g_n.first_ticks)) * g_ns_per_tick / 1e6);
    xl::log("dstorage counters (%s): zlib %llu (%.1f -> %.1f MiB, %.2f ms/MB out), bcpack %llu (%.1f -> %.1f MiB, %.2f ms/MB out), "
            "swizzle %llu (%.1f MiB, %.2f ms/MB), copies %.1f MiB (%.2f ms/MB); status %llu, signals %llu (%llu failed), events %llu; "
            "waits for staging %llu, for flights %llu, oversize %llu; memory: staging %.0f MiB, scratch %.0f MiB, rings %.1f MiB; "
            "%llu title writes journaled (%llu held pieces remapped); holds %llu pages (%.3f us per request that held, %lld held now), %llu refused, %llu faults",
            when, v(g_n.zlib_n), mib(v(g_n.zlib_in)), mib(v(g_n.zlib_out)), ms_per_mb(v(g_n.zlib_ticks), v(g_n.zlib_out)),
            v(g_n.bcpack_n), mib(v(g_n.bcpack_in)), mib(v(g_n.bcpack_out)), ms_per_mb(v(g_n.bcpack_ticks), v(g_n.bcpack_out)),
            v(g_n.swizzle_n), mib(v(g_n.swizzle_bytes)), ms_per_mb(v(g_n.swizzle_ticks), v(g_n.swizzle_bytes)),
            mib(v(g_n.copy_bytes)), ms_per_mb(v(g_n.copy_ticks), v(g_n.copy_bytes)), v(g_n.status), v(g_n.signals),
            v(g_n.signal_failed), v(g_n.events), v(g_n.staging_waits), v(g_n.flight_waits), v(g_n.oversize),
            mib(v(g_n.staging_bytes)), mib(v(g_n.scratch_bytes)), mib(v(g_n.ring_bytes)), v(g_n.title_writes), v(g_n.remapped_writes), v(g_n.holds),
            v(g_n.held_requests) ? double(v(g_n.hold_ticks)) * g_ns_per_tick / 1e3 / double(v(g_n.held_requests)) : 0.0,
            (long long)g_holds_now.load(std::memory_order_relaxed), v(g_n.hold_refused), v(g_n.faults));
}

// GULFSTREAM_DSTORAGE_TRACE=1: one log line per finished request (else the first 8).
const bool g_trace = [] {
    wchar_t v[8];
    return GetEnvironmentVariableW(L"GULFSTREAM_DSTORAGE_TRACE", v, 8) && v[0] == L'1';
}();

// Every 10 s while requests come in: a thread of its own that sleeps, so the line comes even when nothing finishes.
void reporter() {
    uint64_t said = 0;
    for (;;) {
        Sleep(10000);
        uint64_t now = g_n.requests.load(std::memory_order_relaxed);
        if (now != said) report("every 10 s");
        said = now;
    }
}

// Nothing in flight and nothing waiting: the end of a burst. Said at most every 250 ms, and only when there is news.
std::atomic<uint64_t> g_last_idle{0}, g_idle_requests{0};
void report_idle() {
    uint64_t now = ticks(), last = g_last_idle.load(std::memory_order_relaxed);
    uint64_t requests = g_n.requests.load(std::memory_order_relaxed);
    if (requests == g_idle_requests.load(std::memory_order_relaxed) || double(now - last) * g_ns_per_tick < 250e6) return;
    if (g_last_idle.compare_exchange_strong(last, now)) {
        g_idle_requests.store(requests);
        report("idle: nothing in flight");
    }
}

template <typename... A>
void log_some(std::atomic<long>& said, long limit, const char* format, A... args) {
    if (said.fetch_add(1) < limit) xl::log(format, args...);
}

std::wstring sdk_bin() {
    wchar_t path[MAX_PATH] = L"C:\\gulfstream-work\\gdkx-ref\\sdk\\devpctools";
    GetEnvironmentVariableW(L"GULFSTREAM_SDK_BIN", path, MAX_PATH);
    return path;
}
std::wstring module_dir() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&g_ns_per_tick), &self);
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring dir(path);
    return dir.substr(0, dir.find_last_of(L'\\'));
}

// --- BCPack: the SDK's PC library, beside us (the launcher copies it into run\) or in GULFSTREAM_SDK_BIN ------------
using BCPackDecompressFn = HRESULT(__cdecl*)(size_t, void*, size_t, const void*, size_t);
BCPackDecompressFn bcpack() {
    static BCPackDecompressFn fn = [] {
        HMODULE dll = nullptr;
        std::wstring tried;
        for (const std::wstring& dir : {module_dir(), sdk_bin()}) {
            std::wstring path = dir + L"\\BCPack.dll";
            dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            tried += L" " + path;
            if (dll) break;
        }
        auto f = dll ? reinterpret_cast<BCPackDecompressFn>(GetProcAddress(dll, "BCPackDecompress")) : nullptr;
        xl::log("dstorage: BCPack.dll %s (tried%ls)", f ? "loaded" : "NOT FOUND: BCPack requests fail", tried.c_str());
        return f;
    }();
    return fn;
}

// --- places: a stretch of memory as the layer reads or writes it ------------------------------------------------
// A request's destination and source in the title's XMem memory are HELD from the moment the request starts until
// its last byte is written and its read has completed: every physical page under the stretch gets a hold of the
// memory module (xl_mem_hold per 64 KiB of a title address, xl_mem_page_hold per page of a page list), and the
// layer writes through the window pointers the holds gave. If the title frees or unmaps those pages meanwhile, they
// stay (zombies) until the unhold: the bytes land in pages nobody else owns, never in a page that has a new owner
// and never into a closed chunk (the second memory audit's "here" race: with snapshot pointers 513 access violations
// and 264 foreign bytes in pages of a new owner in 6 s). Private memory (the title's pools) needs no hold: it lives
// as long as its range. The pieces are kept per flight in vectors that only grow (nothing is allocated per request
// once they are as large as the largest request), and the hold costs about 0.03 us per 64 KiB (counter "holds").
struct Held {
    std::vector<xl_mem_span> spans;   // the stretch, piece by piece, as the layer reaches it
    std::vector<uintptr_t> numbers;   // page numbers held by number (page lists)
    std::vector<xl_mem_held_piece> pages; // acquired physical identities and their positions in the address span
};

struct Place {
    enum Kind : uint8_t { Plain, Title, Pages } kind = Plain;
    uint8_t* addr = nullptr;   // Plain / Title: the address the title gave
    size_t size = 0;
    uint8_t* flat = nullptr;   // the whole stretch as one piece the layer may use (else the pieces in `held`)
    Held* held = nullptr;      // the flight's: holds taken for this place and its pieces
    uint8_t cls = 15;          // xl_mem_class of the first piece; 14 a page list, 15 not XMem memory
    uint32_t page_offset = 0;  // Pages: where the request's bytes begin in its first page (DestinationPageOffset)
    bool bar = false;          // video memory the CPU reaches through the BAR (xl_mem_info.kind & XL_MEM_BAR): written
                               // once, in order, never read (reads there run at 0.045 GiB/s): every stage into scratch
};

void unhold(Place& p) {
    if (!p.held) return;
    Held& h = *p.held;
    for (uintptr_t n : h.numbers) xl_mem_page_unhold(n);
    for (const auto& piece : h.pages) xl_mem_unhold(piece.page);
    g_holds_now.fetch_sub(int64_t(h.numbers.size() + h.pages.size()), std::memory_order_relaxed);
    h.numbers.clear();
    h.pages.clear();
    h.spans.clear();
    p.held = nullptr;
    p.flat = nullptr;
}

inline void add_span(Held& h, uint8_t* here, size_t bytes) {
    if (!h.spans.empty() && static_cast<uint8_t*>(h.spans.back().here) + h.spans.back().bytes == here) {
        h.spans.back().bytes += bytes;
    } else {
        h.spans.push_back({here, bytes});
    }
}

HRESULT place_memory(Place& p, void* address, size_t size, Held* held) {
    p = {};
    p.addr = static_cast<uint8_t*>(address);
    p.size = size;
    if (!size) {
        p.flat = p.addr;
        return S_OK;
    }
    uint64_t t = ticks();
    p.held = held;
    uint8_t* at = p.addr;
    size_t left = size;
    while (left) {
        size_t piece = 65536 - (uintptr_t(at) & 0xffff);
        if (piece > left) piece = left;
        xl_mem_info info;
        uint8_t* here = nullptr;
        // The hold, and where it holds nothing a look at what is there. That look is used without a hold only for
        // private memory or an alias of private memory (it lives as long as its range); a page the title mapped
        // between the two calls is held on the next round instead (audit 3 #7: its window pointer was used unheld).
        for (int round = 0;; ++round) {
            if (xl_mem_hold(at, &info)) {
                if (at == p.addr) p.cls = uint8_t(info.cls);
                held->pages.push_back({uint32_t((uintptr_t(at) >> 16) - (uintptr_t(address) >> 16)), info.page});
                g_holds_now.fetch_add(1, std::memory_order_relaxed);
                here = static_cast<uint8_t*>(info.here);
                break;
            }
            if (!info.range_base) {
                if (at == p.addr) {  // not XMem memory of the title: the address itself (as host memory, the title's business)
                    p.held = nullptr;
                    p.flat = p.addr;
                    return S_OK;
                }
                here = at;
                break;
            }
            xl_mem_info q;
            if (!xl_mem_query(at, &q) || q.state == XL_MEM_AT_NOTHING) break;  // nothing there (or gone): refused below
            if (q.state == XL_MEM_AT_PRIVATE || (q.state == XL_MEM_AT_ALIAS && q.page == ~0u)) {
                if (at == p.addr) p.cls = uint8_t(q.cls);
                if (at == p.addr) p.bar = (q.kind & XL_MEM_BAR) != 0;
                here = static_cast<uint8_t*>(q.here);
                break;
            }
            if (round == 16) break;  // the title keeps changing the mapping under us: refused like nothing mapped
        }
        if (!here) {  // nothing mapped there, or a page the title freed already
            unhold(p);
            add(g_n.hold_refused, 1);
            return E_DSTORAGE_ACCESS_VIOLATION;
        }
        add_span(*held, here, piece);
        at += piece;
        left -= piece;
    }
    p.kind = Place::Title;
    if (held->spans.size() == 1) p.flat = static_cast<uint8_t*>(held->spans[0].here);
    add(g_n.hold_ticks, ticks() - t);
    add(g_n.holds, held->pages.size());
    add(g_n.held_requests, 1);
    return S_OK;
}

HRESULT place_pages(Place& p, const ULONG_PTR* pages, uint32_t offset, size_t size, Held* held) {
    p = {};
    p.kind = Place::Pages;
    p.cls = 14;
    p.size = size;
    p.page_offset = offset;
    if (!pages || offset >= 65536) return E_INVALIDARG;
    uint64_t t = ticks();
    p.held = held;
    size_t left = size, at = offset;
    for (size_t i = 0; left; ++i) {
        ULONG_PTR number = pages[i];  // the title's array is read once, here
        auto* page = static_cast<uint8_t*>(xl_mem_page_hold(number));
        if (!page) {  // not a page the title holds (never allocated, or freed already)
            unhold(p);
            add(g_n.hold_refused, 1);
            return E_DSTORAGE_ACCESS_VIOLATION;
        }
        held->numbers.push_back(number);
        g_holds_now.fetch_add(1, std::memory_order_relaxed);
        size_t n = 65536 - at < left ? 65536 - at : left;
        add_span(*held, page + at, n);
        left -= n;
        at = 0;
    }
    if (held->spans.size() == 1) p.flat = static_cast<uint8_t*>(held->spans[0].here);
    add(g_n.hold_ticks, ticks() - t);
    add(g_n.holds, held->numbers.size());
    add(g_n.held_requests, 1);
    return S_OK;
}

// Calls fn(here, bytes) for the pieces of `p` in order (what was held when the request started).
template <typename F>
HRESULT each(const Place& p, F&& fn) {
    if (p.flat) {
        fn(p.flat, p.size);
        return S_OK;
    }
    if (!p.held) return E_DSTORAGE_ACCESS_VIOLATION;
    size_t left = p.size;  // may be less than the place (a short output into the first part of it)
    for (const xl_mem_span& s : p.held->spans) {
        if (!left) break;
        size_t n = s.bytes < left ? s.bytes : left;
        fn(static_cast<uint8_t*>(s.here), n);
        left -= n;
    }
    return S_OK;
}

HRESULT scatter(const Place& p, const uint8_t* from) {
    uint64_t t = ticks();
    HRESULT hr = each(p, [&](uint8_t* here, size_t n) {
        memcpy(here, from, n);
        from += n;
    });
    add(g_n.copy_ticks, ticks() - t);
    add(g_n.copy_bytes, p.size);
    return hr;
}
HRESULT gather(const Place& p, uint8_t* to) {
    uint64_t t = ticks();
    HRESULT hr = each(p, [&](uint8_t* here, size_t n) {
        memcpy(to, here, n);
        to += n;
    });
    add(g_n.copy_ticks, ticks() - t);
    add(g_n.copy_bytes, p.size);
    return hr;
}
// Journals what a request wrote: by address into title memory, by page number into page lists.
void wrote(const Place& p, size_t bytes) {
    if (!bytes) return;
    if (p.kind == Place::Title) {
        if (p.held && !p.held->pages.empty()) {
            const size_t changed = xl_mem_held_wrote(p.addr, bytes, p.held->pages.data(), p.held->pages.size());
            if (changed) {
                static std::atomic<long> said{};
                add(g_n.remapped_writes, changed);
                log_some(said, 8, "dstorage: completion wrote %zu held physical pieces after destination remap", changed);
            }
        } else {
            xl_mem_wrote(p.addr, bytes);
        }
        add(g_n.title_writes, 1);
    } else if (p.kind == Place::Pages && p.held && !p.held->numbers.empty()) {
        // With the byte extent (section 16, S2): the graphics module marks stale only the textures under these bytes.
        xl_mem_pages_wrote2(p.held->numbers.data(), p.held->numbers.size(), p.page_offset, bytes);
        add(g_n.title_writes, 1);
    }
}

// --- switches (read once) ------------------------------------------------------------------------------------
int env_int(const wchar_t* name, int fallback) {
    wchar_t text[32];
    return GetEnvironmentVariableW(name, text, 32) ? _wtoi(text) : fallback;
}
// GULFSTREAM_DSTORAGE_UNBUFFERED=1 (default 0): file reads bypass the host's file cache (FILE_FLAG_NO_BUFFERING): the
// drive writes into staging (or, where offset, size and address are on the drive's sector size, into the
// destination itself) by DMA, with no copy out of the cache and nothing of the archives left in the standby list.
// A staged read is widened to whole sectors; the request's bytes start `skip` bytes into it. NOT the default
// (measured, docs\directstorage-design.md section 4): replaying the title's 9,769 start-up reads, the process CPU
// per MiB was the same (0.30 against 0.28 ms) and the drive cold was no faster; in the game the start-up took 5.5 s
// instead of 3.7 s (reads up to 0.8 s: the title opens the same archives through the cache, and a read that
// bypasses it must first get the cached pages of the file written or checked).
const bool g_unbuffered = env_int(L"GULFSTREAM_DSTORAGE_UNBUFFERED", 0) != 0;

// --- GULFSTREAM_DSTORAGE_CSV=<file>: one record per request (times in us since the engine started), rewritten with
// each counter report. For measurement only: 512 Ki records are committed when the switch is on, none without.
struct TraceRec {
    uint64_t t_enq, t_sub, t_start, t_read, t_end;  // ticks
    uint64_t offset, options;
    uint32_t src, dst, inter;
    uint16_t file, queue;
    uint8_t cls, place, worker, direct;
    int32_t hr;
};
struct TraceStore {
    TraceRec* recs = nullptr;
    size_t cap = 0;
    std::atomic<size_t> n{0};
    size_t written = ~size_t(0);
    std::wstring path;
    uint64_t t0 = 0;
    SRWLOCK lock = SRWLOCK_INIT;        // names, writing
    std::vector<std::wstring> files;    // by id
    std::vector<std::string> queues;    // by id
} g_tr;

void trace_init() {
    wchar_t path[MAX_PATH];
    g_tr.t0 = ticks();
    if (!GetEnvironmentVariableW(L"GULFSTREAM_DSTORAGE_CSV", path, MAX_PATH)) return;
    g_tr.cap = 512u << 10;
    g_tr.recs = static_cast<TraceRec*>(VirtualAlloc(nullptr, g_tr.cap * sizeof(TraceRec), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!g_tr.recs) g_tr.cap = 0;
    g_tr.path = path;
    xl::log("dstorage: per-request records into '%ls' (at most %zu)", path, g_tr.cap);
}
uint16_t trace_name_file(const std::wstring& name) {
    AcquireSRWLockExclusive(&g_tr.lock);
    g_tr.files.push_back(name);
    size_t id = g_tr.files.size() - 1;
    ReleaseSRWLockExclusive(&g_tr.lock);
    return uint16_t(id);
}
uint16_t trace_name_queue(const std::string& name) {
    AcquireSRWLockExclusive(&g_tr.lock);
    g_tr.queues.push_back(name);
    size_t id = g_tr.queues.size() - 1;
    ReleaseSRWLockExclusive(&g_tr.lock);
    return uint16_t(id);
}
void trace_write() {
    if (!g_tr.recs || !TryAcquireSRWLockExclusive(&g_tr.lock)) return;
    size_t n = g_tr.n.load(std::memory_order_acquire);
    if (n > g_tr.cap) n = g_tr.cap;
    if (n != g_tr.written) {
        HANDLE h = CreateFileW(g_tr.path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            std::string out;
            out.reserve(n * 120 + 4096);
            char line[512];
            for (size_t i = 0; i < g_tr.files.size(); ++i) {
                _snprintf_s(line, sizeof line, _TRUNCATE, "# file %zu %ls\n", i, g_tr.files[i].c_str());
                out += line;
            }
            for (size_t i = 0; i < g_tr.queues.size(); ++i) {
                _snprintf_s(line, sizeof line, _TRUNCATE, "# queue %zu %s\n", i, g_tr.queues[i].c_str());
                out += line;
            }
            out += "enq_us,sub_us,start_us,read_us,end_us,queue,file,offset,src,inter,dst,options,cls,place,direct,worker,hr\n";
            auto us = [](uint64_t t) { return t ? double(t - g_tr.t0) * g_ns_per_tick / 1e3 : -1.0; };
            for (size_t i = 0; i < n; ++i) {
                const TraceRec& r = g_tr.recs[i];
                _snprintf_s(line, sizeof line, _TRUNCATE, "%.1f,%.1f,%.1f,%.1f,%.1f,%u,%u,%llu,%u,%u,%u,%#llx,%u,%u,%u,%u,%#x\n", us(r.t_enq),
                            us(r.t_sub), us(r.t_start), us(r.t_read), us(r.t_end), r.queue, r.file, r.offset, r.src, r.inter, r.dst,
                            r.options, r.cls, r.place, r.direct, r.worker, unsigned(r.hr));
                out += line;
            }
            DWORD done = 0;
            WriteFile(h, out.data(), DWORD(out.size()), &done, nullptr);
            CloseHandle(h);
            g_tr.written = n;
        }
    }
    ReleaseSRWLockExclusive(&g_tr.lock);
}

// --- the objects the title sees ------------------------------------------------------------------------------
template <typename Interface>
class Unknown : public Interface {
public:
    virtual ~Unknown() = default;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG left = --refs_;
        if (left == 0) delete this;
        return left;
    }

protected:
    std::atomic<ULONG> refs_{1};
};

class File final : public Unknown<IDStorageFileX> {
public:
    File(HANDLE handle, HANDLE raw, uint32_t sector, const wchar_t* title_path, const wchar_t* host_path)
        : handle_(handle), raw_(raw), sector_(sector), title_path_(title_path), host_path_(host_path) {
        add(g_n.files_now, 1);
        add(g_n.files_total, 1);
        id_ = g_tr.recs ? trace_name_file(title_path_) : 0;
    }
    ~File() override {
        Close();
        g_n.files_now.fetch_sub(1);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IDStorageFileX) || iid == __uuidof(IUnknown)) {
            AddRef();
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    void Close() override {
        HANDLE handle = handle_.exchange(INVALID_HANDLE_VALUE);
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        handle = raw_.exchange(INVALID_HANDLE_VALUE);
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
    // The caller closes what this returns (the API says so), so it is a handle of its own: a second open of the
    // file, not bound to our completion port (a duplicate would share the port binding and route the title's own
    // overlapped reads to our workers).
    HANDLE GetHandle() override {
        static std::atomic<long> said{0};
        add(g_n.get_handle, 1);
        HANDLE h = CreateFileW(host_path_.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        log_some(said, 4, "dstorage: GetHandle on '%ls' -> %p", title_path_.c_str(), h);
        return h;
    }
    HANDLE io() const { return handle_.load(std::memory_order_relaxed); }
    HANDLE raw() const { return raw_.load(std::memory_order_relaxed); }  // without the file cache, or INVALID_HANDLE_VALUE
    uint32_t sector() const { return sector_; }                           // alignment the raw handle needs (power of 2)
    uint16_t id() const { return id_; }
    const std::wstring& title_path() const { return title_path_; }

private:
    std::atomic<HANDLE> handle_, raw_;
    uint32_t sector_;
    uint16_t id_ = 0;
    std::wstring title_path_, host_path_;
};

// The title waits for its requests by polling status arrays in a loop (22-74 million polls in its first 4 s, all
// but a few hundred answered "not yet"). On the console that loop costs nothing anyone else needs; here it shares
// cores (and SMT siblings) with the workers that do the decoding it waits for. So a poll answered "not yet" pauses
// the core briefly (_mm_pause: the sibling thread gets the core's issue slots), and after 256 such answers in a row
// on one thread it gives the rest of its time slice to a ready thread on its processor (SwitchToThread), which
// costs the title at most one slice of latency it was spending on spinning. GULFSTREAM_DSTORAGE_POLL_YIELD=0: plain
// polls. Counted per thread and added to the counters every 4096 polls (no shared cache line in the title's loop).
// "In a row" means BACK TO BACK (audit finding 3): a pending poll more than kPollGapUs after the thread's previous
// one starts a new run. A thread that looks at a pending status a few times per frame is not spinning and must not
// lose its slice in the middle of its frame (before: 256 such polls over 32 frames gave the slice to a lower thread,
// worst 22.85 ms in the audit's harness). A spinning loop polls every 10-100 ns, far below the gap. The time is the
// time-stamp counter (one instruction, no system call): kPollGapUs is turned into ticks once the engine starts;
// until then a guess for 5 GHz (a gap of 30 us at 5 GHz is 50 us at 3 GHz: still "not back to back").
constexpr double kPollGapUs = 30.0;
uint64_t g_poll_gap_ticks = uint64_t(kPollGapUs * 5000.0);
void calibrate_poll_gap() {
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    const uint64_t t0 = __rdtsc();
    do {
        QueryPerformanceCounter(&b);
    } while (double(b.QuadPart - a.QuadPart) < double(f.QuadPart) * 200e-6);   // 200 us, once per process
    const double ticks_per_us = double(__rdtsc() - t0) / (double(b.QuadPart - a.QuadPart) * 1e6 / double(f.QuadPart));
    if (ticks_per_us > 100.0 && ticks_per_us < 20000.0) g_poll_gap_ticks = uint64_t(kPollGapUs * ticks_per_us);
}
const bool g_poll_yield = env_int(L"GULFSTREAM_DSTORAGE_POLL_YIELD", 1) != 0;
void title_waits();   // Engine::boost for a spinning poller (below)
thread_local uint32_t t_polls, t_pending, t_run;
thread_local uint64_t t_last_pending;   // time-stamp counter at this thread's previous pending poll
inline void polled(bool done) {
    ++t_polls;
    if (!done) {
        ++t_pending;
        if (g_poll_yield) {
            const uint64_t now = __rdtsc();
            if (now - t_last_pending > g_poll_gap_ticks) t_run = 0;   // not back to back: a new run
            t_last_pending = now;
            _mm_pause();
            if (++t_run >= 256) {
                t_run = 0;
                title_waits();   // a title thread waits for a request: the workers must not be the ones that wait
                SwitchToThread();
                add(g_n.poll_yields, 1);
                t_last_pending = __rdtsc();   // the slice given away is not a gap in the spinning
            }
        }
    } else {
        t_run = 0;
    }
    if (t_polls >= 4096) {
        add(g_n.polls, t_polls);
        add(g_n.polls_pending, t_pending);
        t_polls = t_pending = 0;
    }
}

class StatusArray final : public Unknown<IDStorageStatusArrayX> {
public:
    explicit StatusArray(UINT32 capacity) : slots_(capacity) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IDStorageStatusArrayX) || iid == __uuidof(IUnknown)) {
            AddRef();
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    bool IsComplete(UINT32 index) override {
        bool done = index < slots_.size() && slots_[index].load(std::memory_order_acquire) != kPending;
        polled(done);
        return done;
    }
    HRESULT GetHResult(UINT32 index) override {
        if (index >= slots_.size()) return E_INVALIDARG;
        LONG v = slots_[index].load(std::memory_order_acquire);
        polled(v != kPending);
        return v == kPending ? E_PENDING : HRESULT(v);
    }
    void pending(UINT32 index) {
        if (index < slots_.size()) slots_[index].store(kPending, std::memory_order_relaxed);
    }
    void complete(UINT32 index, HRESULT hr) {
        if (index < slots_.size()) slots_[index].store(hr, std::memory_order_release);
    }

private:
    static constexpr LONG kPending = LONG(0x8000000A);  // E_PENDING's own value: never a final result
    std::vector<std::atomic<LONG>> slots_;
};

class Queue;

// One slot of a queue's ring.
struct Entry {
    enum Kind : uint8_t { Request, Status, Signal, Event };
    enum State : uint8_t { Free, Queued, Ready, Running, Done };
    Kind kind;
    std::atomic<uint8_t> state;
    std::atomic<bool> cancelled;
    HRESULT hr;
    Entry* next;  // the engine's ready list
    Queue* queue;
    uint64_t t_enq, t_sub;  // ticks: enqueued, submitted
    bool pend;              // a page-list destination counted in xmem's pending books at Submit (undone at done)
    union {
        DSTORAGE_REQUEST request;
        struct {
            StatusArray* array;
            UINT32 index;
        } status;
        struct {
            ID3D12Fence* fence;
            UINT64 value;
        } signal;
        HANDLE event;
    };
};

// A request that has been started and is not finished.
struct Flight {
    OVERLAPPED ov;      // first: the completion port hands back &ov
    Entry* entry;
    Place dst, src;     // held from the start of the request until release()
    Held dst_held, src_held;
    uint8_t* staging;   // staging blocks (or an oversize buffer) the read went into, or null
    unsigned blocks;    // staging blocks held (0 with oversize)
    bool oversize;
    bool direct;        // the read went straight into the destination
    bool raw;           // the read bypasses the file cache (the file's raw handle)
    bool reads;         // counts as a read in flight
    uint32_t size;      // bytes read
    uint32_t skip;      // unbuffered reads: bytes before the request's first byte in the read (alignment)
    uint32_t length;    // bytes the read asks for (size, or more for an aligned unbuffered read)
    uint64_t t_start, t_read;  // ticks: taken by a worker, read completed
    Flight* next_free;
};

struct Scratch {
    uint8_t* base = nullptr;
    size_t committed = 0;
    uint8_t* temp = nullptr;
};
constexpr size_t kScratchReserve = (32u << 20) + (64u << 10);

struct Worker {
    Scratch scratch[2];
    unsigned index = 0;
    uint8_t* get(unsigned which, size_t bytes) {
        Scratch& s = scratch[which & 1];
        if (bytes > kScratchReserve) {
            s.temp = static_cast<uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            add(g_n.oversize, 1);
            return s.temp;
        }
        if (!s.base) s.base = static_cast<uint8_t*>(VirtualAlloc(nullptr, kScratchReserve, MEM_RESERVE, PAGE_READWRITE));
        if (!s.base) return nullptr;
        if (bytes > s.committed) {
            size_t want = (bytes + (1u << 20) - 1) & ~size_t((1u << 20) - 1);
            if (want > kScratchReserve) want = kScratchReserve;
            if (!VirtualAlloc(s.base, want, MEM_COMMIT, PAGE_READWRITE)) return nullptr;
            add(g_n.scratch_bytes, want - s.committed);
            s.committed = want;
        }
        return s.base;
    }
    void drop_temps() {
        for (Scratch& s : scratch) {
            if (s.temp) VirtualFree(s.temp, 0, MEM_RELEASE);
            s.temp = nullptr;
        }
    }
};

// Staging: one buffer, handed out in blocks of 16 KiB, first fit.
class Staging {
public:
    static constexpr size_t kBlock = 16u << 10;
    void configure(size_t bytes) {
        if (!base_) size_ = bytes < (1u << 20) ? (1u << 20) : (bytes + kBlock - 1) & ~(kBlock - 1);
    }
    uint8_t* alloc(size_t bytes, unsigned* blocks_out) {
        if (!base_ && !init()) return nullptr;
        unsigned k = unsigned((bytes + kBlock - 1) / kBlock);
        if (k == 0) k = 1;
        if (k > blocks_) return nullptr;
        unsigned run = 0;
        for (unsigned i = 0; i < blocks_; ++i) {
            if (run == 0 && (i & 63) == 0 && used_[i >> 6] == ~0ull) {
                i += 63;
                continue;
            }
            if (used_[i >> 6] & (1ull << (i & 63))) {
                run = 0;
                continue;
            }
            if (++run == k) {
                unsigned first = i + 1 - k;
                for (unsigned j = first; j <= i; ++j) used_[j >> 6] |= 1ull << (j & 63);
                *blocks_out = k;
                return base_ + size_t(first) * kBlock;
            }
        }
        return nullptr;
    }
    void free(uint8_t* p, unsigned k) {
        unsigned first = unsigned((p - base_) / kBlock);
        for (unsigned j = first; j < first + k; ++j) used_[j >> 6] &= ~(1ull << (j & 63));
    }
    size_t size() const { return size_; }
    bool fits(size_t bytes) const { return bytes <= size_; }

private:
    bool init() {
        base_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, size_, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!base_) return false;
        blocks_ = unsigned(size_ / kBlock);
        used_.assign((blocks_ + 63) / 64, 0);
        if (blocks_ & 63) used_.back() = ~0ull << (blocks_ & 63);
        add(g_n.staging_bytes, size_);
        return true;
    }
    uint8_t* base_ = nullptr;
    size_t size_ = 32u << 20;
    unsigned blocks_ = 0;
    std::vector<uint64_t> used_;
};

// --- the engine: one per process ---------------------------------------------------------------------------
class Engine {
public:
    static constexpr ULONG_PTR kIo = 1, kPump = 2, kRun = 3;
    static constexpr unsigned kMaxFlights = 1024;  // GULFSTREAM_DSTORAGE_FLIGHTS (default 256) up to this

    void start();
    HANDLE port() const { return port_; }
    void configure_staging(size_t bytes) {
        AcquireSRWLockExclusive(&lock_);
        staging_.configure(bytes);
        ReleaseSRWLockExclusive(&lock_);
    }
    void set_affinity(UINT64 mask) {
        for (HANDLE t : threads_) SetThreadAffinityMask(t, DWORD_PTR(mask));
    }
    // Links a chain of submitted requests (entry->next) into the ready list of a priority.
    void submit(Entry* first, Entry* last, unsigned priority) {
        AcquireSRWLockExclusive(&lock_);
        last->next = nullptr;
        if (tail_[priority]) tail_[priority]->next = first;
        else head_[priority] = first;
        tail_[priority] = last;
        uint64_t oldest = UINT64_MAX;
        for (int p = 0; p < 4; ++p) {
            if (head_[p] && head_[p]->t_sub < oldest) oldest = head_[p]->t_sub;
        }
        ReleaseSRWLockExclusive(&lock_);
        if (boost_ticks_ && oldest != UINT64_MAX && ticks() - oldest > boost_ticks_) boost(false);
        post_pump();
    }
    void remove_queue(Queue* q);
    // The workers' priority (audit finding 4). Below normal while nothing waits for them, so that the frame's
    // threads keep the cores; NORMAL while a title thread waits for a request (it spins on a status: 256 pending
    // polls back to back) or a ready request has waited longer than GULFSTREAM_DSTORAGE_BOOST_MS (default 4 ms) to
    // start; back to below normal when the engine has run empty. Below normal alone let equal-priority pipeline
    // builders take the workers' cores while the title waited (enqueue to done up to 2.7 s in the audit's runs);
    // normal alone took cores from the frame when nothing waited (the frame lab's p99 doubled). Cost: two system
    // calls per worker per busy period, nothing per request.
    void boost(bool by_poll) {
        if (worker_priority_ >= THREAD_PRIORITY_NORMAL || !boost_ticks_ || boosted_.load(std::memory_order_relaxed)) return;
        AcquireSRWLockExclusive(&boost_lock_);
        if (!boosted_.load(std::memory_order_relaxed)) {
            for (HANDLE t : threads_) SetThreadPriority(t, THREAD_PRIORITY_NORMAL);
            boost_since_ = ticks();
            boosted_.store(true, std::memory_order_relaxed);
            add(g_n.boosts, 1);
            add(by_poll ? g_n.boost_by_poll : g_n.boost_by_age, 1);
        }
        ReleaseSRWLockExclusive(&boost_lock_);
    }
    void unboost() {
        if (!boosted_.load(std::memory_order_relaxed)) return;
        AcquireSRWLockExclusive(&boost_lock_);
        if (boosted_.load(std::memory_order_relaxed)) {
            for (HANDLE t : threads_) SetThreadPriority(t, worker_priority_);
            add(g_n.boost_ticks, ticks() - boost_since_);
            boosted_.store(false, std::memory_order_relaxed);
        }
        ReleaseSRWLockExclusive(&boost_lock_);
    }
    bool busy() const { return flights_used_ != 0 || have_ready(); }
    bool boosted() const { return boosted_.load(std::memory_order_relaxed); }   // a hint (read without the lock)
    // A request taken now that has waited this long since its submission raises the workers.
    void check_age(const Entry* e, uint64_t now);
    void post_pump() {
        if (!pump_posted_.exchange(true)) PostQueuedCompletionStatus(port_, 0, kPump, nullptr);
    }

private:
    void work(unsigned index);
    void pump(Worker& w);
    void issue(Flight* f, Worker& w);
    void finish(Flight* f, Worker& w, DWORD bytes, DWORD error);
    HRESULT run(Flight* f, Worker& w, DWORD bytes, DWORD error);
    void release(Flight* f);
    Entry* pop_ready() {
        for (int p = 3; p >= 0; --p) {
            if (Entry* e = head_[p]) {
                head_[p] = e->next;
                if (!head_[p]) tail_[p] = nullptr;
                return e;
            }
        }
        return nullptr;
    }
    void push_front(Entry* e, unsigned priority) {
        e->next = head_[priority];
        head_[priority] = e;
        if (!tail_[priority]) tail_[priority] = e;
    }
    bool have_ready() const { return head_[0] || head_[1] || head_[2] || head_[3]; }

    HANDLE port_ = nullptr;
    std::vector<HANDLE> threads_;
    SRWLOCK lock_ = SRWLOCK_INIT;  // ready lists, flights, staging
    Entry* head_[4] = {};
    Entry* tail_[4] = {};
    Flight flights_[kMaxFlights] = {};
    unsigned flight_count_ = 256;
    int worker_priority_ = 0;

public:
    uint64_t cpu_100ns() const {
        uint64_t sum = 0;
        for (HANDLE t : threads_) {
            FILETIME c, e, k, u;
            if (GetThreadTimes(t, &c, &e, &k, &u))
                sum += (uint64_t(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (uint64_t(u.dwHighDateTime) << 32 | u.dwLowDateTime);
        }
        return sum;
    }

private:
    Flight* free_ = nullptr;
    SRWLOCK boost_lock_ = SRWLOCK_INIT;
    std::atomic<bool> boosted_{false};
    uint64_t boost_since_ = 0;
    uint64_t boost_ticks_ = 0;   // GULFSTREAM_DSTORAGE_BOOST_MS in ticks; 0: never raised
    unsigned reads_in_flight_ = 0;
    unsigned flights_used_ = 0;
    uint64_t io_since_ = 0;
    bool oversize_live_ = false;
    Staging staging_;
    std::atomic<bool> pump_posted_{false};
};
Engine g_engine;

class Queue final : public Unknown<IDStorageQueueX2> {
public:
    explicit Queue(const DSTORAGE_QUEUE_DESC1& desc) : desc_(desc), name_(desc.Name ? desc.Name : "") {
        desc_.Name = name_.c_str();
        cap_ = desc.Capacity < DSTORAGE_MIN_QUEUE_CAPACITY ? DSTORAGE_MIN_QUEUE_CAPACITY : desc.Capacity;
        priority_ = unsigned(int(desc.Priority) - DSTORAGE_PRIORITY_LOW) & 3;
        size_t bytes = size_t(cap_) * sizeof(Entry);
        ring_ = static_cast<Entry*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        add(g_n.ring_bytes, bytes);
        error_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        add(g_n.queues_now, 1);
        add(g_n.queues_total, 1);
        id_ = g_tr.recs ? trace_name_queue(name_) : 0;
    }
    ~Queue() override {
        Close();
        VirtualFree(ring_, 0, MEM_RELEASE);
        g_n.ring_bytes.fetch_sub(size_t(cap_) * sizeof(Entry));
        CloseHandle(error_event_);
        g_n.queues_now.fetch_sub(1);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IDStorageQueueX2) || iid == __uuidof(IDStorageQueueX1) || iid == __uuidof(IDStorageQueueX) ||
            iid == __uuidof(IUnknown)) {
            AddRef();
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }

    void EnqueueRequest(const DSTORAGE_REQUEST* request) override {
        Entry* e = slot();
        if (!e) return;
        e->kind = Entry::Request;
        e->request = *request;
        e->pend = false;
        if (request->Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE && request->File) request->File->AddRef();
        commit(e);
    }
    void EnqueueStatus(IDStorageStatusArrayX* array, UINT32 index) override {
        Entry* e = slot();
        if (!e) return;
        e->kind = Entry::Status;
        e->status.array = static_cast<StatusArray*>(array);
        e->status.index = index;
        if (array) {
            array->AddRef();
            e->status.array->pending(index);
        }
        commit(e);
    }
    void EnqueueSignal(ID3D12Fence* fence, UINT64 value) override {
        Entry* e = slot();
        if (!e) return;
        e->kind = Entry::Signal;
        e->signal.fence = fence;
        e->signal.value = value;
        if (fence) fence->AddRef();
        commit(e);
    }
    void STDMETHODCALLTYPE EnqueueSetEvent(HANDLE handle) override {
        Entry* e = slot();
        if (!e) return;
        e->kind = Entry::Event;
        e->event = handle;
        commit(e);
    }
    void Submit() override {
        AcquireSRWLockExclusive(&lock_);
        submit_locked();
        ReleaseSRWLockExclusive(&lock_);
        signal_errors();
    }
    void CancelRequestsWithTag(UINT64 mask, UINT64 value) override {
        AcquireSRWLockExclusive(&lock_);
        for (UINT64 i = ret_; i < enq_; ++i) {
            Entry& e = ring_[i % cap_];
            if (e.kind == Entry::Request && (e.request.CancellationTag & mask) == value) e.cancelled.store(true);
        }
        ReleaseSRWLockExclusive(&lock_);
    }
    void Close() override;
    HANDLE GetErrorEvent() override { return error_event_; }
    void RetrieveErrorRecord(DSTORAGE_ERROR_RECORD* record) override {
        AcquireSRWLockExclusive(&lock_);
        *record = record_;
        record->FailureCount = failures_;
        failures_ = 0;
        record_ = {};
        ResetEvent(error_event_);
        ReleaseSRWLockExclusive(&lock_);
    }
    void Query(DSTORAGE_QUEUE_INFO* info) override {
        AcquireSRWLockShared(&lock_);
        info->Desc = {desc_.SourceType, desc_.Capacity, desc_.Priority, desc_.Name};
        fill_counts(info->EmptySlotCount, info->RequestCountUntilAutoSubmit);
        ReleaseSRWLockShared(&lock_);
    }
    void Query1(DSTORAGE_QUEUE_INFO1* info) override {
        AcquireSRWLockShared(&lock_);
        info->Desc = desc_;
        fill_counts(info->EmptySlotCount, info->RequestCountUntilAutoSubmit);
        ReleaseSRWLockShared(&lock_);
    }

    // From the engine: a request is finished (hr already in the entry), or `running` work ended.
    void done(Entry* e, HRESULT hr);
    DSTORAGE_REQUEST_SOURCE_TYPE source_type() const { return desc_.SourceType; }
    unsigned priority() const { return priority_; }
    uint16_t id() const { return id_; }
    std::atomic<int> running{0};  // entries the engine has taken off its lists and not handed back

private:
    Entry* slot() {
        AcquireSRWLockExclusive(&lock_);
        if (closed_) {
            ReleaseSRWLockExclusive(&lock_);
            return nullptr;
        }
        while (enq_ - ret_ >= cap_) {
            // Full: the console blocks the caller until an entry retires. Make sure what is there can retire.
            if (enq_ > sub_) {
                static std::atomic<long> said{0};
                log_some(said, 4, "dstorage: queue '%s' full (%u entries) with unsubmitted ones: submitting", name_.c_str(), cap_);
                add(g_n.submits_full, 1);
                submit_locked();
            }
            SleepConditionVariableSRW(&space_, &lock_, INFINITE, 0);
            if (closed_) {
                ReleaseSRWLockExclusive(&lock_);
                return nullptr;
            }
        }
        Entry* e = &ring_[enq_ % cap_];
        e->state.store(Entry::Queued, std::memory_order_relaxed);
        e->cancelled.store(false, std::memory_order_relaxed);
        e->hr = S_OK;
        e->next = nullptr;
        e->queue = this;
        e->t_enq = ticks();
        e->t_sub = 0;
        return e;  // the lock stays held until commit()
    }
    void commit(Entry*) {
        ++enq_;
        if (!desc_.Options.AutoSubmitDisabled && enq_ - sub_ >= cap_ / 2) {
            add(g_n.submits_auto, 1);
            submit_locked();
        }
        ReleaseSRWLockExclusive(&lock_);
    }
    // Section 16 (S2): a request whose destination is a page list counts on its pages from Submit to done, so that the
    // graphics module reads a texture written by several requests once, after the last. The title's page array is read
    // here and at done (the request's memory stays the title's until it completes; the console reads it at execution).
    static void pend(Entry* e, int delta) {
        const DSTORAGE_REQUEST& r = e->request;
        if (delta > 0) {
            if (!r.Options.DestinationIsPhysicalPages || !r.DestinationPageArray || !r.DestinationSize ||
                r.DestinationPageOffset >= 65536)
                return;
            e->pend = true;
        } else if (!e->pend) {
            return;
        } else {
            e->pend = false;
        }
        const size_t n = size_t((uint64_t(r.DestinationPageOffset) + r.DestinationSize + 65535) >> 16);
        xl_mem_pages_pending(reinterpret_cast<const uintptr_t*>(r.DestinationPageArray), n, delta);
    }
    void submit_locked() {
        Entry* first = nullptr;
        Entry* last = nullptr;
        uint64_t now = ticks(), requests = 0;
        add(g_n.submits, 1);
        for (UINT64 i = sub_; i < enq_; ++i) {
            Entry* e = &ring_[i % cap_];
            e->t_sub = now;
            if (e->kind != Entry::Request) continue;
            ++requests;
            pend(e, +1);
            e->state.store(Entry::Ready, std::memory_order_relaxed);
            if (last) last->next = e;
            else first = e;
            last = e;
        }
        sub_ = enq_;
        if (requests) g_n.batch.add(requests);
        else add(g_n.submits_empty, 1);
        if (first) g_engine.submit(first, last, priority_);
        retire_locked();
    }
    void retire_locked();
    void record_failure(const Entry& e, HRESULT hr);
    void signal_errors() {
        if (errors_new_.exchange(false)) SetEvent(error_event_);
    }
    void release_refs(Entry& e) {
        if (e.kind == Entry::Request) {
            if (e.request.Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE && e.request.File) e.request.File->Release();
        } else if (e.kind == Entry::Status) {
            if (e.status.array) e.status.array->Release();
        } else if (e.kind == Entry::Signal) {
            if (e.signal.fence) e.signal.fence->Release();
        }
        e.state.store(Entry::Free, std::memory_order_relaxed);
    }
    void fill_counts(UINT16& empty, UINT16& until_submit) {
        UINT64 used = enq_ - ret_;
        empty = UINT16(cap_ - 1 > used ? cap_ - 1 - used : 0);
        UINT64 waiting = enq_ - sub_;
        until_submit = UINT16(cap_ / 2 > waiting ? cap_ / 2 - waiting : 0);
    }

    DSTORAGE_QUEUE_DESC1 desc_;
    std::string name_;
    UINT32 cap_;
    unsigned priority_;
    uint16_t id_ = 0;
    Entry* ring_;
    UINT64 enq_ = 0, sub_ = 0, ret_ = 0;  // enqueued, submitted, retired (all counting up)
    SRWLOCK lock_ = SRWLOCK_INIT;
    CONDITION_VARIABLE space_ = CONDITION_VARIABLE_INIT;  // an entry retired
    CONDITION_VARIABLE idle_ = CONDITION_VARIABLE_INIT;   // `running` went to 0 while closing
    bool closed_ = false;
    HRESULT since_status_ = S_OK;  // first failure since the last status entry
    UINT32 failures_ = 0;
    DSTORAGE_ERROR_RECORD record_ = {};
    std::atomic<bool> errors_new_{false};
    HANDLE error_event_ = nullptr;
};

void Queue::record_failure(const Entry& e, HRESULT hr) {
    if (failures_++ == 0) {
        record_ = {};
        auto& f = record_.FirstFailure;
        f.HResult = hr;
        if (e.kind == Entry::Request) {
            const DSTORAGE_REQUEST& r = e.request;
            f.CommandType = DSTORAGE_COMMAND_TYPE_REQUEST;
            f.Request.Options = r.Options;
            f.Request.Destination = r.Destination;
            f.Request.DestinationSize = r.DestinationSize;
            if (r.Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE) {
                if (r.File) wcsncpy_s(f.Request.Filename, static_cast<File*>(r.File)->title_path().c_str(), _TRUNCATE);
                f.Request.FileOffset = r.FileOffset;
            } else {
                f.Request.Source = r.Source;
            }
            f.Request.SourceSize = r.SourceSize;
            f.Request.CancellationTag = r.CancellationTag;
            if (r.Name) strncpy_s(f.Request.Name, r.Name, _TRUNCATE);
        } else if (e.kind == Entry::Signal) {
            f.CommandType = DSTORAGE_COMMAND_TYPE_SIGNAL;
            f.Signal.Fence = e.signal.fence;
            f.Signal.Value = e.signal.value;
        } else if (e.kind == Entry::Status) {
            f.CommandType = DSTORAGE_COMMAND_TYPE_STATUS;
            f.Status.StatusArray = e.status.array;
            f.Status.Index = e.status.index;
        }
    }
    errors_new_.store(true);
}

void Queue::retire_locked() {
    UINT64 before = ret_;
    while (ret_ < sub_) {
        Entry& e = ring_[ret_ % cap_];
        switch (e.kind) {
        case Entry::Request:
            if (e.state.load(std::memory_order_acquire) != Entry::Done) goto stop;
            if (FAILED(e.hr)) {
                if (SUCCEEDED(since_status_)) since_status_ = e.hr;
                record_failure(e, e.hr);
            }
            break;
        case Entry::Status:
            add(g_n.status, 1);
            if (e.t_sub) g_n.lat_status.add(uint64_t(double(ticks() - e.t_sub) * g_ns_per_tick / 1e3));
            if (e.status.array) e.status.array->complete(e.status.index, since_status_);
            since_status_ = S_OK;
            break;
        case Entry::Signal: {
            add(g_n.signals, 1);
            HRESULT hr = e.signal.fence ? e.signal.fence->Signal(e.signal.value) : E_DSTORAGE_INVALID_FENCE;
            if (FAILED(hr)) {
                add(g_n.signal_failed, 1);
                record_failure(e, hr);
            }
            break;
        }
        case Entry::Event:
            add(g_n.events, 1);
            SetEvent(e.event);
            break;
        }
        release_refs(e);
        ++ret_;
    }
stop:
    if (ret_ != before) WakeAllConditionVariable(&space_);
}

void Queue::done(Entry* e, HRESULT hr) {
    if (e) pend(e, -1);   // after the request's journal entry (wrote): the graphics module then sees 0 pending
    AcquireSRWLockExclusive(&lock_);
    if (e) {
        e->hr = hr;
        e->state.store(Entry::Done, std::memory_order_release);
        if (!closed_) retire_locked();
    }
    signal_errors();  // still under the lock: once `running` drops, Close may go on and the queue may be gone
    if (running.fetch_sub(1) == 1 && closed_) WakeAllConditionVariable(&idle_);
    ReleaseSRWLockExclusive(&lock_);
}

void Queue::Close() {
    AcquireSRWLockExclusive(&lock_);
    if (closed_) {
        ReleaseSRWLockExclusive(&lock_);
        return;
    }
    closed_ = true;
    WakeAllConditionVariable(&space_);
    g_engine.remove_queue(this);
    while (running.load() > 0) SleepConditionVariableSRW(&idle_, &lock_, INFINITE, 0);
    for (UINT64 i = ret_; i < enq_; ++i) release_refs(ring_[i % cap_]);
    ret_ = sub_ = enq_;
    ReleaseSRWLockExclusive(&lock_);
}

// --- engine -----------------------------------------------------------------------------------------------
void Engine::start() {
    trace_init();
    calibrate_poll_gap();
    port_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    int flights = env_int(L"GULFSTREAM_DSTORAGE_FLIGHTS", 256);
    flight_count_ = unsigned(flights < 16 ? 16 : flights > int(kMaxFlights) ? int(kMaxFlights) : flights);
    for (unsigned i = 0; i < flight_count_; ++i) {
        flights_[i].next_free = free_;
        free_ = &flights_[i];
    }
    int workers_wanted = env_int(L"GULFSTREAM_DSTORAGE_WORKERS", 4);
    unsigned workers = unsigned(workers_wanted < 1 ? 1 : workers_wanted > 64 ? 64 : workers_wanted);
    {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        const unsigned half = si.dwNumberOfProcessors / 2 ? si.dwNumberOfProcessors / 2 : 1;
        if (workers > half) workers = half;   // bounded: at most half of the logical processors
    }
    // GULFSTREAM_DSTORAGE_PRIORITY: the workers' thread priority (THREAD_PRIORITY_*, -2..2), default 0 (normal), and at most
    // half of the logical processors as workers (bounded concurrency: the workers can never take the whole machine).
    // Measured 2026-11-30 (audit finding 4; 40 s game runs with cold pipelines, 14 builder threads below normal):
    // enqueue to done max at -1: 406 / 230 / 3,031 ms (the last: mean 951 ms, start-up streaming 36 s), at 0: 152 /
    // 147 / 156 / 149 / 477 ms; at -1 with the boost below (normal while the title waits): 800 / 148 / 148 / 151 /
    // 1,228 ms. Below normal lets the equal-priority pipeline builders take the workers' cores while the title waits
    // for its loads; frame times while pipelines were built showed no cost of normal workers (p99 34.9-38.2 ms in 4
    // of 5 runs at 0, the same as at -1). The frame lab's preference for below normal (docs\directstorage-design.md
    // section 5, 4 logical processors) does not carry over to the game on 16. Below normal stays available with the
    // boost (GULFSTREAM_DSTORAGE_BOOST_MS) so that it cannot starve a waiting title.
    worker_priority_ = env_int(L"GULFSTREAM_DSTORAGE_PRIORITY", 0);
    {
        const int ms = env_int(L"GULFSTREAM_DSTORAGE_BOOST_MS", 4);   // 0: the workers keep their priority
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        boost_ticks_ = ms > 0 ? uint64_t(ms) * uint64_t(f.QuadPart) / 1000 : 0;
    }
    if (worker_priority_ < -2) worker_priority_ = -2;
    if (worker_priority_ > 2) worker_priority_ = 2;
    for (unsigned i = 0; i < workers; ++i) {
        HANDLE t = CreateThread(
            nullptr, 256 << 10,
            [](void* p) -> DWORD {
                g_engine.work(unsigned(uintptr_t(p)));
                return 0;
            },
            reinterpret_cast<void*>(uintptr_t(i)), 0, nullptr);
        SetThreadDescription(t, L"xcrdapi worker");
        SetThreadPriority(t, worker_priority_);
        threads_.push_back(t);
    }
    HANDLE t = CreateThread(
        nullptr, 64 << 10,
        [](void*) -> DWORD {
            reporter();
            return 0;
        },
        nullptr, 0, nullptr);
    SetThreadDescription(t, L"xcrdapi counters");
    CloseHandle(t);
    xl::log("dstorage: engine with %u workers (thread priority %d, normal while the title waits or a request waited %lld ms: "
            "GULFSTREAM_DSTORAGE_BOOST_MS), %u flights, one completion port, reads %s",
            workers, worker_priority_, boost_ticks_ ? (long long)env_int(L"GULFSTREAM_DSTORAGE_BOOST_MS", 4) : 0LL, flight_count_, g_unbuffered ? "without the file cache (aligned to the drive's sectors)" : "through the file cache");
}

void Engine::work(unsigned index) {
    Worker w;
    w.index = index;
    for (;;) {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* ov = nullptr;
        BOOL ok = GetQueuedCompletionStatus(port_, &bytes, &key, &ov, INFINITE);
        if (key == kPump) {
            pump_posted_.store(false);
            pump(w);
            continue;
        }
        if (!ov) continue;
        Flight* f = CONTAINING_RECORD(ov, Flight, ov);
        finish(f, w, bytes, key == kIo && !ok ? GetLastError() : 0);
    }
}

void Engine::remove_queue(Queue* q) {
    AcquireSRWLockExclusive(&lock_);
    for (int p = 0; p < 4; ++p) {
        Entry* prev = nullptr;
        for (Entry* e = head_[p]; e;) {
            Entry* next = e->next;
            if (e->queue == q) {
                if (prev) prev->next = next;
                else head_[p] = next;
                if (tail_[p] == e) tail_[p] = prev;
            } else {
                prev = e;
            }
            e = next;
        }
    }
    ReleaseSRWLockExclusive(&lock_);
}

std::atomic<long> g_said_invalid{0};

HRESULT validate(const Entry& e) {
    const DSTORAGE_REQUEST& r = e.request;
    const auto& o = r.Options;
    if (o.Reserved) return E_DSTORAGE_RESERVED_FIELDS;
    if (o.SourceType != e.queue->source_type()) return E_DSTORAGE_INVALID_SOURCE_TYPE;
    if (o.SourceType == DSTORAGE_REQUEST_SOURCE_FILE && o.SourceIsPhysicalPages) return E_DSTORAGE_INVALID_SOURCE_TYPE;
    if (o.BcpackMode > DSTORAGE_BCPACK_MODE_BC7) return E_DSTORAGE_INVALID_BCPACK_MODE;
    if (o.SwizzleMode >= DSTORAGE_SWIZZLE_MODE_MAX) return E_DSTORAGE_INVALID_SWIZZLE_MODE;
    bool compressed = o.ZlibDecompress || o.BcpackMode;
    if (!compressed && r.SourceSize != r.DestinationSize) return E_DSTORAGE_INVALID_DESTINATION_SIZE;
    if (compressed && r.DestinationSize <= r.SourceSize) return E_DSTORAGE_INVALID_DESTINATION_SIZE;
    if (o.ZlibDecompress && o.BcpackMode && !r.IntermediateSize) return E_DSTORAGE_INVALID_INTERMEDIATE_SIZE;
    if (r.DestinationSize > DSTORAGE_MAX_DESTINATION_SIZE && uint64_t(r.SourceSize) + r.DestinationSize > (1ull << 30))
        return E_DSTORAGE_REQUEST_TOO_LARGE;
    if (o.SourceType == DSTORAGE_REQUEST_SOURCE_FILE && (!r.File || static_cast<File*>(r.File)->io() == INVALID_HANDLE_VALUE))
        return E_DSTORAGE_FILE_NOT_OPEN;
    return S_OK;
}

void Engine::pump(Worker& w) {
    struct Item {
        Entry* entry;
        Flight* flight;
        HRESULT hr;
    } items[64];
    unsigned n = 0;
    bool more = false;
    AcquireSRWLockExclusive(&lock_);
    while (n < 64) {
        Entry* e = pop_ready();
        if (!e) break;
        Queue* q = e->queue;
        const DSTORAGE_REQUEST& r = e->request;
        HRESULT hr = e->cancelled.load() ? S_FALSE : validate(*e);
        if (hr != S_OK) {  // finished without work: cancelled (S_FALSE) or invalid
            q->running.fetch_add(1);
            items[n++] = {e, nullptr, hr};
            continue;
        }
        if (!free_) {
            push_front(e, q->priority());
            add(g_n.flight_waits, 1);
            break;
        }
        // The flight is taken first: its places hold the request's pages (see Place) until release().
        Flight* f = free_;
        const auto& o = r.Options;
        bool file = o.SourceType == DSTORAGE_REQUEST_SOURCE_FILE;
        hr = o.DestinationIsPhysicalPages
                 ? place_pages(f->dst, r.DestinationPageArray, r.DestinationPageOffset, r.DestinationSize, &f->dst_held)
                 : place_memory(f->dst, r.Destination, r.DestinationSize, &f->dst_held);
        if (SUCCEEDED(hr) && !file) {
            hr = o.SourceIsPhysicalPages ? place_pages(f->src, r.SourcePageArray, r.SourcePageOffset, r.SourceSize, &f->src_held)
                                         : place_memory(f->src, r.Source, r.SourceSize, &f->src_held);
            if (FAILED(hr)) unhold(f->dst);
        }
        if (FAILED(hr)) {
            q->running.fetch_add(1);
            items[n++] = {e, nullptr, hr};
            continue;
        }
        bool transform = o.ZlibDecompress || o.BcpackMode || o.SwizzleMode;
        bool direct = file && !transform && f->dst.flat;
        // Without the file cache the read covers whole sectors: staged reads are widened, direct ones only go that
        // way when the request already is on sectors (else they take the cache's path, still straight into place).
        File* source = file ? static_cast<File*>(r.File) : nullptr;
        bool raw = source && r.SourceSize && g_unbuffered && source->raw() != INVALID_HANDLE_VALUE;
        uint32_t skip = 0, length = r.SourceSize;
        if (raw) {
            uint64_t a = source->sector(), from = r.FileOffset & ~(a - 1), to = (r.FileOffset + r.SourceSize + a - 1) & ~(a - 1);
            skip = uint32_t(r.FileOffset - from);
            length = uint32_t(to - from);
            if (direct && (skip || length != r.SourceSize || (uintptr_t(f->dst.flat) & (a - 1)))) {
                raw = false;
                skip = 0;
                length = r.SourceSize;
            }
        }
        uint8_t* staging = nullptr;
        unsigned blocks = 0;
        bool oversize = false;
        if (file && !direct && r.SourceSize) {
            staging = staging_.alloc(length, &blocks);
            if (!staging) {
                if (!staging_.fits(length) && !oversize_live_) {
                    staging = static_cast<uint8_t*>(VirtualAlloc(nullptr, length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                    oversize = oversize_live_ = staging != nullptr;
                    add(g_n.oversize, 1);
                }
                if (!staging) {
                    unhold(f->dst);   // taken again when the request is tried again
                    unhold(f->src);
                    push_front(e, q->priority());
                    add(g_n.staging_waits, 1);
                    break;
                }
            }
        }
        free_ = f->next_free;
        ++flights_used_;
        check_age(e, f->t_start = ticks());
        f->entry = e;
        f->staging = staging;
        f->blocks = blocks;
        f->oversize = oversize;
        f->direct = direct;
        f->raw = raw;
        f->size = r.SourceSize;
        f->skip = skip;
        f->length = length;
        f->reads = file && r.SourceSize;
        f->t_read = 0;
        add(g_n.cls_n[f->dst.cls & 15], 1);
        add(g_n.cls_bytes[f->dst.cls & 15], r.DestinationSize);
        if (f->dst.bar) {
            add(g_n.bar_n, 1);
            add(g_n.bar_bytes, r.DestinationSize);
        }
        if (!g_n.first_ticks.load(std::memory_order_relaxed)) g_n.first_ticks.store(ticks(), std::memory_order_relaxed);
        if (f->reads && reads_in_flight_++ == 0) io_since_ = ticks();
        e->state.store(Entry::Running, std::memory_order_relaxed);
        q->running.fetch_add(1);
        items[n++] = {e, f, S_OK};
    }
    more = have_ready() && n == 64;
    ReleaseSRWLockExclusive(&lock_);
    if (more) post_pump();
    for (unsigned i = 0; i < n; ++i) {
        Item& it = items[i];
        if (it.flight) {
            issue(it.flight, w);
            continue;
        }
        add(g_n.requests, 1);
        if (it.hr == S_FALSE) {
            add(g_n.cancelled, 1);
            it.hr = S_OK;
        } else {
            add(g_n.failed, 1);
            add(g_n.validation, 1);
            const DSTORAGE_REQUEST& r = it.entry->request;
            log_some(g_said_invalid, 16,
                     "dstorage: request '%s' refused (%#lx): options %#llx, source %u bytes, intermediate %u, destination %u bytes",
                     r.Name ? r.Name : "", it.hr, r.Options.AsUINT64, r.SourceSize, r.IntermediateSize, r.DestinationSize);
        }
        it.entry->queue->done(it.entry, it.hr);
    }
}

void Engine::issue(Flight* f, Worker& w) {
    const DSTORAGE_REQUEST& r = f->entry->request;
    if (!f->reads) {
        PostQueuedCompletionStatus(port_, 0, kRun, &f->ov);
        return;
    }
    f->ov = {};
    const UINT64 at = r.FileOffset - f->skip;  // an unbuffered read starts on the sector before the request
    f->ov.Offset = DWORD(at);
    f->ov.OffsetHigh = DWORD(at >> 32);
    uint8_t* target = f->direct ? f->dst.flat : f->staging;
    File* file = static_cast<File*>(r.File);
    HANDLE h = f->raw ? file->raw() : file->io();
    uint64_t t = ticks();
    BOOL ok = ReadFile(h, target, f->length, nullptr, &f->ov);
    DWORD error = ok ? 0 : GetLastError();
    add(g_n.read_issue_ticks, ticks() - t);
    if (!ok && error != ERROR_IO_PENDING) finish(f, w, 0, error);  // no completion will come
}

void Engine::release(Flight* f) {
    unhold(f->dst);   // the last write is done and the read has completed: the pages may go now
    unhold(f->src);
    AcquireSRWLockExclusive(&lock_);
    if (f->staging) {
        if (f->oversize) {
            VirtualFree(f->staging, 0, MEM_RELEASE);
            oversize_live_ = false;
        } else {
            staging_.free(f->staging, f->blocks);
        }
    }
    f->staging = nullptr;
    f->next_free = free_;
    free_ = f;
    bool waiting = have_ready();
    bool idle = --flights_used_ == 0 && !waiting;
    ReleaseSRWLockExclusive(&lock_);
    if (waiting) post_pump();
    if (idle) {
        unboost();
        report_idle();
    }
}

void Engine::check_age(const Entry* e, uint64_t now) {
    if (boost_ticks_ && !boosted_.load(std::memory_order_relaxed) && now - e->t_sub > boost_ticks_) {
        boost(false);   // under the engine lock: boost_lock_ is never held while lock_ is taken
    }
}

void title_waits() {
    if (g_engine.busy()) g_engine.boost(true);
}

void Engine::finish(Flight* f, Worker& w, DWORD bytes, DWORD error) {
    Entry* e = f->entry;
    f->t_read = ticks();
    if (f->reads) {  // the read is over: the I/O-busy clock counts reads only, not their decoding
        AcquireSRWLockExclusive(&lock_);
        if (--reads_in_flight_ == 0) add(g_n.io_busy_ticks, ticks() - io_since_);
        ReleaseSRWLockExclusive(&lock_);
    }
    HRESULT hr = run(f, w, bytes, error);
    w.drop_temps();
    if (e->cancelled.load()) {
        add(g_n.cancelled, 1);
        hr = S_OK;  // the API: a cancelled request is no failure, whatever happened to it
    }
    uint64_t count = g_n.requests.fetch_add(1) + 1;
    uint64_t t_end = ticks();
    g_n.last_ticks.store(t_end, std::memory_order_relaxed);
    const DSTORAGE_REQUEST& r = e->request;
    auto us = [](uint64_t from, uint64_t to) { return to > from ? uint64_t(double(to - from) * g_ns_per_tick / 1e3) : 0ull; };
    g_n.lat_total.add(us(e->t_enq, t_end));
    g_n.lat_wait.add(us(e->t_sub, f->t_start));
    if (f->reads) g_n.lat_read.add(us(f->t_start, f->t_read));
    g_n.lat_decode.add(us(f->t_read, t_end));
    g_n.run_bytes.add(r.DestinationSize >> 10);
    if (g_tr.recs) {
        size_t i = g_tr.n.fetch_add(1, std::memory_order_relaxed);
        if (i < g_tr.cap) {
            bool from_file = r.Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE && r.File;
            g_tr.recs[i] = {e->t_enq, e->t_sub, f->t_start, f->t_read, t_end, from_file ? r.FileOffset : 0, r.Options.AsUINT64,
                            r.SourceSize, r.DestinationSize, r.IntermediateSize, uint16_t(from_file ? static_cast<File*>(r.File)->id() : 0xffff),
                            e->queue->id(), f->dst.cls, uint8_t(f->dst.kind == Place::Title ? (f->dst.flat ? 1 : 2) : f->dst.kind == Place::Pages ? 3 : 0),
                            uint8_t(w.index), uint8_t((f->direct ? 1 : 0) | (f->raw ? 2 : 0)), hr};
        }
    }
    if (g_trace || count <= 8) {
        bool from_file = r.Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE && r.File;
        xl::log("dstorage: request #%llu '%s' -> %#lx: options %#llx, %ls %u bytes at %#llx, intermediate %u, destination %p %u bytes "
                "(%s)", count, r.Name ? r.Name : "", hr, r.Options.AsUINT64,
                from_file ? static_cast<File*>(r.File)->title_path().c_str() : L"memory", r.SourceSize,
                r.Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE ? r.FileOffset : UINT64(uintptr_t(r.Source)), r.IntermediateSize,
                r.Destination, r.DestinationSize,
                f->dst.kind == Place::Title ? (f->dst.flat ? "title memory, one piece" : "title memory, pieces")
                : f->dst.kind == Place::Pages ? "page list" : "plain memory");
    }
    if ((count & (count - 1)) == 0 && count >= 64) report("after a power of two of requests");
    if (FAILED(hr)) {
        add(g_n.failed, 1);
        static std::atomic<long> said{0};
        log_some(said, 16, "dstorage: request '%s' FAILED (%#lx): options %#llx, source %u bytes at %#llx, intermediate %u, destination %u bytes",
                 r.Name ? r.Name : "", hr, r.Options.AsUINT64, r.SourceSize,
                 r.Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE ? r.FileOffset : 0ull, r.IntermediateSize, r.DestinationSize);
    }
    release(f);
    e->queue->done(e, hr);
}

HRESULT inflate_error(xl_inflate::Result r) {
    switch (r) {
    case xl_inflate::BadHeader: return E_DSTORAGE_ZLIB_BAD_HEADER;
    case xl_inflate::Parity: return E_DSTORAGE_ZLIB_PARITY_FAIL;
    case xl_inflate::Overflow: return E_DSTORAGE_INVALID_DESTINATION_SIZE;
    default: return E_DSTORAGE_ZLIB_BAD_DATA;
    }
}

// Runs one request whose read (if any) has finished. Called with structured exception handling around it: an
// access violation in title memory becomes E_DSTORAGE_ACCESS_VIOLATION instead of taking the process down.
HRESULT run_stages(Flight* f, Worker& w, size_t& written) {
    const DSTORAGE_REQUEST& r = f->entry->request;
    const auto& o = r.Options;
    const Place& dst = f->dst;
    const bool file = o.SourceType == DSTORAGE_REQUEST_SOURCE_FILE;
    const bool zlib = o.ZlibDecompress, bc = o.BcpackMode != 0, sw = o.SwizzleMode != 0;
    unsigned next = 0;  // scratch buffers alternate between stages
    // The last stage writes straight into a flat destination; one in video memory gets scratch (zlib reads back its window).
    auto out_for = [&](bool last, size_t bytes) -> uint8_t* { return last && dst.flat && !dst.bar ? dst.flat : w.get(next++, bytes); };

    if (f->direct) return S_OK;  // the read went into the destination
    const uint8_t* in = nullptr;
    size_t in_size = r.SourceSize;
    if (file) {
        in = f->staging + f->skip;
    } else {
        const Place& src = f->src;  // held since the request started
        HRESULT hr = S_OK;
        if (!zlib && !bc && !sw) {  // a plain copy, piece to piece
            if (dst.flat) return gather(src, dst.flat);
            if (src.flat) return scatter(dst, src.flat);
            uint8_t* tmp = w.get(next++, in_size);
            if (!tmp) return E_OUTOFMEMORY;
            hr = gather(src, tmp);
            return SUCCEEDED(hr) ? scatter(dst, tmp) : hr;
        }
        if (src.flat) {
            in = src.flat;
        } else {
            uint8_t* tmp = w.get(next++, in_size);
            if (!tmp) return E_OUTOFMEMORY;
            hr = gather(src, tmp);
            if (FAILED(hr)) return hr;
            in = tmp;
        }
    }
    const size_t final_size = r.DestinationSize;
    if (zlib) {
        size_t want = bc ? r.IntermediateSize : final_size;
        uint8_t* out = out_for(!bc && !sw, want);
        if (!out) return E_OUTOFMEMORY;
        uint64_t t = ticks();
        xl_inflate::Outcome z = xl_inflate::zlib(in, in_size, out, want);
        add(g_n.zlib_ticks, ticks() - t);
        add(g_n.zlib_n, 1);
        add(g_n.zlib_in, in_size);
        add(g_n.zlib_out, z.produced);
        if (z.result != xl_inflate::Ok) {
            static std::atomic<long> said{0};
            log_some(said, 8, "dstorage: zlib request '%s': %s after %zu of %zu bytes (source %zu bytes)", r.Name ? r.Name : "",
                     xl_inflate::name(z.result), z.produced, want, in_size);
            return inflate_error(z.result);
        }
        if (z.produced != want) {
            add(g_n.short_out, 1);
            static std::atomic<long> said{0};
            log_some(said, 8, "dstorage: zlib request '%s' gave %zu bytes, %zu expected (counted as short; kept)", r.Name ? r.Name : "",
                     z.produced, want);
            if (sw) return E_DSTORAGE_INVALID_SWIZZLE_ALIGNMENT;
        }
        in = out;
        in_size = z.produced;
    }
    if (bc) {
        BCPackDecompressFn decode = bcpack();
        if (!decode) return E_DSTORAGE_SYSTEM_NOT_SUPPORTED;
        uint8_t* out = out_for(!sw, final_size);
        if (!out) return E_OUTOFMEMORY;
        uint64_t t = ticks();
        HRESULT hr = decode(size_t(o.BcpackMode), out, final_size, in, in_size);
        add(g_n.bcpack_ticks, ticks() - t);
        add(g_n.bcpack_n, 1);
        add(g_n.bcpack_in, in_size);
        add(g_n.bcpack_out, final_size);
        if (FAILED(hr)) {
            static std::atomic<long> said{0};
            log_some(said, 8, "dstorage: BCPack request '%s' (BC%u, %zu -> %zu bytes) -> %#lx", r.Name ? r.Name : "",
                     unsigned(o.BcpackMode), in_size, final_size, hr);
            return E_DSTORAGE_BCPACK_BAD_DATA;
        }
        in = out;
        in_size = final_size;
    }
    if (sw) {
        if (in_size != final_size) return E_DSTORAGE_INVALID_SWIZZLE_ALIGNMENT;
        uint8_t* out = out_for(true, final_size);
        if (!out) return E_OUTOFMEMORY;
        uint64_t t = ticks();
        xl_swizzle::Result s = xl_swizzle::apply(unsigned(o.SwizzleMode), in, out, final_size);
        add(g_n.swizzle_ticks, ticks() - t);
        add(g_n.swizzle_n, 1);
        add(g_n.swizzle_bytes, final_size);
        if (s == xl_swizzle::BadMode) return E_DSTORAGE_INVALID_SWIZZLE_MODE;
        if (s == xl_swizzle::BadAlignment) return E_DSTORAGE_INVALID_SWIZZLE_ALIGNMENT;
        in = out;
    }
    written = in_size;
    if (in != dst.flat) {  // the destination is not one piece (or nothing was to be done to a staged read)
        Place part = dst;
        part.size = in_size;
        return scatter(part, in);
    }
    return S_OK;
}

HRESULT run_guarded(Flight* f, Worker& w, size_t& written) {
    __try {
        return run_stages(f, w, written);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        add(g_n.faults, 1);
        return E_DSTORAGE_ACCESS_VIOLATION;
    }
}

HRESULT Engine::run(Flight* f, Worker& w, DWORD bytes, DWORD error) {
    const DSTORAGE_REQUEST& r = f->entry->request;
    const bool file = r.Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE;
    if (file) {
        add(g_n.file_requests, 1);
        if (f->reads) {
            add(f->direct ? g_n.direct_reads : g_n.staged_reads, 1);
            add(g_n.read_bytes, bytes);
            if (f->raw) {
                add(g_n.unbuffered_reads, 1);
                add(g_n.unbuffered_extra, f->length - f->size);
            }
        }
        if (error == ERROR_HANDLE_EOF || (!error && bytes < uint64_t(f->skip) + f->size)) return E_DSTORAGE_END_OF_FILE;
        if (error) return HRESULT_FROM_WIN32(error);
    } else {
        add(g_n.memory_requests, 1);
    }
    if (f->entry->cancelled.load()) return S_OK;  // no need to decode what nobody will read
    size_t written = r.DestinationSize;
    HRESULT hr = run_guarded(f, w, written);
    if (SUCCEEDED(hr)) {
        wrote(f->dst, written);
        add(g_n.out_bytes, written);
    }
    return hr;
}

uint64_t workers_cpu_100ns() { return g_engine.cpu_100ns(); }

// --- the factory ------------------------------------------------------------------------------------------
INIT_ONCE g_started = INIT_ONCE_STATIC_INIT;
void start_engine() {
    InitOnceExecuteOnce(
        &g_started,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            g_engine.start();
            return TRUE;
        },
        nullptr, nullptr);
}

class Factory final : public IDStorageFactoryX2 {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IDStorageFactoryX2) || iid == __uuidof(IDStorageFactoryX1) || iid == __uuidof(IDStorageFactoryX) ||
            iid == __uuidof(IUnknown)) {
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT CreateQueue(const DSTORAGE_QUEUE_DESC* desc, REFIID iid, void** out) override {
        DSTORAGE_QUEUE_DESC1 d{desc->SourceType, desc->Capacity, desc->Priority, desc->Name, {}};
        return CreateQueue1(&d, iid, out);
    }
    HRESULT CreateQueue1(const DSTORAGE_QUEUE_DESC1* desc, REFIID iid, void** out) override {
        static std::atomic<long> said{0};
        log_some(said, 64, "dstorage: queue '%s' (source type %llu, capacity %u, priority %d, options %#llx)",
                 desc->Name ? desc->Name : "", UINT64(desc->SourceType), desc->Capacity, int(desc->Priority), desc->Options.AsUINT64);
        *out = nullptr;
        if (desc->Capacity < DSTORAGE_MIN_QUEUE_CAPACITY || desc->Capacity > DSTORAGE_MAX_QUEUE_CAPACITY)
            return E_DSTORAGE_INVALID_QUEUE_CAPACITY;
        if (desc->Priority < DSTORAGE_PRIORITY_FIRST || desc->Priority > DSTORAGE_PRIORITY_LAST) return E_DSTORAGE_INVALID_QUEUE_PRIORITY;
        if (desc->SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY && desc->Priority != DSTORAGE_PRIORITY_REALTIME)
            return E_DSTORAGE_INVALID_MEMORY_QUEUE_PRIORITY;
        start_engine();
        auto* queue = new Queue(*desc);
        HRESULT hr = queue->QueryInterface(iid, out);
        queue->Release();
        return hr;
    }
    HRESULT OpenFile(const WCHAR* path, REFIID iid, void** out) override {
        start_engine();
        wchar_t buffer[1024];
        const wchar_t* host = XlrtHostPath(path, buffer, 1024, nullptr);
        HANDLE handle = host ? CreateFileW(host, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr)
                             : INVALID_HANDLE_VALUE;
        DWORD error = handle == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        if (handle != INVALID_HANDLE_VALUE) {
            if (!CreateIoCompletionPort(handle, g_engine.port(), Engine::kIo, 0)) {
                error = GetLastError();
                CloseHandle(handle);
                handle = INVALID_HANDLE_VALUE;
            } else {
                SetFileCompletionNotificationModes(handle, FILE_SKIP_SET_EVENT_ON_HANDLE);
            }
        }
        // The second handle, without the file cache, for reads the engine aligns to the drive's sectors.
        HANDLE raw = INVALID_HANDLE_VALUE;
        uint32_t sector = 4096;
        if (handle != INVALID_HANDLE_VALUE && g_unbuffered) {
            FILE_STORAGE_INFO info{};
            if (GetFileInformationByHandleEx(handle, FileStorageInfo, &info, sizeof info)) {
                uint32_t want = info.PhysicalBytesPerSectorForPerformance;
                if (want < info.LogicalBytesPerSector) want = info.LogicalBytesPerSector;
                if (want >= 512 && want <= 16384 && (want & (want - 1)) == 0) sector = want;
            }
            raw = CreateFileW(host, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr);
            if (raw != INVALID_HANDLE_VALUE && !CreateIoCompletionPort(raw, g_engine.port(), Engine::kIo, 0)) {
                CloseHandle(raw);
                raw = INVALID_HANDLE_VALUE;
            }
            if (raw != INVALID_HANDLE_VALUE) SetFileCompletionNotificationModes(raw, FILE_SKIP_SET_EVENT_ON_HANDLE);
        }
        static std::atomic<long> said{0};
        if (said.fetch_add(1) < 64 || handle == INVALID_HANDLE_VALUE) {
            xl::log("dstorage: open '%ls' -> %s%s (sector %u)", path, handle == INVALID_HANDLE_VALUE ? "FAILED" : "ok",
                    raw != INVALID_HANDLE_VALUE ? ", without the file cache too" : "", sector);
        }
        if (handle == INVALID_HANDLE_VALUE) {
            *out = nullptr;
            return HRESULT_FROM_WIN32(error ? error : ERROR_FILE_NOT_FOUND);
        }
        auto* file = new File(handle, raw, sector, path, host);
        HRESULT hr = file->QueryInterface(iid, out);
        file->Release();
        return hr;
    }
    HRESULT CreateStatusArray(UINT32 capacity, PCSTR name, REFIID iid, void** out) override {
        static std::atomic<long> said{0};
        log_some(said, 64, "dstorage: status array '%s' of %u", name ? name : "", capacity);
        auto* array = new StatusArray(capacity);
        HRESULT hr = array->QueryInterface(iid, out);
        array->Release();
        return hr;
    }
    HRESULT SetCpuAffinity(UINT64 affinity) override {
        start_engine();
        g_engine.set_affinity(affinity);
        xl::log("dstorage: SetCpuAffinity(%#llx): applied to the workers", affinity);
        return S_OK;
    }
    void SetDebugFlags(UINT32 flags) override { xl::log("dstorage: SetDebugFlags(%#x)", flags); }
    HRESULT SetStagingBufferSize(UINT32 size) override {
        if (g_n.queues_now.load() || g_n.files_now.load()) return E_DSTORAGE_STAGING_BUFFER_LOCKED;
        switch (size) {
        case DSTORAGE_STAGING_BUFFER_SIZE_0: case DSTORAGE_STAGING_BUFFER_SIZE_16MB: case DSTORAGE_STAGING_BUFFER_SIZE_20MB:
        case DSTORAGE_STAGING_BUFFER_SIZE_24MB: case DSTORAGE_STAGING_BUFFER_SIZE_28MB: case DSTORAGE_STAGING_BUFFER_SIZE_32MB: break;
        default: return E_DSTORAGE_INVALID_STAGING_BUFFER_SIZE;
        }
        g_engine.configure_staging(size);
        xl::log("dstorage: SetStagingBufferSize(%u): the staging buffer for reads that are decoded", size);
        return S_OK;
    }
    void GetStats(DSTORAGE_STATS* stats) override {
        ZeroMemory(stats, sizeof *stats);
        auto v = [](const Count& c) { return c.load(std::memory_order_relaxed); };
        DSTORAGE_PRIORITY_STATS& all = stats->HighPriorityStats;  // not kept per priority
        all.CurrentQueueCount = UINT32(v(g_n.queues_now));
        all.CumulativeQueueCount = UINT32(v(g_n.queues_total));
        all.TotalStatusCount = UINT32(v(g_n.status));
        all.TotalFenceCount = UINT32(v(g_n.signals));
        all.TotalRequestCount = UINT32(v(g_n.requests));
        all.TotalRequestSourceByteCount = v(g_n.read_bytes);
        all.TotalRequestDestinationByteCount = v(g_n.out_bytes);
        stats->TotalStorageRequestCount = UINT32(v(g_n.direct_reads) + v(g_n.staged_reads));
        stats->TotalDecompressionRequestCount = UINT32(v(g_n.zlib_n) + v(g_n.bcpack_n));
        stats->CurrentOpenFileCount = UINT32(v(g_n.files_now));
        stats->CumulativeOpenFileCount = UINT32(v(g_n.files_total));
        stats->CurrentTitleMemoryUsageBytes = UINT32(v(g_n.staging_bytes) + v(g_n.scratch_bytes) + v(g_n.ring_bytes));
        stats->ErrorCount = UINT32(v(g_n.failed));
    }
};

Factory g_factory;

}  // namespace

extern "C" HRESULT WINAPI DStorageGetFactory(REFIID iid, void** out) {
    if (!out) return E_POINTER;
    HRESULT hr = g_factory.QueryInterface(iid, out);
    xl::log("DStorageGetFactory -> %#lx", hr);
    return hr;
}

// For xcrdapi_test.exe: counters it checks (caught access violations, places refused, pages held now, holds taken,
// time spent taking them in ns, places that took holds).
extern "C" void WINAPI XlDStorageTestCounters(uint64_t out[6]) {
    out[0] = g_n.faults.load();
    out[1] = g_n.hold_refused.load();
    int64_t held = g_holds_now.load();
    out[2] = uint64_t(held > 0 ? held : 0);
    out[3] = g_n.holds.load();
    out[4] = uint64_t(double(g_n.hold_ticks.load()) * g_ns_per_tick);
    out[5] = g_n.held_requests.load();
}

// For xcrdapi_test.exe: print the counters now.
extern "C" void WINAPI XlDStorageReport() { report("asked"); }

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) report("at exit");
    return TRUE;
}

// For xcrdapi_test.exe (second set): polls of status arrays and of them "not yet" (both in steps of 4096 per
// thread), time slices given away by polling loops, reads without the file cache, statuses whose latency was
// measured, requests whose latency was measured, submissions, the largest submission.
extern "C" void WINAPI XlDStorageTestCounters2(uint64_t out[8]) {
    out[0] = g_n.polls.load();
    out[1] = g_n.polls_pending.load();
    out[2] = g_n.poll_yields.load();
    out[3] = g_n.unbuffered_reads.load();
    out[4] = g_n.lat_status.n.load();
    out[5] = g_n.lat_total.n.load();
    out[6] = g_n.submits.load();
    out[7] = g_n.batch.max.load();
}

// Tests: the workers' priority policy (boosts, of them by a waiting poller, by age; raised now).
extern "C" void WINAPI XlDStorageTestCounters3(uint64_t out[4]) {
    out[0] = g_n.boosts.load();
    out[1] = g_n.boost_by_poll.load();
    out[2] = g_n.boost_by_age.load();
    out[3] = g_engine.boosted() ? 1 : 0;
}
