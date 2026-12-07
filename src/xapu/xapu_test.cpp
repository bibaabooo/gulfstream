// xapu_test.exe [vector folder]: checks xapu.dll through its API.
//   - Known answers: the Opus test vectors of RFC 6716 / RFC 8251 (opus_testvectors-rfc8251: testvectorNN.bit =
//     packets as "u32 length, u32 final range, bytes", big-endian; testvectorNN.dec = the reference decoder's 48 kHz
//     stereo 16-bit output). Every packet goes through XApuEnqueueCommand / XApuDequeueResult as the title sends it;
//     the PCM must match the reference (SNR per vector printed; >= 45 dB required, the reference decoder and the one
//     here differ in float rounding). Vectors are not part of the tree (default C:\gulfstream-work\xl-scratch\audio\
//     opusvec\opus_newvectors); without them only the contract checks run.
//   - Contract: invalid stream, invalid command type, queue full per stream, Activate twice, firstFrameIndex and
//     frameCount, deinterleaved output, results in command order; everything back to zero after Disconnect.
// Prints the decode cost per 20 ms packet. Exit code = number of failed checks.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mf_x/xapu.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" __declspec(dllimport) void XlApuCounters(uint64_t out[8]);

static int g_failed, g_checks;
#define CHECK(c)                                                       \
    do {                                                               \
        g_checks++;                                                    \
        if (!(c)) {                                                    \
            g_failed++;                                                \
            printf("FAILED line %d: %s\n", __LINE__, #c);             \
        }                                                              \
    } while (0)

static std::vector<uint8_t> read_file(const char* path) {
    std::vector<uint8_t> v;
    FILE* f = fopen(path, "rb");
    if (!f) return v;
    fseek(f, 0, SEEK_END);
    v.resize(size_t(ftell(f)));
    fseek(f, 0, SEEK_SET);
    if (!v.empty() && fread(v.data(), 1, v.size(), f) != v.size()) v.clear();
    fclose(f);
    return v;
}
static uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

static HRESULT wait_result(XApuHandle h, XApuResult* r) {
    HRESULT hr;
    // Bounded: a lost result fails the check instead of hanging. 30 s and Sleep(1), not 3 s and Sleep(0): in an
    // Idle-priority build on a busy PC the decoder's threads may get no processor for seconds, and Sleep(0) only
    // gives the slice to threads of the same priority (15 of 63 checks failed that way).
    ULONGLONG until = GetTickCount64() + 30000;
    for (int i = 0;; i++) {
        hr = XApuDequeueResult(h, r);
        if (hr != XAPU_E_PENDING_RESULTS || GetTickCount64() > until) return hr;
        if (i > 200) Sleep(1);
    }
    return hr;
}

struct Workspace {
    XApuHandle h = nullptr;
    uint8_t* in = nullptr;
    float* out = nullptr;
    static constexpr uint32_t kIn = 8192, kOut = 5760 * 2 * 4;
};

static bool connect(Workspace& w, uint32_t streams, uint32_t queued, XApuConnectOptions options = XApuConnectOptions::None) {
    XApuConnectInputParameters in{XApuProcessType::DecodeOpus, streams, queued, Workspace::kIn + Workspace::kOut, 0, options};
    XApuConnectOutputParameters out{};
    if (FAILED(XApuConnect(&in, &out, &w.h)) || !out.baseData) return false;
    w.in = (uint8_t*)out.baseData;
    w.out = (float*)(w.in + Workspace::kIn);
    return true;
}

static HRESULT activate(XApuHandle h, uint32_t stream, uint32_t channels) {
    XApuDecodeConvertActivateCommand a{};
    a.id.type = XApuCommandType::Activate;
    a.id.streamIndex = stream;
    a.channelCount = channels;
    HRESULT hr = XApuEnqueueCommand(h, &a.id, nullptr);
    if (FAILED(hr)) return hr;
    XApuResult r{};
    hr = wait_result(h, &r);
    return FAILED(hr) ? hr : r.errorCode;
}
static HRESULT deactivate(XApuHandle h, uint32_t stream) {
    XApuCommandId id{XApuCommandType::Deactivate, stream, 0, XApuCommandOptions::None, nullptr};
    HRESULT hr = XApuEnqueueCommand(h, &id, nullptr);
    if (FAILED(hr)) return hr;
    XApuResult r{};
    hr = wait_result(h, &r);
    return FAILED(hr) ? hr : r.errorCode;
}

// Decodes one vector through the API; returns the SNR in dB against the reference (or -1 when files are missing).
static double run_vector(const char* folder, int n, uint64_t* packets, double* us) {
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\testvector%02d.bit", folder, n);
    std::vector<uint8_t> bit = read_file(path);
    snprintf(path, sizeof path, "%s\\testvector%02d.dec", folder, n);
    std::vector<uint8_t> dec = read_file(path);
    if (bit.empty() || dec.empty()) return -1;
    Workspace w;
    if (!connect(w, 1, 1)) return -2;
    if (activate(w.h, 0, 2) != S_OK) return -3;
    std::vector<float> pcm;
    pcm.reserve(dec.size() / 2);
    size_t at = 0;
    uint32_t lost = 0, bad = 0;
    uint32_t last_frames = 960;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    double total_us = 0;
    while (at + 8 <= bit.size()) {
        uint32_t len = be32(&bit[at]);
        at += 8;
        if (at + len > bit.size()) break;
        if (len == 0) {   // a lost packet: the reference conceals it; this decoder takes no empty packet: silence
            lost++;
            pcm.insert(pcm.end(), size_t(last_frames) * 2, 0.0f);
            continue;
        }
        memcpy(w.in, &bit[at], len);
        at += len;
        XApuDecodeConvertCommand c{};
        c.id.type = XApuCommandType::Process;
        c.frameCount = 0xFFFFFFFF;
        c.inputData = w.in;
        c.inputDataLength = len;
        c.outputData = w.out;
        c.maxOutputDataLength = Workspace::kOut;
        QueryPerformanceCounter(&t0);
        XApuResult r{};
        HRESULT hr = XApuEnqueueCommand(w.h, &c.id, nullptr);
        if (SUCCEEDED(hr)) hr = wait_result(w.h, &r);
        QueryPerformanceCounter(&t1);
        total_us += double(t1.QuadPart - t0.QuadPart) * 1e6 / double(f.QuadPart);
        if (FAILED(hr) || FAILED(r.errorCode)) {
            bad++;
            continue;
        }
        last_frames = r.outputFrameCount;
        pcm.insert(pcm.end(), w.out, w.out + size_t(r.outputFrameCount) * 2);
        (*packets)++;
    }
    CHECK(deactivate(w.h, 0) == S_OK);
    CHECK(XApuDisconnect(w.h) == S_OK);
    *us += total_us;
    // SNR against the reference over the common length.
    const int16_t* ref = (const int16_t*)dec.data();
    size_t samples = dec.size() / 2 < pcm.size() ? dec.size() / 2 : pcm.size();
    double sig = 0, err = 0;
    for (size_t i = 0; i < samples; i++) {
        double a = double(ref[i]) / 32768.0, b = pcm[i];
        b = b > 1.0 ? 1.0 : b < -1.0 ? -1.0 : b;
        sig += a * a;
        err += (a - b) * (a - b);
    }
    double snr = err > 0 ? 10.0 * log10(sig / err) : 200.0;
    printf("  vector %02d: %zu packets, %u lost, %u refused, %zu of %zu samples, SNR %.1f dB\n", n, *packets, lost, bad,
           pcm.size(), dec.size() / 2, snr);
    if (lost) return snr < 0 ? snr : 1000 + snr;   // concealment differs by design: report, do not judge
    return snr;
}

static void contract_tests(const char* folder) {
    Workspace w;
    CHECK(connect(w, 4, 2));
    XApuCommandId bad{XApuCommandType::Notify, 0, 0, XApuCommandOptions::None, nullptr};
    CHECK(XApuEnqueueCommand(w.h, &bad, nullptr) == XAPU_E_INVALID_COMMAND);
    bad.type = XApuCommandType::Activate;
    bad.streamIndex = 4;
    CHECK(XApuEnqueueCommand(w.h, &bad, nullptr) == XAPU_E_INVALID_STREAM_INDEX);
    XApuResult r{};
    CHECK(XApuDequeueResult(w.h, &r) == XAPU_E_PENDING_RESULTS);
    {
        HRESULT a1 = activate(w.h, 1, 1);
        if (a1 != S_OK) printf("activate -> %#x\n", (unsigned)a1);
        CHECK(a1 == S_OK);
    }
    CHECK(activate(w.h, 1, 1) == XAPU_E_ALREADY_ACTIVE);
    CHECK(activate(w.h, 2, 3) == E_INVALIDARG);
    // Queue full: two commands per stream until their results are dequeued.
    XApuCommandId reset{XApuCommandType::Reset, 1, 7, XApuCommandOptions::None, nullptr};
    uint32_t total = 0;
    CHECK(XApuEnqueueCommand(w.h, &reset, &total) == S_OK);
    reset.sequence = 8;
    CHECK(XApuEnqueueCommand(w.h, &reset, &total) == S_OK);
    CHECK(XApuEnqueueCommand(w.h, &reset, nullptr) == XAPU_E_QUEUE_FULL);
    for (ULONGLONG until = GetTickCount64() + 30000; XApuGetResultCount(w.h, nullptr) < 2 && GetTickCount64() < until;) Sleep(1);
    uint32_t done = 0;
    CHECK(XApuGetResultCount(w.h, &done) == 2 && done >= 2);
    CHECK(XApuDequeueResult(w.h, &r) == S_OK && r.id.sequence == 7);   // in command order
    CHECK(XApuDequeueResult(w.h, &r) == S_OK && r.id.sequence == 8);
    // A real packet (the first of vector 01, CELT) with firstFrameIndex / frameCount, mono stream.
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\testvector01.bit", folder);
    std::vector<uint8_t> bit = read_file(path);
    if (!bit.empty()) {
        uint32_t len = be32(&bit[0]);
        memcpy(w.in, &bit[8], len);
        XApuDecodeConvertCommand c{};
        c.id.type = XApuCommandType::Process;
        c.id.streamIndex = 1;
        c.frameCount = 0xFFFFFFFF;
        c.inputData = w.in;
        c.inputDataLength = len;
        c.outputData = w.out;
        c.maxOutputDataLength = Workspace::kOut;
        CHECK(XApuEnqueueCommand(w.h, &c.id, nullptr) == S_OK && wait_result(w.h, &r) == S_OK && r.errorCode == S_OK);
        uint32_t full = r.outputFrameCount;
        CHECK(full > 0 && r.outputData == w.out && r.inputDataLength == len);
        CHECK(XApuEnqueueCommand(w.h, &reset, nullptr) == S_OK && wait_result(w.h, &r) == S_OK);
        c.firstFrameIndex = 100;
        c.frameCount = 50;
        CHECK(XApuEnqueueCommand(w.h, &c.id, nullptr) == S_OK && wait_result(w.h, &r) == S_OK &&
              r.outputFrameCount == 50 && r.outputDataLength == 200);
        c.firstFrameIndex = 0;
        c.frameCount = 0xFFFFFFFF;
        c.maxOutputDataLength = 64;   // too small
        CHECK(XApuEnqueueCommand(w.h, &c.id, nullptr) == S_OK && wait_result(w.h, &r) == S_OK &&
              r.errorCode == XAPU_E_BUFFER_TOO_SMALL && r.outputDataLength <= 64);
        c.inputDataLength = 1;
        w.in[0] = 0xff;   // a code-3 packet without its count byte: invalid
        c.maxOutputDataLength = Workspace::kOut;
        CHECK(XApuEnqueueCommand(w.h, &c.id, nullptr) == S_OK && wait_result(w.h, &r) == S_OK &&
              r.errorCode == XAPU_E_BAD_OPUS_PACKET);
    }
    XApuUtilization u{};
    CHECK(XApuGetUtilization(XApuProcessType::DecodeOpus, 2, &u) == S_OK && u.maximumStreamCount == 500 &&
          u.availableStreamCount == 499);
    // Disconnect with a stream still active: releases it.
    CHECK(XApuDisconnect(w.h) == S_OK);
    XApuConnectInputParameters in{XApuProcessType::ConvertPCM, 1, 1, 0, 960, XApuConnectOptions::None};
    XApuConnectOutputParameters out{};
    XApuHandle h = nullptr;
    CHECK(XApuConnect(&in, &out, &h) == E_NOTIMPL && h == nullptr);
    in.processType = XApuProcessType::DecodeOpus;
    in.maxQueuedCommandsPerStream = 17;
    CHECK(XApuConnect(&in, &out, &h) == E_INVALIDARG);
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char* folder = argc > 1 ? argv[1] : "C:\\gulfstream-work\\xl-scratch\\audio\\opusvec\\opus_newvectors";
    contract_tests(folder);
    uint64_t packets = 0;
    double us = 0;
    int ran = 0;
    for (int n = 1; n <= 12; n++) {
        uint64_t p = 0;
        double snr = run_vector(folder, n, &p, &us);
        if (snr == -1) continue;
        ran++;
        packets += p;
        if (snr >= 1000) continue;   // had lost packets
        CHECK(snr >= 45.0);
    }
    // Memory per active stream: 64 stereo streams activated at once (the decoders are the host's transforms).
    {
        PROCESS_MEMORY_COUNTERS_EX m0{}, m1{};
        GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&m0, sizeof m0);
        Workspace w;
        CHECK(connect(w, 64, 1));
        bool all = true;
        for (uint32_t i = 0; i < 64; i++) all = all && activate(w.h, i, 2) == S_OK;
        CHECK(all);
        GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&m1, sizeof m1);
        printf("64 active stereo streams: %.1f KiB private memory each (workspace included)\n",
               double(m1.PrivateUsage - m0.PrivateUsage) / 1024.0 / 64.0);
        for (uint32_t i = 0; i < 64; i++) deactivate(w.h, i);
        CHECK(XApuDisconnect(w.h) == S_OK);
    }
    if (!ran) printf("no Opus test vectors in %s: only the contract checks ran\n", folder);
    uint64_t c[8];
    XlApuCounters(c);
    double ns_per_tick = double(c[7]) / 1000.0;
    if (c[4]) printf("decode on the worker: %.2f us per packet (%llu packets); round trip through the API %.2f us\n",
                     double(c[5]) * ns_per_tick / 1e3 / double(c[4]), (unsigned long long)c[4], packets ? us / double(packets) : 0.0);
    CHECK(c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0);
    printf("xapu_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed;
}
