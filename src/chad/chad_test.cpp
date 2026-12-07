// chad_test.exe: known answers for XDSP (chad.dll) through its API.
//   - Convolution with a delayed unit impulse gives the input delayed (across partitions and blocks).
//   - Convolution with a random 3000-tap impulse response equals the direct time-domain convolution.
//   - Stereo input, stereo impulse response, deinterleaved buffers; the begin/end scale ramp.
//   - Forward FFT of a cosine: two peaks of N/2 at its bin; inverse FFT gives the input back; polar format.
//   - Contract: buffers outside the connected memory, the aggregate impulse-response limit, Disconnect with active
//     streams; all memory and objects back to zero. Prints the cost of a block (2 s impulse response).
// Exit code = number of failed checks.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mf_x/xdspaudio.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

extern "C" __declspec(dllimport) void XlDspCounters(uint64_t out[6]);

static int g_failed, g_checks;
#define CHECK(c)                                                    \
    do {                                                            \
        g_checks++;                                                 \
        if (!(c)) {                                                 \
            g_failed++;                                             \
            printf("FAILED line %d: %s\n", __LINE__, #c);          \
        }                                                           \
    } while (0)

static float* g_base;
static const uint32_t kBase = 4u << 20;

static bool wait_done(XDspStatus* st, uint32_t seq) {
    ULONGLONG until = GetTickCount64() + 3000;
    while (*(volatile uint32_t*)&st->lastProcessedCommandSequence < seq) {
        if (GetTickCount64() > until) return false;
        Sleep(0);
    }
    return true;
}

// Runs `blocks` blocks of input through a convolution stream; returns the output.
static std::vector<float> convolve(XDspClientHandle c, uint32_t B, uint32_t channels, XDspActivationOptions opt,
                                   const std::vector<float>& ir, uint32_t ir_len, const std::vector<float>& in,
                                   uint32_t blocks, float begin = 1.0f, float end = 1.0f, double* us = nullptr) {
    XDspActivationParameters p{XDspProcessType::Convolution, opt, B, channels, ir_len, const_cast<float*>(ir.data())};
    XDspStatus* st = nullptr;
    XDspStreamHandle s = nullptr;
    std::vector<float> out;
    HRESULT hr = XDspActivate(c, &p, &st, &s);
    CHECK(hr == S_OK && st && s);
    if (FAILED(hr)) return out;
    float* ib = g_base;
    float* ob = g_base + B * channels;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    for (uint32_t b = 0; b < blocks; b++) {
        memcpy(ib, &in[size_t(b) * B * channels], sizeof(float) * B * channels);
        XDspCommand cmd{begin, end, ib, ob, nullptr};
        uint32_t seq = 0;
        CHECK(XDspSubmitCommand(s, &cmd, &seq) == S_OK && seq == b + 1);
        CHECK(wait_done(st, seq));
        out.insert(out.end(), ob, ob + B * channels);
    }
    QueryPerformanceCounter(&t1);
    if (us) *us = double(t1.QuadPart - t0.QuadPart) * 1e6 / double(f.QuadPart) / blocks;
    CHECK(st->firstFailedCommandSequence == 0 && st->lastSubmittedCommandSequence == blocks);
    CHECK(XDspDeactivate(s) == S_OK);
    return out;
}

static double max_err(const std::vector<float>& a, const std::vector<double>& b) {
    double m = 0;
    for (size_t i = 0; i < a.size() && i < b.size(); i++) m = fmax(m, fabs(double(a[i]) - b[i]));
    return m;
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    g_base = (float*)VirtualAlloc(nullptr, kBase, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    XDspClientHandle c = nullptr;
    // The title's call: 0x60000 bytes, 30 s, 128 streams, 1 channel. Here 4 MiB and 2 channels for the tests.
    CHECK(XDspConnectWithMaximumStreamLimit(g_base, 0x1000, 30, 128, 1, &c) == E_INVALIDARG);
    CHECK(XDspConnectWithMaximumStreamLimit(g_base, kBase, 30, 128, 2, &c) == S_OK && c);
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> u(-1.0f, 1.0f);

    // 1. Delayed unit impulse: out[n] = in[n - 700], B = 512 (the delay crosses a partition and a block).
    {
        const uint32_t B = 512, blocks = 8, d = 700;
        std::vector<float> ir(1024, 0.0f), in(B * blocks);
        ir[d] = 1.0f;
        for (float& v : in) v = u(rng);
        std::vector<float> out = convolve(c, B, 1, XDspActivationOptions::None, ir, 1024, in, blocks);
        std::vector<double> ref(in.size(), 0.0);
        for (size_t i = d; i < in.size(); i++) ref[i] = in[i - d];
        double e = max_err(out, ref);
        printf("delayed impulse: max error %.2e\n", e);
        CHECK(out.size() == in.size() && e < 1e-5);
    }
    // 2. Random 3000-tap impulse response against the direct convolution, B = 1024.
    {
        const uint32_t B = 1024, blocks = 6, L = 3000;
        std::vector<float> ir(L), in(B * blocks);
        for (float& v : ir) v = u(rng) * 0.05f;
        for (float& v : in) v = u(rng);
        std::vector<float> out = convolve(c, B, 1, XDspActivationOptions::None, ir, L, in, blocks);
        std::vector<double> ref(in.size(), 0.0);
        for (size_t n = 0; n < in.size(); n++)
            for (size_t k = 0; k < L && k <= n; k++) ref[n] += double(ir[k]) * in[n - k];
        double e = max_err(out, ref);
        printf("3000-tap impulse response: max error %.2e\n", e);
        CHECK(e < 1e-4);
    }
    // 3. Stereo, stereo impulse response (left: delay 3, right: gain 0.5), deinterleaved; then the scale ramp.
    {
        const uint32_t B = 512, blocks = 3;
        std::vector<float> ir(2 * 512, 0.0f), in(2 * B * blocks);
        ir[3] = 1.0f;
        ir[512 + 0] = 0.5f;
        for (float& v : in) v = u(rng);
        auto opt = XDspActivationOptions::Deinterleaved | XDspActivationOptions::StereoImpulseResponse;
        std::vector<float> out = convolve(c, B, 2, opt, ir, 512, in, blocks);
        std::vector<double> ref(in.size(), 0.0);
        // per block: [left B][right B]; the left channel's continuity runs across blocks
        for (uint32_t b = 0; b < blocks; b++) {
            for (uint32_t i = 0; i < B; i++) {
                size_t n = size_t(b) * B + i;
                ref[size_t(b) * 2 * B + i] = n >= 3 ? in[((n - 3) / B) * 2 * B + (n - 3) % B] : 0.0;
                ref[size_t(b) * 2 * B + B + i] = 0.5 * in[size_t(b) * 2 * B + B + i];
            }
        }
        double e = max_err(out, ref);
        printf("stereo, stereo impulse response, deinterleaved: max error %.2e\n", e);
        CHECK(e < 1e-5);
        std::vector<float> one(512, 0.0f), ones(B, 1.0f);
        one[0] = 1.0f;
        std::vector<float> r = convolve(c, B, 1, XDspActivationOptions::None, one, 512, ones, 1, 0.0f, 1.0f);
        CHECK(r.size() == B && fabs(r[0]) < 1e-6 && fabs(r[256] - 0.5f) < 1e-5 && fabs(r[511] - 511.0f / 512.0f) < 1e-5);
    }
    // 4. Forward FFT of a cosine at bin 5; inverse back; polar.
    {
        const uint32_t N = 1024;
        XDspActivationParameters pf{XDspProcessType::ForwardFourierTransform, XDspActivationOptions::None, N, 1, 0, nullptr};
        XDspActivationParameters pi{XDspProcessType::InverseFourierTransform, XDspActivationOptions::None, N, 1, 0, nullptr};
        XDspActivationParameters pp{XDspProcessType::ForwardFourierTransform, XDspActivationOptions::EnablePolarFormat, N, 1, 0, nullptr};
        XDspStatus *sf, *si, *sp;
        XDspStreamHandle hf, hi, hp;
        CHECK(XDspActivate(c, &pf, &sf, &hf) == S_OK && XDspActivate(c, &pi, &si, &hi) == S_OK &&
              XDspActivate(c, &pp, &sp, &hp) == S_OK);
        float* x = g_base;
        float* X = g_base + N;
        float* y = g_base + 3 * N;
        float* P = g_base + 4 * N;
        for (uint32_t n = 0; n < N; n++) x[n] = cosf(2.0f * 3.14159265f * 5.0f * n / N);
        XDspCommand cmd{1, 1, x, X, nullptr};
        uint32_t seq;
        CHECK(XDspSubmitCommand(hf, &cmd, &seq) == S_OK && wait_done(sf, seq));
        double peak5 = hypot(X[10], X[11]), peakm = hypot(X[2 * (N - 5)], X[2 * (N - 5) + 1]), other = 0;
        for (uint32_t k = 0; k < N; k++)
            if (k != 5 && k != N - 5) other = fmax(other, hypot(X[2 * k], X[2 * k + 1]));
        printf("FFT of a cosine at bin 5: |X5| %.2f, |X(N-5)| %.2f, largest other %.2e\n", peak5, peakm, other);
        CHECK(fabs(peak5 - N / 2) < 0.01 && fabs(peakm - N / 2) < 0.01 && other < 1e-2);
        XDspCommand inv{1, 1, X, y, nullptr};
        CHECK(XDspSubmitCommand(hi, &inv, &seq) == S_OK && wait_done(si, seq));
        double e = 0;
        for (uint32_t n = 0; n < N; n++) e = fmax(e, fabs(y[n] - x[n]));
        CHECK(e < 1e-5);
        XDspCommand pol{1, 1, x, P, nullptr};
        CHECK(XDspSubmitCommand(hp, &pol, &seq) == S_OK && wait_done(sp, seq) && fabs(P[10] - N / 2) < 0.01);
        // Buffers outside the connected memory are refused.
        float local[2 * N];
        XDspCommand outside{1, 1, local, X, nullptr};
        CHECK(XDspSubmitCommand(hf, &outside, &seq) == E_INVALIDARG);
        CHECK(XDspDisconnect(c) == XDSP_E_NOT_ALL_HANDLES_DEACTIVATED);
        CHECK(XDspDeactivate(hf) == S_OK && XDspDeactivate(hi) == S_OK && XDspDeactivate(hp) == S_OK);
    }
    // 5. The aggregate limit (30 s at 48 kHz) and the cost of a block with a 2 s impulse response.
    {
        std::vector<float> big(31 * 48000, 0.0f);
        XDspActivationParameters p{XDspProcessType::Convolution, XDspActivationOptions::None, 1024, 1, 31 * 48000, big.data()};
        XDspStatus* st;
        XDspStreamHandle s;
        CHECK(XDspActivate(c, &p, &st, &s) == XDSP_E_MAX_AGGREGATE_IMPULSE_RESPONSE_EXCEEDED);
        std::vector<float> ir(96000), in(1024 * 40);
        for (float& v : ir) v = u(rng) * 0.01f;
        for (float& v : in) v = u(rng);
        double us = 0;
        convolve(c, 1024, 1, XDspActivationOptions::None, ir, 96000, in, 40, 1, 1, &us);
        uint64_t k[6];
        XlDspCounters(k);
        printf("convolution, 2 s impulse response, block 1024 (21.3 ms of audio): %.1f us per block (submit to done)\n", us);
    }
    CHECK(XDspDisconnect(c) == S_OK);
    uint64_t k[6];
    XlDspCounters(k);
    CHECK(k[0] == 0 && k[1] == 0 && k[2] == 0);
    VirtualFree(g_base, 0, MEM_RELEASE);
    printf("chad_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed;
}
