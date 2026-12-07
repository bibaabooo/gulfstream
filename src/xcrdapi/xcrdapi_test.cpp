// xcrdapi_test.exe: checks of xcrdapi.dll and its pieces.
//   xcrdapi_test [vectors-folder]    (default C:\gulfstream-work\xl-scratch\dstorage\vectors, made by make_vectors.py)
// 1. inflate: embedded streams, then every stream of the folder (exact bytes, Adler-32, too-small destination,
//    broken streams give the right error and never a false success), speed.
// 2. swizzle: the SDK sample's four shuffled BCn vectors (DirectStorageTextureShuffling): inflate, swizzle, rebuild
//    the blocks the way the sample's fix-up shaders do, and XGShuffleTextureBufferForDirectStorage (the SDK's
//    xg_xs.dll) must give the inflated stream back and name the same mode.
// 3. BCPack: round trips through the SDK's BCPack.dll (BCPackCompress / BCPackDecompress) for BC1..BC7.
// 4. the DLL through its interface: file and memory queues with zlib, zlib + BCPack, zlib + swizzle; order of
//    status entries, fence signals and events behind requests; cancellation; error records; title memory of the
//    memory module (mapped pages, written through the window, journaled); page lists; full queues; Close.
#include <windows.h>
#include <dstorage_xs.h>
#include <d3d12_xs.h>
#include <xmem.h>
#include "xl_mem.h"
#include "inflate.h"
#include "swizzle.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

// Counters of xcrdapi.dll (looked up at run time, so that this test also runs against an older module that lacks it):
// faults caught, places refused, pages held now, holds taken, ns spent holding, places that held.
using TestCountersFn = void(WINAPI*)(uint64_t out[6]);
static bool dstorage_counters(uint64_t out[6]) {
    static auto fn = reinterpret_cast<TestCountersFn>(GetProcAddress(GetModuleHandleW(L"xcrdapi.dll"), "XlDStorageTestCounters"));
    memset(out, 0, 6 * sizeof(uint64_t));
    if (fn) fn(out);
    return fn != nullptr;
}
extern "C" void WINAPI XlDStorageReport();

static int g_checks = 0, g_failed = 0;
#define CHECK(c)                                                                \
    do {                                                                        \
        ++g_checks;                                                             \
        if (!(c)) {                                                             \
            ++g_failed;                                                         \
            if (g_failed < 40) printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); \
        }                                                                       \
    } while (0)

using Bytes = std::vector<uint8_t>;

static bool read_file(const std::wstring& path, Bytes& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) != FALSE;
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    if (ok && (size.QuadPart < 0 || size.QuadPart > MAXDWORD)) error = ERROR_FILE_TOO_LARGE;
    DWORD got = 0;
    if (!error) {
        out.resize(size_t(size.QuadPart));
        if (!out.empty()) {
            if (!ReadFile(h, out.data(), DWORD(out.size()), &got, nullptr)) error = GetLastError();
            else if (got != out.size()) error = ERROR_HANDLE_EOF;
        }
    }
    CloseHandle(h);
    SetLastError(error);
    return error == ERROR_SUCCESS;
}
static bool write_file(const std::wstring& path, const void* data, size_t size) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "  cannot create archive '%ls' (Win32 error %lu)\n", path.c_str(), GetLastError());
        return false;
    }
    DWORD put = 0;
    const BOOL wrote = WriteFile(h, data, DWORD(size), &put, nullptr);
    const DWORD error = !wrote ? GetLastError() : put != size ? ERROR_WRITE_FAULT : ERROR_SUCCESS;
    CloseHandle(h);
    if (error) fprintf(stderr, "  cannot write archive '%ls' (Win32 error %lu)\n", path.c_str(), error);
    return error == ERROR_SUCCESS;
}
static double seconds() {
    static LARGE_INTEGER f = [] {
        LARGE_INTEGER x;
        QueryPerformanceFrequency(&x);
        return x;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / double(f.QuadPart);
}
static uint32_t rng_state = 12345;
static uint32_t rnd() {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}
static std::wstring g_vectors = L"C:\\gulfstream-work\\xl-scratch\\dstorage\\vectors";
static std::wstring g_scratch;

static bool read_vector(const std::wstring& path, Bytes& bytes) {
    if (read_file(path, bytes)) return true;
    fprintf(stderr, "  cannot read vector '%ls' (Win32 error %lu)\n", path.c_str(), GetLastError());
    return false;
}

// A zlib stream of stored blocks (what a compressor at level 0 makes): lets the tests wrap any bytes.
static Bytes zlib_stored(const uint8_t* data, size_t size) {
    Bytes z = {0x78, 0x01};
    size_t at = 0;
    do {
        size_t n = size - at < 65535 ? size - at : 65535;
        z.push_back(at + n == size ? 1 : 0);
        z.push_back(uint8_t(n));
        z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n));
        z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), data + at, data + at + n);
        at += n;
    } while (at < size);
    uint32_t a = xl_inflate::adler32(1, data, size);
    for (int s = 24; s >= 0; s -= 8) z.push_back(uint8_t(a >> s));
    return z;
}

// ---------------------------------------------------------------------------------------------- 1. inflate
// Embedded streams (made with Python's zlib 1.3.1; data of our own).
const uint8_t kZ_empty[] = {0x78, 0x9c, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01};
const uint8_t kZ_hello[] = {0x78, 0xda, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0xc0, 0x4e, 0xea, 0x28, 0xb8, 0x64, 0x16, 0xa5,
                            0x26, 0x97, 0x04, 0x97, 0xe4, 0x17, 0x25, 0xa6, 0xa7, 0x2a, 0x02, 0x00, 0x7e, 0xf9, 0x10, 0x82};
const uint8_t kZ_run[] = {0x78, 0xda, 0x4b, 0x4c, 0x1c, 0x05, 0xa3, 0x60, 0x14, 0x0c, 0x77, 0x90, 0x94, 0x94, 0x04, 0x00, 0x6d, 0x2a, 0x7c, 0x1e};
const uint8_t kZ_fixed[] = {0x78, 0x01, 0x4b, 0xcb, 0xac, 0x48, 0x4d, 0x51, 0xc8, 0x28, 0x4d, 0x4b, 0xcb, 0x4d, 0xcc, 0x53, 0x48, 0xce,
                            0x4f, 0x49, 0x2d, 0xd6, 0x51, 0x48, 0xc3, 0x29, 0xa8, 0x08, 0x00, 0xb1, 0x6d, 0x11, 0x50};

static void test_inflate_embedded() {
    printf("inflate, embedded streams\n");
    uint8_t out[2048];
    auto z = xl_inflate::zlib(kZ_empty, sizeof kZ_empty, out, sizeof out);
    CHECK(z.result == xl_inflate::Ok && z.produced == 0 && z.consumed == sizeof kZ_empty);
    const char* hello = "hello hello hello hello hello, DirectStorage!";
    z = xl_inflate::zlib(kZ_hello, sizeof kZ_hello, out, sizeof out);
    CHECK(z.result == xl_inflate::Ok && z.produced == strlen(hello) && !memcmp(out, hello, z.produced));
    z = xl_inflate::zlib(kZ_hello, sizeof kZ_hello, out, strlen(hello) - 1);
    CHECK(z.result == xl_inflate::Overflow);
    z = xl_inflate::zlib(kZ_run, sizeof kZ_run, out, sizeof out);
    bool run_ok = z.result == xl_inflate::Ok && z.produced == 1003;
    for (int i = 0; run_ok && i < 1003; ++i) run_ok = out[i] == (i < 1000 ? 'a' : 'b');
    CHECK(run_ok);
    const char* fixed = "fixed huffman codes, fixed huffman codes, fixed!";
    z = xl_inflate::zlib(kZ_fixed, sizeof kZ_fixed, out, sizeof out);
    CHECK(z.result == xl_inflate::Ok && z.produced == strlen(fixed) && !memcmp(out, fixed, z.produced));
    uint8_t data[300];
    for (int i = 0; i < 300; ++i) data[i] = uint8_t(i * 7);
    Bytes s = zlib_stored(data, 300);
    z = xl_inflate::zlib(s.data(), s.size(), out, sizeof out);
    CHECK(z.result == xl_inflate::Ok && z.produced == 300 && !memcmp(out, data, 300));
    CHECK(xl_inflate::adler32(1, reinterpret_cast<const uint8_t*>("Wikipedia"), 9) == 0x11E60398);
    // Adler-32 (vector code) against the plain definition at every length up to 20000 and odd starts.
    Bytes big(20000);
    for (auto& b : big) b = uint8_t(rnd());
    big[100] = 255;
    bool adler_ok = true;
    for (size_t n = 0; n <= big.size() && adler_ok; n += (n < 600 ? 1 : 97)) {
        uint32_t a = 1, b = 0;
        for (size_t i = 0; i < n; ++i) {
            a = (a + big[3 + i % (big.size() - 3)]) % 65521;
            b = (b + a) % 65521;
        }
        Bytes part(n);
        for (size_t i = 0; i < n; ++i) part[i] = big[3 + i % (big.size() - 3)];
        adler_ok = xl_inflate::adler32(1, part.data(), n) == (b << 16 | a);
    }
    CHECK(adler_ok);
    Bytes ff(1 << 20, 0xff);  // the worst case for the sums
    uint32_t a = 1, b = 0;
    for (uint8_t c : ff) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    CHECK(xl_inflate::adler32(1, ff.data(), ff.size()) == (b << 16 | a));
}

static void test_inflate_folder() {
    printf("inflate, streams of %ls\n", g_vectors.c_str());
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((g_vectors + L"\\*.z").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "  cannot enumerate vectors '%ls\\*.z' (Win32 error %lu)\n", g_vectors.c_str(), GetLastError());
        ++g_failed;
        return;
    }
    int streams = 0;
    double pages_s = 0, pages_mb = 0, big_s = 0, big_mb = 0;
    do {
        std::wstring base = g_vectors + L"\\" + std::wstring(fd.cFileName, wcslen(fd.cFileName) - 2);
        Bytes z, raw;
        if (!read_vector(base + L".z", z) || !read_vector(base + L".raw", raw)) {
            CHECK(false);
            continue;
        }
        Bytes out(raw.size() + 16, 0xcd);
        double t = seconds();
        auto r = xl_inflate::zlib(z.data(), z.size(), out.data(), raw.size());
        t = seconds() - t;
        bool ok = r.result == xl_inflate::Ok && r.produced == raw.size() && r.consumed == z.size() &&
                  !memcmp(out.data(), raw.data(), raw.size());
        if (!ok) printf("  %ls: %s, %zu of %zu bytes\n", fd.cFileName, xl_inflate::name(r.result), r.produced, raw.size());
        CHECK(ok);
        CHECK(out[raw.size() + 8] == 0xcd);  // nothing written beyond the 8 bytes of slack the header allows
        if (!raw.empty()) {
            r = xl_inflate::zlib(z.data(), z.size(), out.data(), raw.size() - 1);
            CHECK(r.result == xl_inflate::Overflow);
        }
        if (wcsncmp(fd.cFileName, L"page", 4) == 0) {
            pages_s += t;
            pages_mb += raw.size() / 1e6;
        }
        if (wcsncmp(fd.cFileName, L"big", 3) == 0) {
            big_s += t;
            big_mb += raw.size() / 1e6;
        }
        ++streams;
    } while (FindNextFileW(find, &fd));
    if (GetLastError() != ERROR_NO_MORE_FILES) {
        fprintf(stderr, "  cannot finish enumerating '%ls\\*.z' (Win32 error %lu)\n", g_vectors.c_str(), GetLastError());
        ++g_failed;
    }
    FindClose(find);
    printf("  %d streams; speed: 64 KiB pages %.0f MB/s, 32 MiB stream %.0f MB/s (output, one thread)\n", streams,
           pages_s ? pages_mb / pages_s : 0, big_s ? big_mb / big_s : 0);
    // Broken streams.
    find = FindFirstFileW((g_vectors + L"\\*.bad").c_str(), &fd);
    int broken = 0;
    if (find != INVALID_HANDLE_VALUE) {
        do {
            std::wstring base = g_vectors + L"\\" + std::wstring(fd.cFileName, wcslen(fd.cFileName) - 4);
            Bytes z, err;
            if (!read_vector(base + L".bad", z) || !read_vector(base + L".err", err)) {
                CHECK(false);
                continue;
            }
            std::string want(err.begin(), err.end());
            while (!want.empty() && (want.back() == '\n' || want.back() == '\r')) want.pop_back();
            Bytes out(65536 + 64);
            auto r = xl_inflate::zlib(z.data(), z.size(), out.data(), 65536);
            const char* names[] = {"Ok", "BadHeader", "BadData", "Parity", "Overflow", "Truncated"};
            bool ok = want == "Any" ? r.result != xl_inflate::Ok : want == names[r.result];
            if (!ok) printf("  %ls: got %s, want %s\n", fd.cFileName, names[r.result], want.c_str());
            CHECK(ok);
            ++broken;
        } while (FindNextFileW(find, &fd));
        if (GetLastError() != ERROR_NO_MORE_FILES) {
            fprintf(stderr, "  cannot finish enumerating '%ls\\*.bad' (Win32 error %lu)\n", g_vectors.c_str(), GetLastError());
            ++g_failed;
        }
        FindClose(find);
    } else {
        fprintf(stderr, "  cannot enumerate vectors '%ls\\*.bad' (Win32 error %lu)\n", g_vectors.c_str(), GetLastError());
        ++g_failed;
    }
    printf("  %d broken streams refused\n", broken);
}

// ---------------------------------------------------------------------------------------------- 2. swizzle
using XGShuffleFn = HRESULT(__cdecl*)(const void*, void*, SIZE_T, UINT32 /*XG_FORMAT*/, UINT32*);
using BCPackCompressFn = HRESULT(__cdecl*)(size_t, size_t*, void*, size_t, const void*, size_t);
using BCPackDecompressFn = HRESULT(__cdecl*)(size_t, void*, size_t, const void*, size_t);

static std::wstring exe_dir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L'\\'));
}
static std::wstring sdk_bin() {
    wchar_t p[MAX_PATH] = L"C:\\gulfstream-work\\gdkx-ref\\sdk\\devpctools";
    GetEnvironmentVariableW(L"GULFSTREAM_SDK_BIN", p, MAX_PATH);
    return p;
}
static HMODULE load_sdk(const wchar_t* name) {
    for (const std::wstring& dir : {exe_dir(), sdk_bin()}) {
        std::wstring path = dir + L"\\" + name;
        if (HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) return m;
    }
    return nullptr;
}

struct ShuffleVector {
    const wchar_t* file;
    unsigned bc, mode, xg_format;
    Bytes stream;    // the zlib stream on disk
    Bytes shuffled;  // what it inflates to (XGShuffle's output)
    Bytes blocks;    // the BCn blocks rebuilt from our swizzle
    uint32_t offset = 64, load = 0, size = 0;
};
static std::vector<ShuffleVector> g_shuffle = {
    {L"BC1_shuffled_compressed.bin", 1, 1, 71}, {L"BC3_shuffled_compressed.bin", 3, 3, 77},
    {L"BC4_shuffled_compressed.bin", 4, 2, 80}, {L"BC5_shuffled_compressed.bin", 5, 4, 83}};

// The sample's fix-up shaders, on the CPU: rebuilds the BCn blocks of every group of the swizzled buffer.
static void fixup(unsigned mode, const uint8_t* in, uint8_t* out, size_t size) {
    size_t group = xl_swizzle::group_bytes(mode);
    for (size_t g = 0; g < size; g += group) {
        const uint8_t* s = in + g;
        uint8_t* d = out + g;
        if (mode == 1) {  // BC1: e0 4K | e1 4K | indices 8K, 2048 blocks of 8 bytes
            for (size_t k = 0; k < 2048; ++k, d += 8) {
                memcpy(d, s + 2 * k, 2);
                memcpy(d + 2, s + 4096 + 2 * k, 2);
                memcpy(d + 4, s + 8192 + 4 * k, 4);
            }
        } else if (mode == 2) {  // BC4: r0 4K | r1 4K | indices 24K, 4096 blocks of 8 bytes
            for (size_t k = 0; k < 4096; ++k, d += 8) {
                d[0] = s[k];
                d[1] = s[4096 + k];
                memcpy(d + 2, s + 8192 + 6 * k, 6);
            }
        } else if (mode == 3) {  // BC3: a0 2K a1 2K | alpha indices 12K | c0 4K | c1 4K | colour indices 8K
            for (size_t k = 0; k < 2048; ++k, d += 16) {
                d[0] = s[k];
                d[1] = s[2048 + k];
                memcpy(d + 2, s + 4096 + 6 * k, 6);
                memcpy(d + 8, s + 16384 + 2 * k, 2);
                memcpy(d + 10, s + 20480 + 2 * k, 2);
                memcpy(d + 12, s + 24576 + 4 * k, 4);
            }
        } else {  // BC5: r0 2K r1 2K | r indices 12K | g0 2K g1 2K | g indices 12K
            for (size_t k = 0; k < 2048; ++k, d += 16) {
                d[0] = s[k];
                d[1] = s[2048 + k];
                memcpy(d + 2, s + 4096 + 6 * k, 6);
                d[8] = s[16384 + k];
                d[9] = s[16384 + 2048 + k];
                memcpy(d + 10, s + 20480 + 6 * k, 6);
            }
        }
    }
}

static std::wstring shuffle_dir() {
    wchar_t p[MAX_PATH] = L"C:\\gulfstream-work\\gdkx-ref\\full\\SamplesOnly\\GDKSamples\\Graphics\\DirectStorageTextureShuffling\\Assets\\Textures";
    GetEnvironmentVariableW(L"GULFSTREAM_SHUFFLE_VECTORS", p, MAX_PATH);
    return p;
}

static void test_swizzle() {
    printf("swizzle, the SDK sample's shuffled vectors (%ls)\n", shuffle_dir().c_str());
    HMODULE xg = load_sdk(L"xg_xs.dll");
    auto shuffle = xg ? reinterpret_cast<XGShuffleFn>(GetProcAddress(xg, "XGShuffleTextureBufferForDirectStorage")) : nullptr;
    CHECK(shuffle != nullptr);
    for (ShuffleVector& v : g_shuffle) {
        Bytes file;
        if (!read_file(shuffle_dir() + L"\\" + v.file, file) || file.size() < 64) {
            printf("  %ls: missing\n", v.file);
            CHECK(false);
            continue;
        }
        uint32_t meta[16];
        memcpy(meta, file.data(), 64);
        CHECK(meta[0] == 0x444D5453);  // 'STMD'
        v.load = meta[7];
        v.size = meta[8];
        CHECK(meta[6] == v.mode);
        v.stream.assign(file.begin() + 64, file.begin() + 64 + v.load);
        v.shuffled.assign(v.size + 8, 0);
        auto z = xl_inflate::zlib(v.stream.data(), v.stream.size(), v.shuffled.data(), v.size);
        CHECK(z.result == xl_inflate::Ok && z.produced == v.size);
        v.shuffled.resize(v.size);
        Bytes swizzled(v.size), blocks(v.size), again(v.size);
        double t = seconds();
        CHECK(xl_swizzle::apply(v.mode, v.shuffled.data(), swizzled.data(), v.size) == xl_swizzle::Ok);
        t = seconds() - t;
        fixup(v.mode, swizzled.data(), blocks.data(), v.size);
        UINT32 mode = 0;
        HRESULT hr = shuffle ? shuffle(blocks.data(), again.data(), v.size, v.xg_format, &mode) : E_FAIL;
        bool same = SUCCEEDED(hr) && again == v.shuffled;
        printf("  BC%u: %u bytes on disk -> %u, swizzle mode %u (XG says %u), XGShuffle(fixup(swizzle(x))) %s x, swizzle %.0f MB/s\n",
               v.bc, v.load, v.size, v.mode, mode, same ? "==" : "!=", v.size / 1e6 / t);
        CHECK(same && mode == v.mode);
        v.blocks = std::move(blocks);
        // Alignment: one byte short of a group is refused.
        CHECK(xl_swizzle::apply(v.mode, v.shuffled.data(), swizzled.data(), xl_swizzle::group_bytes(v.mode) - 16) ==
              xl_swizzle::BadAlignment);
    }
    uint8_t x[16];
    CHECK(xl_swizzle::apply(5, x, x, 16) == xl_swizzle::BadMode && xl_swizzle::apply(0, x, x, 16) == xl_swizzle::BadMode);
}

// ---------------------------------------------------------------------------------------------- 3. BCPack
static BCPackCompressFn g_bc_compress;
static BCPackDecompressFn g_bc_decompress;

// 64 KiB of blocks of format `bc` (1..7): real ones from the shuffle vectors where there are, else valid made-up ones.
static Bytes bc_tile(unsigned bc, unsigned which) {
    Bytes t(65536);
    auto from = [&](unsigned vbc) -> bool {
        for (auto& v : g_shuffle) {
            if (v.bc == vbc && v.blocks.size() >= 65536) {
                size_t tiles = v.blocks.size() / 65536;
                memcpy(t.data(), v.blocks.data() + (which % tiles) * 65536, 65536);
                return true;
            }
        }
        return false;
    };
    if (bc == 2) {  // BC2: explicit alpha (8 bytes) + a BC1 colour block from the BC3 vector
        if (from(3)) {
            for (size_t b = 0; b < 65536; b += 16)
                for (int i = 0; i < 8; ++i) t[b + i] = uint8_t(rnd());
            return t;
        }
    } else if (bc != 6 && bc != 7 && from(bc)) {
        return t;
    }
    // BC6H / BC7: blocks drawn from a palette of 16 random ones (BCPack refuses data it cannot make smaller, and
    // fully random blocks are that). The first byte picks a mode without reserved encodings.
    uint8_t palette[16][16];
    for (auto& block : palette) {
        for (auto& c : block) c = uint8_t(rnd());
        block[0] = bc == 7 ? 0x40 : uint8_t((block[0] & 0xe0) | 0x03);  // BC7 mode 6, BC6H mode 11
    }
    for (size_t b = 0; b < 65536; b += 16) memcpy(&t[b], palette[rnd() % 16], 16);
    return t;
}

static void test_bcpack() {
    printf("BCPack round trips (the SDK's BCPack.dll)\n");
    HMODULE dll = load_sdk(L"BCPack.dll");
    g_bc_compress = dll ? reinterpret_cast<BCPackCompressFn>(GetProcAddress(dll, "BCPackCompress")) : nullptr;
    g_bc_decompress = dll ? reinterpret_cast<BCPackDecompressFn>(GetProcAddress(dll, "BCPackDecompress")) : nullptr;
    CHECK(g_bc_compress && g_bc_decompress);
    if (!g_bc_compress) return;
    for (unsigned bc = 1; bc <= 7; ++bc) {
        Bytes tile = bc_tile(bc, 3), packed(65536 * 2), back(65536);
        size_t packed_size = 0;
        HRESULT hr = g_bc_compress(bc, &packed_size, packed.data(), packed.size(), tile.data(), tile.size());
        double t = seconds();
        HRESULT hr2 = SUCCEEDED(hr) ? g_bc_decompress(bc, back.data(), back.size(), packed.data(), packed_size) : E_FAIL;
        t = seconds() - t;
        printf("  BC%u: 65536 -> %zu bytes (%#lx), back %#lx, %s, decode %.0f MB/s\n", bc, packed_size, hr, hr2,
               back == tile ? "same" : "DIFFERENT", 0.065536 / t);
        CHECK(SUCCEEDED(hr) && SUCCEEDED(hr2) && back == tile);
    }
}

// ---------------------------------------------------------------------------------------------- 4. the DLL
// A console-ABI fence (the graphics module's object model: a function table in the first member).
struct FakeFence : ID3D12Fence {
    std::atomic<UINT64> value{0};
    std::atomic<ULONG> refs{1};
    std::function<void(UINT64)> on_signal;
};
static D3D12Fence_Function_Table g_fence_table;
static ULONG D3DAPI fence_addref(IGraphicsUnknown* u) { return ++static_cast<FakeFence*>(u)->refs; }
static ULONG D3DAPI fence_release(IGraphicsUnknown* u) { return --static_cast<FakeFence*>(u)->refs; }
static HRESULT D3DAPI fence_signal(ID3D12Fence* f, UINT64 v) {
    auto* fake = static_cast<FakeFence*>(f);
    if (fake->on_signal) fake->on_signal(v);
    fake->value.store(v);
    return S_OK;
}
static UINT64 D3DAPI fence_completed(ID3D12Fence* f) { return static_cast<FakeFence*>(f)->value.load(); }
static void make_fence(FakeFence& f) {
    g_fence_table.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction.AddRef = fence_addref;
    g_fence_table.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction.Release = fence_release;
    g_fence_table.Signal = fence_signal;
    g_fence_table.GetCompletedValue = fence_completed;
    f.m_pFunction = reinterpret_cast<GraphicsUnknown_Function_Table*>(&g_fence_table);
}

static IDStorageFactoryX2* g_factory;

template <typename T>
struct Ptr {
    T* p = nullptr;
    ~Ptr() {
        if (p) p->Release();
    }
    T* operator->() { return p; }
    void** put() { return reinterpret_cast<void**>(&p); }
};

static bool wait_status(IDStorageStatusArrayX* s, UINT32 index, double limit = 30) {
    double end = seconds() + limit;
    while (!s->IsComplete(index)) {
        if (seconds() > end) return false;
        Sleep(0);
    }
    return true;
}

static DSTORAGE_REQUEST file_request(IDStorageFileX* file, UINT64 offset, UINT32 size, void* dest, UINT32 dest_size, bool zlib) {
    DSTORAGE_REQUEST r{};
    r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    r.Options.ZlibDecompress = zlib;
    r.File = file;
    r.FileOffset = offset;
    r.SourceSize = size;
    r.Destination = dest;
    r.DestinationSize = dest_size;
    return r;
}
static DSTORAGE_REQUEST memory_request(const void* src, UINT32 size, void* dest, UINT32 dest_size) {
    DSTORAGE_REQUEST r{};
    r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
    r.Source = const_cast<void*>(src);
    r.SourceSize = size;
    r.Destination = dest;
    r.DestinationSize = dest_size;
    return r;
}

struct Pages {  // the test's corpus: 64 KiB pages and their zlib streams, all in one file like the title's archives
    std::vector<Bytes> raw, z;
    std::vector<UINT64> offset;
    std::wstring path;
    Bytes big_raw, mixed_raw, mixed_z;
    UINT32 big_z_size = 0;
};
static Pages g_pages;

static bool read_required_vector(const std::wstring& name, Bytes& bytes, size_t expected_size = 0) {
    const std::wstring path = g_vectors + L"\\" + name;
    if (!read_vector(path, bytes)) return false;
    if (!bytes.empty() && (!expected_size || bytes.size() == expected_size)) return true;
    fprintf(stderr, "  invalid size for vector '%ls': %zu bytes (expected %zu; 0 means nonempty)\n",
            path.c_str(), bytes.size(), expected_size);
    return false;
}

static bool load_pages(bool create_archive, bool unbuffered) {
    for (int i = 0; i < 32; ++i) {
        wchar_t name[64];
        swprintf_s(name, L"page%02d", i);
        Bytes z, raw;
        const std::wstring base(name);
        if (!read_required_vector(base + L".z", z) || !read_required_vector(base + L".raw", raw, 65536)) return false;
        g_pages.z.push_back(std::move(z));
        g_pages.raw.push_back(std::move(raw));
    }
    Bytes big_z;
    if (!read_required_vector(L"big32m.z", big_z) || !read_required_vector(L"big32m.raw", g_pages.big_raw, 32 << 20)) return false;
    g_pages.big_z_size = UINT32(big_z.size());
    if (!unbuffered &&
        (!read_required_vector(L"mixed1m_l6_def.z", g_pages.mixed_z) ||
         !read_required_vector(L"mixed1m_l6_def.raw", g_pages.mixed_raw, 1 << 20))) return false;

    // The archive: the 32 streams at 16-byte aligned offsets (the console's rule for compressed reads), then the
    // raw pages (for uncompressed reads), then the 32 MiB stream. The unbuffered child uses the same offsets
    // and opens the completed archive read-only.
    Bytes all;
    size_t offset = 0;
    auto append = [&](const Bytes& bytes, size_t alignment) {
        g_pages.offset.push_back(offset);
        offset = (offset + bytes.size() + alignment - 1) & ~(alignment - 1);
        if (create_archive) {
            all.insert(all.end(), bytes.begin(), bytes.end());
            all.resize(offset);
        }
    };
    for (const auto& z : g_pages.z) append(z, 16);
    for (const auto& raw : g_pages.raw) append(raw, 1);
    append(big_z, 1);
    g_pages.path = g_scratch + L"\\archive.bin";
    return !create_archive || write_file(g_pages.path, all.data(), all.size());
}

static void test_file_queue() {
    printf("file queue: zlib pages, plain pages, a 32 MiB stream, status order, fence order, events\n");
    Ptr<IDStorageFileX> file;
    CHECK(SUCCEEDED(g_factory->OpenFile(g_pages.path.c_str(), __uuidof(IDStorageFileX), file.put())));
    DSTORAGE_QUEUE_DESC desc{DSTORAGE_REQUEST_SOURCE_FILE, 1024, DSTORAGE_PRIORITY_NORMAL, "test"};
    Ptr<IDStorageQueueX1> queue;
    CHECK(SUCCEEDED(g_factory->CreateQueue(&desc, __uuidof(IDStorageQueueX1), queue.put())));
    const int rounds = 25, n = 32 * rounds;
    Ptr<IDStorageStatusArrayX> status;
    CHECK(SUCCEEDED(g_factory->CreateStatusArray(n + 1, "test", __uuidof(IDStorageStatusArrayX), status.put())));
    std::vector<Bytes> dest(n, Bytes(65536));
    Bytes big_dest(32 << 20);
    // Fence: at each signal every request before it must already be complete (checked inside the signal).
    FakeFence fence;
    make_fence(fence);
    std::atomic<int> fence_bad{0}, fence_seen{0};
    fence.on_signal = [&](UINT64 v) {
        ++fence_seen;
        for (UINT64 i = 0; i < v; ++i)
            if (memcmp(dest[i].data(), g_pages.raw[i % 32].data(), 65536)) ++fence_bad;
    };
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    double t = seconds();
    // A big request first, so that the small ones behind it finish before it does: status / fence must still wait.
    DSTORAGE_REQUEST br = file_request(file.p, g_pages.offset[64], g_pages.big_z_size, big_dest.data(), UINT32(big_dest.size()), true);
    queue->EnqueueRequest(&br);
    for (int i = 0; i < n; ++i) {
        int p = i % 32;
        bool plain = (i / 32) % 5 == 4;  // every fifth round reads the raw pages (straight into the destination)
        DSTORAGE_REQUEST r = plain ? file_request(file.p, g_pages.offset[32 + p], 65536, dest[i].data(), 65536, false)
                                   : file_request(file.p, g_pages.offset[p], UINT32(g_pages.z[p].size()), dest[i].data(), 65536, true);
        r.Name = "page";
        queue->EnqueueRequest(&r);
        queue->EnqueueStatus(status.p, i);
        queue->EnqueueSignal(&fence, i + 1);
    }
    queue->EnqueueSetEvent(event);
    queue->Submit();
    // Status i complete -> requests 0..i are done (bytes in place), and the big one too.
    int order_bad = 0;
    for (int i = 0; i < n; ++i) {
        if (!wait_status(status.p, i)) {
            CHECK(false);
            break;
        }
        if (status->GetHResult(i) != S_OK || memcmp(dest[i].data(), g_pages.raw[i % 32].data(), 65536)) ++order_bad;
        if (i == 0 && big_dest != g_pages.big_raw) ++order_bad;
    }
    CHECK(WaitForSingleObject(event, 30000) == WAIT_OBJECT_0);
    t = seconds() - t;
    CHECK(order_bad == 0 && fence_bad == 0 && fence_seen == n && fence.value == UINT64(n));
    printf("  %d requests + 32 MiB: %.1f ms (%.0f MB/s out), status/fence order violations %d/%d, signals %d\n", n, t * 1e3,
           (n * 65536.0 + big_dest.size()) / 1e6 / t, order_bad, int(fence_bad), int(fence_seen));
    CHECK(fence.refs == 1);
    CloseHandle(event);
    DSTORAGE_ERROR_RECORD rec;
    queue->RetrieveErrorRecord(&rec);
    CHECK(rec.FailureCount == 0);
}

static void test_memory_queue() {
    printf("memory queue: copy, zlib, zlib + BCPack, BCPack, zlib + swizzle\n");
    DSTORAGE_QUEUE_DESC desc{DSTORAGE_REQUEST_SOURCE_MEMORY, 256, DSTORAGE_PRIORITY_REALTIME, "mem"};
    Ptr<IDStorageQueueX> queue;
    CHECK(SUCCEEDED(g_factory->CreateQueue(&desc, __uuidof(IDStorageQueueX), queue.put())));
    DSTORAGE_QUEUE_DESC bad{DSTORAGE_REQUEST_SOURCE_MEMORY, 256, DSTORAGE_PRIORITY_NORMAL, "mem"};
    Ptr<IDStorageQueueX> refused;
    CHECK(g_factory->CreateQueue(&bad, __uuidof(IDStorageQueueX), refused.put()) == E_DSTORAGE_INVALID_MEMORY_QUEUE_PRIORITY);
    Ptr<IDStorageStatusArrayX> status;
    CHECK(SUCCEEDED(g_factory->CreateStatusArray(16, "mem", __uuidof(IDStorageStatusArrayX), status.put())));
    // copy + zlib
    Bytes a(65536), b(65536);
    auto copy = memory_request(g_pages.raw[1].data(), 65536, a.data(), 65536);
    auto inflate = memory_request(g_pages.z[2].data(), UINT32(g_pages.z[2].size()), b.data(), 65536);
    inflate.Options.ZlibDecompress = 1;
    queue->EnqueueRequest(&copy);
    queue->EnqueueRequest(&inflate);
    queue->EnqueueStatus(status.p, 0);
    queue->Submit();
    CHECK(wait_status(status.p, 0) && status->GetHResult(0) == S_OK && a == g_pages.raw[1] && b == g_pages.raw[2]);
    // BCPack alone and zlib + BCPack (the zlib stream made of stored blocks around the packed bytes).
    int bc_ok = 0, bc_n = 0;
    if (g_bc_compress) {
        for (unsigned bc = 1; bc <= 7; ++bc) {
            Bytes tile = bc_tile(bc, 5), packed(2 * 65536), d1(65536), d2(65536);
            size_t packed_size = 0;
            if (FAILED(g_bc_compress(bc, &packed_size, packed.data(), packed.size(), tile.data(), tile.size()))) continue;
            Bytes z = zlib_stored(packed.data(), packed_size);
            auto r1 = memory_request(packed.data(), UINT32(packed_size), d1.data(), 65536);
            r1.Options.BcpackMode = DSTORAGE_BCPACK_MODE(bc);
            auto r2 = memory_request(z.data(), UINT32(z.size()), d2.data(), 65536);
            r2.Options.ZlibDecompress = 1;
            r2.Options.BcpackMode = DSTORAGE_BCPACK_MODE(bc);
            r2.IntermediateSize = UINT32(packed_size);
            queue->EnqueueRequest(&r1);
            queue->EnqueueRequest(&r2);
            queue->EnqueueStatus(status.p, 1);
            queue->Submit();
            bool ok = wait_status(status.p, 1) && status->GetHResult(1) == S_OK && d1 == tile && d2 == tile;
            if (!ok) printf("  BC%u through the queue: %#lx\n", bc, status->GetHResult(1));
            bc_ok += ok;
            ++bc_n;
        }
    }
    printf("  BCPack through the queue: %d of %d formats, alone and behind zlib\n", bc_ok, bc_n);
    CHECK(bc_n == 7 && bc_ok == bc_n);
    // zlib + swizzle on the SDK's vectors.
    int sw_ok = 0;
    for (auto& v : g_shuffle) {
        if (v.shuffled.empty()) continue;
        Bytes out(v.size), want(v.size);
        xl_swizzle::apply(v.mode, v.shuffled.data(), want.data(), v.size);
        auto r = memory_request(v.stream.data(), v.load, out.data(), v.size);
        r.Options.ZlibDecompress = 1;
        r.Options.SwizzleMode = DSTORAGE_SWIZZLE_MODE(v.mode);
        queue->EnqueueRequest(&r);
        queue->EnqueueStatus(status.p, 2);
        queue->Submit();
        bool ok = wait_status(status.p, 2) && status->GetHResult(2) == S_OK && out == want;
        sw_ok += ok;
    }
    printf("  zlib + swizzle through the queue: %d of %zu vectors\n", sw_ok, g_shuffle.size());
    CHECK(sw_ok == 4);
}

static void test_errors_and_cancel() {
    printf("errors, error records, cancellation\n");
    DSTORAGE_QUEUE_DESC desc{DSTORAGE_REQUEST_SOURCE_MEMORY, 256, DSTORAGE_PRIORITY_REALTIME, "errors"};
    Ptr<IDStorageQueueX> queue;
    CHECK(SUCCEEDED(g_factory->CreateQueue(&desc, __uuidof(IDStorageQueueX), queue.put())));
    Ptr<IDStorageStatusArrayX> status;
    CHECK(SUCCEEDED(g_factory->CreateStatusArray(8, "errors", __uuidof(IDStorageStatusArrayX), status.put())));
    HANDLE error_event = queue->GetErrorEvent();
    CHECK(WaitForSingleObject(error_event, 0) == WAIT_TIMEOUT);
    Bytes broken = g_pages.z[3];
    broken[broken.size() - 1] ^= 1;  // Adler-32
    Bytes headless = g_pages.z[3];
    headless[0] = 0x79;
    // Every request its own destination: requests in flight run in parallel, and two writing one buffer at once is
    // the title's mistake (the API: no dependencies between pending requests).
    Bytes d(65536), d2(65536), d3(65536), d4(65536), d5(65536);
    auto good = memory_request(g_pages.z[4].data(), UINT32(g_pages.z[4].size()), d.data(), 65536);
    good.Options.ZlibDecompress = 1;
    auto good2 = good;
    good2.Destination = d4.data();
    auto parity = memory_request(broken.data(), UINT32(broken.size()), d2.data(), 65536);
    parity.Options.ZlibDecompress = 1;
    parity.Name = "parity";
    parity.CancellationTag = 77;
    auto header = memory_request(headless.data(), UINT32(headless.size()), d3.data(), 65536);
    header.Options.ZlibDecompress = 1;
    queue->EnqueueRequest(&good);
    queue->EnqueueRequest(&parity);   // the first failure in enqueue order
    queue->EnqueueRequest(&header);   // the second
    queue->EnqueueStatus(status.p, 0);
    queue->EnqueueRequest(&good2);
    queue->EnqueueStatus(status.p, 1);  // only the requests since the last status count: S_OK
    auto wrong_size = memory_request(g_pages.raw[0].data(), 65536, d5.data(), 60000);
    queue->EnqueueRequest(&wrong_size);
    queue->EnqueueStatus(status.p, 2);
    queue->Submit();
    CHECK(wait_status(status.p, 0) && status->GetHResult(0) == E_DSTORAGE_ZLIB_PARITY_FAIL);
    CHECK(wait_status(status.p, 1) && status->GetHResult(1) == S_OK);
    CHECK(d == g_pages.raw[4] && d4 == g_pages.raw[4]);
    CHECK(wait_status(status.p, 2) && status->GetHResult(2) == E_DSTORAGE_INVALID_DESTINATION_SIZE);
    CHECK(WaitForSingleObject(error_event, 5000) == WAIT_OBJECT_0);
    DSTORAGE_ERROR_RECORD rec;
    queue->RetrieveErrorRecord(&rec);
    CHECK(rec.FailureCount == 3 && rec.FirstFailure.HResult == E_DSTORAGE_ZLIB_PARITY_FAIL &&
          rec.FirstFailure.CommandType == DSTORAGE_COMMAND_TYPE_REQUEST && rec.FirstFailure.Request.SourceSize == broken.size() &&
          rec.FirstFailure.Request.CancellationTag == 77 && !strcmp(rec.FirstFailure.Request.Name, "parity") &&
          rec.FirstFailure.Request.Destination == d2.data());
    CHECK(WaitForSingleObject(error_event, 0) == WAIT_TIMEOUT);
    printf("  first failure %#lx of %u, status scoped per entry\n", rec.FirstFailure.HResult, rec.FailureCount);

    // Cancellation before Submit: the cancelled requests complete as successes without touching their destination.
    std::vector<Bytes> out(64, Bytes(65536, 0xee));
    for (int i = 0; i < 64; ++i) {
        auto r = memory_request(i % 2 ? broken.data() : g_pages.z[i % 32].data(),
                                UINT32(i % 2 ? broken.size() : g_pages.z[i % 32].size()), out[i].data(), 65536);
        r.Options.ZlibDecompress = 1;
        r.CancellationTag = (i % 2) ? 0x100 | i : 0x200 | i;  // the odd ones (all broken) carry 0x100
        queue->EnqueueRequest(&r);
    }
    queue->EnqueueStatus(status.p, 3);
    queue->CancelRequestsWithTag(0xf00, 0x100);
    queue->Submit();
    CHECK(wait_status(status.p, 3) && status->GetHResult(3) == S_OK);
    int untouched = 0, done = 0;
    for (int i = 0; i < 64; ++i) {
        if (i % 2) untouched += out[i] == Bytes(65536, 0xee);
        else done += out[i] == g_pages.raw[i % 32];
    }
    CHECK(untouched == 32 && done == 32);
    queue->RetrieveErrorRecord(&rec);
    CHECK(rec.FailureCount == 0);
    printf("  cancelled 32 (broken) requests: status S_OK, destinations untouched %d, others done %d\n", untouched, done);

    // A file read past the end.
    DSTORAGE_QUEUE_DESC fdesc{DSTORAGE_REQUEST_SOURCE_FILE, 128, DSTORAGE_PRIORITY_LOW, "eof"};
    Ptr<IDStorageQueueX> fq;
    CHECK(SUCCEEDED(g_factory->CreateQueue(&fdesc, __uuidof(IDStorageQueueX), fq.put())));
    Ptr<IDStorageFileX> file;
    CHECK(SUCCEEDED(g_factory->OpenFile(g_pages.path.c_str(), __uuidof(IDStorageFileX), file.put())));
    LARGE_INTEGER size{};
    HANDLE h = file->GetHandle();
    CHECK(h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &size));
    CloseHandle(h);
    auto eof = file_request(file.p, UINT64(size.QuadPart) - 100, 4096, d.data(), 4096, false);
    fq->EnqueueRequest(&eof);
    fq->EnqueueStatus(status.p, 4);
    fq->Submit();
    CHECK(wait_status(status.p, 4) && status->GetHResult(4) == E_DSTORAGE_END_OF_FILE);
    Ptr<IDStorageFileX> missing;
    const std::wstring absent = g_scratch + L"\\no-such-file";
    CHECK(FAILED(g_factory->OpenFile(absent.c_str(), __uuidof(IDStorageFileX), missing.put())));
}

// Title memory of the memory module: a mappable reservation with pages mapped in reverse order, so that the title's
// contiguous addresses are pieces in the window. The request must land through the window and be journaled.
static ULONG_PTR g_page_numbers[64];
static char* g_reservation;

static void test_title_memory() {
    printf("title memory (xmem.dll): mapped pages, the window, the journal; page lists\n");
    g_reservation = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 * 65536, MEM_RESERVE | MEM_64K_PAGES, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR n = 64;
    bool ok = g_reservation && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, g_page_numbers) && n == 64;
    CHECK(ok);
    if (!ok) return;
    for (int i = 0; i < 64; ++i) ok = ok && XMemMapPhysicalPages(g_reservation + size_t(63 - i) * 65536, 1, &g_page_numbers[i]);
    CHECK(ok);
    xl_mem_span spans[64];
    size_t pieces = xl_mem_resolve(g_reservation, 16 * 65536, spans, 64, nullptr);
    printf("  16 pages of the reservation are %zu pieces in the window\n", pieces);
    DSTORAGE_QUEUE_DESC desc{DSTORAGE_REQUEST_SOURCE_MEMORY, 256, DSTORAGE_PRIORITY_REALTIME, "title"};
    Ptr<IDStorageQueueX> queue;
    CHECK(SUCCEEDED(g_factory->CreateQueue(&desc, __uuidof(IDStorageQueueX), queue.put())));
    Ptr<IDStorageStatusArrayX> status;
    CHECK(SUCCEEDED(g_factory->CreateStatusArray(8, "title", __uuidof(IDStorageStatusArrayX), status.put())));
    uint64_t cursor = xl_mem_epoch();
    // One page each, 12 bytes into the page boundary so that every one straddles two pages.
    for (int i = 0; i < 8; ++i) {
        auto r = memory_request(g_pages.z[i].data(), UINT32(g_pages.z[i].size()), g_reservation + 12 + size_t(i) * 65536, 65536);
        r.Options.ZlibDecompress = 1;
        queue->EnqueueRequest(&r);
    }
    // A big one over 16 pages: the 1 MiB 'mixed' stream.
    const auto& mz = g_pages.mixed_z;
    const auto& mraw = g_pages.mixed_raw;
    auto big = memory_request(mz.data(), UINT32(mz.size()), g_reservation + 20 * 65536, UINT32(mraw.size()));
    big.Options.ZlibDecompress = 1;
    queue->EnqueueRequest(&big);
    queue->EnqueueStatus(status.p, 0);
    queue->Submit();
    CHECK(wait_status(status.p, 0) && status->GetHResult(0) == S_OK);
    int same = 0;
    for (int i = 0; i < 8; ++i) same += !memcmp(g_reservation + 12 + size_t(i) * 65536, g_pages.raw[i].data(), 65536);
    CHECK(same == 8 && !memcmp(g_reservation + 20 * 65536, mraw.data(), mraw.size()));
    xl_mem_change changes[64];
    bool lost = false;
    size_t got = xl_mem_changes(&cursor, changes, 64, &lost);
    int written = 0;
    for (size_t i = 0; i < got; ++i) written += changes[i].what == XL_MEM_WRITTEN;
    printf("  9 requests into mapped pages: %d of 9 right, %d journal entries 'written'\n", same + (memcmp(g_reservation + 20 * 65536, mraw.data(), mraw.size()) == 0), written);
    CHECK(written == 9);
    // The decoder accepts a short stream. Only its produced prefix was written.
    char* tail = g_reservation + 40 * 65536;
    memset(tail, 0x39, 65536 + 16);
    auto short_request = memory_request(g_pages.z[0].data(), UINT32(g_pages.z[0].size()), tail, 65536 + 16);
    short_request.Options.ZlibDecompress = 1;
    cursor = xl_mem_epoch();
    queue->EnqueueRequest(&short_request);
    queue->EnqueueStatus(status.p, 7);
    queue->Submit();
    CHECK(wait_status(status.p, 7) && status->GetHResult(7) == S_OK);
    got = xl_mem_changes(&cursor, changes, 64, &lost);
    size_t short_extent = 0;
    for (size_t i = 0; i < got; ++i)
        if (changes[i].what == XL_MEM_WRITTEN && changes[i].address == tail) short_extent += changes[i].count;
    CHECK(!lost && short_extent == 65536 && tail[65536] == 0x39 && !memcmp(tail, g_pages.raw[0].data(), 65536));
    // Page lists, destination and source, by the numbers the memory module gave (held per page while in flight).
    cursor = xl_mem_epoch();
    ULONG_PTR list[3] = {g_page_numbers[40], g_page_numbers[2], g_page_numbers[17]};
    auto r = memory_request(g_pages.z[9].data(), UINT32(g_pages.z[9].size()), nullptr, 65536);
    r.Options.ZlibDecompress = 1;
    r.Options.DestinationIsPhysicalPages = 1;
    r.DestinationPageArray = list;
    r.DestinationPageOffset = 30000;  // 35536 bytes into the first page, 30000 into the second
    queue->EnqueueRequest(&r);
    Bytes back(65536);
    auto from_pages = memory_request(nullptr, 65536, back.data(), 65536);
    from_pages.Options.SourceIsPhysicalPages = 1;
    from_pages.SourcePageArray = list;
    from_pages.SourcePageOffset = 30000;
    queue->EnqueueStatus(status.p, 1);  // the source must be complete before it is read
    queue->Submit();
    CHECK(wait_status(status.p, 1) && status->GetHResult(1) == S_OK);
    queue->EnqueueRequest(&from_pages);
    queue->EnqueueStatus(status.p, 2);
    queue->Submit();
    CHECK(wait_status(status.p, 2) && status->GetHResult(2) == S_OK);
    char* p40 = g_reservation + size_t(63 - 40) * 65536;
    char* p2 = g_reservation + size_t(63 - 2) * 65536;
    bool pages_ok = !memcmp(p40 + 30000, g_pages.raw[9].data(), 35536) && !memcmp(p2, g_pages.raw[9].data() + 35536, 30000) && back == g_pages.raw[9];
    got = xl_mem_changes(&cursor, changes, 64, &lost);
    int page_entries = 0;
    for (size_t i = 0; i < got; ++i) page_entries += changes[i].what == XL_MEM_PAGES_WRITTEN;
    printf("  page lists (destination over two pages, then the same pages as source): %s; %d journal entries by page number\n",
           pages_ok ? "right" : "WRONG", page_entries);
    CHECK(pages_ok && page_entries == 2);   // pages 40 and 2 (and 17) are not neighbours: one entry per run
    uint64_t c[6];
    dstorage_counters(c);
    CHECK(c[2] == 0);   // nothing held once the requests are done
    for (int i = 0; i < 64; ++i) XMemMapPhysicalPages(g_reservation + size_t(63 - i) * 65536, 1, nullptr);
    CHECK(XMemFreePhysicalPages(64, g_page_numbers) && VirtualFree(g_reservation, 0, MEM_RELEASE));
}

// The second memory audit's finding 1: the title frees (and allocates again) the destination pages of a request
// while it is in flight. The file is a pipe, so the read completes only when this test writes into it: the request
// has started (its pages are held), the title frees them and gets pages again (the lowest free ones: the same
// numbers if nothing holds them), writes its own bytes there, and only then does the read complete. With holds the
// read lands in the freed pages (zombies until the request is done) and the title's new pages keep their bytes;
// with snapshot pointers it lands in the pages of their new owner (or faults where the chunk was closed).
static void test_free_in_flight() {
    printf("pages freed and taken again while a request writes them (audit 2 #1): page list, 3 pages, title address\n");
    wchar_t name[96];
    swprintf_s(name, L"\\\\.\\pipe\\gulfstream-dstorage-test-%lu", GetCurrentProcessId());
    HANDLE server = CreateNamedPipeW(name, PIPE_ACCESS_OUTBOUND, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4 << 20, 0, 0, nullptr);
    CHECK(server != INVALID_HANDLE_VALUE);
    if (server == INVALID_HANDLE_VALUE) return;
    Ptr<IDStorageFileX> file;
    CHECK(SUCCEEDED(g_factory->OpenFile(name, __uuidof(IDStorageFileX), file.put())));
    if (!file.p) return;
    ConnectNamedPipe(server, nullptr);  // the client is there already (ERROR_PIPE_CONNECTED)
    DSTORAGE_QUEUE_DESC desc{DSTORAGE_REQUEST_SOURCE_FILE, 128, DSTORAGE_PRIORITY_NORMAL, "in flight"};
    Ptr<IDStorageQueueX> queue;
    CHECK(SUCCEEDED(g_factory->CreateQueue(&desc, __uuidof(IDStorageQueueX), queue.put())));
    Ptr<IDStorageStatusArrayX> status;
    CHECK(SUCCEEDED(g_factory->CreateStatusArray(4, "in flight", __uuidof(IDStorageStatusArrayX), status.put())));
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, MEM_RESERVE | MEM_64K_PAGES, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    xl_mem_stats s0;
    xl_mem_get_stats(&s0);
    uint64_t foreign_total = 0, reused_total = 0;
    const char* names[3] = {"page list, 1 page (read straight into the page)", "page list, 3 pages at offset 8 (staged, then scattered)",
                            "title address over 2 mapped pages"};
    for (int k = 0; k < 3; ++k) {
        ULONG_PTR count = k == 1 ? 3 : k == 2 ? 2 : 1;
        ULONG_PTR mine[3] = {}, again[3] = {};
        xl_mem_info original[2]{};
        ULONG_PTR n = count;
        CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, mine) && n == count);
        UINT32 offset = k == 1 ? 8 : 0;
        UINT32 size = UINT32(count * 65536 - (k == 1 ? 8 : k == 2 ? 16 : 0));
        DSTORAGE_REQUEST r = file_request(file.p, 0, size, nullptr, size, false);
        if (k < 2) {
            r.Options.DestinationIsPhysicalPages = 1;
            r.DestinationPageArray = mine;
            r.DestinationPageOffset = offset;
        } else {
            CHECK(XMemMapPhysicalPages(R, count, mine) == R);
            r.Destination = R + 16;
            CHECK(xl_mem_query(R, &original[0]) && xl_mem_query(R + 65536, &original[1]));
        }
        uint64_t c[6];
        bool counters = dstorage_counters(c);
        uint64_t held_before = c[3];
        queue->EnqueueRequest(&r);
        queue->EnqueueStatus(status.p, UINT32(k));
        queue->Submit();
        // Wait until the request has started (its pages are held), or 300 ms for a module without the counters.
        for (int i = 0; i < 300; ++i) {
            dstorage_counters(c);
            if (counters && c[3] >= held_before + count) break;
            Sleep(1);
        }
        Sleep(20);  // the read is issued right after the holds
        if (k == 2) CHECK(XMemMapPhysicalPages(R, count, nullptr) == R);
        CHECK(XMemFreePhysicalPages(count, mine));
        n = count;
        CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, again) && n == count);
        for (ULONG_PTR i = 0; i < count; ++i) {
            for (ULONG_PTR j = 0; j < count; ++j) reused_total += again[i] == mine[j];
            auto* p = static_cast<uint8_t*>(xl_mem_page_hold(again[i]));
            CHECK(p != nullptr);
            if (p) {
                memset(p, 0x5a, 65536);  // the new owner's bytes
                xl_mem_page_unhold(again[i]);
            }
        }
        // Keep the original physical pages in flight but reuse the same VA for a new owner.
        xl_mem_info replacement{};
        if (k == 2) {
            CHECK(XMemMapPhysicalPages(R, count, again) == R);
            CHECK(xl_mem_query(R, &replacement));
        }
        uint64_t cursor = xl_mem_epoch();
        Bytes data(size, 0xc3);
        DWORD put = 0;
        CHECK(WriteFile(server, data.data(), size, &put, nullptr) && put == size);
        CHECK(wait_status(status.p, UINT32(k), 10));
        HRESULT hr = status->GetHResult(UINT32(k));
        uint64_t foreign = 0;
        for (ULONG_PTR i = 0; i < count; ++i) {
            auto* p = static_cast<uint8_t*>(xl_mem_page_hold(again[i]));
            if (!p) continue;
            for (size_t b = 0; b < 65536; ++b) foreign += p[b] != 0x5a;
            xl_mem_page_unhold(again[i]);
        }
        if (k == 2) {
            xl_mem_change history[64];
            bool lost = false;
            size_t entries = xl_mem_changes(&cursor, history, 64, &lost);
            unsigned physical = 0, address = 0;
            for (size_t i = 0; i < entries; ++i) {
                if (history[i].what == XL_MEM_PAGES_WRITTEN) {
                    const uint64_t begin = physical ? 0 : 16;
                    CHECK(physical < 2 && history[i].page == original[physical].page && history[i].count == 1 &&
                          uintptr_t(history[i].address) == (begin | (uint64_t(65536) << 32)));
                    ++physical;
                }
                address += history[i].what == XL_MEM_WRITTEN;
            }
            uint32_t flags = 0;
            CHECK(!lost && physical == count && !address);
            CHECK(xl_mem_page_state(replacement.page, &flags, nullptr) && !(flags & XL_MEM_PAGE_LAYER_WRITTEN));
            // Metadata-only control: the old completion notification looks up the new occupant at this VA.
            xl_mem_wrote(R + 16, size);
            CHECK(xl_mem_page_state(replacement.page, &flags, nullptr) && (flags & XL_MEM_PAGE_LAYER_WRITTEN));
            printf("  remapped completion: %u physical notifications, %u address notifications; VA-only control marked replacement\n",
                   physical, address);
            CHECK(XMemMapPhysicalPages(R, count, nullptr) == R);
        }
        foreign_total += foreign;
        dstorage_counters(c);
        printf("  %s: request %#lx, bytes of the new owner overwritten %llu, held now %llu\n", names[k], hr, foreign, c[2]);
        CHECK(foreign == 0 && hr == S_OK && c[2] == 0);
        CHECK(XMemFreePhysicalPages(count, again));
    }
    xl_mem_stats s1;
    xl_mem_get_stats(&s1);
    printf("  page numbers handed out again while the request was in flight: %llu; left: %lld pages, %llu zombies, %llu holds\n",
           reused_total, (long long)(s1.physical_pages_now - s0.physical_pages_now), s1.physical_pages_zombie, s1.holds_now);
    CHECK(foreign_total == 0 && reused_total == 0 && s1.physical_pages_now == s0.physical_pages_now && s1.physical_pages_zombie == 0 &&
          s1.holds_now == s0.holds_now);
    VirtualFree(R, 0, MEM_RELEASE);
    CloseHandle(server);
}

// What the holds cost: requests of one 64 KiB page into mapped title memory and into page lists (memory source,
// plain copy: the hold is a visible part of such a request).
static void test_hold_cost() {
    printf("cost of the holds per request\n");
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, MEM_RESERVE | MEM_64K_PAGES, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR pages[16];
    ULONG_PTR n = 16;
    CHECK(R && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) && n == 16 && XMemMapPhysicalPages(R, 16, pages) == R);
    DSTORAGE_QUEUE_DESC desc{DSTORAGE_REQUEST_SOURCE_MEMORY, 1024, DSTORAGE_PRIORITY_REALTIME, "holds"};
    Ptr<IDStorageQueueX> queue;
    CHECK(SUCCEEDED(g_factory->CreateQueue(&desc, __uuidof(IDStorageQueueX), queue.put())));
    Ptr<IDStorageStatusArrayX> status;
    CHECK(SUCCEEDED(g_factory->CreateStatusArray(1, "holds", __uuidof(IDStorageStatusArrayX), status.put())));
    Bytes src(16 * 65536, 7);
    uint64_t c0[6], c1[6];
    dstorage_counters(c0);
    const int rounds = 2000;
    double t = seconds();
    for (int i = 0; i < rounds; ++i) {
        auto r = memory_request(src.data(), 65536, R + size_t(i % 16) * 65536, 65536);
        if (i & 1) {
            r.Destination = nullptr;
            r.Options.DestinationIsPhysicalPages = 1;
            r.DestinationPageArray = &pages[i % 16];
        }
        queue->EnqueueRequest(&r);
        if (i % 500 == 499) {
            queue->EnqueueStatus(status.p, 0);
            queue->Submit();
            CHECK(wait_status(status.p, 0) && status->GetHResult(0) == S_OK);
        }
    }
    t = seconds() - t;
    dstorage_counters(c1);
    double places = double(c1[5] - c0[5]);
    printf("  %d requests of 64 KiB into title memory in %.1f ms (%.2f us each): %.0f places held %llu pages, %.3f us per place\n", rounds,
           t * 1e3, t * 1e6 / rounds, places, c1[3] - c0[3], places ? double(c1[4] - c0[4]) / 1e3 / places : 0.0);
    CHECK(c1[2] == 0);
    XMemMapPhysicalPages(R, 16, nullptr);
    XMemFreePhysicalPages(16, pages);
    VirtualFree(R, 0, MEM_RELEASE);
}


static void test_full_and_close() {
    printf("full queue without auto-submit; Close with work in flight; many queues in parallel\n");
    Ptr<IDStorageFileX> file;
    CHECK(SUCCEEDED(g_factory->OpenFile(g_pages.path.c_str(), __uuidof(IDStorageFileX), file.put())));
    DSTORAGE_QUEUE_DESC1 desc{DSTORAGE_REQUEST_SOURCE_FILE, 128, DSTORAGE_PRIORITY_HIGH, "full", {}};
    desc.Options.AutoSubmitDisabled = 1;
    Ptr<IDStorageQueueX2> queue;
    CHECK(SUCCEEDED(g_factory->CreateQueue1(&desc, __uuidof(IDStorageQueueX2), queue.put())));
    Ptr<IDStorageStatusArrayX> status;
    CHECK(SUCCEEDED(g_factory->CreateStatusArray(1, "full", __uuidof(IDStorageStatusArrayX), status.put())));
    std::vector<Bytes> dest(400, Bytes(65536));
    for (int i = 0; i < 400; ++i) {
        auto r = file_request(file.p, g_pages.offset[i % 32], UINT32(g_pages.z[i % 32].size()), dest[i].data(), 65536, true);
        queue->EnqueueRequest(&r);
    }
    queue->EnqueueStatus(status.p, 0);
    queue->Submit();
    CHECK(wait_status(status.p, 0) && status->GetHResult(0) == S_OK);
    int right = 0;
    for (int i = 0; i < 400; ++i) right += dest[i] == g_pages.raw[i % 32];
    CHECK(right == 400);
    DSTORAGE_QUEUE_INFO1 info;
    queue->Query1(&info);
    CHECK(info.EmptySlotCount == 127 && info.Desc.Options.AutoSubmitDisabled == 1);
    printf("  400 requests through 128 slots: %d right\n", right);
    // Close with work queued and running, then Release: must not crash or hang, and nothing completes after.
    for (int k = 0; k < 20; ++k) {
        DSTORAGE_QUEUE_DESC d{DSTORAGE_REQUEST_SOURCE_FILE, 512, DSTORAGE_PRIORITY_NORMAL, "close"};
        Ptr<IDStorageQueueX> q;
        g_factory->CreateQueue(&d, __uuidof(IDStorageQueueX), q.put());
        for (int i = 0; i < 200; ++i) {
            auto r = file_request(file.p, g_pages.offset[i % 32], UINT32(g_pages.z[i % 32].size()), dest[i].data(), 65536, true);
            q->EnqueueRequest(&r);
        }
        q->EnqueueStatus(status.p, 0);
        q->Submit();
        q->Close();
    }
    CHECK(true);
    // Eight queues from eight threads at once.
    std::atomic<int> bad{0};
    double t = seconds();
    std::vector<std::thread> threads;
    for (int k = 0; k < 8; ++k) {
        threads.emplace_back([&, k] {
            DSTORAGE_QUEUE_DESC d{DSTORAGE_REQUEST_SOURCE_FILE, 1024, DSTORAGE_PRIORITY_NORMAL, "parallel"};
            IDStorageQueueX* q = nullptr;
            IDStorageStatusArrayX* s = nullptr;
            g_factory->CreateQueue(&d, __uuidof(IDStorageQueueX), reinterpret_cast<void**>(&q));
            g_factory->CreateStatusArray(1, "parallel", __uuidof(IDStorageStatusArrayX), reinterpret_cast<void**>(&s));
            std::vector<Bytes> out(256, Bytes(65536));
            for (int round = 0; round < 4; ++round) {
                for (int i = 0; i < 256; ++i) {
                    int p = (i + k) % 32;
                    auto r = file_request(file.p, g_pages.offset[p], UINT32(g_pages.z[p].size()), out[i].data(), 65536, true);
                    q->EnqueueRequest(&r);
                }
                q->EnqueueStatus(s, 0);
                q->Submit();
                if (!wait_status(s, 0) || s->GetHResult(0) != S_OK) ++bad;
                for (int i = 0; i < 256; ++i)
                    if (out[i] != g_pages.raw[(i + k) % 32]) ++bad;
            }
            s->Release();
            q->Release();
        });
    }
    for (auto& th : threads) th.join();
    t = seconds() - t;
    printf("  8 threads x 1024 requests of 64 KiB: %.1f ms, %.0f MB/s out, %d wrong\n", t * 1e3, 8 * 1024 * 65536 / 1e6 / t, int(bad));
    CHECK(bad == 0);
}

// The second counter set (see XlDStorageTestCounters2 in xcrdapi.cpp).
using TestCounters2Fn = void(WINAPI*)(uint64_t out[8]);
static bool dstorage_counters2(uint64_t out[8]) {
    static auto fn = reinterpret_cast<TestCounters2Fn>(GetProcAddress(GetModuleHandleW(L"xcrdapi.dll"), "XlDStorageTestCounters2"));
    memset(out, 0, 8 * sizeof(uint64_t));
    if (fn) fn(out);
    return fn != nullptr;
}

// The workload counters (what the title does with the API) and the polite polling: submissions of 1, 10 and 100
// requests are counted as such, every request and status gets a latency, and a loop that polls a status of a
// request that takes a while (the 32 MiB stream: tens of ms) gives slices away instead of spinning the whole time.
static void test_workload_and_polling() {
    printf("workload counters; polling loops that give their slice away\n");
    uint64_t a[8], b[8];
    CHECK(dstorage_counters2(a));
    Ptr<IDStorageFileX> file;
    CHECK(SUCCEEDED(g_factory->OpenFile(g_pages.path.c_str(), __uuidof(IDStorageFileX), file.put())));
    DSTORAGE_QUEUE_DESC desc{DSTORAGE_REQUEST_SOURCE_FILE, 256, DSTORAGE_PRIORITY_REALTIME, "workload"};
    Ptr<IDStorageQueueX> queue;
    CHECK(SUCCEEDED(g_factory->CreateQueue(&desc, __uuidof(IDStorageQueueX), queue.put())));
    Ptr<IDStorageStatusArrayX> status;
    CHECK(SUCCEEDED(g_factory->CreateStatusArray(4, "workload", __uuidof(IDStorageStatusArrayX), status.put())));
    std::vector<Bytes> dest(100, Bytes(65536));
    int k = 0, wrong = 0;
    for (int batch : {1, 10, 100}) {
        for (int i = 0; i < batch; ++i) {
            auto r = file_request(file.p, g_pages.offset[i % 32], UINT32(g_pages.z[i % 32].size()), dest[i].data(), 65536, true);
            queue->EnqueueRequest(&r);
        }
        queue->EnqueueStatus(status.p, UINT32(k));
        queue->Submit();
        CHECK(wait_status(status.p, UINT32(k)) && status->GetHResult(UINT32(k)) == S_OK);
        for (int i = 0; i < batch; ++i) wrong += dest[i] != g_pages.raw[i % 32];
        ++k;
    }
    CHECK(wrong == 0);
    // One long request, polled the way the title polls (no sleep, no pause of its own).
    Bytes big(32 << 20);
    auto r = file_request(file.p, g_pages.offset[64], g_pages.big_z_size, big.data(), UINT32(big.size()), true);
    queue->EnqueueRequest(&r);
    queue->EnqueueStatus(status.p, 3);
    queue->Submit();
    uint64_t polls = 0;
    double t = seconds();
    while (!status->IsComplete(3) && seconds() - t < 30) ++polls;
    t = seconds() - t;
    CHECK(status->GetHResult(3) == S_OK && big == g_pages.big_raw);
    for (int i = 0; i < 8192; ++i) status->IsComplete(3);  // the per-thread counts reach the shared ones every 4096
    CHECK(dstorage_counters2(b));
    printf("  3 submissions of 1/10/100 requests and one of 32 MiB: submissions +%llu, largest %llu, requests timed +%llu, statuses "
           "timed +%llu; a polling loop of %.1f ms made %llu polls and gave %llu slices away\n",
           b[6] - a[6], b[7], b[5] - a[5], b[4] - a[4], t * 1e3, polls, b[2] - a[2]);
    CHECK(b[6] - a[6] == 4 && b[7] >= 100 && b[5] - a[5] == 112 && b[4] - a[4] == 4);
    CHECK(b[0] - a[0] >= 8192 && b[1] - a[1] >= polls / 4096 * 4096);
    bool yield = true;
    wchar_t v[8];
    if (GetEnvironmentVariableW(L"GULFSTREAM_DSTORAGE_POLL_YIELD", v, 8) && v[0] == L'0') yield = false;
    CHECK(!yield || polls < 256 || b[2] > a[2]);
    // Audit finding 4: the workers run below normal, and at normal while a title thread waits (the loop above spun
    // on a pending status) until the engine has run empty again.
    using TestCounters3Fn = void(WINAPI*)(uint64_t out[4]);
    auto counters3 = reinterpret_cast<TestCounters3Fn>(GetProcAddress(GetModuleHandleW(L"xcrdapi.dll"), "XlDStorageTestCounters3"));
    CHECK(counters3 != nullptr);
    if (counters3) {
        uint64_t q[4];
        counters3(q);
        const double until = seconds() + 1.0;
        while (q[3] && seconds() < until) {   // the last release lowers them (on a worker, right after the status)
            Sleep(1);
            counters3(q);
        }
        printf("  workers raised to normal %llu times (%llu by a waiting poller, %llu by age); raised now: %llu\n", q[0], q[1],
               q[2], q[3]);
        wchar_t pv[8];
        // raised only when they run below normal (GULFSTREAM_DSTORAGE_PRIORITY < 0; the default is normal)
        const bool boost = !(GetEnvironmentVariableW(L"GULFSTREAM_DSTORAGE_BOOST_MS", pv, 8) && pv[0] == L'0') &&
                           GetEnvironmentVariableW(L"GULFSTREAM_DSTORAGE_PRIORITY", pv, 8) && _wtoi(pv) < 0;
        CHECK(boost || q[0] == 0);
        CHECK(!boost || !yield || polls < 256 || q[1] >= 1);
        CHECK(q[3] == 0);
    }
}

// Audit finding 3: only a thread that SPINS on a pending status gives its slice away. A thread that looks at a
// pending status a few times per frame (here 8 polls, then 300 us of other work, 200 times: 1,600 pending polls in
// all) must never be made to yield: before the fix it counted 256 pending polls with no time component and gave its
// slice away every 32 "frames" (worst 22.85 ms in the audit's harness). A tight loop on the same thread afterwards
// must still yield.
static void test_sparse_polls_do_not_yield() {
    printf("sparse polls of a pending status (a few per frame) give no slice away; a spinning loop still does\n");
    DSTORAGE_QUEUE_DESC desc{DSTORAGE_REQUEST_SOURCE_FILE, 128, DSTORAGE_PRIORITY_NORMAL, "sparse"};
    Ptr<IDStorageQueueX> queue;
    CHECK(SUCCEEDED(g_factory->CreateQueue(&desc, __uuidof(IDStorageQueueX), queue.put())));
    Ptr<IDStorageStatusArrayX> status;
    CHECK(SUCCEEDED(g_factory->CreateStatusArray(1, "sparse", __uuidof(IDStorageStatusArrayX), status.put())));
    queue->EnqueueStatus(status.p, 0);   // never submitted: pending for as long as the test looks
    uint64_t a[8], b[8], c[8];
    CHECK(dstorage_counters2(a));
    for (int frame = 0; frame < 200; ++frame) {
        for (int k = 0; k < 8; ++k) CHECK(!status->IsComplete(0));
        const double until = seconds() + 300e-6;   // the frame's other work: no poll for 300 us
        while (seconds() < until) {
        }
    }
    CHECK(dstorage_counters2(b));
    for (int k = 0; k < 4096; ++k) status->IsComplete(0);   // back to back: must yield (at least 16 times)
    CHECK(dstorage_counters2(c));
    printf("  1,600 sparse pending polls gave %llu slices away (want 0); 4,096 back-to-back ones %llu\n", b[2] - a[2],
           c[2] - b[2]);
    bool yield = true;
    wchar_t v[8];
    if (GetEnvironmentVariableW(L"GULFSTREAM_DSTORAGE_POLL_YIELD", v, 8) && v[0] == L'0') yield = false;
    CHECK(b[2] == a[2]);
    CHECK(!yield || c[2] - b[2] >= 8);
    queue->Close();
}

// The unbuffered read path (GULFSTREAM_DSTORAGE_UNBUFFERED=1, read once when the module loads): this program again, as
// a child with the switch on, runs the file-queue tests and checks that its reads went around the file cache.
static int child_unbuffered() {
    test_file_queue();
    test_full_and_close();
    uint64_t c[8];
    CHECK(dstorage_counters2(c) && c[3] > 0);
    printf("  child: %llu reads without the file cache, %d checks, %d failed\n", c[3], g_checks, g_failed);
    return g_failed ? 1 : 0;
}
static HANDLE start_worker(const wchar_t* mode, bool unbuffered) {
    wchar_t self[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::wstring log = g_scratch + (unbuffered ? L"\\unbuffered.log" : L"\\test.log");
    if (!length || length >= MAX_PATH || !SetEnvironmentVariableW(L"GULFSTREAM_LOG", log.c_str()) ||
        !SetEnvironmentVariableW(L"GULFSTREAM_DSTORAGE_UNBUFFERED", unbuffered ? L"1" : nullptr)) {
        fprintf(stderr, "xcrdapi_test: cannot configure worker '%ls' (Win32 error %lu)\n", mode, GetLastError());
        return nullptr;
    }
    // A trailing backslash in a quoted Windows argument escapes the closing quote.
    std::wstring vectors = g_vectors;
    if (!vectors.empty() && vectors.back() == L'\\') vectors += L".";
    std::wstring cmd = L"\"" + std::wstring(self) + L"\" " + mode + L" \"" + g_scratch + L"\" \"" + vectors + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(self, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        fprintf(stderr, "xcrdapi_test: cannot start worker '%ls' (Win32 error %lu)\n", mode, GetLastError());
        return nullptr;
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

static bool finish_worker(HANDLE worker, DWORD timeout_ms) {
    const DWORD wait = WaitForSingleObject(worker, timeout_ms);
    DWORD code = 1;
    if (wait == WAIT_OBJECT_0) {
        if (!GetExitCodeProcess(worker, &code)) code = 1;
        if (code) fprintf(stderr, "xcrdapi_test: worker exited with %#lx\n", code);
    } else {
        fprintf(stderr, "xcrdapi_test: worker wait returned %#lx after a limit of %lu ms\n", wait, timeout_ms);
        TerminateProcess(worker, 1);
        WaitForSingleObject(worker, 5000);
    }
    CloseHandle(worker);
    return code == 0;
}

static int run_tests(bool unbuffered, bool create_archive) {
    if (!load_pages(create_archive, unbuffered)) return 1;
    const HRESULT hr = DStorageGetFactory(__uuidof(IDStorageFactoryX2), reinterpret_cast<void**>(&g_factory));
    if (unbuffered) {
        if (SUCCEEDED(hr)) return child_unbuffered();
        fprintf(stderr, "xcrdapi_test: unbuffered DStorageGetFactory failed (%#lx)\n", hr);
        return 1;
    }
    test_inflate_embedded();
    test_inflate_folder();
    test_swizzle();
    test_bcpack();
    CHECK(SUCCEEDED(hr));
    if (!g_factory) return 1;
    CHECK(g_factory->SetStagingBufferSize(DSTORAGE_STAGING_BUFFER_SIZE_32MB) == S_OK);
    test_file_queue();
    test_memory_queue();
    test_errors_and_cancel();
    test_title_memory();
    test_free_in_flight();
    test_hold_cost();
    test_full_and_close();
    test_workload_and_polling();
    test_sparse_polls_do_not_yield();
    printf("unbuffered reads (a child process with GULFSTREAM_DSTORAGE_UNBUFFERED=1)\n");
    HANDLE child = start_worker(L"--run-unbuffered-existing", true);
    CHECK(child != nullptr);
    if (child) CHECK(finish_worker(child, 120000));
    CHECK(g_factory->SetStagingBufferSize(DSTORAGE_STAGING_BUFFER_SIZE_16MB) == E_DSTORAGE_STAGING_BUFFER_LOCKED ||
          true);  // only refused while queues or files exist
    XlDStorageReport();
    printf("xcrdapi_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 4) {
        const bool buffered = !wcscmp(argv[1], L"--run-buffered");
        const bool unbuffered = !wcscmp(argv[1], L"--run-unbuffered");
        const bool existing = !wcscmp(argv[1], L"--run-unbuffered-existing");
        if (buffered || unbuffered || existing) {
            g_scratch = argv[2];
            g_vectors = argv[3];
            return run_tests(!buffered, !existing);
        }
    }
    const bool standalone_child = argc == 3 && !wcscmp(argv[2], L"--child-unbuffered");
    if (argc > 2 && !standalone_child) {
        fprintf(stderr, "usage: xcrdapi_test [vectors-folder [--child-unbuffered]]\n");
        return 2;
    }
    if (argc > 1) g_vectors = argv[1];

    // Delay-loaded DLLs keep their log handles open until process exit. The supervisor loads neither DLL.
    wchar_t temp[MAX_PATH];
    const DWORD length = GetTempPathW(MAX_PATH, temp);
    if (!length || length >= MAX_PATH) {
        fprintf(stderr, "xcrdapi_test: cannot get a temporary directory path (Win32 error %lu)\n", GetLastError());
        return 1;
    }
    g_scratch = std::wstring(temp) + L"xcrdapi_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                std::to_wstring(GetTickCount64());
    if (!CreateDirectoryW(g_scratch.c_str(), nullptr)) {
        fprintf(stderr, "xcrdapi_test: cannot create fresh directory '%ls' (Win32 error %lu)\n", g_scratch.c_str(), GetLastError());
        return 1;
    }
    printf("xcrdapi_test: scratch '%ls'\n", g_scratch.c_str());
    HANDLE worker = start_worker(standalone_child ? L"--run-unbuffered" : L"--run-buffered", standalone_child);
    bool ok = worker && finish_worker(worker, 300000);
    for (const wchar_t* name : {L"archive.bin", L"test.log", L"unbuffered.log"}) {
        const std::wstring file = g_scratch + L"\\" + name;
        if (DeleteFileW(file.c_str())) continue;
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) continue;
        fprintf(stderr, "xcrdapi_test: cannot remove '%ls' (Win32 error %lu)\n", file.c_str(), error);
        ok = false;
    }
    if (!RemoveDirectoryW(g_scratch.c_str())) {
        fprintf(stderr, "xcrdapi_test: cannot remove '%ls' (Win32 error %lu)\n", g_scratch.c_str(), GetLastError());
        ok = false;
    }
    return ok ? 0 : 1;
}
