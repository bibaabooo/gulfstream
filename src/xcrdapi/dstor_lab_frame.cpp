// dstor_lab frame: does streaming steal the render thread's time? A synthetic frame loop (60 Hz, a fixed amount of
// CPU work per frame calibrated to --work ms on an idle machine) and --threads busy "game" threads run while
// xcrdapi.dll (ours, the console API) replays a game run's requests (GULFSTREAM_DSTORAGE_CSV) batch by batch with the
// run's timing; the replaying thread waits for each batch by polling its status like the title does. Printed: the
// frame work's wall time p50/p99/max and frames over budget, without and with streaming. The engine's switches
// (GULFSTREAM_DSTORAGE_PRIORITY, _WORKERS, _UNBUFFERED) are environment variables of this process.
#include <windows.h>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include <dstorage_xs.h>

extern "C" HRESULT WINAPI DStorageGetFactory(REFIID iid, void** out);

namespace {
double g_freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return double(f.QuadPart);
}();
double now_s() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / g_freq;
}
const char* arg(int argc, char** argv, const char* name, const char* fallback) {
    for (int i = 0; i + 1 < argc; ++i)
        if (!strcmp(argv[i], name)) return argv[i + 1];
    return fallback;
}

struct FReq {
    int file;
    uint64_t offset;
    uint32_t src, dst, inter;
    uint64_t options;
    double sub_us;
    int queue;
};

volatile uint64_t g_sink;
// A fixed piece of integer work (no memory traffic beyond L1): `n` rounds.
uint64_t work(uint64_t n) {
    uint64_t x = 88172645463325252ull, s = 0;
    for (uint64_t i = 0; i < n; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        s += x;
    }
    return s;
}

struct Stats {
    std::vector<double> ms;
    int over = 0;
};
void print(const char* what, Stats& s, double budget) {
    std::sort(s.ms.begin(), s.ms.end());
    auto p = [&](double q) { return s.ms.empty() ? 0.0 : s.ms[std::min(s.ms.size() - 1, size_t(s.ms.size() * q))]; };
    printf("  %-26s frames %4zu: work p50 %.2f p90 %.2f p99 %.2f max %.2f ms; over the %.1f ms budget: %d\n", what, s.ms.size(), p(.5), p(.9),
           p(.99), s.ms.empty() ? 0.0 : s.ms.back(), budget, s.over);
}
}  // namespace

int cmd_frame(int argc, char** argv) {
    std::wstring game = L"C:\\gulfstream-work\\game";
    double work_ms = atof(arg(argc, argv, "--work", "8"));
    unsigned busy = unsigned(atoi(arg(argc, argv, "--threads", "6")));
    int loops = atoi(arg(argc, argv, "--loops", "3"));
    // --affinity <hex mask>: the whole process (and so the engine's workers) on these logical processors, so that
    // contention can be produced with few hardware threads (CONTRIBUTING.md: at most 8 of the user's 16).
    if (unsigned long long mask = strtoull(arg(argc, argv, "--affinity", "0"), nullptr, 16))
        SetProcessAffinityMask(GetCurrentProcess(), DWORD_PTR(mask));
    // Requests and file names.
    std::vector<FReq> reqs;
    std::map<int, std::wstring> names;
    {
        FILE* f = fopen(argv[2], "r");
        if (!f) return 1;
        char line[2048];
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "# file ", 7)) {
                int id = atoi(line + 7);
                std::string n(strchr(line + 7, ' ') + 1);
                while (!n.empty() && (n.back() == '\n' || n.back() == '\r')) n.pop_back();
                if (n.rfind("G:\\", 0) == 0) n = n.substr(3);
                if (n.rfind(".\\", 0) == 0) n = n.substr(2);
                names[id] = game + L"\\" + std::wstring(n.begin(), n.end());
                continue;
            }
            if (line[0] == '#' || !strncmp(line, "enq_us", 6)) continue;
            double t[5];
            unsigned q, file, src, inter, dst, cls, place, direct, worker, hr;
            unsigned long long off, opt;
            if (sscanf(line, "%lf,%lf,%lf,%lf,%lf,%u,%u,%llu,%u,%u,%u,%llx,%u,%u,%u,%u,%x", &t[0], &t[1], &t[2], &t[3], &t[4], &q, &file, &off,
                       &src, &inter, &dst, &opt, &cls, &place, &direct, &worker, &hr) != 17)
                continue;
            if (file == 0xffff || !src) continue;
            reqs.push_back({int(file), off, src, dst, inter, opt, t[1], int(q)});
        }
        fclose(f);
    }
    std::stable_sort(reqs.begin(), reqs.end(), [](const FReq& a, const FReq& b) { return a.sub_us < b.sub_us; });
    // Calibrate the frame's work on this machine (idle): rounds per millisecond.
    uint64_t rounds = 1 << 20;
    double t0 = now_s();
    g_sink = work(rounds);
    double per_ms = double(rounds) / ((now_s() - t0) * 1e3);
    uint64_t frame_rounds = uint64_t(per_ms * work_ms);
    const double period = 1.0 / 60;
    std::atomic<bool> stop{false}, streaming{false};
    std::atomic<int> phase{0};
    Stats stats[2];
    // Busy game threads.
    std::vector<std::thread> game_threads;
    for (unsigned k = 0; k < busy; ++k)
        game_threads.emplace_back([&] {
            while (!stop.load()) g_sink = work(20000);
        });
    // The render thread.
    std::thread render([&] {
        double next = now_s();
        while (!stop.load()) {
            double a = now_s();
            g_sink = work(frame_rounds);
            double ms = (now_s() - a) * 1e3;
            Stats& s = stats[streaming.load() ? 1 : 0];
            if (phase.load() > 0) {
                s.ms.push_back(ms);
                if (ms > period * 1e3) ++s.over;
            }
            next += period;
            double wait = next - now_s();
            if (wait > 0) Sleep(DWORD(wait * 1e3));
            else next = now_s();
        }
    });
    // The streaming side: our xcrdapi.dll.
    IDStorageFactoryX* factory = nullptr;
    if (FAILED(DStorageGetFactory(__uuidof(IDStorageFactoryX), reinterpret_cast<void**>(&factory)))) return 1;
    factory->SetStagingBufferSize(DSTORAGE_STAGING_BUFFER_SIZE_32MB);
    std::map<int, IDStorageFileX*> files;
    for (auto& [id, name] : names) {
        IDStorageFileX* f = nullptr;
        if (SUCCEEDED(factory->OpenFile(name.c_str(), __uuidof(IDStorageFileX), reinterpret_cast<void**>(&f)))) files[id] = f;
    }
    DSTORAGE_QUEUE_DESC qd{DSTORAGE_REQUEST_SOURCE_FILE, 8192, DSTORAGE_PRIORITY_REALTIME, "frame"};
    IDStorageQueueX* queue = nullptr;
    factory->CreateQueue(&qd, __uuidof(IDStorageQueueX), reinterpret_cast<void**>(&queue));
    IDStorageStatusArrayX* status = nullptr;
    factory->CreateStatusArray(1, "frame", __uuidof(IDStorageStatusArrayX), reinterpret_cast<void**>(&status));
    const size_t arena_size = 256u << 20;
    auto* arena = static_cast<uint8_t*>(VirtualAlloc(nullptr, arena_size + (32u << 20), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    memset(arena, 0, arena_size + (32u << 20));
    phase = 1;
    Sleep(3000);  // frames without streaming
    double busy_s = 0, wait_poll_s = 0;
    for (int loop = 0; loop < loops; ++loop) {
        streaming = true;
        double start = now_s();
        size_t at = 0, i = 0;
        while (i < reqs.size()) {
            double sub = reqs[i].sub_us;
            double due = start + (sub - reqs[0].sub_us) / 1e6;
            while (now_s() < due) Sleep(1);
            size_t first = i;
            for (; i < reqs.size() && reqs[i].sub_us == sub; ++i) {
                const FReq& r = reqs[i];
                auto it = files.find(r.file);
                if (it == files.end()) continue;
                DSTORAGE_REQUEST d{};
                d.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
                d.Options.ZlibDecompress = r.options & 1;
                d.File = it->second;
                d.FileOffset = r.offset;
                d.SourceSize = r.src;
                d.DestinationSize = r.dst;
                d.IntermediateSize = r.inter;
                if (at + r.dst > arena_size) at = 0;
                d.Destination = arena + at;
                at = (at + r.dst + 4095) & ~size_t(4095);
                queue->EnqueueRequest(&d);
            }
            (void)first;
            queue->EnqueueStatus(status, 0);
            queue->Submit();
            double w0 = now_s();
            while (!status->IsComplete(0)) YieldProcessor();  // the title polls like this
            wait_poll_s += now_s() - w0;
        }
        busy_s += now_s() - start;
        streaming = false;
        Sleep(1000);
    }
    stop = true;
    render.join();
    for (auto& t : game_threads) t.join();
    printf("frame: work %.1f ms per 16.7 ms frame, %u busy threads, %d replays of %zu requests: %.0f ms per replay (of it %.0f ms the "
           "replaying thread polled for completion)\n",
           work_ms, busy, loops, reqs.size(), busy_s * 1e3 / loops, wait_poll_s * 1e3 / loops);
    print("without streaming", stats[0], period * 1e3);
    print("while streaming", stats[1], period * 1e3);
    status->Release();
    queue->Release();
    for (auto& [id, f] : files) f->Release();
    return 0;
}
