// chad.dll: an in-place complex FFT of a power-of-two size (radix 2, iterative, tables made once per stream).
// Data is interleaved (re, im). forward: X[k] = sum x[n] e^(-2 pi i k n / N); inverse: the conjugate sum / N.
#pragma once
#include <malloc.h>
#include <cmath>
#include <cstdint>

namespace xdsp {

inline volatile long long g_fft_bytes;   // tables of all live transforms (counted, back to zero at the end)

class Fft {
public:
    bool open(uint32_t n) {
        close();
        if (n < 2 || (n & (n - 1))) return false;
        n_ = n;
        bytes_ = sizeof(float) * n + sizeof(uint32_t) * n;
        tw_ = (float*)_aligned_malloc(bytes_, 64);
        if (!tw_) return false;
        rev_ = (uint32_t*)(tw_ + n);
        uint32_t bits = 0;
        while ((1u << bits) < n) bits++;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t r = 0;
            for (uint32_t b = 0; b < bits; b++) r |= ((i >> b) & 1u) << (bits - 1 - b);
            rev_[i] = r;
        }
        for (uint32_t k = 0; k < n / 2; k++) {   // e^(-2 pi i k / n)
            double a = -2.0 * 3.14159265358979323846 * double(k) / double(n);
            tw_[2 * k] = float(cos(a));
            tw_[2 * k + 1] = float(sin(a));
        }
        _InterlockedExchangeAdd64(&g_fft_bytes, (long long)bytes_);
        return true;
    }
    void close() {
        if (tw_) {
            _aligned_free(tw_);
            _InterlockedExchangeAdd64(&g_fft_bytes, -(long long)bytes_);
        }
        tw_ = nullptr;
        rev_ = nullptr;
    }
    ~Fft() { close(); }
    void forward(float* x) const { run(x, false); }
    void inverse(float* x) const {
        run(x, true);
        float s = 1.0f / float(n_);
        for (uint32_t i = 0; i < 2 * n_; i++) x[i] *= s;
    }
    uint32_t size() const { return n_; }

private:
    void run(float* x, bool inv) const {
        const uint32_t n = n_;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t r = rev_[i];
            if (r > i) {
                float t0 = x[2 * i], t1 = x[2 * i + 1];
                x[2 * i] = x[2 * r];
                x[2 * i + 1] = x[2 * r + 1];
                x[2 * r] = t0;
                x[2 * r + 1] = t1;
            }
        }
        for (uint32_t len = 2; len <= n; len <<= 1) {
            const uint32_t half = len >> 1, step = n / len;
            for (uint32_t i = 0; i < n; i += len) {
                for (uint32_t j = 0; j < half; j++) {
                    float wr = tw_[2 * j * step], wi = tw_[2 * j * step + 1];
                    if (inv) wi = -wi;
                    float* a = x + 2 * (i + j);
                    float* b = x + 2 * (i + j + half);
                    float br = b[0] * wr - b[1] * wi, bi = b[0] * wi + b[1] * wr;
                    b[0] = a[0] - br;
                    b[1] = a[1] - bi;
                    a[0] += br;
                    a[1] += bi;
                }
            }
        }
    }
    uint32_t n_ = 0;
    size_t bytes_ = 0;
    float* tw_ = nullptr;
    uint32_t* rev_ = nullptr;
};

}  // namespace xdsp
