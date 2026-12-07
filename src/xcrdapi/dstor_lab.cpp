// dstor_lab.exe: measurements behind the DirectStorage design (docs\directstorage-design.md). Development tool, not
// part of the layer. It only READS the game's archives; what it derives (numbers, a sample cache) goes outside the
// tree (GULFSTREAM_DSTOR_SCRATCH, default C:\gulfstream-work\xl-scratch\dstor; the sample cache into
// C:\gulfstream-work\cache\dstor-sample). Run it at Idle priority with at most 8 threads (CONTRIBUTING.md).
//
//   dstor_lab reads <requests.csv> [--unbuffered] [--qd N] [--coalesce KiB] [--cold]
//       replays the read pattern of a game run (GULFSTREAM_DSTORAGE_CSV) against the archives: overlapped reads on one
//       completion port, N in flight; --cold moves every request to a random place in levels.pak (data no run has
//       read, so not in the file cache) to compare the cache's path with unbuffered reads honestly.
//   dstor_lab inflate <requests.csv> [--threads N]
//       our inflate on the run's zlib streams (read into memory first), N threads.
//   dstor_lab scan <archive> [--samples N] [--window MiB]
//       finds zlib streams in N random windows of an archive (16-byte aligned headers that inflate with a right
//       Adler-32): share of the bytes that are zlib, stream sizes, ratio. Extrapolates to the archive.
//   dstor_lab gdeflate <requests.csv> [--max MiB] [--threads N]
//       transcodes the run's zlib streams to GDeflate with the PC DirectStorage codec: ratio, encode cost; writes a
//       sample cache file and reads it back through the PC DirectStorage runtime into a GPU buffer (GPU
//       decompression) and into memory (its CPU path), against our inflate.
//   dstor_lab frame <requests.csv> [--work ms] [--threads N]
//       a synthetic render thread (60 Hz, `work` ms of CPU per frame) plus N busy game threads while xcrdapi.dll
//       replays the run's requests: frame time p50/p99/max with and without streaming.
#include <windows.h>
#include <winioctl.h>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include "inflate.h"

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
double cpu_s() {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    auto v = [](FILETIME f) { return double(uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime) / 1e7; };
    return v(k) + v(u);
}

std::wstring g_game = L"C:\\gulfstream-work\\game";

struct Req {
    std::wstring file;   // host path
    uint64_t offset;
    uint32_t src, dst, inter;
    uint64_t options;
    uint32_t cls;
    double enq_us;
};

std::vector<Req> load_csv(const char* path) {
    std::vector<Req> out;
    FILE* f = fopen(path, "r");
    if (!f) {
        printf("cannot open %s\n", path);
        exit(1);
    }
    std::map<int, std::wstring> files;
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "# file ", 7)) {
            int id = atoi(line + 7);
            const char* name = strchr(line + 7, ' ') + 1;
            std::string n(name);
            while (!n.empty() && (n.back() == '\n' || n.back() == '\r')) n.pop_back();
            if (n.rfind("G:\\", 0) == 0) n = n.substr(3);
            if (n.rfind(".\\", 0) == 0) n = n.substr(2);
            files[id] = g_game + L"\\" + std::wstring(n.begin(), n.end());
            continue;
        }
        if (line[0] == '#' || !strncmp(line, "enq_us", 6)) continue;
        double enq, sub, st, rd, en;
        unsigned q, file, src, inter, dst, cls, place, direct, worker, hr;
        unsigned long long off, opt;
        if (sscanf(line, "%lf,%lf,%lf,%lf,%lf,%u,%u,%llu,%u,%u,%u,%llx,%u,%u,%u,%u,%x", &enq, &sub, &st, &rd, &en, &q, &file, &off, &src,
                   &inter, &dst, &opt, &cls, &place, &direct, &worker, &hr) != 17)
            continue;
        if (file == 0xffff || !src) continue;
        out.push_back({files[int(file)], off, src, dst, inter, opt, cls, enq});
    }
    fclose(f);
    std::sort(out.begin(), out.end(), [](const Req& a, const Req& b) { return a.enq_us < b.enq_us; });
    return out;
}

const char* arg(int argc, char** argv, const char* name, const char* fallback) {
    for (int i = 0; i + 1 < argc; ++i)
        if (!strcmp(argv[i], name)) return argv[i + 1];
    return fallback;
}
bool flag(int argc, char** argv, const char* name) {
    for (int i = 0; i < argc; ++i)
        if (!strcmp(argv[i], name)) return true;
    return false;
}

uint64_t file_size(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return 0;
    return uint64_t(a.nFileSizeHigh) << 32 | a.nFileSizeLow;
}

// --- reads ---------------------------------------------------------------------------------------------------
int cmd_reads(int argc, char** argv) {
    std::vector<Req> reqs = load_csv(argv[2]);
    bool raw = flag(argc, argv, "--unbuffered"), cold = flag(argc, argv, "--cold");
    unsigned qd = unsigned(atoi(arg(argc, argv, "--qd", "64")));
    uint64_t coalesce = uint64_t(atoi(arg(argc, argv, "--coalesce", "0"))) << 10;
    std::wstring levels = g_game + L"\\levels.pak";
    uint64_t levels_size = file_size(levels);
    uint64_t seed = GetTickCount64() * 2654435761ull;
    // Read units: one per request, or runs of requests that touch each other in one file (coalescing).
    struct Unit {
        std::wstring file;
        uint64_t offset, size;
    };
    std::vector<Unit> units;
    for (const Req& r : reqs) {
        Unit u{r.file, r.offset, r.src};
        if (cold) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            u.file = levels;
            u.offset = ((seed >> 11) % (levels_size - (64ull << 20))) & ~15ull;
        }
        if (coalesce && !units.empty() && units.back().file == u.file && u.offset >= units.back().offset + units.back().size &&
            u.offset - (units.back().offset + units.back().size) < 4096 && units.back().size + u.size <= coalesce) {
            units.back().size = u.offset + u.size - units.back().offset;
            continue;
        }
        units.push_back(u);
    }
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    std::map<std::wstring, HANDLE> handles;
    for (const Unit& u : units) {
        HANDLE& h = handles[u.file];
        if (h) continue;
        h = CreateFileW(u.file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                        FILE_FLAG_OVERLAPPED | (raw ? FILE_FLAG_NO_BUFFERING : 0), nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            printf("cannot open %ls\n", u.file.c_str());
            return 1;
        }
        CreateIoCompletionPort(h, port, 1, 0);
        SetFileCompletionNotificationModes(h, FILE_SKIP_SET_EVENT_ON_HANDLE | FILE_SKIP_COMPLETION_PORT_ON_SUCCESS);
    }
    struct Slot {
        OVERLAPPED ov;
        uint8_t* buf;
        size_t cap;
    };
    std::vector<Slot> slots(qd);
    std::vector<Slot*> free_slots;
    for (Slot& s : slots) {
        s.cap = 1u << 20;
        s.buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, s.cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        free_slots.push_back(&s);
    }
    double t0 = now_s(), c0 = cpu_s(), issue = 0;
    uint64_t bytes = 0, inline_done = 0, extra = 0;
    size_t next = 0, pending = 0;
    while (next < units.size() || pending) {
        while (next < units.size() && !free_slots.empty()) {
            const Unit& u = units[next++];
            Slot* s = free_slots.back();
            free_slots.pop_back();
            uint64_t from = u.offset, len = u.size;
            if (raw) {
                from = u.offset & ~4095ull;
                len = ((u.offset + u.size + 4095) & ~4095ull) - from;
                extra += len - u.size;
            }
            if (len > s->cap) {
                VirtualFree(s->buf, 0, MEM_RELEASE);
                s->cap = (len + 0xffff) & ~0xffffull;
                s->buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, s->cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            }
            s->ov = {};
            s->ov.Offset = DWORD(from);
            s->ov.OffsetHigh = DWORD(from >> 32);
            double a = now_s();
            BOOL ok = ReadFile(handles[u.file], s->buf, DWORD(len), nullptr, &s->ov);
            issue += now_s() - a;
            if (ok) {  // done inline (the cache had it): no completion packet
                ++inline_done;
                bytes += len;
                free_slots.push_back(s);
            } else if (GetLastError() == ERROR_IO_PENDING) {
                ++pending;
            } else {
                printf("read failed %lu\n", GetLastError());
                return 1;
            }
        }
        if (!pending) continue;
        DWORD got;
        ULONG_PTR key;
        OVERLAPPED* ov;
        GetQueuedCompletionStatus(port, &got, &key, &ov, INFINITE);
        --pending;
        bytes += got;
        free_slots.push_back(CONTAINING_RECORD(ov, Slot, ov));
    }
    double wall = now_s() - t0, cpu = cpu_s() - c0;
    printf("reads %s%s, qd %u, coalesce %llu KiB: %zu requests as %zu reads, %.1f MiB (%.1f MiB for alignment) in %.1f ms = %.0f MB/s; "
           "issue %.1f us per read, %llu done inline; process CPU %.1f ms = %.2f ms per MiB\n",
           raw ? "unbuffered" : "through the file cache", cold ? " (cold: random places in levels.pak)" : "", qd,
           (unsigned long long)(coalesce >> 10), reqs.size(), units.size(), bytes / 1048576.0, extra / 1048576.0, wall * 1e3,
           bytes / 1e6 / wall, issue * 1e6 / units.size(), (unsigned long long)inline_done, cpu * 1e3, cpu * 1e3 / (bytes / 1048576.0));
    return 0;
}

// --- inflate -------------------------------------------------------------------------------------------------
struct Stream {
    std::vector<uint8_t> z;
    uint32_t out;
    uint32_t cls;
};
std::vector<Stream> load_streams(const std::vector<Req>& reqs, size_t max_bytes) {
    std::vector<Stream> out;
    std::map<std::wstring, HANDLE> handles;
    size_t total = 0;
    for (const Req& r : reqs) {
        if (!(r.options & 1) || ((r.options >> 1) & 15)) continue;  // zlib only, without BCPack
        HANDLE& h = handles[r.file];
        if (!h) h = CreateFileW(r.file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        Stream s;
        s.z.resize(r.src);
        s.out = r.dst;
        s.cls = r.cls;
        OVERLAPPED o{};
        o.Offset = DWORD(r.offset);
        o.OffsetHigh = DWORD(r.offset >> 32);
        DWORD got = 0;
        if (!ReadFile(h, s.z.data(), r.src, &got, &o) || got != r.src) continue;
        total += r.dst;
        out.push_back(std::move(s));
        if (max_bytes && total >= max_bytes) break;
    }
    for (auto& [k, h] : handles) CloseHandle(h);
    return out;
}

int cmd_inflate(int argc, char** argv) {
    std::vector<Req> reqs = load_csv(argv[2]);
    unsigned threads = unsigned(atoi(arg(argc, argv, "--threads", "1")));
    std::vector<Stream> streams = load_streams(reqs, 0);
    size_t out_total = 0, in_total = 0;
    for (auto& s : streams) out_total += s.out, in_total += s.z.size();
    for (int pass = 0; pass < 3; ++pass) {
        std::atomic<size_t> next{0}, bad{0};
        double t0 = now_s(), c0 = cpu_s();
        std::vector<std::thread> ts;
        for (unsigned t = 0; t < threads; ++t)
            ts.emplace_back([&] {
                std::vector<uint8_t> out(32u << 20);
                for (size_t i; (i = next.fetch_add(1)) < streams.size();) {
                    auto z = xl_inflate::zlib(streams[i].z.data(), streams[i].z.size(), out.data(), streams[i].out);
                    if (z.result != xl_inflate::Ok || z.produced != streams[i].out) ++bad;
                }
            });
        for (auto& t : ts) t.join();
        double wall = now_s() - t0, cpu = cpu_s() - c0;
        printf("inflate pass %d, %u threads: %zu streams %.1f -> %.1f MiB, %zu bad: %.1f ms wall = %.0f MB/s out; CPU %.2f ms per MiB out\n", pass,
               threads, streams.size(), in_total / 1048576.0, out_total / 1048576.0, size_t(bad), wall * 1e3, out_total / 1e6 / wall,
               cpu * 1e3 / (out_total / 1048576.0));
    }
    return 0;
}

// --- scan ----------------------------------------------------------------------------------------------------
int cmd_scan(int argc, char** argv) {
    std::wstring path(argv[2], argv[2] + strlen(argv[2]));
    unsigned samples = unsigned(atoi(arg(argc, argv, "--samples", "16")));
    size_t window = size_t(atoi(arg(argc, argv, "--window", "16"))) << 20;
    uint64_t size = file_size(path);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);
    if (h == INVALID_HANDLE_VALUE || !size) {
        printf("cannot open %s\n", argv[2]);
        return 1;
    }
    if (window > size) window = size_t(size) & ~size_t(4095);
    if (window < 4096) window = 4096;
    auto* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, window + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    std::vector<uint8_t> out(32u << 20);
    uint64_t seed = 0x9e3779b97f4a7c15ull ^ size;
    uint64_t scanned = 0, zbytes = 0, zout = 0, nstreams = 0;
    std::vector<uint32_t> sizes, outs;
    double t0 = now_s();
    for (unsigned k = 0; k < samples; ++k) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        uint64_t at = size > window ? ((seed >> 11) % (size - window)) & ~4095ull : 0;
        DWORD got = 0;
        OVERLAPPED o{};
        o.Offset = DWORD(at);
        o.OffsetHigh = DWORD(at >> 32);
        if (!ReadFile(h, buf, DWORD(window), &got, &o)) continue;
        scanned += got;
        // Walk 16-byte steps; a hit consumes its stream (streams do not overlap).
        for (size_t i = 0; i + 8 < got;) {
            uint8_t cmf = buf[i], flg = buf[i + 1];
            if ((cmf & 0x0f) == 8 && (cmf >> 4) <= 7 && ((cmf << 8) | flg) % 31 == 0 && !(flg & 0x20)) {
                // Output size unknown: try with the MDU's limit (32 MiB); the first error / success decides.
                auto z = xl_inflate::zlib(buf + i, got - i, out.data(), out.size());
                if (z.result == xl_inflate::Ok && z.consumed > 16 && z.produced > z.consumed) {
                    ++nstreams;
                    zbytes += z.consumed;
                    zout += z.produced;
                    sizes.push_back(uint32_t(z.consumed));
                    outs.push_back(uint32_t(z.produced));
                    i += (z.consumed + 15) & ~size_t(15);
                    continue;
                }
            }
            i += 16;
        }
    }
    double wall = now_s() - t0;
    std::sort(sizes.begin(), sizes.end());
    std::sort(outs.begin(), outs.end());
    auto p = [](std::vector<uint32_t>& v, double q) { return v.empty() ? 0.0 : v[std::min(v.size() - 1, size_t(v.size() * q))] / 1024.0; };
    double share = scanned ? double(zbytes) / double(scanned) : 0;
    printf("scan %s: %.1f GiB, %u windows of %zu MiB (%.1f MiB scanned in %.1f s): %llu zlib streams = %.1f %% of the bytes, ratio %.2f; "
           "stream KiB in p10/p50/p90/max %.1f/%.1f/%.1f/%.1f, out p50/p90/max %.1f/%.1f/%.1f; extrapolated: %.2f GiB of zlib -> %.2f GiB out\n",
           argv[2], size / 1073741824.0, samples, window >> 20, scanned / 1048576.0, wall, (unsigned long long)nstreams, share * 100,
           zbytes ? double(zout) / zbytes : 0.0, p(sizes, .1), p(sizes, .5), p(sizes, .9), p(sizes, 1), p(outs, .5), p(outs, .9), p(outs, 1),
           share * size / 1073741824.0, zbytes ? share * size / 1073741824.0 * double(zout) / zbytes : 0.0);
    return 0;
}

}  // namespace

int cmd_gdeflate(int argc, char** argv);  // dstor_lab_gpu.cpp
int cmd_frame(int argc, char** argv);     // dstor_lab_frame.cpp

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        printf("dstor_lab reads|inflate|scan|gdeflate|frame <requests.csv or archive> [options]: see the comment at the top\n");
        return 2;
    }
    if (const char* g = getenv("GULFSTREAM_GAME_DIR")) g_game = std::wstring(g, g + strlen(g));
    std::string c = argv[1];
    if (c == "reads") return cmd_reads(argc, argv);
    if (c == "inflate") return cmd_inflate(argc, argv);
    if (c == "scan") return cmd_scan(argc, argv);
    if (c == "gdeflate") return cmd_gdeflate(argc, argv);
    if (c == "frame") return cmd_frame(argc, argv);
    printf("unknown command %s\n", argv[1]);
    return 2;
}
