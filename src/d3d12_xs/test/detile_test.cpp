// detile_test: our de-tiler (xs_detile.cpp) against the console SDK's own (xg_xs CopyFromSubresource), byte for byte,
// and the speed of both.
//
//   detile_test prove [--hw lockhart|anaconda]   every swizzle mode the library supports x element sizes (1..16 bytes,
//                                                BCn) x sizes (odd ones too) x mip chains x arrays x volumes; exit 0 when
//                                                every subresource is identical
//   detile_test bench [--threads N]              MiB/s per mode and format: the library, ours into cached memory, ours
//                                                into write-combined memory (as the upload heap), ours on N threads
// Needs xg_xs.dll beside it (run\, where xlaunch puts it). Random bytes stand for the title's tiled texels.
#include <windows.h>

#include <xg_xs.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "xs_detile.h"

using namespace xs::detile;

static XGTextureAddressComputer* computer(const XG_RESOURCE_DESC& d) {
    XGTextureAddressComputer* c = nullptr;
    return xg_create()(&d, (void**)&c) >= 0 ? c : nullptr;
}

static uint64_t ticks() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}
static double seconds_since(uint64_t from) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (double)(ticks() - from) / (double)f.QuadPart;
}

static void fill_random(uint8_t* p, size_t n, uint64_t seed) {
    uint64_t s = seed * 0x9E3779B97F4A7C15ull + 1;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        memcpy(p + i, &s, 8);
    }
    for (; i < n; i++) p[i] = (uint8_t)(s >> (i & 7));
}

struct Shape {
    XG_RESOURCE_DIMENSION dim;
    uint32_t w, h, d;   // d: depth for volumes, array size otherwise
    uint16_t mips;      // 0: full chain
};

static XG_RESOURCE_DESC make_desc(const Shape& s, XG_FORMAT format, unsigned mode) {
    XG_RESOURCE_DESC d{};
    d.Dimension = s.dim;
    d.Width = s.w;
    d.Height = s.dim == XG_RESOURCE_DIMENSION_TEXTURE1D ? 1 : s.h;
    d.DepthOrArraySize = (UINT16)s.d;
    d.MipLevels = s.mips;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Layout = (XG_TEXTURE_LAYOUT)(0x100 | mode);
    return d;
}

// One description: every subresource of ours against the library's. Returns -1 skipped (no plan or the library
// refuses), 0 identical, >0 subresources that differ.
struct Totals { uint64_t cases, skipped_library, no_plan, subresources, bytes, differ, checks, oracle_refused; };
static int prove_one(const XG_RESOURCE_DESC& d, Totals& tot, bool verbose) {
    XGTextureAddressComputer* c = computer(d);
    if (!c) {
        tot.skipped_library++;
        return -1;
    }
    char why[256] = "";
    uint32_t checks = 0;
    Plan* plan = plan_make(&d, why, sizeof why, &checks);
    if (!plan) {
        tot.no_plan++;
        if (verbose) {
            printf("  no plan: dim %d %llu x %u x %u, %u mips, format %d, mode %u: %s\n", (int)d.Dimension, d.Width, d.Height,
                   d.DepthOrArraySize, d.MipLevels, (int)d.Format, d.Layout & 31, why);
        }
        c->Release();
        return -1;
    }
    tot.checks += checks;
    const size_t size = (size_t)plan->size;
    std::vector<uint8_t> tiled(size + 64);
    fill_random(tiled.data(), size, d.Width * 31 + d.Height * 7 + d.Format + (d.Layout << 8));
    int bad = 0;
    std::vector<uint8_t> a, b;
    for (uint32_t s = 0; s < plan->slices; s++) {
        for (uint32_t m = 0; m < plan->mips; m++) {
            const Mip& q = plan->mip[m];
            // A pitch that is a multiple of nothing in particular first; the library wants some alignment for some
            // layouts (it says E_INVALIDARG), then the next multiple of 256 bytes.
            uint32_t pitch = q.w * plan->bpe + 8;
            uint64_t slice_pitch = (uint64_t)pitch * q.h + 24;
            size_t n = (size_t)(slice_pitch * q.d);
            const UINT sub = s * plan->mips + m;
            HRESULT hr = E_FAIL;
            for (int attempt = 0; attempt < 2 && FAILED(hr); attempt++) {
                if (attempt) {
                    pitch = (q.w * plan->bpe + 255) & ~255u;
                    slice_pitch = (uint64_t)pitch * q.h;
                    n = (size_t)(slice_pitch * q.d);
                }
                a.assign(n, 0xCD);
                b.assign(n, 0xCD);
                hr = c->CopyFromSubresource(a.data(), 0, sub, 0, tiled.data(), pitch, (UINT)slice_pitch);
            }
            if (FAILED(hr)) {
                tot.oracle_refused++;
                if (verbose || tot.oracle_refused <= 8) {
                    printf("  the library refuses CopyFromSubresource: dim %d %llu x %u x %u, %u mips, format %d, mode %u, "
                           "subresource %u (%u x %u x %u elements of %u bytes): %#lx\n", (int)d.Dimension, d.Width, d.Height,
                           d.DepthOrArraySize, d.MipLevels, (int)d.Format, d.Layout & 31, sub, q.w, q.h, q.d, plan->bpe, hr);
                }
                continue;
            }
            copy_rows(*plan, m, s, tiled.data(), b.data(), pitch, slice_pitch, 0, q.h * q.d);
            tot.subresources++;
            tot.bytes += (uint64_t)q.w * q.h * q.d * plan->bpe;
            if (memcmp(a.data(), b.data(), n)) {
                bad++;
                if (verbose || bad == 1) {
                    size_t i = 0;
                    while (i < n && a[i] == b[i]) i++;
                    printf("  DIFFERS: dim %d %llu x %u x %u, %u mips, format %d, mode %u: mip %u slice %u (%u x %u x %u "
                           "elements, %u bytes each, run %u): first at byte %zu (row %zu)\n",
                           (int)d.Dimension, d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, (int)d.Format,
                           d.Layout & 31, m, s, q.w, q.h, q.d, plan->bpe, q.run, i, i / pitch);
                }
            }
        }
    }
    tot.cases++;
    tot.differ += bad;
    plan_free(plan);
    c->Release();
    return bad;
}

// "quick" (build.cmd): every mode and format, the shapes up to 64 K texels only (a few seconds instead of ~40).
static bool g_quick;
static int prove(bool verbose) {
    const XG_FORMAT formats[] = {
        XG_FORMAT_R8_UNORM, XG_FORMAT_R8G8_UNORM, XG_FORMAT_R16_FLOAT, XG_FORMAT_R8G8B8A8_UNORM, XG_FORMAT_R32_FLOAT,
        XG_FORMAT_R10G10B10A2_UNORM, XG_FORMAT_R16G16B16A16_FLOAT, XG_FORMAT_R32G32_FLOAT, XG_FORMAT_R32G32B32A32_FLOAT,
        XG_FORMAT_R32G32B32_FLOAT, XG_FORMAT_BC1_UNORM, XG_FORMAT_BC2_UNORM, XG_FORMAT_BC3_UNORM, XG_FORMAT_BC4_UNORM,
        XG_FORMAT_BC5_UNORM, XG_FORMAT_BC6H_UF16, XG_FORMAT_BC7_UNORM};
    const Shape shapes[] = {
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, 1, 1},       {XG_RESOURCE_DIMENSION_TEXTURE2D, 3, 5, 1, 0},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 17, 16, 1, 0},     {XG_RESOURCE_DIMENSION_TEXTURE2D, 64, 64, 1, 0},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 100, 37, 1, 0},    {XG_RESOURCE_DIMENSION_TEXTURE2D, 256, 256, 1, 1},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 513, 300, 1, 0},   {XG_RESOURCE_DIMENSION_TEXTURE2D, 1024, 512, 1, 0},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 1816, 1024, 1, 0}, {XG_RESOURCE_DIMENSION_TEXTURE2D, 64, 64, 6, 0},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 128, 72, 16, 0},   {XG_RESOURCE_DIMENSION_TEXTURE2D, 33, 33, 3, 1},
        {XG_RESOURCE_DIMENSION_TEXTURE1D, 128, 1, 1, 1},     {XG_RESOURCE_DIMENSION_TEXTURE1D, 300, 1, 4, 0},
        {XG_RESOURCE_DIMENSION_TEXTURE3D, 17, 16, 16, 1},    {XG_RESOURCE_DIMENSION_TEXTURE3D, 33, 33, 33, 0},
        {XG_RESOURCE_DIMENSION_TEXTURE3D, 64, 64, 8, 0},     {XG_RESOURCE_DIMENSION_TEXTURE3D, 128, 128, 3, 0},
    };
    Totals tot{};
    uint64_t per_mode_cases[32] = {}, per_mode_bad[32] = {}, per_mode_noplan[32] = {};
    const uint64_t from = ticks();
    for (unsigned mode = 0; mode < 32; mode++) {
        if ((mode >= 12 && mode <= 15) || mode >= 28) {
            continue;   // VAR: "not yet supported" by the library
        }
        for (const XG_FORMAT f : formats) {
            for (const Shape& s : shapes) {
                if (g_quick && (uint64_t)s.w * s.h * s.d > 65536) {
                    continue;
                }
                XG_RESOURCE_DESC d = make_desc(s, f, mode);
                const bool bc = f >= XG_FORMAT_BC1_TYPELESS && f <= XG_FORMAT_BC5_SNORM || f >= XG_FORMAT_BC6H_TYPELESS && f <= XG_FORMAT_BC7_UNORM_SRGB;
                if (bc && s.dim == XG_RESOURCE_DIMENSION_TEXTURE1D) {
                    continue;
                }
                const uint64_t cases = tot.cases, noplan = tot.no_plan;
                const int bad = prove_one(d, tot, verbose);
                per_mode_cases[mode] += tot.cases - cases;
                per_mode_noplan[mode] += tot.no_plan - noplan;
                per_mode_bad[mode] += bad > 0 ? 1 : 0;
            }
        }
    }
    printf("mode: descriptions proven / differing / no plan (the library refused the rest)\n");
    for (unsigned mode = 0; mode < 32; mode++) {
        if (per_mode_cases[mode] || per_mode_noplan[mode]) {
            printf("  %2u: %4llu / %llu / %llu\n", mode, per_mode_cases[mode] - per_mode_bad[mode], per_mode_bad[mode],
                   per_mode_noplan[mode]);
        }
    }
    printf("prove: %llu descriptions, %llu subresources (%.1f MiB of texels) compared, %llu differ; %llu without a plan, "
           "%llu refused by the library; %llu sample checks in plan_make; %llu subresources the library would not copy "
           "(their plans passed the checks); %.1f s\n",
           tot.cases, tot.subresources, tot.bytes / 1048576.0, tot.differ, tot.no_plan, tot.skipped_library, tot.checks,
           tot.oracle_refused, seconds_since(from));
    return tot.differ ? 1 : 0;
}

// --- bench ---------------------------------------------------------------------------------------------------------
struct Pool {
    std::vector<std::thread> threads;
    std::atomic<uint32_t> next{0}, done{0};
    std::atomic<uint64_t> generation{0};
    const Plan* plan;
    const uint8_t* tiled;
    uint8_t* out;
    uint32_t mip, pitch, rows, chunk;
    uint64_t slice_pitch;
    std::atomic<bool> quit{false};
    void work() {
        for (;;) {
            const uint32_t r = next.fetch_add(chunk);
            if (r >= rows) {
                return;
            }
            const uint32_t n = r + chunk <= rows ? chunk : rows - r;
            copy_rows(*plan, mip, 0, tiled, out, pitch, slice_pitch, r, n);
            done.fetch_add(n);
        }
    }
    void start(unsigned n) {
        for (unsigned i = 0; i < n; i++) {
            threads.emplace_back([this] {
                uint64_t seen = 0;
                while (!quit.load()) {
                    const uint64_t g = generation.load();
                    if (g == seen) {
                        YieldProcessor();
                        continue;
                    }
                    seen = g;
                    work();
                }
            });
        }
    }
    void run() {
        next = 0;
        done = 0;
        generation++;
        work();
        while (done.load() < rows) YieldProcessor();
    }
    ~Pool() {
        quit = true;
        for (auto& t : threads) t.join();
    }
};

static void bench(unsigned threads) {
    struct Case { const char* name; Shape s; XG_FORMAT f; unsigned mode; };
    const Case cases[] = {
        {"BC7 2048^2 mips 4KB_S", {XG_RESOURCE_DIMENSION_TEXTURE2D, 2048, 2048, 1, 0}, XG_FORMAT_BC7_UNORM, 5},
        {"BC1 2048^2 mips 4KB_S", {XG_RESOURCE_DIMENSION_TEXTURE2D, 2048, 2048, 1, 0}, XG_FORMAT_BC1_UNORM, 5},
        {"RGBA8 1024^2 4KB_S", {XG_RESOURCE_DIMENSION_TEXTURE2D, 1024, 1024, 1, 1}, XG_FORMAT_R8G8B8A8_UNORM, 5},
        {"R8 1024^2 4KB_S", {XG_RESOURCE_DIMENSION_TEXTURE2D, 1024, 1024, 1, 1}, XG_FORMAT_R8_UNORM, 5},
        {"R16G16B16A16F 33^3 4KB_S", {XG_RESOURCE_DIMENSION_TEXTURE3D, 33, 33, 33, 1}, XG_FORMAT_R16G16B16A16_FLOAT, 5},
        {"BC7 2048^2 64KB_S", {XG_RESOURCE_DIMENSION_TEXTURE2D, 2048, 2048, 1, 1}, XG_FORMAT_BC7_UNORM, 9},
        {"BC7 2048^2 64KB_D", {XG_RESOURCE_DIMENSION_TEXTURE2D, 2048, 2048, 1, 1}, XG_FORMAT_BC7_UNORM, 10},
        {"RGBA8 2048^2 64KB_R_X", {XG_RESOURCE_DIMENSION_TEXTURE2D, 2048, 2048, 1, 1}, XG_FORMAT_R8G8B8A8_UNORM, 27},
        {"RGBA8 2048^2 64KB_Z_X", {XG_RESOURCE_DIMENSION_TEXTURE2D, 2048, 2048, 1, 1}, XG_FORMAT_R8G8B8A8_UNORM, 24},
        {"RGBA8 2048^2 256B_S", {XG_RESOURCE_DIMENSION_TEXTURE2D, 2048, 2048, 1, 1}, XG_FORMAT_R8G8B8A8_UNORM, 1},
        {"RGBA8 2048^2 LINEAR", {XG_RESOURCE_DIMENSION_TEXTURE2D, 2048, 2048, 1, 1}, XG_FORMAT_R8G8B8A8_UNORM, 0},
    };
    Pool pool;
    if (threads > 1) {
        pool.start(threads - 1);
    }
    printf("MiB/s of texels (output bytes): library | ours into cached | ours into write-combined | ours on %u threads, "
           "write-combined | ours from a cold source (512 MiB), write-combined; (cold against the library); plan in us\n",
           threads);
    for (const Case& k : cases) {
        XG_RESOURCE_DESC d = make_desc(k.s, k.f, k.mode);
        XGTextureAddressComputer* c = computer(d);
        uint64_t f0 = ticks();
        Plan* plan = plan_make(&d, nullptr, 0);
        const double plan_us = seconds_since(f0) * 1e6;
        if (!c || !plan) {
            printf("  %-26s: no plan\n", k.name);
            continue;
        }
        std::vector<uint8_t> tiled(plan->size + 64);
        fill_random(tiled.data(), plan->size, 7);
        uint64_t bytes = 0;
        for (uint32_t m = 0; m < plan->mips; m++) bytes += (uint64_t)plan->mip[m].w * plan->mip[m].h * plan->mip[m].d * plan->bpe;
        uint8_t* cached = (uint8_t*)VirtualAlloc(nullptr, bytes * 2 + (1 << 20), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        uint8_t* wc = (uint8_t*)VirtualAlloc(nullptr, bytes * 2 + (1 << 20), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_WRITECOMBINE);
        memset(cached, 0, bytes * 2);
        memset(wc, 0, bytes * 2);
        auto run = [&](int how, uint8_t* out) {
            const int reps = 5;
            double best = 1e9;
            for (int rep = 0; rep < reps; rep++) {
                const uint64_t from = ticks();
                uint8_t* at = out;
                for (uint32_t m = 0; m < plan->mips; m++) {
                    const Mip& q = plan->mip[m];
                    const uint32_t pitch = (q.w * plan->bpe + 255) & ~255u;
                    const uint64_t sp = (uint64_t)pitch * q.h;
                    if (how == 0) {
                        c->CopyFromSubresource(at, 0, m, 0, tiled.data(), pitch, (UINT)sp);
                    } else if (how == 1 || q.h * q.d < 64) {
                        copy_rows(*plan, m, 0, tiled.data(), at, pitch, sp, 0, q.h * q.d);
                    } else {
                        pool.plan = plan;
                        pool.tiled = tiled.data();
                        pool.out = at;
                        pool.mip = m;
                        pool.pitch = pitch;
                        pool.slice_pitch = sp;
                        pool.rows = q.h * q.d;
                        pool.chunk = 32;
                        pool.run();
                    }
                    at += (sp * q.d + 511) & ~511ull;
                }
                const double s = seconds_since(from);
                best = s < best ? s : best;
                if (how == 0 && s > 0.5) {
                    break;
                }
            }
            return bytes / 1048576.0 / best;
        };
        const double lib = run(0, cached), ours = run(1, cached), ours_wc = run(1, wc), ours_mt = threads > 1 ? run(2, wc) : 0;
        // Cold: the title's texels are not in the cache (this CPU has 96 MiB of L3): 512 MiB of copies, each once.
        const size_t copies = (size_t)((512ull << 20) / plan->size) + 1, stride = ((size_t)plan->size + 4095) & ~(size_t)4095;
        uint8_t* many = (uint8_t*)VirtualAlloc(nullptr, copies * stride, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        double cold = 0;
        if (many) {
            for (size_t i = 0; i < copies; i++) memcpy(many + i * stride, tiled.data(), (size_t)plan->size);
            const uint64_t from = ticks();
            for (size_t i = 0; i < copies; i++) {
                uint8_t* at = wc;
                for (uint32_t m = 0; m < plan->mips; m++) {
                    const Mip& q = plan->mip[m];
                    const uint32_t pitch = (q.w * plan->bpe + 255) & ~255u;
                    const uint64_t sp = (uint64_t)pitch * q.h;
                    copy_rows(*plan, m, 0, many + i * stride, at, pitch, sp, 0, q.h * q.d);
                    at += (sp * q.d + 511) & ~511ull;
                }
            }
            cold = bytes * copies / 1048576.0 / seconds_since(from);
            VirtualFree(many, 0, MEM_RELEASE);
        }
        printf("  %-26s %5.1f MiB: %6.0f | %6.0f | %6.0f | %6.0f | %6.0f  (%4.0fx)  plan %3.0f us, runs of %u elements\n",
               k.name, bytes / 1048576.0, lib, ours, ours_wc, ours_mt, cold, cold / lib, plan_us, plan->mip[0].run);
        VirtualFree(cached, 0, MEM_RELEASE);
        VirtualFree(wc, 0, MEM_RELEASE);
        plan_free(plan);
        c->Release();
    }
}

int main(int argc, char** argv) {
    const char* what = argc > 1 ? argv[1] : "prove";
    unsigned threads = 4;
    bool verbose = false;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--threads") && i + 1 < argc) threads = (unsigned)atoi(argv[++i]);
        if (!strcmp(argv[i], "--verbose")) verbose = true;
        if (!strcmp(argv[i], "--hw") && i + 1 < argc) {
            typedef void(__cdecl * SetHw)(XG_HARDWARE_VERSION);
            SetHw set = (SetHw)GetProcAddress(LoadLibraryW(L"xg_xs.dll"), "XGSetHardwareVersion");
            const char* v = argv[++i];
            if (set) set(!strcmp(v, "lockhart") ? XG_HARDWARE_VERSION_XBOX_SCARLETT_LOCKHART : XG_HARDWARE_VERSION_XBOX_SCARLETT_ANACONDA);
            printf("hardware version: %s\n", v);
        }
    }
    if (!xg_create()) {
        printf("xg_xs.dll is not beside the test (run\\ after xlaunch has put it there)\n");
        return 2;
    }
    if (!strcmp(what, "bench")) {
        bench(threads);
        return 0;
    }
    g_quick = !strcmp(what, "quick");
    return prove(verbose);
}
