// xmem_test: the harness of xmem.dll. It calls the module the way the title does (through the SDK's xmem.h and
// the host's VirtualFree) and the way the other modules do (xl_mem.h).
//   xmem_test test            every call sequence, checked against what a console would show
//   xmem_test stress [sec]    mapper threads, readers of memory whose mapping is exchanged under them, aliases
//   xmem_test bench [sec]     the title's pattern: single-page maps from 3 threads while 4 threads read memory
//   xmem_test probe           the host's primitives on their own (what a view, a fault, a section cost)
//   xmem_test test rev | watch | watch_<name>   X4 (docs 15.6 B1-B3): the reverse map, the write watch, kernel writes
//   xmem_test race [sec]      X4: writers, an armer and a remapper on 256 watched pages (0 failures)
//   xmem_test test audit_x4   X4 audit repros (also in the plain run since the fixes; findings: xl-scratch, audit-x4)
#include <windows.h>
#include <psapi.h>
#include <intrin.h>
#pragma comment(lib, "onecore.lib")
#include <xmem.h>
#include "xl_mem.h"
#include "xl_ledger.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dxgi1_6.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#pragma comment(lib, "dxgi.lib")

static const size_t K64 = 65536, M2 = 2 << 20;
static int g_failed, g_checked;
#define CHECK(x) do { g_checked++; if (!(x)) { g_failed++; printf("  FAILED line %d: %s (last error %lu)\n", __LINE__, #x, GetLastError()); } } while (0)

static double now() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return double(c.QuadPart) / double(f.QuadPart);
}
static uint64_t rnd(uint64_t& s) {
    s ^= s << 13; s ^= s >> 7; s ^= s << 17;
    return s;
}
static xl_mem_stats stats() {
    xl_mem_stats s;
    xl_mem_get_stats(&s);
    return s;
}
struct Sys { double commit, nonpaged, priv, ws; };
static Sys sys() {
    PERFORMANCE_INFORMATION p{};
    p.cb = sizeof p;
    GetPerformanceInfo(&p, sizeof p);
    PROCESS_MEMORY_COUNTERS_EX c{};
    c.cb = sizeof c;
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&c), sizeof c);
    return {p.CommitTotal * 4096.0 / 1048576, p.KernelNonpaged * 4096.0 / 1048576, c.PrivateUsage / 1048576.0, c.WorkingSetSize / 1048576.0};
}
// Reads a byte; false if the read faults (nothing mapped there).
static bool readable(const void* p) {
    __try {
        volatile char c = *static_cast<const volatile char*>(p);
        (void)c;
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
static const DWORD kReserve64 = MEM_RESERVE | MEM_64K_PAGES;
static uint64_t& at64(void* p, size_t offset = 0) { return *reinterpret_cast<uint64_t*>(static_cast<char*>(p) + offset); }
static bool lazy_mode() {
    char v[8];
    return GetEnvironmentVariableA("GULFSTREAM_XMEM_LAZY", v, 8) && v[0] == '1';
}

// ---------------------------------------------------------------------------------------------------------------
static void test_pages() {
    printf("pages: allocate, map, map over mapped, unmap, scatter, several addresses, free while mapped\n");
    xl_mem_stats s0 = stats();
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    CHECK(R && uintptr_t(R) >= 0x100000000ull && uintptr_t(R) + (64 << 20) <= (1ull << 40));
    ULONG_PTR pages[64];
    ULONG_PTR n = 64;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) && n == 64);
    for (int i = 0; i < 64; i++) {
        CHECK(pages[i] && !(pages[i] & 15) && (pages[i] >> 4) < (1u << 21));
        for (int k = 0; k < i; k++) CHECK(pages[k] != pages[i]);
    }
    CHECK(stats().physical_pages_now == s0.physical_pages_now + 64);
    CHECK(stats().physical_chunks_now == s0.physical_chunks_now + 2);
    CHECK(XMemMapPhysicalPages(R, 16, pages) == R);
    for (int i = 0; i < 16; i++) {
        at64(R + i * K64) = 0x1000 + i;
        at64(R + i * K64, K64 - 8) = 0x2000 + i;
    }
    for (int i = 0; i < 16; i++) CHECK(at64(R + i * K64) == 0x1000 + i && at64(R + i * K64, K64 - 8) == 0x2000 + i);
    // what the other modules see
    xl_mem_info info{};
    CHECK(xl_mem_query(R + 3 * K64 + 8, &info) && info.state == XL_MEM_AT_PAGE && info.range_base == R && info.xmem_flags == 0x21);
    CHECK(info.here && info.here != R + 3 * K64 + 8 && info.page_offset == 8 && info.section && info.page_size == K64);
    CHECK(info.kind == (XL_MEM_CPU_READ | XL_MEM_CPU_WRITE | XL_MEM_MAPPABLE));
    at64(info.here) = 0xabcdef;   // the layer writes through its window: the title sees it
    CHECK(at64(R + 3 * K64, 8) == 0xabcdef);
    XMEM_BASIC_INFORMATION q{};
    CHECK(XMemVirtualQuery(GetCurrentProcess(), R + K64, &q) && q.State == (MEM_COMMIT | MEM_64K_PAGES) && q.RegionSize == 15 * K64 &&
          q.XMemFlags == 0x21 && q.AllocationBase == R && q.Protect == PAGE_READWRITE);
    CHECK(XMemVirtualQuery(GetCurrentProcess(), R + 16 * K64, &q) && q.State == (MEM_RESERVE | MEM_64K_PAGES) && q.RegionSize == (64 << 20) - 16 * K64);
    // map over mapped: the new pages show, the old ones keep what they held
    CHECK(XMemMapPhysicalPages(R + 32 * K64, 4, pages + 16) == R + 32 * K64);
    for (int i = 0; i < 4; i++) at64(R + (32 + i) * K64) = 0x3000 + i;
    CHECK(XMemMapPhysicalPages(R, 4, pages + 16) == R);
    for (int i = 0; i < 4; i++) CHECK(at64(R + i * K64) == 0x3000 + i);
    CHECK(XMemMapPhysicalPages(R + 40 * K64, 4, pages) == R + 40 * K64);
    for (int i = 0; i < 4; i++) CHECK(at64(R + (40 + i) * K64) == (i == 3 ? 0x1003 : 0x1000 + i) && at64(R + (40 + i) * K64, K64 - 8) == 0x2000 + i);
    CHECK(stats().replace_pages >= s0.replace_pages + 4);
    // mapping the same again costs nothing
    uint64_t host_before = stats().host_map + stats().host_unmap;
    CHECK(XMemMapPhysicalPages(R, 4, pages + 16) == R && stats().host_map + stats().host_unmap == host_before);
    // unmap: nothing is there
    CHECK(XMemMapPhysicalPages(R + 4 * K64, 4, nullptr) == R + 4 * K64);
    CHECK(!readable(R + 4 * K64) && !readable(R + 7 * K64 + 100) && readable(R + 8 * K64) && readable(R + 3 * K64));
    CHECK(xl_mem_query(R + 5 * K64, &info) && info.state == XL_MEM_AT_NOTHING && !info.here);
    // scatter: map, unmap and "nothing" entries mixed, in two 2 MiB windows
    PVOID where[5] = {R + 50 * K64, R + 4 * K64, R + 8 * K64, R + 5 * K64, R + 51 * K64};
    ULONG_PTR what[5] = {pages[20], pages[21], 0, pages[22], pages[23]};
    CHECK(XMemMapPhysicalPagesScatter(where, 5, what));
    at64(R + 50 * K64) = 50; at64(R + 4 * K64) = 4; at64(R + 5 * K64) = 5; at64(R + 51 * K64) = 51;
    CHECK(!readable(R + 8 * K64) && at64(R + 50 * K64) == 50 && at64(R + 5 * K64) == 5);
    CHECK(XMemMapPhysicalPagesScatter(where, 5, nullptr));
    for (PVOID w : where) CHECK(!readable(w));
    // the same page at several addresses
    PVOID three[3] = {R + 60 * K64, R + 100 * K64, R + 128 * K64};
    ULONG_PTR same[3] = {pages[30], pages[30], pages[30]};
    CHECK(XMemMapPhysicalPagesScatter(three, 3, same));
    at64(three[0], 4096) = 777;
    CHECK(at64(three[1], 4096) == 777 && at64(three[2], 4096) == 777);
    at64(three[2], 4096) = 778;
    CHECK(at64(three[0], 4096) == 778);
    CHECK(XMemMapPhysicalPages(three[1], 1, nullptr) && at64(three[0], 4096) == 778 && !readable(three[1]));
    // free while mapped: stays readable where it is shown, cannot be mapped anew, goes with its last mapping
    uint64_t pages_before = stats().physical_pages_now;
    CHECK(XMemFreePhysicalPages(1, &pages[30]));
    CHECK(stats().physical_pages_zombie == s0.physical_pages_zombie + 1 && stats().physical_pages_now == pages_before);
    CHECK(at64(three[0], 4096) == 778 && at64(three[2], 4096) == 778);
    CHECK(!XMemMapPhysicalPages(R + 61 * K64, 1, &pages[30]) && !readable(R + 61 * K64));
    CHECK(XMemMapPhysicalPages(three[0], 1, nullptr) && XMemMapPhysicalPages(three[2], 1, nullptr));
    CHECK(stats().physical_pages_zombie == s0.physical_pages_zombie && stats().physical_pages_now == pages_before - 1);
    // what cannot work says so
    ULONG_PTR bogus = 0x12340;
    CHECK(!XMemMapPhysicalPages(R + 62 * K64, 1, &bogus) && !XMemMapPhysicalPages(R + 100, 1, pages) &&
          !XMemMapPhysicalPages(reinterpret_cast<PVOID>(uintptr_t(0x7000)), 1, pages) && !XMemMapPhysicalPages(R + (64 << 20) - K64, 2, pages));
    CHECK(!XMemFreePhysicalPages(1, &pages[30]));   // twice
    // decommit of a mappable range is an unmap (the SDK's samples do it so)
    CHECK(readable(R + 40 * K64) && VirtualFree(R + 40 * K64, 2 * K64, MEM_DECOMMIT) && !readable(R + 40 * K64) && readable(R + 42 * K64));
    // releasing the reservation with views in it; then the pages can go, and with them the commit
    CHECK(stats().views_now > s0.views_now || lazy_mode());
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    MEMORY_BASIC_INFORMATION host;
    CHECK(VirtualQuery(R + K64, &host, sizeof host) && host.State == MEM_FREE && !xl_mem_query(R, &info));
    CHECK(stats().views_now == s0.views_now);
    pages[30] = pages[0];   // already freed above: free 63 distinct ones
    CHECK(XMemFreePhysicalPages(30, pages) && XMemFreePhysicalPages(33, pages + 31));
    CHECK(stats().physical_pages_now == s0.physical_pages_now && stats().physical_chunks_now == s0.physical_chunks_now);
}

static void test_clusters() {
    printf("2 MiB clusters and a reservation of 2 MiB pages\n");
    xl_mem_stats s0 = stats();
    ULONG_PTR pages[64];
    ULONG_PTR n = 48;
    CHECK(!XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS, &n, pages));   // not a multiple of 32
    n = 64;
    CHECK(XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS, &n, pages) && n == 64);
    for (int c = 0; c < 2; c++) {
        CHECK(((pages[c * 32] >> 4) % 32) == 0);
        for (int i = 1; i < 32; i++) CHECK(pages[c * 32 + i] == pages[c * 32] + 16 * i);
    }
    char* fine = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    char* coarse = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, MEM_RESERVE | MEM_2MB_PAGES, XMEM_CPU | XMEM_MAPPABLE, PAGE_READONLY));
    CHECK(fine && coarse && !(uintptr_t(coarse) & (M2 - 1)));
    CHECK(XMemMapPhysicalPages(fine, 64, pages) == fine);
    ULONG_PTR firsts[2] = {pages[0], pages[32]};
    CHECK(XMemMapPhysicalPages(coarse, 2, firsts) == coarse);
    memset(fine, 0x17, 4 << 20);
    for (size_t i = 0; i < (4u << 20); i += 4096) at64(fine, i) = i;
    CHECK(!memcmp(fine, coarse, 4 << 20));
    ULONG_PTR middle = pages[5];
    CHECK(!XMemMapPhysicalPages(coarse, 1, &middle));   // not the first page of a cluster
    XMEM_BASIC_INFORMATION q{};
    CHECK(XMemVirtualQuery(GetCurrentProcess(), coarse + M2, &q) && q.State == (MEM_COMMIT | MEM_2MB_PAGES) && q.Protect == PAGE_READONLY);
    CHECK(XMemMapPhysicalPages(coarse, 2, nullptr) && XMemMapPhysicalPages(fine, 64, nullptr));
    CHECK(!readable(coarse) && !readable(fine + 70000));
    CHECK(XMemFreePhysicalPages(64, pages) && VirtualFree(fine, 0, MEM_RELEASE) && VirtualFree(coarse, 0, MEM_RELEASE));
    CHECK(stats().physical_chunks_now == s0.physical_chunks_now && stats().views_now == s0.views_now);
}

static void test_alias() {
    printf("aliases (the GPU's page-mapping copies): table only\n");
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 16 << 20, kReserve64, XMEM_GRAPHICS | XMEM_MAPPABLE, PAGE_READWRITE | 0x22000));
    char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 256 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, M2, MEM_RESERVE | MEM_COMMIT | MEM_2MB_PAGES, XMEM_GRAPHICS | 0x180, PAGE_READWRITE | 0x22000));
    CHECK(R && G && P);
    ULONG_PTR pages[8];
    ULONG_PTR n = 8;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) && n == 8);
    ULONG_PTR shuffled[8] = {pages[3], pages[0], pages[7], pages[1], pages[2], pages[6], pages[5], pages[4]};
    CHECK(XMemMapPhysicalPages(R, 8, shuffled) == R);
    for (int i = 0; i < 8; i++) at64(R + i * K64, 16) = 0x5000 + i;
    xl_mem_stats before = stats();
    CHECK(xl_mem_alias(G + 5 * K64, R, 8));
    xl_mem_stats after = stats();
    CHECK(after.host_map == before.host_map && after.host_unmap == before.host_unmap && after.host_split == before.host_split &&
          after.views_now == before.views_now && after.alias_pages == before.alias_pages + 8);
    MEMORY_BASIC_INFORMATION host;
    CHECK(VirtualQuery(G + 5 * K64, &host, sizeof host) && host.State == MEM_RESERVE && !readable(G + 5 * K64));
    xl_mem_info a{}, b{};
    for (int i = 0; i < 8; i++) {
        CHECK(xl_mem_query(G + (5 + i) * K64 + 16, &a) && xl_mem_query(R + i * K64 + 16, &b));
        CHECK(a.state == XL_MEM_AT_ALIAS && b.state == XL_MEM_AT_PAGE && a.page == b.page && a.here == b.here && at64(a.here) == 0x5000 + i);
        CHECK(a.kind & XL_MEM_GRAPHICS);
    }
    xl_mem_span spans[16];
    size_t done = 0;
    size_t count = xl_mem_resolve(G + 4 * K64, 10 * K64, spans, 16, &done);
    CHECK(count >= 3 && done == 10 * K64 && !spans[0].here && spans[0].bytes == K64 && !spans[count - 1].here);
    size_t total = 0;
    for (size_t i = 0; i < count; i++) total += spans[i].bytes;
    CHECK(total == 10 * K64);
    // the title unmaps its own address: the GPU's mapping still shows the page
    CHECK(XMemMapPhysicalPages(R, 8, nullptr));
    CHECK(xl_mem_query(G + 5 * K64 + 16, &a) && a.state == XL_MEM_AT_ALIAS && at64(a.here) == 0x5000);
    // alias of private memory: the address is the memory
    at64(P, K64 + 24) = 0x6000;
    CHECK(xl_mem_alias(G + 100 * K64, P, 4));
    CHECK(xl_mem_query(G + 101 * K64 + 24, &a) && a.state == XL_MEM_AT_ALIAS && a.here == P + K64 + 24 && at64(a.here) == 0x6000 && a.page == ~0u);
    count = xl_mem_resolve(G + 100 * K64, 4 * K64, spans, 16, &done);
    CHECK(count == 1 && spans[0].here == P && spans[0].bytes == 4 * K64);
    // clearing, and pages freed under an alias
    CHECK(xl_mem_alias(G + 5 * K64, nullptr, 2) && xl_mem_query(G + 5 * K64, &a) && a.state == XL_MEM_AT_NOTHING && !a.here);
    CHECK(XMemFreePhysicalPages(8, pages));
    CHECK(xl_mem_query(G + 8 * K64, &a) && a.state == XL_MEM_AT_NOTHING && !a.here);
    CHECK(!xl_mem_alias(G + 100, R, 1) && !xl_mem_alias(reinterpret_cast<void*>(uintptr_t(0x10000)), R, 1));
    CHECK(VirtualFree(R, 0, MEM_RELEASE) && VirtualFree(G, 0, MEM_RELEASE) && VirtualFree(P, 0, MEM_RELEASE));
}

static void* g_provided;
static size_t g_provided_bytes;
static int g_provider_released;
static void* provide(void*, size_t bytes, uint64_t, uint32_t, uint32_t kind, uintptr_t lowest, uintptr_t highest) {
    if (!(kind & XL_MEM_WRITE_COMBINE)) return nullptr;   // only the "CPU writes, GPU reads" pools
    MEM_ADDRESS_REQUIREMENTS need{reinterpret_cast<PVOID>(lowest), reinterpret_cast<PVOID>(highest), 0};
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &need;
    g_provided = VirtualAlloc2(GetCurrentProcess(), nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &parameter, 1);
    g_provided_bytes = bytes;
    return g_provided;
}
static void unprovide(void*, void* base, size_t bytes) {
    if (base == g_provided && bytes == g_provided_bytes) g_provider_released++;
    VirtualFree(base, 0, MEM_RELEASE);   // (the range is gone from xmem's directory by now: this is the host's)
}

static void test_virtual() {
    printf("XMemVirtualAlloc: pools, limits of addresses, commit inside a reservation, VirtualFree, statistics\n");
    xl_mem_stats s0 = stats();
    XMEM_WORKING_SET_STATISTICS w0{}, w{};
    CHECK(XMemGetWorkingSetStatistics(XMEM_WORKING_SET_TITLE, &w0));
    char* A = static_cast<char*>(XMemVirtualAlloc(nullptr, 0x1400000, 0x20403000, 0x181, 0x4));
    char* B = static_cast<char*>(XMemVirtualAlloc(nullptr, (5 << 20) + 1, 0x20003000, 0x283, 0x2404));
    char* C = static_cast<char*>(XMemVirtualAlloc(nullptr, 1 << 20, 0x20403000, 0x7, 0x2004));
    char* D = static_cast<char*>(XMemVirtualAlloc(nullptr, 185 << 20, 0x20402000, 0x27, 0x22004));
    CHECK(A && B && C && D);
    CHECK(uintptr_t(A) >= (4ull << 30) && uintptr_t(A) < (1ull << 40) && uintptr_t(B) < (1ull << 40) && !(uintptr_t(B) & (M2 - 1)));
    CHECK(uintptr_t(C) + (1 << 20) <= (4ull << 30) && uintptr_t(D) + (185 << 20) <= (4ull << 30));
    memset(A, 1, 0x1400000);
    memset(B, 2, 6 << 20);   // rounded up to 2 MiB pages
    memset(C, 3, 1 << 20);
    xl_mem_info info{};
    CHECK(xl_mem_query(B + 100, &info) && info.state == XL_MEM_AT_PRIVATE && info.here == B + 100 && info.range_size == (6 << 20) && info.page_size == M2);
    CHECK(info.kind == (XL_MEM_CPU_READ | XL_MEM_CPU_WRITE | XL_MEM_WRITE_COMBINE | XL_MEM_GPU_READ | XL_MEM_GPU_WRITE | XL_MEM_GRAPHICS |
                        XL_MEM_GPU_OPTIMAL | XL_MEM_PAGES_2M));
    CHECK(xl_mem_query(D, &info) && (info.kind & XL_MEM_LOW_4G) && (info.kind & XL_MEM_MAPPABLE) && (info.kind & XL_MEM_COHERENT));
    CHECK(stats().private_bytes_now == s0.private_bytes_now + 0x1400000 + (6 << 20) + (1 << 20));
    CHECK(XMemGetWorkingSetStatistics(XMEM_WORKING_SET_TITLE, &w) && w.GameUsed == w0.GameUsed + 0x1400000 + (7 << 20) &&
          w.GpuOptimalBandwidthUsed == w0.GpuOptimalBandwidthUsed + (6 << 20) && w.GameLimit == w0.GameLimit && w.GameUsedPeak >= w.GameUsed);
    XMEM_BASIC_INFORMATION q{};
    CHECK(XMemVirtualQuery(GetCurrentProcess(), B + M2, &q) && q.State == (MEM_COMMIT | MEM_2MB_PAGES) && q.XMemFlags == 0x283 &&
          q.Protect == 0x2404 && q.AllocationBase == B && q.RegionSize == (4 << 20));
    // the 32-bit heap takes pages like any mappable range
    ULONG_PTR pages[4];
    ULONG_PTR n = 4;
    CHECK(XMemAllocatePhysicalPages(0x183, &n, pages) && n == 4 && XMemMapPhysicalPages(D + (100 << 20), 4, pages));
    at64(D + (100 << 20), 3 * K64) = 9;
    CHECK(XMemMapPhysicalPages(D + (100 << 20), 4, nullptr) && XMemFreePhysicalPages(4, pages));
    // reserve, commit a part, decommit half of it, release
    char* E = static_cast<char*>(XMemVirtualAlloc(nullptr, 16 << 20, kReserve64, XMEM_CPU, PAGE_READWRITE));
    uint64_t base_private = stats().private_bytes_now;
    CHECK(E && !readable(E + (1 << 20)));
    CHECK(XMemVirtualAlloc(E + (1 << 20), 2 << 20, MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE) == E + (1 << 20));
    CHECK(XMemVirtualAlloc(E + (2 << 20), 2 << 20, MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE) == E + (2 << 20));   // half of it again
    E[(3 << 20) - 1] = 1;
    CHECK(stats().private_bytes_now == base_private + (3 << 20));
    CHECK(VirtualFree(E + (1 << 20), 1 << 20, MEM_DECOMMIT) && stats().private_bytes_now == base_private + (2 << 20) && !readable(E + (1 << 20)));
    CHECK(VirtualFree(E, 0, MEM_RELEASE) && stats().private_bytes_now == base_private && !xl_mem_query(E, &info));
    // an address limit asked for by name
    char* F = static_cast<char*>(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU | XMEM_46BIT_ADDRESS, PAGE_READWRITE));
    CHECK(F && uintptr_t(F) < (1ull << 46) && VirtualFree(F, 0, MEM_RELEASE));
    // handing memory to the system lowers the limit by whole 2 MiB
    CHECK(XMemTransferMemory(XMemTransferTitleToSystem, 3 << 20) && XMemGetWorkingSetStatistics(XMEM_WORKING_SET_TITLE, &w) &&
          w.GameLimit == w0.GameLimit - (4 << 20));
    CHECK(!XMemTransferMemory(XMemTransferToolsToTitle, 1 << 20) && !XMemIsToolsMemAvailable());
    // a backing provider takes the write-combined graphics pool and gets it back
    xl_mem_backing backing{provide, unprovide, nullptr};
    xl_mem_set_backing(&backing);
    char* H = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, 0x20003000, 0x283, 0x2404));
    char* I = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, 0x20003000, 0x183, 0x22004));
    CHECK(H && H == g_provided && I && I != H && xl_mem_query(H, &info) && (info.kind & XL_MEM_PROVIDED));
    CHECK(xl_mem_query(I, &info) && !(info.kind & XL_MEM_PROVIDED));
    H[100] = 1;
    CHECK(VirtualFree(H, 0, MEM_RELEASE) && g_provider_released == 1 && VirtualFree(I, 0, MEM_RELEASE));
    xl_mem_set_backing(nullptr);
    CHECK(VirtualFree(A, 0, MEM_RELEASE) && VirtualFree(B, 0, MEM_RELEASE) && VirtualFree(C, 0, MEM_RELEASE) && VirtualFree(D, 0, MEM_RELEASE));
    CHECK(stats().private_bytes_now == s0.private_bytes_now && stats().ranges_now == s0.ranges_now);
    // memory that is not XMem's
    void* own = VirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(XMemVirtualQuery(GetCurrentProcess(), own, &q) && q.XMemFlags == XMEM_CPU && q.State == MEM_COMMIT && VirtualFree(own, 0, MEM_RELEASE));
}

static void test_alloc() {
    printf("XMemAlloc/XMemFree with attributes\n");
    xl_mem_stats s0 = stats();
    struct Case { size_t size; ULONGLONG attributes; size_t align; bool low; } cases[] = {
        {100, MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_HEAP_CACHEABLE, XALLOC_PAGESIZE_4KB, XALLOC_ALIGNMENT_16, 0), 16, false},
        {5000, MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_HEAP_CACHEABLE, XALLOC_PAGESIZE_4KB, XALLOC_ALIGNMENT_4K, 0), 4096, false},
        {3000, MAKE_XALLOC_ATTRIBUTES(128, 7, XALLOC_MEMTYPE_GRAPHICS_WRITECOMBINE, XALLOC_PAGESIZE_64KB, XALLOC_ALIGNMENT_256, 0), 256, false},
        {100 * 1024, MAKE_XALLOC_ATTRIBUTES(128, 7, XALLOC_MEMTYPE_GRAPHICS_CACHEABLE, XALLOC_PAGESIZE_64KB, XALLOC_ALIGNMENT_64, 0), 64, false},
        {300 * 1024, MAKE_XALLOC_ATTRIBUTES(128, 7, XALLOC_MEMTYPE_GRAPHICS_CACHEABLE, XALLOC_PAGESIZE_64KB, XALLOC_ALIGNMENT_64K, 0), K64, false},
        {64 * 1024, MAKE_XALLOC_ATTRIBUTES(128, 7, XALLOC_MEMTYPE_GRAPHICS_COMMAND_BUFFER_WRITECOMBINE, XALLOC_PAGESIZE_64KB, XALLOC_ALIGNMENT_64K, 1), K64, true},
        {3 << 20, MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_GRAPHICS_WRITECOMBINE, XALLOC_PAGESIZE_2MB, XALLOC_ALIGNMENT_ANY, 0), M2, false},
        {70000, MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_PHYSICAL_CACHEABLE, XALLOC_PAGESIZE_64KB, XALLOC_ALIGNMENT_128K, 0), 128 * 1024, false},
    };
    void* blocks[8];
    int i = 0;
    for (const Case& c : cases) {
        char* p = static_cast<char*>(XMemAlloc(c.size, c.attributes));
        blocks[i++] = p;
        CHECK(p && !(uintptr_t(p) & (c.align - 1)) && (!c.low || uintptr_t(p) + c.size <= (4ull << 30)));
        if (p) memset(p, 0x5a, c.size);
    }
    xl_mem_info info{};
    CHECK(xl_mem_query(blocks[4], &info) && (info.kind & XL_MEM_COHERENT) && (info.kind & XL_MEM_GRAPHICS));
    CHECK(xl_mem_query(blocks[5], &info) && (info.kind & XL_MEM_LOW_4G) && (info.kind & XL_MEM_GPU_EXECUTE) && (info.kind & XL_MEM_GPU_NOCACHE));
    CHECK(!XMemAlloc(0, cases[0].attributes));
    i = 0;
    for (const Case& c : cases) XMemFree(blocks[i++], c.attributes);
    CHECK(stats().ranges_now == s0.ranges_now && stats().private_bytes_now == s0.private_bytes_now);
}

static void test_journal() {
    printf("the journal of changes\n");
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    ULONG_PTR pages[3];
    ULONG_PTR n = 3;
    XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS | 0x400000, &n, pages);
    uint64_t cursor = xl_mem_epoch();
    xl_mem_info info{};
    xl_mem_query(R, &info);
    uint64_t changes0 = info.range_changes;
    XMemMapPhysicalPages(R + K64, 3, pages);
    xl_mem_alias(G, R + K64, 2);
    xl_mem_wrote(R + K64 + 5, 1000);
    XMemMapPhysicalPages(R + 2 * K64, 1, nullptr);
    PVOID where[2] = {R + K64, R + 3 * K64};
    XMemMapPhysicalPagesScatter(where, 2, nullptr);
    XMemFreePhysicalPages(3, pages);
    xl_mem_change c[16];
    bool lost = true;
    size_t got = xl_mem_changes(&cursor, c, 16, &lost);
    CHECK(got == 7 && !lost && cursor == xl_mem_epoch());
    uint32_t first = uint32_t((pages[0] >> 4) - 0x1000);
    CHECK(c[0].what == XL_MEM_MAPPED && c[0].address == R + K64 && c[0].count == 3 && c[0].page == first);
    CHECK(c[1].what == XL_MEM_ALIASED && c[1].address == G && c[1].count == 2 && c[1].page == first);
    CHECK(c[2].what == XL_MEM_WRITTEN && c[2].address == R + K64 + 5 && c[2].count == 1000 && c[2].page == first);
    CHECK(c[3].what == XL_MEM_UNMAPPED && c[3].address == R + 2 * K64 && c[3].count == 1);
    CHECK(c[4].what == XL_MEM_UNMAPPED && c[4].address == R + K64 && c[5].what == XL_MEM_UNMAPPED && c[5].address == R + 3 * K64);
    CHECK(c[6].what == XL_MEM_FREED && c[6].count == 3 && c[6].sequence == cursor - 1);
    CHECK(xl_mem_changes(&cursor, c, 16, &lost) == 0 && !lost);
    CHECK(xl_mem_query(R, &info) && info.range_changes == changes0 + 3);
    uint64_t old = cursor;
    for (int i = 0; i < 40000; i++) xl_mem_wrote(R, 1);
    got = xl_mem_changes(&old, c, 16, &lost);
    CHECK(lost && got == 16 && c[0].what == XL_MEM_WRITTEN);
    VirtualFree(R, 0, MEM_RELEASE);
    VirtualFree(G, 0, MEM_RELEASE);
}

// Random calls against a model: after every call the slots it touched, and every so often all of them, must
// show exactly the page the model says, by content and by xl_mem_query.
static void test_random(int rounds) {
    printf("random calls against a model (%d rounds)\n", rounds);
    xl_mem_stats s0 = stats();
    const int kSlots = 512, kPages = 400;
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, kSlots * K64, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    struct Page { ULONG_PTR number; uint64_t token; bool held, written; int maps; };
    std::vector<Page> pages(kPages);
    std::vector<int> slot(kSlots, -1);
    uint64_t seed = 0x9e3779b97f4a7c15ull, next_token = 1;
    auto allocate = [&](int p) {
        ULONG_PTR n = 1;
        CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, &pages[p].number) && n == 1);
        pages[p].token = next_token++ << 20;
        pages[p].held = true;
        pages[p].written = false;
    };
    for (int p = 0; p < kPages; p++) { pages[p].maps = 0; allocate(p); }
    auto verify = [&](int s) {
        char* at = R + s * K64;
        xl_mem_info info{};
        xl_mem_query(at, &info);
        if (slot[s] < 0) {
            CHECK(info.state == XL_MEM_AT_NOTHING);
            return;
        }
        Page& p = pages[slot[s]];
        if (!p.written) {
            for (int k = 0; k < 16; k++) at64(at, k * 4096 + 8) = p.token + k;
            p.written = true;
        }
        CHECK(info.state == XL_MEM_AT_PAGE && info.page == uint32_t((p.number >> 4) - 0x1000));
        CHECK(at64(at, 8) == p.token && at64(at, 15 * 4096 + 8) == p.token + 15 && at64(info.here, 7 * 4096 + 8) == p.token + 7);
    };
    auto set = [&](int s, int p) {   // model only
        if (slot[s] >= 0) pages[slot[s]].maps--;
        slot[s] = p;
        if (p >= 0) pages[p].maps++;
    };
    for (int round = 0; round < rounds; round++) {
        uint64_t r = rnd(seed);
        int op = int(r % 100), s = int((r >> 8) % kSlots), p = int((r >> 24) % kPages), len = 1 + int((r >> 40) % 8);
        if (s + len > kSlots) len = kSlots - s;
        // (A page that is freed and shown nowhere is gone: its number may already name another page.)
        auto gone = [&](int q) { return !pages[q].held && pages[q].maps == 0; };
        if (op < 50) {
            bool any_gone = false;
            for (int i = 0; i < (op < 35 ? 1 : len); i++) any_gone |= gone((p + i) % kPages);
            if (any_gone) continue;
        }
        if (op < 35) {   // map a single page (maybe over a mapped one, maybe one that is mapped elsewhere)
            bool ok = XMemMapPhysicalPages(R + s * K64, 1, &pages[p].number) != nullptr;
            CHECK(ok == (pages[p].held || slot[s] == p));   // what is there already is "mapped" without a look at the page
            if (ok) set(s, p);   // a refused map changes nothing
            verify(s);
        } else if (op < 50) {   // map a run
            ULONG_PTR numbers[8];
            bool all = true;
            for (int i = 0; i < len; i++) { numbers[i] = pages[(p + i) % kPages].number; all &= pages[(p + i) % kPages].held || slot[s + i] == (p + i) % kPages; }
            bool ok = XMemMapPhysicalPages(R + s * K64, len, numbers) != nullptr;
            CHECK(ok == all);
            for (int i = 0; i < len; i++) { if (pages[(p + i) % kPages].held) set(s + i, (p + i) % kPages); verify(s + i); }
        } else if (op < 65) {   // unmap a run
            CHECK(XMemMapPhysicalPages(R + s * K64, len, nullptr));
            for (int i = 0; i < len; i++) { set(s + i, -1); verify(s + i); }
        } else if (op < 80) {   // scatter: maps and unmaps mixed, anywhere
            PVOID where[8];
            ULONG_PTR numbers[8];
            int slots[8], what[8];
            for (int i = 0; i < len; i++) {
                uint64_t q = rnd(seed);
                slots[i] = int(q % kSlots);
                for (int k = 0; k < i; k++) if (slots[k] == slots[i]) slots[i] = -1;
                if (slots[i] < 0) { i--; continue; }
                what[i] = (q >> 20) % 3 ? int((q >> 30) % kPages) : -1;
                if (what[i] >= 0 && !pages[what[i]].held) what[i] = -1;
                where[i] = R + slots[i] * K64;
                numbers[i] = what[i] >= 0 ? pages[what[i]].number : 0;
            }
            CHECK(XMemMapPhysicalPagesScatter(where, len, numbers));
            for (int i = 0; i < len; i++) { set(slots[i], what[i]); verify(slots[i]); }
        } else if (op < 90) {   // free a page, mapped or not
            if (pages[p].held) {
                CHECK(XMemFreePhysicalPages(1, &pages[p].number));
                pages[p].held = false;
            }
        } else {   // take a new page in place of one that is gone entirely
            if (!pages[p].held && pages[p].maps == 0) allocate(p);
        }
        if (round % 5000 == 4999) {
            for (int i = 0; i < kSlots; i++) verify(i);
            uint64_t held = 0, zombies = 0;
            for (Page& q : pages) { held += q.held; zombies += !q.held && q.maps > 0; }
            CHECK(stats().physical_pages_now == s0.physical_pages_now + held + zombies && stats().physical_pages_zombie == zombies);
            for (int i = 0; i < kSlots; i += 37) CHECK(readable(R + i * K64) == (slot[i] >= 0));
        }
    }
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    for (Page& q : pages) if (q.held) CHECK(XMemFreePhysicalPages(1, &q.number));
    CHECK(stats().physical_pages_now == s0.physical_pages_now && stats().physical_chunks_now == s0.physical_chunks_now &&
          stats().views_now == s0.views_now && stats().physical_pages_zombie == 0);
}

static void test_commit() {
    printf("commit: what pages cost the host, and that freeing gives it back\n");
    Sys a = sys();
    const ULONG_PTR want = 16384;   // 1 GiB
    std::vector<ULONG_PTR> pages(want);
    ULONG_PTR n = want;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == want);
    Sys b = sys();
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 24ull << 30, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    CHECK(R && XMemMapPhysicalPages(R + (1ull << 30), want, pages.data()));
    Sys c = sys();
    for (size_t i = 0; i < want * K64; i += 4096) R[(1ull << 30) + i] = 1;
    Sys d = sys();
    CHECK(XMemMapPhysicalPages(R + (1ull << 30), want, nullptr));
    // free every second page: nothing can be given back yet; then the rest
    std::vector<ULONG_PTR> half;
    for (size_t i = 0; i < want; i += 2) half.push_back(pages[i]);
    CHECK(XMemFreePhysicalPages(half.size(), half.data()));
    Sys e = sys();
    xl_mem_stats held = stats();
    half.clear();
    for (size_t i = 1; i < want; i += 2) half.push_back(pages[i]);
    CHECK(XMemFreePhysicalPages(half.size(), half.data()));
    Sys f = sys();
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    printf("  1 GiB of pages allocated:        system commit %+8.1f MiB, working set %+7.1f MiB\n", b.commit - a.commit, b.ws - a.ws);
    printf("  mapped as 16384 views of 64 KiB: system commit %+8.1f MiB, kernel nonpaged %+6.2f MiB, process private %+6.2f MiB (page tables)\n",
           c.commit - b.commit, c.nonpaged - b.nonpaged, c.priv - b.priv);
    printf("  every byte touched:              working set %+8.1f MiB\n", d.ws - c.ws);
    printf("  unmapped, every 2nd page freed:  system commit %+8.1f MiB against the start (%llu free pages held in live chunks)\n", e.commit - a.commit,
           held.physical_pages_held);
    printf("  all freed:                       system commit %+8.1f MiB against the start, working set %+7.1f MiB\n", f.commit - a.commit, f.ws - a.ws);
    CHECK(b.commit - a.commit > 900 && b.commit - a.commit < 1300 && f.commit - a.commit < 200 && held.physical_pages_held == want / 2);
}

// ---------------------------------------------------------------------------------------------------------------
// Tests from the review of 2026-11-29 (REVIEW.md in the reviewer's scratch folder; each names its finding).
static bool read64(const void* p, uint64_t* out) {
    __try {
        *out = *static_cast<const volatile uint64_t*>(p);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
static uint32_t index_of(ULONG_PTR number) { return uint32_t((number >> 4) - 0x1000); }

// #1: aliases own no page reference; alias entries of every sort are taken away without touching a page's count.
static void test_alias_refs() {
    printf("review #1: aliases into a mappable range without CPU access; unmap, release and map over them\n");
    xl_mem_stats s0 = stats();
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_GRAPHICS | XMEM_MAPPABLE, PAGE_READWRITE | 0x22000));
    char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_GRAPHICS | XMEM_MAPPABLE, PAGE_NOACCESS | 0x2000));
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, M2, MEM_RESERVE | MEM_COMMIT | MEM_2MB_PAGES, XMEM_GRAPHICS | 0x180, PAGE_READWRITE | 0x22000));
    CHECK(R && G && P);
    xl_mem_info info{};
    CHECK(xl_mem_query(G, &info) && (info.kind & XL_MEM_MAPPABLE) && !(info.kind & XL_MEM_CPU_READ));
    ULONG_PTR pages[4];
    ULONG_PTR n = 4;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) && n == 4);
    CHECK(XMemMapPhysicalPages(R, 4, pages) == R);
    at64(R) = 0x5000;
    // (a) alias of mapped pages, then the title unmaps the alias' addresses and its own, and frees the pages
    CHECK(xl_mem_alias(G, R, 4));
    CHECK(xl_mem_query(G, &info) && info.state == XL_MEM_AT_ALIAS && info.page == index_of(pages[0]) && at64(info.here) == 0x5000);
    CHECK(XMemMapPhysicalPages(G, 4, nullptr) == G);
    CHECK(XMemMapPhysicalPages(R, 4, nullptr) == R);
    CHECK(XMemFreePhysicalPages(4, pages));
    CHECK(stats().physical_pages_now == s0.physical_pages_now && stats().physical_chunks_now == s0.physical_chunks_now &&
          stats().physical_pages_zombie == s0.physical_pages_zombie);
    // (b) an alias of private memory holds an ADDRESS (>> 16), not a page: taking it away must not touch the page
    // whose index happens to equal it. Make that page exist: alias the address (index + 1) << 16.
    ULONG_PTR victim;
    n = 1;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, &victim) && n == 1);
    void* fake = reinterpret_cast<void*>(uintptr_t(index_of(victim) + 1) << 16);
    CHECK(xl_mem_alias(G + (1 << 20), fake, 1) && xl_mem_query(G + (1 << 20), &info) && info.state == XL_MEM_AT_ALIAS && info.here == fake);
    CHECK(XMemMapPhysicalPages(G + (1 << 20), 1, nullptr));   // unmap over the alias
    CHECK(xl_mem_alias(G + (2 << 20), fake, 1) && xl_mem_alias(G + (2 << 20) + K64, P, 1));
    CHECK(XMemMapPhysicalPages(R, 1, &victim) == R);           // the victim is mapped: one reference
    CHECK(XMemFreePhysicalPages(1, &victim));                  // a zombie while R shows it
    CHECK(stats().physical_pages_zombie == s0.physical_pages_zombie + 1);
    CHECK(XMemMapPhysicalPages(R, 1, nullptr) == R);           // its last mapping: it goes
    CHECK(stats().physical_pages_now == s0.physical_pages_now && stats().physical_pages_zombie == s0.physical_pages_zombie);
    // (c) an alias (or a clear) over a title mapping without CPU access drops that mapping's reference
    ULONG_PTR page;
    n = 1;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, &page) && n == 1);
    CHECK(XMemMapPhysicalPages(G + 3 * K64, 1, &page) == G + 3 * K64);
    CHECK(xl_mem_alias(G + 3 * K64, nullptr, 1));
    CHECK(XMemFreePhysicalPages(1, &page));
    CHECK(stats().physical_pages_now == s0.physical_pages_now && stats().physical_pages_zombie == s0.physical_pages_zombie);
    // the title maps over an alias, then releases the range with aliases of both sorts in it
    n = 1;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, &page) && n == 1);
    CHECK(XMemMapPhysicalPages(R + K64, 1, &page) && xl_mem_alias(G + 5 * K64, R + K64, 1));
    CHECK(XMemMapPhysicalPages(G + 5 * K64, 1, &page) == G + 5 * K64);   // the title's own mapping in place of the alias
    CHECK(XMemMapPhysicalPages(R + K64, 1, nullptr) && XMemFreePhysicalPages(1, &page));
    CHECK(stats().physical_pages_zombie == s0.physical_pages_zombie + 1);   // G still shows it
    CHECK(VirtualFree(G, 0, MEM_RELEASE));
    CHECK(VirtualFree(R, 0, MEM_RELEASE) && VirtualFree(P, 0, MEM_RELEASE));
    CHECK(stats().physical_pages_now == s0.physical_pages_now && stats().physical_chunks_now == s0.physical_chunks_now &&
          stats().physical_pages_zombie == s0.physical_pages_zombie && stats().views_now == s0.views_now);
}

// #4: layer threads ask about an address while the title releases its range and reserves another one there.
static void test_reuse(int seconds) {
    printf("review #4: queries racing release + reserve at the same address (%d s)\n", seconds);
    const size_t big = 64 << 20;
    char* X = static_cast<char*>(XMemVirtualAlloc(nullptr, big, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    CHECK(X != nullptr);
    char* Q = X + big - K64;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> queries{0}, crashes{0}, cycles{0}, odd{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 12; t++) {
        readers.emplace_back([&] {
            while (!stop) {
                __try {
                    for (int k = 0; k < 256; k++) {
                        xl_mem_info info{};
                        if (xl_mem_query(Q, &info) && (static_cast<char*>(info.range_base) > Q || static_cast<char*>(info.range_base) + info.range_size <= Q)) odd++;
                        xl_mem_span span;
                        xl_mem_resolve(Q, 16, &span, 1, nullptr);
                    }
                    queries += 256;
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    crashes++;
                }
            }
        });
    }
    std::thread title([&] {
        char* at = X;
        bool large = true;
        while (!stop) {
            VirtualFree(at, 0, MEM_RELEASE);
            large = !large;
            at = static_cast<char*>(XMemVirtualAlloc(X, large ? big : K64, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
            if (!at) at = X;
            cycles++;
        }
        VirtualFree(at, 0, MEM_RELEASE);
    });
    Sleep(seconds * 1000);
    stop = true;
    title.join();
    for (std::thread& t : readers) t.join();
    printf("  %llu queries, %llu release+reserve cycles: wrong answers %llu, access violations inside the module %llu\n", queries.load(),
           cycles.load(), odd.load(), crashes.load());
    CHECK(odd == 0 && crashes == 0 && cycles > 1000);
}

// #5: page numbers written into (and read from) mapped memory while the page under it is exchanged.
static void test_deadlock(int seconds) {
    printf("review #5: the title's page-number arrays in mapped memory under an exchange (%d s)\n", seconds);
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR keep[8];
    ULONG_PTR n = 8;
    CHECK(R && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, keep) && n == 8);   // keeps the chunk alive
    CHECK(XMemMapPhysicalPages(R, 1, &keep[0]) == R);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> a{0}, b{0};
    std::thread A([&] {
        ULONG_PTR* out = reinterpret_cast<ULONG_PTR*>(R);   // the title's array lives in mapped memory
        while (!stop) {
            ULONG_PTR one = 1;
            __try {
                if (XMemAllocatePhysicalPages(MEM_64K_PAGES, &one, out) && one == 1) XMemFreePhysicalPages(1, out);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
            a++;
        }
    });
    std::thread B([&] {
        while (!stop) {
            ULONG_PTR x;
            ULONG_PTR one = 1;
            if (!XMemAllocatePhysicalPages(MEM_64K_PAGES, &one, &x) || one != 1) continue;
            XMemMapPhysicalPages(R, 1, &x);        // exchange keep[0] -> x
            XMemFreePhysicalPages(1, &x);          // x: freed while mapped
            XMemMapPhysicalPages(R, 1, &keep[0]);  // exchange x -> keep[0]; the last mapping of x goes
            b++;
        }
    });
    uint64_t la = 0, lb = 0;
    int stuck = 0;
    for (int i = 0; i < seconds * 10; i++) {
        Sleep(100);
        uint64_t na = a, nb = b;
        stuck = (na == la && nb == lb) ? stuck + 1 : 0;
        la = na;
        lb = nb;
        if (stuck >= 20) {
            printf("  FAILED: DEADLOCK, no call returned for 2 s (allocator loop at %llu, mapper loop at %llu)\n", na, nb);
            fflush(stdout);
            TerminateProcess(GetCurrentProcess(), 3);
        }
    }
    stop = true;
    A.join();
    B.join();
    printf("  no deadlock: allocator loop %llu, mapper loop %llu\n", a.load(), b.load());
    CHECK(a > 0 && b > 0);
    CHECK(XMemMapPhysicalPages(R, 1, nullptr) && XMemFreePhysicalPages(8, keep) && VirtualFree(R, 0, MEM_RELEASE));
    // Thread A reads its page number back from R, where B may have put the other page meanwhile: then A frees a
    // number that is not its own and loses its own (the test's race, not the module's). Free what is left by
    // number (pages go out lowest first; numbers not allocated are ignored); then nothing may remain.
    std::vector<ULONG_PTR> sweep(4096);
    for (size_t i = 0; i < sweep.size(); i++) sweep[i] = (i + 0x1000) << 4;
    XMemFreePhysicalPages(sweep.size(), sweep.data());
    CHECK(stats().physical_pages_now == 0 && stats().physical_chunks_now == 0);
}

// #2: the fault handler decides (is an accessible view there?) instead of counting faults at an address.
static void test_fault_decides(int seconds) {
    printf("review #2: one reader at one address under exchange; map/touch/unmap at one address; a view the title protected\n");
    xl_mem_stats s0 = stats();
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR twins[2];
    ULONG_PTR n = 2;
    CHECK(R && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, twins) && n == 2);
    for (int t = 0; t < 2; t++) {
        XMemMapPhysicalPages(R, 1, &twins[t]);
        at64(R) = 0xfeed;
    }
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> reads{0}, faults{0}, flips{0}, wrong{0};
    std::thread flipper([&] {
        int t = 0;
        while (!stop) {
            XMemMapPhysicalPages(R, 1, &twins[t ^= 1]);
            flips++;
        }
    });
    std::thread reader([&] {
        while (!stop) {
            uint64_t v;
            if (!read64(R, &v)) faults++;
            else if (v != 0xfeed) wrong++;
            reads++;
        }
    });
    Sleep(seconds * 1000);
    stop = true;
    flipper.join();
    reader.join();
    uint64_t waits = stats().fault_waits - s0.fault_waits;
    printf("  one reader at one address, %d s: %llu reads, %llu exchanges, faults waited out %llu, faults that reached the reader %llu\n", seconds,
           reads.load(), flips.load(), waits, faults.load());
    CHECK(faults == 0 && wrong == 0);
    if (waits <= 64) printf("  (note: fewer than 65 waited faults: this run could not have shown the old counter's failure)\n");
    // lazy views: map, first touch at the same byte, unmap; 200 times (a fault each time, made into a view)
    int bad = 0;
    for (int i = 0; i < 200; i++) {
        XMemMapPhysicalPages(R + K64, 1, &twins[0]);
        uint64_t v;
        if (!read64(R + K64, &v)) bad++;
        XMemMapPhysicalPages(R + K64, 1, nullptr);
    }
    printf("  200 cycles of map / first touch / unmap at one address: %d touches faulted through\n", bad);
    CHECK(bad == 0);
    // a view the title protected itself: its fault goes to the title at once, without waits
    CHECK(XMemMapPhysicalPages(R + 2 * K64, 1, &twins[1]) && readable(R + 2 * K64));
    DWORD old;
    CHECK(VirtualProtect(R + 2 * K64, K64, PAGE_NOACCESS, &old));
    uint64_t w0 = stats().fault_waits;
    CHECK(!readable(R + 2 * K64) && !readable(R + 2 * K64 + 8));
    printf("  a view protected by the title: %llu waits before its fault reached the title\n", stats().fault_waits - w0);
    CHECK(stats().fault_waits == w0);
    CHECK(VirtualProtect(R + 2 * K64, K64, PAGE_READWRITE, &old) && readable(R + 2 * K64));
    CHECK(XMemMapPhysicalPages(R, 4, nullptr) && XMemFreePhysicalPages(2, twins) && VirtualFree(R, 0, MEM_RELEASE));
}

// #3: a window pointer and a section handle across a free that would close the chunk, with the hold API.
static void test_hold(int seconds) {
    printf("review #3: xl_mem_hold keeps a page and its chunk across unmap and free; then a race of holders and the title\n");
    xl_mem_stats s0 = stats();
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, M2, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    ULONG_PTR pages[32];
    ULONG_PTR n = 32;
    CHECK(R && G && P && XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS, &n, pages) && n == 32);   // one whole chunk
    CHECK(XMemMapPhysicalPages(R, 1, pages) == R);
    at64(R) = 0x1111;
    xl_mem_info info{};
    CHECK(xl_mem_hold(R + 8, &info) && info.state == XL_MEM_AT_PAGE && info.page == index_of(pages[0]) && info.here && info.section);
    CHECK(stats().holds_now == s0.holds_now + 1);
    void* here = static_cast<char*>(info.here) - 8;
    HANDLE section = static_cast<HANDLE>(info.section);
    uint32_t held = info.page;
    CHECK(xl_mem_alias(G, R, 1));                         // an alias of the held page
    uint64_t chunks = stats().physical_chunks_now;
    CHECK(XMemMapPhysicalPages(R, 1, nullptr) && XMemFreePhysicalPages(32, pages));
    DWORD handle_flags;
    CHECK(stats().physical_chunks_now == chunks && stats().physical_pages_zombie == s0.physical_pages_zombie + 1);
    CHECK(readable(here) && at64(here) == 0x1111 && GetHandleInformation(section, &handle_flags));
    // the alias of the held zombie: another hold of it works (refs > 0); an alias of a page gone does not
    xl_mem_info again{};
    CHECK(xl_mem_hold(G, &again) && again.page == held && again.state == XL_MEM_AT_ALIAS && again.here == here);
    xl_mem_unhold(again.page);
    // allocations meanwhile never hand out the held page
    ULONG_PTR more[64];
    n = 64;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, more) && n == 64);
    for (ULONG_PTR m : more) CHECK(index_of(m) != held);
    xl_mem_unhold(held);
    CHECK(stats().holds_now == s0.holds_now && stats().physical_pages_zombie == s0.physical_pages_zombie);
    CHECK(!xl_mem_hold(G, &again) && again.state == XL_MEM_AT_NOTHING && !again.here);   // the alias' page is gone
    CHECK(XMemFreePhysicalPages(64, more));
    CHECK(stats().physical_chunks_now == s0.physical_chunks_now && stats().physical_pages_now == s0.physical_pages_now);
    // nothing to hold
    CHECK(!xl_mem_hold(R, &info) && info.state == XL_MEM_AT_NOTHING && info.range_base == R);
    CHECK(!xl_mem_hold(P + 100, &info) && info.state == XL_MEM_AT_PRIVATE && !info.here);   // false hands out no pointer
    CHECK(!xl_mem_hold(reinterpret_cast<void*>(uintptr_t(0x10000)), &info) && !info.range_base && info.page == ~0u);
    // a holder reads through the window while the title maps, writes, unmaps and frees whole chunks in a loop:
    // with the hold, never a fault and never another page's bytes (page p only ever holds 0 or its own number)
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> holds{0}, bad{0}, faults{0}, cycles{0};
    std::thread title([&] {
        ULONG_PTR mine[32];
        while (!stop) {
            ULONG_PTR count = 32;
            if (!XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS, &count, mine) || count != 32) continue;
            if (XMemMapPhysicalPages(R + K64, 1, &mine[cycles % 32])) {
                at64(R + K64) = mine[cycles % 32];
                XMemMapPhysicalPages(R + K64, 1, nullptr);
            }
            XMemFreePhysicalPages(32, mine);
            cycles++;
        }
    });
    std::vector<std::thread> holders;
    for (int t = 0; t < 3; t++) {
        holders.emplace_back([&] {
            while (!stop) {
                xl_mem_info h{};
                if (!xl_mem_hold(R + K64, &h)) continue;
                holds++;
                uint64_t v = 0;
                DWORD f;
                if (!read64(static_cast<char*>(h.here) - h.page_offset, &v)) faults++;
                else if (v && v != (ULONG_PTR(h.page) + 0x1000) << 4) bad++;
                if (!GetHandleInformation(static_cast<HANDLE>(h.section), &f)) bad++;
                xl_mem_unhold(h.page);
            }
        });
    }
    Sleep(seconds * 1000);
    stop = true;
    title.join();
    for (std::thread& t : holders) t.join();
    printf("  %d s: %llu title cycles (allocate a chunk, map, write, unmap, free), %llu holds: %llu faults, %llu wrong\n", seconds,
           cycles.load(), holds.load(), faults.load(), bad.load());
    CHECK(faults == 0 && bad == 0 && holds > 0);
    CHECK(VirtualFree(R, 0, MEM_RELEASE) && VirtualFree(G, 0, MEM_RELEASE) && VirtualFree(P, 0, MEM_RELEASE));
    CHECK(stats().holds_now == s0.holds_now && stats().physical_chunks_now == s0.physical_chunks_now &&
          stats().physical_pages_now == s0.physical_pages_now && stats().physical_pages_zombie == s0.physical_pages_zombie);
}

// #10: xl_mem_pin says true only where the title's CPU can read now.
static void test_pin() {
    printf("review #10: xl_mem_pin\n");
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    char* N = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_GRAPHICS | XMEM_MAPPABLE, PAGE_NOACCESS | 0x2000));
    char* E = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU, PAGE_READWRITE));
    ULONG_PTR pages[2];
    ULONG_PTR n = 2;
    CHECK(R && N && E && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) && n == 2);
    CHECK(XMemMapPhysicalPages(R, 2, pages) && XMemMapPhysicalPages(N, 2, pages));
    CHECK(xl_mem_pin(R, 2 * K64) && xl_mem_pin(R + 100, 1000));
    CHECK(!xl_mem_pin(R, 3 * K64));            // the third page is not mapped
    CHECK(!xl_mem_pin(N, K64));                // mapped, but no CPU access: no view, ever
    CHECK(!xl_mem_pin(E, K64));                // reserved, not committed
    CHECK(XMemVirtualAlloc(E + K64, K64, MEM_COMMIT, XMEM_CPU, PAGE_READWRITE) == E + K64);
    CHECK(xl_mem_pin(E + K64, K64) && !xl_mem_pin(E + K64, 2 * K64));
    CHECK(!xl_mem_pin(reinterpret_cast<void*>(uintptr_t(0x10000)), 16));
    CHECK(XMemMapPhysicalPages(R, 2, nullptr) && XMemMapPhysicalPages(N, 2, nullptr) && XMemFreePhysicalPages(2, pages));
    CHECK(VirtualFree(R, 0, MEM_RELEASE) && VirtualFree(N, 0, MEM_RELEASE) && VirtualFree(E, 0, MEM_RELEASE));
}

// #6: the title's own placeholder: reserve, cut, take pieces, give them back, a refused or inexact replace.
static void test_placeholders() {
    printf("review #6: the title's placeholder pieces\n");
    xl_mem_stats s0 = stats();
    const DWORD kPlaceholder = MEM_RESERVE | MEM_RESERVE_PLACEHOLDER;          // 0x42000, flags 7: what the title does
    const DWORD kPieceMap = MEM_64K_PAGES | MEM_REPLACE_PLACEHOLDER | MEM_RESERVE;   // 0x20406000, flags 0x27
    const DWORD kPieceMem = MEM_64K_PAGES | MEM_REPLACE_PLACEHOLDER | MEM_RESERVE | MEM_COMMIT;
    char* W = static_cast<char*>(XMemVirtualAlloc(nullptr, 16 << 20, kPlaceholder, 7, PAGE_NOACCESS));
    CHECK(W && !(uintptr_t(W) & (M2 - 1)));   // the SDK: a placeholder is 2 MiB aligned
    xl_mem_info info{};
    CHECK(xl_mem_query(W, &info) && info.state == XL_MEM_AT_NOTHING);
    CHECK(VirtualFree(W, 4 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));   // the title's cut
    // (c) a piece that is not exactly one placeholder is refused (here: 4 MiB of the 12 MiB one)
    CHECK(!XMemVirtualAlloc(W + (4 << 20), 4 << 20, kPieceMap, 0x27, PAGE_READWRITE | 0x22000));
    CHECK(xl_mem_query(W + (4 << 20), &info) && info.range_base == W);   // and the whole is still known
    char* A = static_cast<char*>(XMemVirtualAlloc(W, 4 << 20, kPieceMap, 0x27, PAGE_READWRITE | 0x22000));
    char* B = static_cast<char*>(XMemVirtualAlloc(W + (4 << 20), 12 << 20, kPieceMem, 7, PAGE_READWRITE | 0x22000));
    CHECK(A == W && B == W + (4 << 20));
    CHECK(stats().ranges_now == s0.ranges_now + 2 && stats().private_bytes_now == s0.private_bytes_now + (12 << 20));
    CHECK(xl_mem_query(A, &info) && (info.kind & XL_MEM_MAPPABLE) && xl_mem_query(B, &info) && info.state == XL_MEM_AT_PRIVATE);
    ULONG_PTR pages[4];
    ULONG_PTR n = 4;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) && n == 4 && XMemMapPhysicalPages(A + K64, 4, pages));
    at64(A + K64) = 7;
    B[100] = 1;
    // (a) both pieces go back to being placeholders
    CHECK(VirtualFree(A, 4 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    MEMORY_BASIC_INFORMATION host{};
    CHECK(!xl_mem_query(A + K64, &info) && stats().views_now == s0.views_now);
    CHECK(VirtualQuery(A, &host, sizeof host) && host.State == MEM_RESERVE && host.BaseAddress == A && host.RegionSize == (4 << 20));
    CHECK(VirtualFree(B, 12 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    CHECK(!xl_mem_query(B, &info) && stats().private_bytes_now == s0.private_bytes_now && stats().ranges_now == s0.ranges_now);
    CHECK(VirtualQuery(B, &host, sizeof host) && host.State == MEM_RESERVE && host.BaseAddress == B && host.RegionSize == (12 << 20));
    // ... and can be taken again
    A = static_cast<char*>(XMemVirtualAlloc(W, 4 << 20, kPieceMap, 0x27, PAGE_READWRITE | 0x22000));
    CHECK(A == W && XMemMapPhysicalPages(A, 4, pages) && at64(A) == 7);   // the pages kept their bytes
    CHECK(XMemMapPhysicalPages(A, 4, nullptr) && XMemFreePhysicalPages(4, pages));
    CHECK(VirtualFree(A, 0, MEM_RELEASE) && VirtualFree(B, 0, MEM_RELEASE));   // A is ours, B the host's placeholder
    CHECK(stats().ranges_now == s0.ranges_now && stats().physical_pages_now == s0.physical_pages_now);
    // (b) MEM_REPLACE_PLACEHOLDER inside a committed pool: refused, and the pool stays what it was
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    CHECK(P && !XMemVirtualAlloc(P, 1 << 20, kPieceMap, 0x21, PAGE_READWRITE));
    CHECK(!XMemVirtualAlloc(P, 1 << 20, kPieceMem, 0x1, PAGE_READWRITE));
    CHECK(xl_mem_query(P, &info) && info.range_base == P && info.state == XL_MEM_AT_PRIVATE);
    CHECK(VirtualFree(P, 0, MEM_RELEASE) && stats().private_bytes_now == s0.private_bytes_now && stats().ranges_now == s0.ranges_now);
    // a replace the host refuses (not exactly the placeholder) leaves the whole placeholder known
    char* W2 = static_cast<char*>(XMemVirtualAlloc(nullptr, 8 << 20, kPlaceholder, 7, PAGE_NOACCESS));
    CHECK(W2 && !XMemVirtualAlloc(W2, 4 << 20, kPieceMem, 7, PAGE_READWRITE));
    CHECK(xl_mem_query(W2 + (5 << 20), &info) && info.range_base == W2 && VirtualFree(W2, 0, MEM_RELEASE));
    CHECK(stats().ranges_now == s0.ranges_now && stats().private_bytes_now == s0.private_bytes_now);
}

// #7: a mapping call that fails half-way (injected host failures) leaves what was there, and journals only changes.
static void test_rollback() {
    printf("review #7: roll back half-way failures; the journal says only what happened\n");
    if (lazy_mode()) {
        printf("  (lazy views: map calls make no views, nothing to inject; skipped)\n");
        return;
    }
    xl_mem_stats s0 = stats();
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR pages[4];
    ULONG_PTR n = 4;
    CHECK(R && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) && n == 4);
    CHECK(XMemMapPhysicalPages(R, 1, &pages[0]) == R);
    at64(R) = 0xa0;
    // an exchange whose new view fails: the old page is shown again, its reference kept, the new one's dropped
    xl_mem_test_inject(XL_MEM_TEST_FAIL_MAP, 1);
    CHECK(!XMemMapPhysicalPages(R, 1, &pages[1]));
    xl_mem_info info{};
    CHECK(readable(R) && at64(R) == 0xa0 && xl_mem_query(R, &info) && info.page == index_of(pages[0]));
    CHECK(XMemFreePhysicalPages(1, &pages[1]) && stats().physical_pages_zombie == s0.physical_pages_zombie);   // never mapped
    // a first mapping whose cut fails (and so its view): the next attempt cuts again and works
    xl_mem_test_inject(XL_MEM_TEST_FAIL_CUT, 1);
    CHECK(!XMemMapPhysicalPages(R + 5 * K64, 1, &pages[2]) && !readable(R + 5 * K64));
    CHECK(XMemMapPhysicalPages(R + 5 * K64, 1, &pages[2]) == R + 5 * K64 && readable(R + 5 * K64));
    // a run where the middle unit fails: the journal names the units that changed, nothing else
    uint64_t cursor = xl_mem_epoch();
    ULONG_PTR run[3] = {pages[3], pages[2], pages[0]};
    xl_mem_test_inject(XL_MEM_TEST_FAIL_MAP, 0);
    CHECK(XMemMapPhysicalPages(R + 10 * K64, 1, &pages[3]));
    xl_mem_change c[8];
    bool lost;
    CHECK(xl_mem_changes(&cursor, c, 8, &lost) == 1 && c[0].what == XL_MEM_MAPPED && c[0].address == R + 10 * K64);
    CHECK(XMemMapPhysicalPages(R + 10 * K64, 1, &pages[3]) && xl_mem_changes(&cursor, c, 8, &lost) == 0);   // same again: nothing
    CHECK(XMemMapPhysicalPages(R + 20 * K64, 1, nullptr) && xl_mem_changes(&cursor, c, 8, &lost) == 0);     // unmap of nothing
    ULONG_PTR bogus = 0x12340;
    run[1] = bogus;
    CHECK(!XMemMapPhysicalPages(R + 11 * K64, 3, run));
    size_t got = xl_mem_changes(&cursor, c, 8, &lost);
    CHECK(got == 2 && c[0].address == R + 11 * K64 && c[0].count == 1 && c[1].address == R + 13 * K64 && c[1].count == 1);
    CHECK(!readable(R + 12 * K64) && readable(R + 11 * K64) && readable(R + 13 * K64));
    // a run of consecutive pages is one entry with its first page; scattered pages one entry with page ~0u
    ULONG_PTR n2 = 32, cluster[32];
    CHECK(XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS, &n2, cluster) && n2 == 32);
    cursor = xl_mem_epoch();
    CHECK(XMemMapPhysicalPages(R + 32 * K64, 4, cluster));
    ULONG_PTR mixed[2] = {cluster[9], cluster[4]};
    CHECK(XMemMapPhysicalPages(R + 40 * K64, 2, mixed));
    got = xl_mem_changes(&cursor, c, 8, &lost);
    CHECK(got == 2 && c[0].count == 4 && c[0].page == index_of(cluster[0]) && c[1].count == 2 && c[1].page == ~0u);
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    CHECK(XMemFreePhysicalPages(1, &pages[0]) && XMemFreePhysicalPages(2, &pages[2]) && XMemFreePhysicalPages(32, cluster));
    CHECK(stats().physical_pages_now == s0.physical_pages_now && stats().views_now == s0.views_now &&
          stats().physical_pages_zombie == s0.physical_pages_zombie);
}

// #8: sizes that overflow or reach past a range.
static void test_bounds() {
    printf("review #8: oversized counts and stretches past the end\n");
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    CHECK(R && G);
    int inside = 0;
    __try {
        CHECK(!XMemMapPhysicalPages(R, ULONG_PTR(1) << 48, nullptr));
        CHECK(!XMemMapPhysicalPages(R + K64, ULONG_PTR(-1) / K64 + 2, nullptr));
        CHECK(!VirtualFree(R + (64 << 20) - K64, 64 * K64, MEM_DECOMMIT));
        CHECK(!VirtualFree(R + K64, SIZE_T(-1) - 100, MEM_DECOMMIT));
        CHECK(!xl_mem_alias(G, R, size_t(1) << 48) && !xl_mem_alias(G + K64, nullptr, size_t(-1) / K64 + 2));
        xl_mem_span span[4];
        size_t done = 0;
        CHECK(xl_mem_resolve(G, SIZE_T(-1), span, 4, &done) >= 1 && done >= (4 << 20) && !span[0].here && span[0].bytes == (4 << 20));
        CHECK(!XMemVirtualAlloc(nullptr, SIZE_T(-1) - 100, MEM_RESERVE, XMEM_CPU, PAGE_READWRITE));
        CHECK(!xl_mem_pin(R, SIZE_T(-1)));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        inside++;
    }
    CHECK(inside == 0);
    CHECK(VirtualFree(R, 0, MEM_RELEASE) && VirtualFree(G, 0, MEM_RELEASE));
}

// #11: tables of released ranges come back (no growth over reserve/release cycles); more than 8192 ranges.
static void test_tables() {
    printf("review #11: tables of released ranges; more than 8192 ranges at once\n");
    xl_mem_stats s0{};
    for (int i = 0; i < 2001; i++) {
        if (i == 1) s0 = stats();   // after the first cycle: the directory's first commit is a high-water mark
        char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
        char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
        if (!R || !G || !xl_mem_alias(G, R, 1) || !VirtualFree(R, 0, MEM_RELEASE) || !VirtualFree(G, 0, MEM_RELEASE)) {
            CHECK(false);
            break;
        }
    }
    xl_mem_stats s1 = stats();
    printf("  2000 cycles of two 64 MiB ranges with tables: tables %+lld KiB in use, %llu KiB kept for reuse\n",
           (long long)(s1.table_bytes - s0.table_bytes) / 1024, s1.table_bytes_cached >> 10);
    CHECK(s1.table_bytes == s0.table_bytes && s1.table_bytes_cached <= s0.table_bytes_cached + (64 << 10));
    const int kMany = 9000;
    std::vector<char*> many(kMany);
    int tracked = 0;
    for (int i = 0; i < kMany; i++) {
        many[i] = static_cast<char*>(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE));
        xl_mem_info info{};
        tracked += many[i] && xl_mem_query(many[i], &info) && info.range_base == many[i];
    }
    printf("  %d ranges at once: %d tracked\n", kMany, tracked);
    CHECK(tracked == kMany && stats().ranges_now == s0.ranges_now + kMany);
    for (char* p : many) CHECK(!p || VirtualFree(p, 0, MEM_RELEASE));
    std::vector<void*> blocks(kMany);   // the default allocator's big blocks are ranges too
    ULONGLONG big = MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_HEAP_CACHEABLE, XALLOC_PAGESIZE_64KB, XALLOC_ALIGNMENT_16, 0);
    for (void*& b : blocks) b = XMemAllocDefault(200 * 1024, big);
    for (void* b : blocks) CHECK(b != nullptr);
    for (void* b : blocks) XMemFreeDefault(b, big);
    CHECK(stats().ranges_now == s0.ranges_now && stats().private_bytes_now == s0.private_bytes_now);
}

// #13: freeing many chunks does not hold up an allocator (the system calls are made after g_phys.lock).
static void test_lock_calls() {
    printf("review #13: an allocator while another thread frees 1 GiB of pages (512 chunks)\n");
    const ULONG_PTR want = 16384;
    std::vector<ULONG_PTR> pages(want);
    // In calls of 128 pages: single chunks (a call of 256 pages and more takes page groups, whose free is one section
    // per 256 MiB and too short to show anything: 0.4 ms for 1 GiB, measured).
    for (ULONG_PTR done = 0; done < want; done += 128) {
        ULONG_PTR n = 128;
        CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data() + done) && n == 128);
    }
    std::atomic<bool> go{false}, stop{false}, freeing{false};
    double worst = 0;
    uint64_t calls = 0;
    std::atomic<uint64_t> inside{0};   // allocator calls that began and ended while the free ran
    std::thread allocator([&] {
        while (!go) _mm_pause();
        while (!stop) {
            ULONG_PTR one = 1, page;
            const bool during = freeing.load();
            double t = now();
            if (XMemAllocatePhysicalPages(MEM_64K_PAGES, &one, &page) && one == 1) XMemFreePhysicalPages(1, &page);
            double took = now() - t;
            if (during && freeing.load()) inside++;
            if (took > worst) worst = took;
            calls++;
        }
    });
    go = true;
    Sleep(5);
    freeing = true;
    double t = now();
    CHECK(XMemFreePhysicalPages(want, pages.data()));
    double free_ms = (now() - t) * 1e3;
    freeing = false;
    Sleep(5);
    stop = true;
    allocator.join();
    printf("  free of 1 GiB: %.1f ms; the allocator meanwhile: %llu calls (%llu of them while the free ran), the slowest %.2f ms\n",
           free_ms, calls, (unsigned long long)inside.load(), worst * 1e3);
    // Before: the allocator waited for the whole free, so no call of it could begin and end inside the free. Counted
    // calls instead of the slowest one's time: on a loaded PC (an Idle-priority build) any one call may lose its slice,
    // which says nothing about the lock. A free too short to tell (< 5 ms) proves nothing either way.
    CHECK(free_ms < 5 || inside.load() >= 1);
}

// #9: FREED entries per run of consecutive pages, a zombie's when its last mapping goes; page-number writes.
static void test_journal_runs() {
    printf("review #9 and the page-number calls: FREED runs, xl_mem_page_hold / here / pages_wrote\n");
    xl_mem_stats s0 = stats();
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR c[32];
    ULONG_PTR n = 32;
    CHECK(R && XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS, &n, c) && n == 32);   // consecutive indices
    CHECK(XMemMapPhysicalPages(R, 1, &c[5]));
    uint64_t cursor = xl_mem_epoch();
    ULONG_PTR some[6] = {c[1], c[2], c[3], c[5], c[9], c[10]};
    CHECK(XMemFreePhysicalPages(6, some));
    xl_mem_change e[8];
    bool lost;
    size_t got = xl_mem_changes(&cursor, e, 8, &lost);
    CHECK(got == 2 && e[0].what == XL_MEM_FREED && e[0].page == index_of(c[1]) && e[0].count == 3 && e[1].page == index_of(c[9]) &&
          e[1].count == 2);   // c[5] is still mapped: not yet
    CHECK(XMemMapPhysicalPages(R, 1, nullptr));
    got = xl_mem_changes(&cursor, e, 8, &lost);   // (the page goes inside the unmap: its FREED comes first)
    CHECK(got == 2 && ((e[0].what == XL_MEM_UNMAPPED && e[1].what == XL_MEM_FREED) || (e[1].what == XL_MEM_UNMAPPED && e[0].what == XL_MEM_FREED)));
    CHECK((e[0].what == XL_MEM_FREED ? e[0] : e[1]).page == index_of(c[5]) && (e[0].what == XL_MEM_FREED ? e[0] : e[1]).count == 1);
    // page numbers: here, hold across a free, written pages
    CHECK(XMemMapPhysicalPages(R, 1, &c[0]));
    char* here = static_cast<char*>(xl_mem_page_here(c[0]));
    CHECK(here && !xl_mem_page_here(c[1]) && !xl_mem_page_here(0x12340) && !xl_mem_page_here(0));
    char* held = static_cast<char*>(xl_mem_page_hold(c[0]));
    CHECK(held == here && stats().holds_now == s0.holds_now + 1);
    memcpy(held + 100, "dstorage", 8);
    CHECK(!memcmp(R + 100, "dstorage", 8));   // the title sees what the layer wrote through the window
    ULONG_PTR wrote[4] = {c[0], c[4], c[6], c[7]};
    xl_mem_pages_wrote(wrote, 4);
    got = xl_mem_changes(&cursor, e, 8, &lost);
    CHECK(got == 4 && e[1].what == XL_MEM_PAGES_WRITTEN && e[1].page == index_of(c[0]) && e[1].count == 1 && !e[1].address &&
          e[2].page == index_of(c[4]) && e[2].count == 1 && e[3].page == index_of(c[6]) && e[3].count == 2);
    uint64_t chunks = stats().physical_chunks_now;
    std::vector<ULONG_PTR> rest;
    for (int i = 0; i < 32; i++) if (i != 1 && i != 2 && i != 3 && i != 5 && i != 9 && i != 10) rest.push_back(c[i]);
    CHECK(XMemMapPhysicalPages(R, 1, nullptr) && XMemFreePhysicalPages(rest.size(), rest.data()));
    CHECK(stats().physical_chunks_now == chunks && !memcmp(held + 100, "dstorage", 8));   // held: zombie, chunk stays
    CHECK(!xl_mem_page_here(c[0]) && !xl_mem_page_hold(c[1]));   // freed: no snapshot pointer, nothing to hold
    xl_mem_page_unhold(c[0]);
    CHECK(stats().holds_now == s0.holds_now && stats().physical_chunks_now == s0.physical_chunks_now &&
          stats().physical_pages_now == s0.physical_pages_now && stats().physical_pages_zombie == s0.physical_pages_zombie);
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
}

// #12: a second copy of the module, loaded and unloaded: the title's import and the exception handler are put back.
// What the executable's import slot of VirtualFree holds now (the one xmem.dll points at itself).
static void* virtual_free_import() {
    char* image = reinterpret_cast<char*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(image + reinterpret_cast<IMAGE_DOS_HEADER*>(image)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(image + dir.VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(image + d->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(image + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            if (!strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(image + names->u1.AddressOfData)->Name, "VirtualFree")) {
                return reinterpret_cast<void*>(slots->u1.Function);
            }
        }
    }
    return nullptr;
}
static void test_unload() {
    printf("review #12: load and unload a second copy of xmem.dll\n");
    wchar_t self[MAX_PATH], copy[MAX_PATH];
    GetModuleFileNameW(GetModuleHandleW(L"xmem.dll"), self, MAX_PATH);
    GetTempPathW(MAX_PATH, copy);
    wcscat_s(copy, L"xmem_unload_test.dll");
    CHECK(CopyFileW(self, copy, FALSE));
    void* before = virtual_free_import();
    MEMORYSTATUSEX m0{sizeof m0}, m1{sizeof m1};
    GlobalMemoryStatusEx(&m0);
    HMODULE second = LoadLibraryW(copy);
    MEMORYSTATUSEX mid{sizeof mid};
    GlobalMemoryStatusEx(&mid);
    CHECK(second != nullptr);
    void* during = virtual_free_import();
    CHECK(during != before);   // the second copy patched the import
    CHECK(FreeLibrary(second));
    GlobalMemoryStatusEx(&m1);
    const long long kept = (long long)(m0.ullAvailVirtual - m1.ullAvailVirtual);
    printf("  address space the second copy took: %lld MiB, kept after its unload: %lld KiB\n",
           (long long)(m0.ullAvailVirtual - mid.ullAvailVirtual) >> 20, kept >> 10);
    CHECK(kept < (32ll << 20));   // audit X4 #9: the 128 MiB of reverse-map nodes went with it
    CHECK(virtual_free_import() == before);
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE));
    CHECK(P && VirtualFree(P, 0, MEM_RELEASE));   // through the import: would call into the unloaded copy before
    CHECK(!readable(reinterpret_cast<void*>(uintptr_t(0x10))));   // an access violation: no handler of the unloaded copy
    DeleteFileW(copy);
}

// #14: commits and frees at the edges.
static void test_edges() {
    printf("review #14: commit granularity, decommit with size 0, the limit, GPU-only pools, a provider's memory\n");
    xl_mem_stats s0 = stats();
    char* E = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU, PAGE_READWRITE));
    CHECK(E && XMemVirtualAlloc(E + K64 + 100, 10, MEM_COMMIT, XMEM_CPU, PAGE_READWRITE) == E + K64);
    CHECK(stats().private_bytes_now == s0.private_bytes_now + K64);   // a whole 64 KiB page, as the console commits
    CHECK(readable(E + K64) && readable(E + 2 * K64 - 1) && !readable(E + 2 * K64));
    CHECK(!VirtualFree(E + K64, 0, MEM_DECOMMIT) && readable(E + K64));   // size 0 inside: refused, as by the host
    CHECK(VirtualFree(E, 0, MEM_RELEASE));
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    CHECK(R && !VirtualFree(R + K64, 0, MEM_DECOMMIT) && VirtualFree(R, 0, MEM_RELEASE));
    // GPU-only committed memory: the layer can read and write it
    char* Q = static_cast<char*>(XMemVirtualAlloc(nullptr, M2, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_GRAPHICS, PAGE_NOACCESS | 0x2000));
    xl_mem_info info{};
    CHECK(Q && xl_mem_query(Q + 8, &info) && info.state == XL_MEM_AT_PRIVATE && info.here == Q + 8);
    if (info.here) at64(info.here) = 5;
    CHECK(VirtualFree(Q, 0, MEM_RELEASE));
    // more given to the system than the limit: zero, not a wrapped number
    XMEM_WORKING_SET_STATISTICS w{};
    CHECK(XMemTransferMemory(XMemTransferTitleToSystem, SIZE_T(64) << 30) && XMemGetWorkingSetStatistics(XMEM_WORKING_SET_TITLE, &w) && w.GameLimit == 0);
    // a provider's memory is committed from the start: a commit or reset inside it is answered without the host
    xl_mem_backing backing{provide, unprovide, nullptr};
    xl_mem_set_backing(&backing);
    char* H = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, 0x20003000, 0x283, 0x2404));
    CHECK(H && H == g_provided && XMemVirtualAlloc(H + M2, K64, MEM_COMMIT, 0x283, 0x2404) == H + M2);
    CHECK(XMemVirtualAlloc(H, K64, MEM_RESET, 0x283, 0x2404) == H && H[5] == 0);
    CHECK(VirtualFree(H, 0, MEM_RELEASE));
    xl_mem_set_backing(nullptr);
    CHECK(stats().private_bytes_now == s0.private_bytes_now && stats().ranges_now == s0.ranges_now);
}

// ---------------------------------------------------------------------------------------------------------------
// Tests from the second audit (2026-11-29, xl-scratch\xmem-audit2: its repro programs, moved here). Each names its
// finding; the stale_* tests fail against a module whose release_range skips table_barrier (the audit's mutation).
static bool write64(void* p, uint64_t v) {
    __try {
        *static_cast<volatile uint64_t*>(p) = v;
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
static void spin(int n) {
    for (int i = 0; i < n; i++) _mm_pause();
}

// Alias writers into a non-mappable range race its release; the range that takes its table next must stay empty.
static void test_stale_alias(int seconds) {
    printf("audit 2, test gap: alias writers racing a release whose table is reused (%d s)\n", seconds);
    const size_t SZ = 4 << 20;   // 64 slots: a table of 4 KiB
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, M2, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    char* X = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    char* Y = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    CHECK(P && X && Y);
    if (!P || !X || !Y) return;
    VirtualFree(X, 0, MEM_RELEASE);
    VirtualFree(Y, 0, MEM_RELEASE);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> cycles{0}, aliases{0}, bad{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&, t] {
            uint64_t seed = 99 + t;
            while (!stop) {
                uint64_t r = rnd(seed);
                size_t n = 1 + (r >> 8) % 16, slot = 1 + (r >> 20) % (63 - n);   // slot 0 is never written by these
                xl_mem_alias(X + slot * K64, P + ((r >> 40) % 16) * K64, n);
                aliases++;
            }
        });
    }
    std::thread title([&] {
        uint64_t seed = 5;
        while (!stop) {
            char* A = static_cast<char*>(XMemVirtualAlloc(X, SZ, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
            if (!A) continue;
            xl_mem_alias(A, P, 1);   // its table exists
            spin(int(rnd(seed) % 400));
            VirtualFree(A, 0, MEM_RELEASE);   // the table goes to the pool
            char* B = static_cast<char*>(XMemVirtualAlloc(Y, SZ, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
            if (!B) continue;
            xl_mem_alias(B, P, 1);   // takes the table from the pool: only slot 0 is written, by this thread
            spin(int(rnd(seed) % 400));
            for (size_t i = 1; i < 64; i++) {
                xl_mem_info info{};
                if (!xl_mem_query(B + i * K64, &info) || info.state != XL_MEM_AT_NOTHING) bad++;
            }
            VirtualFree(B, 0, MEM_RELEASE);
            cycles++;
        }
    });
    Sleep(seconds * 1000);
    stop = true;
    title.join();
    for (auto& t : threads) t.join();
    printf("  %llu release cycles, %llu alias calls: stale writes into the next range %llu\n", cycles.load(), aliases.load(), bad.load());
    CHECK(bad == 0 && cycles > 100);
    VirtualFree(P, 0, MEM_RELEASE);
}

// Mappers, scatterers, aliasers and unmappers into a mappable range race its release; the next range taking its
// table must stay empty, and page references must balance.
static void test_stale_map(int seconds, bool cpu) {
    printf("audit 2, test gap: mapping calls racing a release whose table is reused, %s range (%d s)\n", cpu ? "CPU" : "GPU-only", seconds);
    const size_t SZ = 4 << 20;
    const DWORD protect = cpu ? PAGE_READWRITE : (PAGE_NOACCESS | 0x2000);
    const ULONGLONG flags = cpu ? (XMEM_CPU | XMEM_MAPPABLE) : (XMEM_GRAPHICS | XMEM_MAPPABLE);
    char* S = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));   // alias source
    char* X = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, kReserve64, flags, protect));
    char* Y = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, kReserve64, flags, protect));
    ULONG_PTR pages[64];
    ULONG_PTR n = 64;
    bool setup = S && X && Y && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) && n == 64;
    CHECK(setup);
    if (!setup) return;
    VirtualFree(X, 0, MEM_RELEASE);
    VirtualFree(Y, 0, MEM_RELEASE);
    xl_mem_stats start = stats();
    XMemMapPhysicalPages(S, 16, pages);
    xl_mem_stats s0 = stats();
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> cycles{0}, calls{0}, bad{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&, t] {
            uint64_t seed = 199 + t;
            while (!stop) {
                uint64_t r = rnd(seed);
                size_t slot = (r >> 20) % 60;
                switch (r % 4) {
                case 0: XMemMapPhysicalPages(X + slot * K64, 1 + (r >> 8) % 3, &pages[16 + (r >> 40) % 40]); break;
                case 1: {
                    PVOID where[2] = {X + slot * K64, X + ((slot + 7) % 60) * K64};
                    ULONG_PTR numbers[2] = {pages[16 + (r >> 40) % 40], pages[20 + (r >> 44) % 40]};
                    XMemMapPhysicalPagesScatter(where, 2, numbers);
                    break;
                }
                case 2: xl_mem_alias(X + slot * K64, S + ((r >> 40) % 14) * K64, 2); break;
                default: XMemMapPhysicalPages(X + slot * K64, 2, nullptr); break;
                }
                calls++;
            }
        });
    }
    std::thread title([&] {
        uint64_t seed = 5;
        while (!stop) {
            char* A = static_cast<char*>(XMemVirtualAlloc(X, SZ, kReserve64, flags, protect));
            if (!A) continue;
            spin(int(rnd(seed) % 2000));
            VirtualFree(A, 0, MEM_RELEASE);
            char* B = static_cast<char*>(XMemVirtualAlloc(Y, SZ, kReserve64, flags, protect));   // takes A's table from the pool
            if (!B) continue;
            spin(int(rnd(seed) % 400));
            for (size_t i = 0; i < 64; i++) {
                xl_mem_info info{};
                if (!xl_mem_query(B + i * K64, &info) || info.state != XL_MEM_AT_NOTHING) bad++;
            }
            VirtualFree(B, 0, MEM_RELEASE);
            cycles++;
        }
    });
    Sleep(seconds * 1000);
    stop = true;
    title.join();
    for (auto& t : threads) t.join();
    xl_mem_stats s1 = stats();
    bool balanced = s1.physical_pages_now == s0.physical_pages_now && s1.physical_pages_zombie == s0.physical_pages_zombie &&
                    s1.views_now == s0.views_now && s1.ranges_now == s0.ranges_now;
    XMemMapPhysicalPages(S, 16, nullptr);
    BOOL freed = XMemFreePhysicalPages(64, pages);
    VirtualFree(S, 0, MEM_RELEASE);
    xl_mem_stats s2 = stats();
    bool empty = freed && s2.physical_pages_now == start.physical_pages_now - 64 && s2.physical_pages_zombie == start.physical_pages_zombie &&
                 s2.views_now == start.views_now && s2.physical_chunks_now == start.physical_chunks_now - 2;
    printf("  %llu release cycles, %llu mapping calls: stale writes %llu; references %s; all freed %s\n", cycles.load(), calls.load(), bad.load(),
           balanced ? "balanced" : "DRIFTED", empty ? "yes" : "NO");
    CHECK(bad == 0 && balanced && empty && cycles > 100);
}

// Page-number holds and holds through alias addresses race allocate/free/reuse and chunk teardown.
static std::atomic<uint32_t> g_alloc_gen[4096];
static void test_holdrace(int seconds) {
    printf("audit 2: holds by number and by alias address racing allocation, free and chunk teardown (%d s)\n", seconds);
    xl_mem_stats s0 = stats();
    const int kTitles = 2;
    char* R[kTitles];
    char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    for (int t = 0; t < kTitles; t++) R[t] = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    std::atomic<ULONG_PTR> pub[64];
    for (auto& p : pub) p = 0;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> cycles{0}, holds{0}, faults{0}, reused{0}, wrong{0}, ahold{0}, afault{0}, awrong{0}, handles_bad{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kTitles; t++) {
        threads.emplace_back([&, t] {
            uint64_t seed = 7 + t;
            ULONG_PTR mine[32];
            while (!stop) {
                uint64_t r = rnd(seed);
                ULONG_PTR n = 1 + r % 32;
                if (!XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, mine) || !n) continue;
                for (ULONG_PTR i = 0; i < n; i++) {
                    uint32_t idx = index_of(mine[i]);
                    if (idx < 4096) g_alloc_gen[idx].fetch_add(1);
                }
                if (XMemMapPhysicalPages(R[t], n, mine)) {
                    for (ULONG_PTR i = 0; i < n; i++) at64(R[t] + i * K64) = mine[i];
                    if (r & 0x100) xl_mem_alias(G + (t * 32) * K64, R[t], n);   // aliases outlive the pages
                }
                for (ULONG_PTR i = 0; i < n; i++) pub[(r >> (16 + i)) % 64] = mine[i];
                spin(int((r >> 32) % 300));
                if (r & 0x200) {   // free while mapped (zombies), then unmap; or the other way round
                    XMemFreePhysicalPages(n, mine);
                    XMemMapPhysicalPages(R[t], 32, nullptr);
                } else {
                    XMemMapPhysicalPages(R[t], 32, nullptr);
                    XMemFreePhysicalPages(n, mine);
                }
                cycles++;
            }
        });
    }
    for (int t = 0; t < 3; t++) {
        threads.emplace_back([&, t] {
            uint64_t seed = 1234 + t;
            while (!stop) {
                uint64_t r = rnd(seed);
                ULONG_PTR number = pub[r % 64];
                if (!number) continue;
                char* p = static_cast<char*>(xl_mem_page_hold(number));
                if (!p) continue;
                holds++;
                uint32_t idx = index_of(number);
                uint32_t g1 = idx < 4096 ? g_alloc_gen[idx].load() : 0;
                uint64_t v = 0;
                if (!read64(p, &v)) faults++;
                else if (v && v != number) wrong++;   // a page only ever holds 0 or its own number
                for (int k = 0; k < 20; k++) {
                    spin(int((r >> 20) % 200));
                    if ((r >> 30) & 1) SwitchToThread();
                    if (!read64(p + 4096 * (k % 16), &v)) { faults++; break; }
                }
                if (!write64(p + 8, 0x77)) faults++;
                uint32_t g2 = idx < 4096 ? g_alloc_gen[idx].load() : 0;
                if (g2 - g1 > 1) reused++;   // allocated twice while held: handed out again under the hold
                xl_mem_page_unhold(number);
            }
        });
    }
    threads.emplace_back([&] {   // holds through alias addresses
        uint64_t seed = 4321;
        while (!stop) {
            uint64_t r = rnd(seed);
            xl_mem_info h{};
            if (!xl_mem_hold(G + (r % 64) * K64 + 16, &h)) continue;
            ahold++;
            uint64_t v = 0;
            DWORD f;
            if (!read64(static_cast<char*>(h.here) - h.page_offset, &v)) afault++;
            else if (v && v != (ULONG_PTR(h.page) + 0x1000) << 4) awrong++;
            if (!GetHandleInformation(static_cast<HANDLE>(h.section), &f)) handles_bad++;
            spin(int((r >> 20) % 200));
            if (!read64(static_cast<char*>(h.here), &v)) afault++;
            xl_mem_unhold(h.page);
        }
    });
    Sleep(seconds * 1000);
    stop = true;
    for (auto& t : threads) t.join();
    VirtualFree(G, 0, MEM_RELEASE);
    for (int t = 0; t < kTitles; t++) VirtualFree(R[t], 0, MEM_RELEASE);
    xl_mem_stats s1 = stats();
    bool clean = s1.physical_pages_now == s0.physical_pages_now && s1.physical_chunks_now == s0.physical_chunks_now &&
                 s1.physical_pages_zombie == s0.physical_pages_zombie && s1.holds_now == s0.holds_now && s1.views_now == s0.views_now;
    printf("  %llu title cycles; holds by number %llu: faults %llu, wrong %llu, handed out again %llu; by alias %llu: faults %llu, wrong %llu, "
           "dead handles %llu; %s\n", cycles.load(), holds.load(), faults.load(), wrong.load(), reused.load(), ahold.load(), afault.load(),
           awrong.load(), handles_bad.load(), clean ? "clean" : "NOT CLEAN");
    CHECK(!faults && !wrong && !reused && !afault && !awrong && !handles_bad && clean && holds > 0);
}

// The title's arrays (addresses and page numbers) live in mapped memory whose page another thread exchanges, in
// the same 2 MiB window (stripe) as the calls' targets: no deadlock.
static void test_arrays(int seconds) {
    printf("audit 2: page and address arrays in memory under exchange, same stripe (%d s)\n", seconds);
    xl_mem_stats s0 = stats();
    char* R0 = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    char* R = reinterpret_cast<char*>((uintptr_t(R0) + M2 - 1) & ~(M2 - 1));   // a whole 2 MiB window: one stripe
    ULONG_PTR twins[2], work[4];
    ULONG_PTR n = 2;
    XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, twins);
    n = 4;
    XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, work);
    for (int t = 0; t < 2; t++) {   // both twins hold the same arrays: addresses at +0, numbers at +256, a free list at +512
        XMemMapPhysicalPages(R, 1, &twins[t]);
        PVOID* where = reinterpret_cast<PVOID*>(R);
        ULONG_PTR* numbers = reinterpret_cast<ULONG_PTR*>(R + 256);
        where[0] = R + 3 * K64;
        where[1] = R + 5 * K64;
        numbers[0] = work[0];
        numbers[1] = work[1];
    }
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> a{0}, b{0};
    std::thread A([&] {
        PVOID* where = reinterpret_cast<PVOID*>(R);
        ULONG_PTR* numbers = reinterpret_cast<ULONG_PTR*>(R + 256);
        ULONG_PTR* out = reinterpret_cast<ULONG_PTR*>(R + 512);
        while (!stop) {
            XMemMapPhysicalPagesScatter(where, 2, numbers);
            XMemMapPhysicalPages(R + 8 * K64, 2, numbers);
            XMemMapPhysicalPagesScatter(where, 2, nullptr);
            xl_mem_pages_wrote(reinterpret_cast<uintptr_t*>(numbers), 2);
            ULONG_PTR count = 2;
            ULONG_PTR local[2];
            if (XMemAllocatePhysicalPages(MEM_64K_PAGES, &count, out) && count == 2) {
                local[0] = out[0];   // `out` may be exchanged right now: free what a single read gave (the rest is swept below)
                local[1] = out[1];
                XMemFreePhysicalPages(2, local);
            }
            a++;
        }
    });
    std::thread B([&] {
        int t = 0;
        while (!stop) {
            XMemMapPhysicalPages(R, 1, &twins[t ^= 1]);
            b++;
        }
    });
    uint64_t la = 0, lb = 0;
    int stuck = 0;
    for (int i = 0; i < seconds * 10; i++) {
        Sleep(100);
        uint64_t na = a, nb = b;
        stuck = (na == la || nb == lb) ? stuck + 1 : 0;
        la = na;
        lb = nb;
        if (stuck >= 20) {
            printf("  DEADLOCK: no progress for 2 s (caller %llu, exchanger %llu)\n", na, nb);
            fflush(stdout);
            TerminateProcess(GetCurrentProcess(), 3);
        }
    }
    stop = true;
    A.join();
    B.join();
    VirtualFree(R0, 0, MEM_RELEASE);
    std::vector<ULONG_PTR> sweep(4096);
    for (size_t i = 0; i < sweep.size(); i++) sweep[i] = (i + 0x1000) << 4;
    XMemFreePhysicalPages(sweep.size(), sweep.data());   // (refuses the numbers nobody holds: last error set)
    xl_mem_stats s1 = stats();
    printf("  no deadlock: caller loop %llu, exchanger loop %llu; left %llu pages, %llu chunks\n", a.load(), b.load(), s1.physical_pages_now,
           s1.physical_chunks_now);
    CHECK(s1.physical_pages_now == s0.physical_pages_now && s1.physical_chunks_now == s0.physical_chunks_now && a > 0 && b > 0);
}

// The put-back of a failed exchange failing too (two injected failures), and a run whose first unit fails.
static void test_lost() {
    printf("audit 2: an exchange whose new view and put-back both fail; a run with a failing first unit\n");
    if (lazy_mode()) {
        printf("  (lazy views: nothing to inject; skipped)\n");
        return;
    }
    xl_mem_stats s0 = stats();
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR p[6];
    ULONG_PTR n = 6;
    CHECK(R && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, p) && n == 6);
    CHECK(XMemMapPhysicalPages(R, 1, &p[0]) == R);
    at64(R) = 0xa0;
    uint64_t cursor = xl_mem_epoch();
    xl_mem_test_inject(XL_MEM_TEST_FAIL_MAP, 2);
    CHECK(!XMemMapPhysicalPages(R, 1, &p[1]));
    uint64_t v;
    xl_mem_info info{};
    CHECK(!read64(R, &v) && xl_mem_query(R, &info) && info.state == XL_MEM_AT_NOTHING);   // nothing is there now
    xl_mem_change c[8];
    bool was_lost;
    size_t got = xl_mem_changes(&cursor, c, 8, &was_lost);
    CHECK(got == 1 && c[0].what == XL_MEM_UNMAPPED && c[0].address == R && c[0].count == 1);
    CHECK(stats().views_now == s0.views_now);
    CHECK(XMemFreePhysicalPages(2, p));   // neither page is referenced any more
    CHECK(stats().physical_pages_zombie == s0.physical_pages_zombie && stats().physical_pages_now == s0.physical_pages_now + 4);
    CHECK(XMemMapPhysicalPages(R, 1, &p[2]) == R && read64(R, &v));
    CHECK(XMemMapPhysicalPages(R + K64, 2, &p[3]));   // R: p2, R+1: p3, R+2: p4
    ULONG_PTR run[2] = {p[5], p[2]};
    cursor = xl_mem_epoch();
    xl_mem_test_inject(XL_MEM_TEST_FAIL_MAP, 1);
    CHECK(!XMemMapPhysicalPages(R + K64, 2, run));   // unit 0 fails and is put back (p3), unit 1 changes to p2
    CHECK(xl_mem_query(R + K64, &info) && info.page == index_of(p[3]) && read64(R + K64, &v));
    CHECK(xl_mem_query(R + 2 * K64, &info) && info.page == index_of(p[2]));
    got = xl_mem_changes(&cursor, c, 8, &was_lost);
    CHECK(got == 1 && c[0].address == R + 2 * K64);
    CHECK(XMemMapPhysicalPages(R, 64, nullptr) && XMemFreePhysicalPages(4, &p[2]) && VirtualFree(R, 0, MEM_RELEASE));
    xl_mem_stats s2 = stats();
    CHECK(s2.physical_pages_now == s0.physical_pages_now && s2.physical_chunks_now == s0.physical_chunks_now && s2.views_now == s0.views_now &&
          s2.physical_pages_zombie == s0.physical_pages_zombie);
}

// Journal readers against concurrent writers: entries well formed and in order.
static void test_journal_race(int seconds) {
    printf("audit 2: journal readers against four writers (%d s)\n", seconds);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> written{0}, read{0}, malformed{0}, order{0}, lost_n{0};
    const int kWriters = 4;
    std::vector<std::thread> threads;
    for (int t = 0; t < kWriters; t++) {
        threads.emplace_back([&, t] {
            uint64_t k = 0;
            while (!stop) {
                k++;
                xl_mem_wrote(reinterpret_cast<void*>((uint64_t(t + 1) << 60) | (k << 4)), (uint64_t(t + 1) << 60) | (k << 4) | 1);
                written++;
                if (!(k & 0xfff)) SwitchToThread();
            }
        });
    }
    for (int rdr = 0; rdr < 2; rdr++) {
        threads.emplace_back([&] {
            uint64_t cursor = xl_mem_epoch(), last_seq = 0;
            xl_mem_change c[256];
            while (!stop) {
                bool lost = false;
                uint64_t before = cursor;
                size_t n = xl_mem_changes(&cursor, c, 256, &lost);
                if (lost) lost_n++;
                if (cursor < before && !lost) order++;
                for (size_t i = 0; i < n; i++) {
                    if (last_seq && c[i].sequence <= last_seq && !lost) order++;
                    last_seq = c[i].sequence;
                    if (c[i].what != XL_MEM_WRITTEN || c[i].count != (uint64_t(c[i].address) | 1) || c[i].page != ~0u) malformed++;
                }
                read += n;
            }
        });
    }
    Sleep(seconds * 1000);
    stop = true;
    for (auto& t : threads) t.join();
    printf("  %llu entries written, %llu read (%llu times lost): malformed %llu, out of order %llu\n", written.load(), read.load(), lost_n.load(),
           malformed.load(), order.load());
    CHECK(!malformed && !order && read > 0);
}

// First aliases into a range without a table from several threads at once: one table, no write lost, none leaked.
static void test_ensure_race(int seconds) {
    printf("audit 2: first aliases into a range without a table, six threads at once (%d s)\n", seconds);
    const size_t SZ = 64 << 20;
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, M2, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    xl_mem_stats s0 = stats();
    std::atomic<char*> target{nullptr};
    std::atomic<int> go{0}, done{0};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> lost_writes{0}, cycles{0};
    const int kThreads = 6;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; t++) {
        threads.emplace_back([&, t] {
            int seen = 0;
            while (!stop) {
                int g = go.load();
                if (g == seen) {
                    _mm_pause();
                    continue;
                }
                seen = g;
                if (stop) break;
                xl_mem_alias(target.load() + size_t(t) * 8 * K64, P, 8);
                done++;
            }
        });
    }
    ULONGLONG end = GetTickCount64() + ULONGLONG(seconds) * 1000;
    while (GetTickCount64() < end) {
        char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
        if (!G) continue;
        target = G;
        done = 0;
        go++;
        while (done.load() != kThreads) _mm_pause();
        for (int t = 0; t < kThreads; t++) {
            for (int k = 0; k < 8; k++) {
                xl_mem_info info{};
                if (!xl_mem_query(G + (size_t(t) * 8 + k) * K64, &info) || info.state != XL_MEM_AT_ALIAS || info.here != P + k * K64) lost_writes++;
            }
        }
        VirtualFree(G, 0, MEM_RELEASE);
        cycles++;
    }
    stop = true;
    go++;
    for (auto& t : threads) t.join();
    xl_mem_stats s1 = stats();
    printf("  %llu ranges: alias writes lost %llu; tables in use %+lld KiB\n", cycles.load(), lost_writes.load(),
           (long long)(s1.table_bytes - s0.table_bytes) / 1024);
    CHECK(!lost_writes && s1.table_bytes == s0.table_bytes && cycles > 0);
    VirtualFree(P, 0, MEM_RELEASE);
}

// Threads that alias and end (their writer slot goes) while ranges are released: no crash.
static void test_writer_exit(int seconds) {
    printf("audit 2: aliasing threads that start and end while aliased ranges are released (%d s)\n", seconds);
    const size_t SZ = 4 << 20;
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, M2, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    char* X = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    VirtualFree(X, 0, MEM_RELEASE);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> cycles{0}, spawned{0};
    std::thread title([&] {
        while (!stop) {
            char* A = static_cast<char*>(XMemVirtualAlloc(X, SZ, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
            if (!A) continue;
            xl_mem_alias(A, P, 1);
            spin(100);
            VirtualFree(A, 0, MEM_RELEASE);
            cycles++;
        }
    });
    std::vector<std::thread> spawners;
    for (int k = 0; k < 3; k++) {
        spawners.emplace_back([&] {
            while (!stop) {
                std::thread t([&] {
                    for (int i = 0; i < 50; i++) xl_mem_alias(X + (i % 60) * K64, P, 2);
                });
                t.join();
                spawned++;
            }
        });
    }
    Sleep(seconds * 1000);
    stop = true;
    title.join();
    for (auto& t : spawners) t.join();
    printf("  %llu release cycles while %llu aliasing threads started and ended\n", cycles.load(), spawned.load());
    CHECK(cycles > 0 && spawned > 0);
    VirtualFree(P, 0, MEM_RELEASE);
}

// Finding 4: two threads commit different 4 KiB pieces of the same 64 KiB page at once; the count stays exact.
static void test_commit_race() {
    printf("audit 2 #4: two threads commit pieces of the same 64 KiB page at once\n");
    const size_t SZ = 64 << 20;
    xl_mem_stats s0 = stats();
    char* E = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, kReserve64, XMEM_CPU, PAGE_READWRITE));
    std::atomic<int> go{0}, done{0};
    std::atomic<bool> stop{false};
    std::thread other([&] {
        int seen = 0;
        while (!stop) {
            int g = go.load();
            if (g == seen) {
                _mm_pause();
                continue;
            }
            seen = g;
            if (stop) break;
            XMemVirtualAlloc(E + size_t(g - 1) * K64 + 8192, 4096, MEM_COMMIT, XMEM_CPU, PAGE_READWRITE);
            done = g;
        }
    });
    for (int i = 0; i < 1024; i++) {
        go = i + 1;
        XMemVirtualAlloc(E + size_t(i) * K64, 4096, MEM_COMMIT, XMEM_CPU, PAGE_READWRITE);
        while (done.load() != i + 1) _mm_pause();
    }
    stop = true;
    go = 100000;
    other.join();
    uint64_t counted = stats().private_bytes_now - s0.private_bytes_now;
    VirtualFree(E, SZ, MEM_DECOMMIT);
    uint64_t after = stats().private_bytes_now - s0.private_bytes_now;
    VirtualFree(E, 0, MEM_RELEASE);
    printf("  64 MiB committed in 1024 pages by two threads: counted %llu KiB; after decommitting all %llu KiB\n", counted >> 10, after >> 10);
    CHECK(counted == SZ && after == 0 && stats().private_bytes_now == s0.private_bytes_now);
}

// Finding 3: an unhold without a hold must not take a reference that is not there.
static void test_unhold_misuse() {
    printf("audit 2 #3: xl_mem_page_unhold / xl_mem_unhold without a hold\n");
    xl_mem_stats s0 = stats();
    ULONG_PTR page, n = 1;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, &page) && n == 1);
    xl_mem_page_unhold(page);   // no hold was taken
    xl_mem_unhold(index_of(page));
    xl_mem_stats s1 = stats();
    void* here = xl_mem_page_here(page);
    CHECK(here && s1.holds_now == s0.holds_now);
    CHECK(XMemFreePhysicalPages(1, &page));
    xl_mem_stats s2 = stats();
    printf("  holds %llu -> %llu; after the free: pages %llu (was %llu), zombies %llu\n", s0.holds_now, s1.holds_now, s2.physical_pages_now,
           s0.physical_pages_now, s2.physical_pages_zombie);
    CHECK(s2.physical_pages_now == s0.physical_pages_now && s2.physical_pages_zombie == s0.physical_pages_zombie &&
          s2.physical_chunks_now == s0.physical_chunks_now);
}

// Finding 5: physical_pages_zombie never shows an absurd value while frees-while-mapped race the unmaps.
static void test_zombie_counter(int seconds) {
    printf("audit 2 #5: the zombie counter while frees race the unmaps that release (%d s)\n", seconds);
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_GRAPHICS | XMEM_MAPPABLE, PAGE_NOACCESS | 0x2000));
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> cycles{0}, wild{0}, samples{0};
    std::atomic<int> phase{0};
    ULONG_PTR pages[32];
    std::thread unmapper([&] {
        while (!stop) {
            if (phase.load() == 1) {
                XMemMapPhysicalPages(R, 32, nullptr);
                phase = 2;
            }
        }
    });
    std::thread sampler([&] {
        while (!stop) {
            if (stats().physical_pages_zombie > 1000000) wild++;
            samples++;
        }
    });
    ULONGLONG end = GetTickCount64() + ULONGLONG(seconds) * 1000;
    while (GetTickCount64() < end) {
        ULONG_PTR n = 32;
        if (!XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) || n != 32) continue;
        XMemMapPhysicalPages(R, 32, pages);
        phase = 1;   // the other thread unmaps while this one frees
        XMemFreePhysicalPages(32, pages);
        while (phase.load() != 2) _mm_pause();
        phase = 0;
        cycles++;
    }
    stop = true;
    unmapper.join();
    sampler.join();
    VirtualFree(R, 0, MEM_RELEASE);
    printf("  %llu cycles, %llu samples: absurd %llu; zombies now %llu\n", cycles.load(), samples.load(), wild.load(), stats().physical_pages_zombie);
    CHECK(!wild && !stats().physical_pages_zombie && cycles > 0);
}

// Children: runs of this program with another environment (lazy views; a log of its own) or that must end.
static DWORD run_child(const char* mode, const wchar_t* env_name, const wchar_t* env_value, DWORD timeout_ms, bool* timed_out) {
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 64];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    swprintf_s(cmd, L"\"%s\" child %hs", exe, mode);
    wchar_t old[MAX_PATH] = L"";
    bool had = env_name && GetEnvironmentVariableW(env_name, old, MAX_PATH) > 0;
    if (env_name) SetEnvironmentVariableW(env_name, env_value);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    BOOL started = CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    if (env_name) SetEnvironmentVariableW(env_name, had ? old : nullptr);
    *timed_out = false;
    if (!started) return 0xffffffff;
    DWORD code = 0xffffffff;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT) {
        *timed_out = true;
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code;
}

// Finding 6 (child, lazy views on): the host refuses the view once on first touch; the touch must still work.
static int child_lazyfail() {
    if (!lazy_mode()) return 2;
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR page, n = 1;
    XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, &page);
    XMemMapPhysicalPages(R, 1, &page);
    xl_mem_test_inject(XL_MEM_TEST_FAIL_MAP, 1);
    uint64_t v;
    bool first = read64(R, &v);
    xl_mem_test_inject(XL_MEM_TEST_FAIL_MAP, 0);
    XMemMapPhysicalPages(R, 1, nullptr);
    XMemFreePhysicalPages(1, &page);
    VirtualFree(R, 0, MEM_RELEASE);
    return first ? 0 : 1;
}
static void test_lazyfail() {
    printf("audit 2 #6: lazy views, the host refuses the view on first touch once\n");
    bool timed_out;
    DWORD code = run_child("lazyfail", L"GULFSTREAM_XMEM_LAZY", L"1", 20000, &timed_out);
    printf("  child: exit code %lu%s (0: the touch read after a retry; 1: the fault reached the title)\n", code, timed_out ? " (TIMED OUT)" : "");
    CHECK(code == 0 && !timed_out);
}

// Finding 7 (child): a release waits in the writers' barrier for a suspended writer when the process exits; the
// exit must not hang on the writers' lock, and the end line must be in the log.
static int child_exit_stuck() {
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    char* X = static_cast<char*>(XMemVirtualAlloc(nullptr, size_t(4) << 30, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    char* Z = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    xl_mem_alias(Z, P, 1);   // this (the exiting) thread has a writer slot now
    xl_mem_alias(X, P, 1);
    static std::atomic<bool> released;
    static char* args[2];
    args[0] = X;
    args[1] = P;
    HANDLE w = CreateThread(nullptr, 0, [](void*) -> DWORD {
        for (;;) xl_mem_alias(args[0], args[1], 60000);
    }, nullptr, 0, nullptr);
    Sleep(50);
    SuspendThread(w);
    std::thread([=] {
        VirtualFree(X, 0, MEM_RELEASE);
        released = true;
    }).detach();
    Sleep(300);
    ExitProcess(released ? 5 : 0);   // 5: the writer was between two calls (no barrier wait): the parent tries again
}
static void test_exit_stuck() {
    printf("audit 2 #7: process exit while a release waits in the writers' barrier\n");
    wchar_t log[MAX_PATH];
    GetTempPathW(MAX_PATH, log);
    wcscat_s(log, L"xmem_exit_test.log");
    DWORD code = 5;
    bool timed_out = false;
    for (int attempt = 0; attempt < 4 && code == 5 && !timed_out; attempt++) {
        DeleteFileW(log);
        code = run_child("exit_stuck", L"GULFSTREAM_LOG", log, 15000, &timed_out);
    }
    bool end_line = false;
    HANDLE f = CreateFileW(log, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        static char text[1 << 16];
        DWORD got = 0;
        ReadFile(f, text, sizeof text - 1, &got, nullptr);
        text[got] = 0;
        end_line = strstr(text, "xmem (end)") != nullptr;
        CloseHandle(f);
    }
    DeleteFileW(log);
    printf("  child: exit code %lu%s, end line in its log: %s\n", code, timed_out ? " (HUNG: killed after 15 s)" : "", end_line ? "yes" : "NO");
    CHECK(!timed_out && code == 0 && end_line);
}

// Finding 8: a reader that finds the directory's version odd (a writer stopped in the middle) must let that writer
// run. Reader and writer share one processor; the reader has the higher priority and wakes up at random points of
// the writer's work: without a yield it spins until the host's starvation boost (seconds).
static void test_version_spin(int seconds) {
    printf("audit 2 #8: a reader at high priority while a writer at idle priority is in the middle of the directory (%d s)\n", seconds);
    std::vector<char*> many(4000);
    for (char*& p : many) p = static_cast<char*>(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE));
    std::sort(many.begin(), many.end());
    char* hole = many[0];   // the writer's range goes in front of all others: every add and remove moves the whole directory
    VirtualFree(hole, 0, MEM_RELEASE);
    char* probe = many[2000];
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> cycles{0};
    std::thread writer([&] {
        SetThreadAffinityMask(GetCurrentThread(), 2);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
        while (!stop) {
            char* p = static_cast<char*>(XMemVirtualAlloc(hole, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE));
            if (p) VirtualFree(p, 0, MEM_RELEASE);
            cycles++;
        }
    });
    double worst = 0, worst_spun = 0;
    uint64_t queries = 0;
    std::thread reader([&] {
        SetThreadAffinityMask(GetCurrentThread(), 2);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        double end = now() + seconds;
        while (now() < end) {
            LARGE_INTEGER due;
            due.QuadPart = -int64_t(1000 + (queries * 7919) % 3000);   // 100 to 400 us: wake up at a random point of the writer's work
            if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
            else Sleep(1);
            ULONG64 ran0 = 0, ran1 = 0;
            QueryThreadCycleTime(GetCurrentThread(), &ran0);
            const uint64_t tsc0 = __rdtsc();
            double t = now();
            xl_mem_info info;
            xl_mem_query(probe, &info);
            double took = now() - t;
            QueryThreadCycleTime(GetCurrentThread(), &ran1);
            const uint64_t tsc1 = __rdtsc();
            if (took > worst) worst = took;
            // The share of the query's time the reader itself ran: ~1 when it spun, small when the PC gave its processor
            // to someone else (an Idle-priority build on a busy PC).
            const double share = tsc1 > tsc0 ? (double)(ran1 - ran0) / (double)(tsc1 - tsc0) : 0;
            if (share > 0.5 && took > worst_spun) worst_spun = took;
            queries++;
        }
        if (timer) CloseHandle(timer);
    });
    reader.join();
    stop = true;
    writer.join();
    for (size_t i = 1; i < many.size(); i++) VirtualFree(many[i], 0, MEM_RELEASE);
    printf("  %llu queries, %llu writer cycles: the slowest query %.3f ms, the slowest the reader spent running %.3f ms\n",
           queries, cycles.load(), worst * 1e3, worst_spun * 1e3);
    // Before the fix 2.6 s, spinning until the host's starvation boost; after it 0.03-0.3 ms. What is checked is the
    // spinning (a query the reader itself was running for), not the wall time: on a loaded PC a query may wait for the
    // processor without any fault of the directory.
    CHECK(worst_spun < 0.01 && worst < 2.0);
}

// Finding 9: a hold that fails gives no pointer; test injection is off unless the harness's switch is set.
static void test_contracts() {
    printf("audit 2 #9/#10: hold without a page gives no pointer; injection needs its switch; an alias that changes nothing\n");
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, M2, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    xl_mem_info info{};
    CHECK(P && !xl_mem_hold(P + 16, &info) && info.state == XL_MEM_AT_PRIVATE && info.here == nullptr && info.range_base == P);
    // injection without GULFSTREAM_XMEM_TEST: nothing happens
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR page, n = 1;
    CHECK(R && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, &page) && n == 1);
    if (!lazy_mode()) {
        SetEnvironmentVariableW(L"GULFSTREAM_XMEM_TEST", nullptr);
        xl_mem_test_inject(XL_MEM_TEST_FAIL_MAP, 1);
        CHECK(XMemMapPhysicalPages(R, 1, &page) == R);
        SetEnvironmentVariableW(L"GULFSTREAM_XMEM_TEST", L"1");
        CHECK(XMemMapPhysicalPages(R, 1, nullptr) == R);
        xl_mem_test_inject(XL_MEM_TEST_FAIL_MAP, 1);
        CHECK(!XMemMapPhysicalPages(R, 1, &page));
    }
    // #10: an alias that writes what is there already is no change: no journal entry
    char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    CHECK(G && xl_mem_alias(G, P, 4));
    uint64_t cursor = xl_mem_epoch();
    CHECK(xl_mem_alias(G, P, 4));
    xl_mem_change c[4];
    bool lost;
    CHECK(xl_mem_changes(&cursor, c, 4, &lost) == 0);
    CHECK(XMemFreePhysicalPages(1, &page));
    CHECK(VirtualFree(G, 0, MEM_RELEASE) && VirtualFree(R, 0, MEM_RELEASE) && VirtualFree(P, 0, MEM_RELEASE));
}

// #10: XMemVirtualQuery of a range released meanwhile (its table reused by a range that maps everything) must
// never say "committed" for a range that never mapped anything.
static void test_query_reuse(int seconds) {
    printf("audit 2 #10: XMemVirtualQuery racing a release whose table is reused (%d s)\n", seconds);
    const size_t SZ = 4 << 20;
    char* X = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    char* Y = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR pages[64];
    ULONG_PTR n = 64;
    CHECK(X && Y && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) && n == 64);
    VirtualFree(X, 0, MEM_RELEASE);
    VirtualFree(Y, 0, MEM_RELEASE);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> wrong{0}, queries{0}, cycles{0};
    std::thread title([&] {
        while (!stop) {
            char* A = static_cast<char*>(XMemVirtualAlloc(X, SZ, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));   // never maps
            if (A) VirtualFree(A, 0, MEM_RELEASE);
            char* B = static_cast<char*>(XMemVirtualAlloc(Y, SZ, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));   // A's table
            if (!B) continue;
            XMemMapPhysicalPages(B, 64, pages);
            XMemMapPhysicalPages(B, 64, nullptr);
            VirtualFree(B, 0, MEM_RELEASE);
            cycles++;
        }
    });
    std::vector<std::thread> askers;
    for (int t = 0; t < 2; t++) {
        askers.emplace_back([&, t] {
            uint64_t seed = 31 + t;
            while (!stop) {
                XMEM_BASIC_INFORMATION q{};
                if (XMemVirtualQuery(GetCurrentProcess(), X + (rnd(seed) % 64) * K64, &q) && q.XMemFlags == (XMEM_CPU | XMEM_MAPPABLE) &&
                    (q.State & MEM_COMMIT))
                    wrong++;
                queries++;
            }
        });
    }
    Sleep(seconds * 1000);
    stop = true;
    title.join();
    for (auto& t : askers) t.join();
    printf("  %llu cycles, %llu queries of the range that never maps: 'committed' answers %llu\n", cycles.load(), queries.load(), wrong.load());
    CHECK(!wrong && cycles > 0);
    XMemFreePhysicalPages(64, pages);
}

// ---------------------------------------------------------------------------------------------------------------
// Third audit (2026-11-29; repros in xl-scratch\xmem-audit3): each test names its finding and failed before the fix.

// Children with an environment of their own (several variables) and a log of their own; started without waiting
// when `wait` is false (then *process receives the handle).
static DWORD run_child_env(const char* args, std::vector<std::pair<const wchar_t*, std::wstring>> env, DWORD timeout_ms, bool* timed_out,
                           HANDLE* process = nullptr) {
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 128];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    swprintf_s(cmd, L"\"%s\" child %hs", exe, args);
    std::vector<std::pair<const wchar_t*, std::wstring>> old;
    for (auto& e : env) {
        wchar_t v[MAX_PATH] = L"";
        DWORD n = GetEnvironmentVariableW(e.first, v, MAX_PATH);
        old.push_back({e.first, n ? std::wstring(v) : std::wstring(L"\x1")});
        SetEnvironmentVariableW(e.first, e.second.c_str());
    }
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    BOOL started = CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    for (auto& e : old) SetEnvironmentVariableW(e.first, e.second == L"\x1" ? nullptr : e.second.c_str());
    if (timed_out) *timed_out = false;
    if (!started) return 0xffffffff;
    CloseHandle(pi.hThread);
    if (process) {
        *process = pi.hProcess;
        return 0;
    }
    DWORD code = 0xffffffff;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT) {
        if (timed_out) *timed_out = true;
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return code;
}
static std::wstring temp_file(const wchar_t* name) {
    wchar_t path[MAX_PATH];
    GetTempPathW(MAX_PATH, path);
    wcscat_s(path, name);
    return path;
}
static std::string read_text(const std::wstring& path) {
    std::string text;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return text;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    text.resize(size_t(size.QuadPart));
    DWORD got = 0;
    if (!text.empty()) ReadFile(f, &text[0], DWORD(text.size()), &got, nullptr);
    text.resize(got);
    CloseHandle(f);
    return text;
}
static size_t count_of(const std::string& text, const char* what) {
    size_t n = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) n++;
    return n;
}

// #1: RELEASING of a replaced piece of the title's placeholder: the memory must still be there in the callback.
static int g_piece_readable = -1;
static void on_piece(void*, uint32_t what, const xl_mem_range* r) {
    uint64_t v = 0;
    if (what == XL_MEM_RANGE_RELEASING) g_piece_readable = read64(r->base, &v) && v == 0x1122334455667788ull;
}
static void test_piece_releasing() {
    printf("audit 3 #1: RELEASING of a committed piece of the title's placeholder comes while its memory is there\n");
    char* W = static_cast<char*>(XMemVirtualAlloc(nullptr, 8 << 20, 0x42000, 7, PAGE_NOACCESS));
    CHECK(W && VirtualFree(W, 2 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    char* A = static_cast<char*>(XMemVirtualAlloc(W, 2 << 20, 0x20400000 | MEM_COMMIT | MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, 7, 0x22004));
    CHECK(A == W);
    if (A != W) return;
    at64(A) = 0x1122334455667788ull;
    xl_mem_stats s0 = stats();
    xl_mem_on_range(on_piece, nullptr);
    CHECK(VirtualFree(A, 2 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    xl_mem_on_range(nullptr, nullptr);
    MEMORY_BASIC_INFORMATION m{};
    VirtualQuery(A, &m, sizeof m);
    printf("  memory readable with its value in RELEASING: %d; afterwards the piece is a placeholder again: %s\n", g_piece_readable,
           m.State == MEM_RESERVE ? "yes" : "NO");
    CHECK(g_piece_readable == 1 && m.State == MEM_RESERVE && stats().private_bytes_now == s0.private_bytes_now - (2 << 20));
    // the piece can be taken again (it is a placeholder of exactly its size)
    char* B = static_cast<char*>(XMemVirtualAlloc(W, 2 << 20, 0x20400000 | MEM_COMMIT | MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, 7, 0x22004));
    CHECK(B == W && VirtualFree(B, 2 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    VirtualFree(W, 0, MEM_RELEASE);
}

// #2 (child, GULFSTREAM_TITLE_MB=64): a commit of memory that is committed already adds nothing and is not refused.
static int child_recommit() {
    int bad = 0;
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 48 << 20, 0x20003000, 0x283, 0x2404));   // section, 48 of 64 MiB
    bad += !P || XMemVirtualAlloc(P, 32 << 20, MEM_COMMIT, 0x283, 0x2404) != P;
    bad += !VirtualFree(P + (4 << 20), 4 << 20, MEM_DECOMMIT);   // 44 MiB held: a commit over 8 MiB of which 4 are new
    bad += XMemVirtualAlloc(P, 8 << 20, MEM_COMMIT, 0x283, 0x2404) != P;
    xl_mem_budget b{};
    xl_mem_get_budget(&b);
    bad += b.title_now != (48ull << 20) || b.refused_calls != 0;
    VirtualFree(P, 0, MEM_RELEASE);
    char* Q = static_cast<char*>(XMemVirtualAlloc(nullptr, 48 << 20, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    bad += !Q || XMemVirtualAlloc(Q, 32 << 20, MEM_COMMIT, XMEM_CPU, PAGE_READWRITE) != Q;
    bad += !VirtualFree(Q + (4 << 20), 4 << 20, MEM_DECOMMIT);
    bad += XMemVirtualAlloc(Q, 8 << 20, MEM_COMMIT, XMEM_CPU, PAGE_READWRITE) != Q;
    // more than is left is still refused: 20 MiB new with 16 MiB free
    bad += !VirtualFree(Q + (8 << 20), 20 << 20, MEM_DECOMMIT);   // 28 MiB held, 36 free
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 20 << 20, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));   // 16 free
    bad += !R || XMemVirtualAlloc(Q, 28 << 20, MEM_COMMIT, XMEM_CPU, PAGE_READWRITE) != nullptr;
    xl_mem_get_budget(&b);
    bad += b.title_now != (48ull << 20) || b.refused_calls != 1;
    VirtualFree(R, 0, MEM_RELEASE);
    VirtualFree(Q, 0, MEM_RELEASE);
    xl_mem_get_budget(&b);
    bad += b.title_now != 0;
    return bad;
}
// #2 (child, GULFSTREAM_TITLE_MB=256): concurrent allocations, commits and recommits never take the title above its limit.
static int child_limit_race() {
    const uint64_t limit = 256ull << 20;
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; t++) {
        threads.emplace_back([&, t] {
            uint64_t seed = 1000 + t;
            std::vector<ULONG_PTR> pages(1024);
            while (!stop) {
                uint64_t r = rnd(seed);
                if (r & 1) {
                    ULONG_PTR n = 1 + (r >> 8) % 1000;
                    if (XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n) XMemFreePhysicalPages(n, pages.data());
                } else {
                    const bool sec = (r & 2) != 0;
                    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, (1 + (r >> 8) % 40) << 20, sec ? 0x20003000 : (MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES),
                                                                  sec ? 0x283 : XMEM_CPU, sec ? 0x2404 : PAGE_READWRITE));
                    if (P) {
                        VirtualFree(P, 4 << 20, MEM_DECOMMIT);
                        XMemVirtualAlloc(P, 4 << 20, MEM_COMMIT, sec ? 0x283 : XMEM_CPU, sec ? 0x2404 : PAGE_READWRITE);
                        XMemVirtualAlloc(P, 1 << 20, MEM_COMMIT, sec ? 0x283 : XMEM_CPU, sec ? 0x2404 : PAGE_READWRITE);   // committed already
                        VirtualFree(P, 0, MEM_RELEASE);
                    }
                }
            }
        });
    }
    uint64_t over = 0;
    double end = now() + 2;
    while (now() < end) {
        xl_mem_budget b;
        xl_mem_get_budget(&b);
        over += b.title_now > limit;
    }
    stop = true;
    for (auto& t : threads) t.join();
    xl_mem_budget b;
    xl_mem_get_budget(&b);
    return int(over > 0) + int(b.title_peak > limit) + int(b.title_now != 0) + int(xl_mem_audit() != 0);
}
static void test_recommit() {
    printf("audit 3 #2: a commit of committed memory is charged only for what is new (children with a small partition)\n");
    bool timed_out;
    std::wstring log = temp_file(L"xmem_a3_recommit.log");
    DWORD code = run_child_env("recommit", {{L"GULFSTREAM_TITLE_MB", L"64"}, {L"GULFSTREAM_LOG", log}}, 30000, &timed_out);
    printf("  recommit near the limit (sections and private memory): %lu checks failed%s\n", code, timed_out ? " (TIMED OUT)" : "");
    CHECK(code == 0 && !timed_out);
    code = run_child_env("limit_race", {{L"GULFSTREAM_TITLE_MB", L"256"}, {L"GULFSTREAM_LOG", log}}, 30000, &timed_out);
    printf("  six threads racing at the limit for 2 s: %lu checks failed (above the limit, peak, left over, audit)%s\n", code,
           timed_out ? " (TIMED OUT)" : "");
    CHECK(code == 0 && !timed_out);
    DeleteFileW(log.c_str());
}

// #3: the audit while a RELEASING callback waits, and against churn; a real mismatch (injected) is still found.
static HANDLE g_cb_in, g_cb_leave;
static size_t g_audit_in_cb = 99;
static void on_waiting(void*, uint32_t what, const xl_mem_range* r) {
    if (what == XL_MEM_RANGE_RELEASING && r->range_section) {
        g_audit_in_cb = xl_mem_audit();   // asked from inside the call: skipped (0), at once
        SetEvent(g_cb_in);
        WaitForSingleObject(g_cb_leave, 10000);
    }
}
static void test_audit_in_flight() {
    printf("audit 3 #3: the audit while calls are in flight (a waiting RELEASING callback; churn), and a real mismatch\n");
    g_cb_in = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_cb_leave = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, 0x20003000, 0x283, 0x2404));
    CHECK(P && xl_mem_audit() == 0);
    xl_mem_on_range(on_waiting, nullptr);
    std::thread title([&] { VirtualFree(P, 0, MEM_RELEASE); });
    WaitForSingleObject(g_cb_in, 10000);
    size_t during = xl_mem_audit();
    SetEvent(g_cb_leave);
    title.join();
    xl_mem_on_range(nullptr, nullptr);
    size_t after = xl_mem_audit();
    xl_mem_test_inject(XL_MEM_TEST_SKEW, 1);
    size_t real = xl_mem_audit();
    xl_mem_test_inject(XL_MEM_TEST_SKEW, 0);
    printf("  while RELEASING waits: %zu mismatches (inside the callback %zu); after: %zu; with one view too many at rest: %zu\n", during,
           g_audit_in_cb, after, real);
    CHECK(during == 0 && g_audit_in_cb == 0 && after == 0 && real == 1);
    CloseHandle(g_cb_in);
    CloseHandle(g_cb_leave);
    // churn: pages in large batches, pools, zombies ended by unholds, mappings; with pauses, so that the audit finds
    // moments without a call in flight (`gaps`), or without (then every pass may be skipped, never wrong)
    for (int phase = 0; phase < 3; phase++) {
        const bool gaps = phase > 0, skew = phase == 2;
        std::atomic<bool> stop{false};
        std::vector<std::thread> threads;
        char* M = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
        for (int t = 0; t < 2; t++) {
            threads.emplace_back([&, t] {
                std::vector<ULONG_PTR> pages(8192);
                uint64_t seed = 7 + t;
                while (!stop) {
                    ULONG_PTR n = 1024 + rnd(seed) % 7000;
                    if (XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n) {
                        XMemMapPhysicalPages(M + t * (32 << 20), 16, pages.data());
                        XMemMapPhysicalPages(M + t * (32 << 20), 16, nullptr);
                        XMemFreePhysicalPages(n, pages.data());
                    }
                    if (gaps) Sleep(1);
                }
            });
        }
        threads.emplace_back([&] {
            while (!stop) {
                char* Q = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, 0x20003000, 0x283, 0x2404));
                if (Q) VirtualFree(Q, 0, MEM_RELEASE);
                void* B = XMemAllocDefault(1000, MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_HEAP_CACHEABLE, XALLOC_PAGESIZE_4KB, XALLOC_ALIGNMENT_16, 0));
                XMemFreeDefault(B, MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_HEAP_CACHEABLE, XALLOC_PAGESIZE_4KB, XALLOC_ALIGNMENT_16, 0));
                if (gaps) Sleep(1);
            }
        });
        threads.emplace_back([&] {
            ULONG_PTR pages[64];
            while (!stop) {
                ULONG_PTR n = 64;
                if (XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages) && n) {
                    for (ULONG_PTR i = 0; i < n; i++) xl_mem_page_hold(pages[i]);
                    XMemFreePhysicalPages(n, pages);
                    for (ULONG_PTR i = 0; i < n; i++) xl_mem_page_unhold(pages[i]);
                }
                if (gaps) Sleep(1);
            }
        });
        if (skew) xl_mem_test_inject(XL_MEM_TEST_SKEW, 1);
        uint64_t audits = 0, with = 0, wrong = 0;
        double end = now() + 2;
        while (now() < end) {
            size_t bad = xl_mem_audit();
            audits++;
            with += bad != 0;
            wrong += skew ? bad > 1 : bad != 0;
        }
        xl_mem_test_inject(XL_MEM_TEST_SKEW, 0);
        stop = true;
        for (auto& t : threads) t.join();
        VirtualFree(M, 0, MEM_RELEASE);
        printf("  churn %s%s, 2 s: %llu audits, %llu reported a mismatch, %llu of them wrongly\n", gaps ? "with pauses" : "flat out",
               skew ? ", one view too many injected" : "", audits, with, wrong);
        CHECK(wrong == 0);
        if (skew) CHECK(with > 0);   // the audit still runs under churn and finds a real mismatch
    }
    CHECK(xl_mem_audit() == 0);
}

// #4: xl_mem_set_pinned(true) racing the release of its range never leaves pinned bytes of a range that is gone.
static void test_pin_race() {
    printf("audit 3 #4: pins racing releases (2 s)\n");
    std::atomic<bool> stop{false};
    std::atomic<char*> current{nullptr};
    std::atomic<uint64_t> cycles{0}, pins{0};
    std::vector<std::thread> threads;
    threads.emplace_back([&] {
        while (!stop) {
            char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, M2, 0x20003000, 0x283, 0x2404));
            current = P;
            for (int i = 0; i < 20; i++) _mm_pause();
            VirtualFree(P, 0, MEM_RELEASE);
            cycles++;
        }
    });
    for (int t = 0; t < 5; t++) {
        threads.emplace_back([&] {
            while (!stop) {
                char* P = current.load();
                if (P && xl_mem_set_pinned(P, M2, true)) pins++;
            }
        });
    }
    Sleep(2000);
    stop = true;
    for (auto& t : threads) t.join();
    xl_mem_budget b{};
    xl_mem_get_budget(&b);
    printf("  %llu pool cycles, %llu pins taken: pinned bytes left %llu\n", cycles.load(), pins.load(), b.pinned_bytes);
    CHECK(b.pinned_bytes == 0 && cycles > 0);
}

// #5 (child with a log of its own): unpinning a range that is gone (from RELEASING, as the old design text said) is
// silent; refused pins are logged 8 times, then counted.
static void on_unpin(void*, uint32_t what, const xl_mem_range* r) {
    if (what == XL_MEM_RANGE_RELEASING && r->range_section) xl_mem_set_pinned(r->base, r->size, false);
}
static int child_unpin() {
    int bad = 0;
    xl_mem_on_range(on_unpin, nullptr);
    for (int i = 0; i < 20; i++) {
        char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, 0x20003000, 0x283, 0x2404));
        bad += !P || !xl_mem_set_pinned(P, 4 << 20, true);
        bad += !VirtualFree(P, 0, MEM_RELEASE);
    }
    xl_mem_on_range(nullptr, nullptr);
    char* E = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    for (int i = 0; i < 20; i++) bad += xl_mem_set_pinned(E, 4 << 20, true);   // private memory: refused, logged 8 times
    VirtualFree(E, 0, MEM_RELEASE);
    xl_mem_budget b{};
    xl_mem_get_budget(&b);
    return bad + (b.pinned_bytes != 0);
}
static void test_unpin_silent() {
    printf("audit 3 #5: unpinning a range that is gone is silent; refused pins are logged 8 times\n");
    std::wstring log = temp_file(L"xmem_a3_unpin.log");
    DeleteFileW(log.c_str());
    bool timed_out;
    DWORD code = run_child_env("unpin", {{L"GULFSTREAM_LOG", log}}, 30000, &timed_out);
    std::string text = read_text(log);
    size_t lines = count_of(text, "xl_mem_set_pinned(");
    printf("  child: %lu checks failed; 'refused' lines in its log: %zu (20 unpins from RELEASING, 20 refused pins)\n", code, lines);
    CHECK(code == 0 && !timed_out && lines == 8 && count_of(text, "not logged again") >= 1);
    DeleteFileW(log.c_str());
}

// #6 (children): the process ends at the moment the governor used to load DXGI: the exit report is in every log.
static int child_exit_early(int ms) {
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    (void)P;
    Sleep(DWORD(ms));
    ExitProcess(0);
}
static void test_exit_report() {
    printf("audit 3 #6: processes that end 0.95 to 1.2 s after their first memory call: the exit report is in each log\n");
    std::vector<HANDLE> children;
    std::vector<std::wstring> logs;
    for (int i = 0; i < 12; i++) {
        int ms = 950 + i * 20;
        wchar_t name[64];
        swprintf_s(name, L"xmem_a3_exit_%d.log", ms);
        logs.push_back(temp_file(name));
        DeleteFileW(logs.back().c_str());
        char args[32];
        sprintf_s(args, "exit_early %d", ms);
        HANDLE h = nullptr;
        run_child_env(args, {{L"GULFSTREAM_LOG", logs.back()}}, 0, nullptr, &h);
        children.push_back(h);
        Sleep(7);   // staggered: they look for DXGI at different moments
    }
    int missing = 0;
    for (size_t i = 0; i < children.size(); i++) {
        if (!children[i] || WaitForSingleObject(children[i], 20000) != WAIT_OBJECT_0) missing++;
        else missing += read_text(logs[i]).find("xmem (end)") == std::string::npos;
        if (children[i]) CloseHandle(children[i]);
        DeleteFileW(logs[i].c_str());
    }
    printf("  12 children: exit report missing in %d\n", missing);
    CHECK(missing == 0);
    // no DXGI before the graphics module names its adapter; then the governor reads it
    xl_mem_budget b{};
    xl_mem_get_budget(&b);
    bool dxgi_before = GetModuleHandleW(L"dxgi.dll") != nullptr;
    CHECK(b.vram_budget == 0 || dxgi_before);
}

// #8 (child): the caller's buffer of xl_mem_ranges faults; the directory lock must not stay held.
static bool ranges_into(void* out) {
    __try {
        xl_mem_ranges(static_cast<xl_mem_range*>(out), 4);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
static int child_ranges_fault() {
    char* M = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));   // nothing mapped
    if (ranges_into(M)) return 8;   // it should have faulted
    std::atomic<bool> done{false};
    std::thread t([&] {
        char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE));   // the directory's lock
        VirtualFree(P, 0, MEM_RELEASE);
        done = true;
    });
    for (int i = 0; i < 200 && !done; i++) Sleep(10);
    if (!done) ExitProcess(7);   // hung on the lock the fault left behind
    t.join();
    return 0;
}
static void test_ranges_fault() {
    printf("audit 3 #8: xl_mem_ranges into a buffer that faults leaves no lock behind (child)\n");
    bool timed_out;
    DWORD code = run_child_env("ranges_fault", {}, 20000, &timed_out);
    printf("  child: exit code %lu (7: the next allocation hung on the directory's lock)\n", code);
    CHECK(code == 0 && !timed_out);
}

// #9 (child with a small partition and a log of its own): short and failed calls are logged a bounded number of times.
static int child_log_bounds() {
    std::vector<ULONG_PTR> pages(2048);
    ULONG_PTR n = 1024;   // 64 MiB of 64
    int bad = !XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) || n != 1024;
    for (int i = 0; i < 200; i++) {
        ULONG_PTR one = 1;
        XMemAllocatePhysicalPages(MEM_64K_PAGES, &one, &pages[1024]);   // full: none
        bad += XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE) != nullptr;
        ULONG_PTR stale = (0x1000 + 0x3ffff) << 4;   // a page nobody holds
        XMemFreePhysicalPages(1, &stale);
    }
    XMemFreePhysicalPages(1024, pages.data());
    return bad;
}
static void test_log_bounds() {
    printf("audit 3 #9: 200 short page calls, 200 refused allocations, 200 frees of pages nobody holds: bounded log lines\n");
    std::wstring log = temp_file(L"xmem_a3_bounds.log");
    DeleteFileW(log.c_str());
    bool timed_out;
    DWORD code = run_child_env("log_bounds", {{L"GULFSTREAM_TITLE_MB", L"64"}, {L"GULFSTREAM_LOG", log}}, 30000, &timed_out);
    std::string text = read_text(log);
    size_t pa = count_of(text, "XMemAllocatePhysicalPages("), va = count_of(text, "XMemVirtualAlloc("), pf = count_of(text, "XMemFreePhysicalPages(");
    printf("  child: %lu checks failed; lines: pages %zu, allocations %zu, frees %zu\n", code, pa, va, pf);
    CHECK(code == 0 && !timed_out && pa <= 32 + 16 + 1 && va <= 64 + 32 && pf <= 32 + 16 + 1);
    DeleteFileW(log.c_str());
}

// #10: unregistering waits for a callback in flight on another thread; callback and context are one pair.
static std::atomic<int> g_slow_state;
static void on_slow(void*, uint32_t what, const xl_mem_range*) {
    if (what != XL_MEM_RANGE_RELEASING) return;
    g_slow_state = 1;
    Sleep(300);
    g_slow_state = 2;
}
static std::atomic<uint64_t> g_pair_bad, g_pair_calls;
static int g_ctx_a, g_ctx_b;
static void on_pair_a(void* ctx, uint32_t, const xl_mem_range*) { g_pair_calls++; g_pair_bad += ctx != &g_ctx_a; }
static void on_pair_b(void* ctx, uint32_t, const xl_mem_range*) { g_pair_calls++; g_pair_bad += ctx != &g_ctx_b; }
static void on_self_off(void*, uint32_t, const xl_mem_range*) { xl_mem_on_range(nullptr, nullptr); }   // must not wait for itself
static void test_callback_pairs() {
    printf("audit 3 #10: switching the range callback off waits for a call in flight; callback and context stay a pair\n");
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE));
    xl_mem_on_range(on_slow, nullptr);
    g_slow_state = 0;
    std::thread title([&] { VirtualFree(P, 0, MEM_RELEASE); });
    while (g_slow_state == 0) Sleep(1);
    xl_mem_on_range(nullptr, nullptr);
    int state = g_slow_state;
    title.join();
    printf("  the call in flight when on_range(null) returned: %s\n", state == 2 ? "had returned" : "STILL RUNNING");
    CHECK(state == 2);
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 3; t++) {
        threads.emplace_back([&] {
            while (!stop) {
                char* Q = static_cast<char*>(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE));
                VirtualFree(Q, 0, MEM_RELEASE);
            }
        });
    }
    uint64_t switches = 0;
    double end = now() + 1;
    while (now() < end) {
        xl_mem_on_range(on_pair_a, &g_ctx_a);
        xl_mem_on_range(on_pair_b, &g_ctx_b);
        switches += 2;
    }
    xl_mem_on_range(on_self_off, nullptr);
    char* Q = static_cast<char*>(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE));   // switches itself off
    stop = true;
    for (auto& t : threads) t.join();
    VirtualFree(Q, 0, MEM_RELEASE);
    xl_mem_on_range(nullptr, nullptr);
    printf("  %llu registrations under 3 allocating threads: %llu callbacks, %llu with the other registration's context\n", switches,
           g_pair_calls.load(), g_pair_bad.load());
    CHECK(g_pair_bad == 0 && g_pair_calls > 0);
}

// #10 (child, XL_MEM_TRACE into a pipe nobody reads for a while): title threads never wait for the trace's writes.
static int child_trace_pipe() {
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR page, n = 1;
    XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, &page);
    double worst = 0, end = now() + 1.5;
    uint64_t calls = 0;
    while (now() < end) {
        double t = now();
        XMemMapPhysicalPages(R, 1, &page);
        XMemMapPhysicalPages(R, 1, nullptr);
        double took = now() - t;
        if (took > worst) worst = took;
        calls += 2;
    }
    XMemFreePhysicalPages(1, &page);
    VirtualFree(R, 0, MEM_RELEASE);
    printf("  child: %llu traced calls in 1.5 s, the slowest %.2f ms\n", calls, worst * 1e3);
    return worst > 0.1 ? 1 : 0;   // 100 ms: a title thread waited for the pipe (before: the whole 2 s)
}
static void test_trace_writer() {
    printf("audit 3 #10: the trace is written by the governor only (a child traces into a pipe that is not read for 2 s)\n");
    wchar_t name[96];
    swprintf_s(name, L"\\\\.\\pipe\\xmem-a3-trace-%lu", GetCurrentProcessId());
    HANDLE server = CreateNamedPipeW(name, PIPE_ACCESS_INBOUND, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 0, 4096, 0, nullptr);
    CHECK(server != INVALID_HANDLE_VALUE);
    if (server == INVALID_HANDLE_VALUE) return;
    HANDLE child = nullptr;
    run_child_env("trace_pipe", {{L"XL_MEM_TRACE", name}}, 0, nullptr, &child);
    CHECK(child != nullptr);
    if (!child) return;
    ConnectNamedPipe(server, nullptr);
    Sleep(2000);   // nobody reads: every write into the pipe waits
    uint64_t got = 0;
    std::thread reader([&] {
        static char buffer[1 << 16];
        DWORD n;
        while (ReadFile(server, buffer, sizeof buffer, &n, nullptr) && n) got += n;
    });
    DWORD code = 0xffffffff;
    if (WaitForSingleObject(child, 20000) == WAIT_TIMEOUT) TerminateProcess(child, 99);
    GetExitCodeProcess(child, &code);
    CloseHandle(child);
    DisconnectNamedPipe(server);
    CloseHandle(server);
    reader.join();
    printf("  child exit %lu (1: a title call waited for the pipe), %llu bytes of trace read\n", code, got);
    CHECK(code == 0 && got > 0);
}

// Coordinator 2026-11-29: the system's commit pressure never refuses a title request inside its partition.
static void test_pressure_never_refuses() {
    printf("policy: at commit pressure level 2 (simulated) the title's allocations inside its partition succeed\n");
    VirtualFree(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE), 0, MEM_RELEASE);   // the governor runs
    xl_mem_test_inject(XL_MEM_TEST_PRESSURE, 3);
    xl_mem_budget b{};
    for (int i = 0; i < 100; i++) {
        xl_mem_get_budget(&b);
        if (b.pressure == 2) break;
        Sleep(20);
    }
    CHECK(b.pressure == 2);
    uint64_t refused = b.refused_calls;
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 20 << 20, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    char* S = static_cast<char*>(XMemVirtualAlloc(nullptr, 20 << 20, 0x20003000, 0x283, 0x2404));
    ULONG_PTR pages[64];
    ULONG_PTR n = 64;
    BOOL got = XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages);
    void* B = XMemAllocDefault(1000, MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_HEAP_CACHEABLE, XALLOC_PAGESIZE_4KB, XALLOC_ALIGNMENT_16, 0));
    xl_mem_get_budget(&b);
    printf("  at level %u: private 20 MiB %s, section pool 20 MiB %s, 64 pages -> %zu, heap block %s; refused calls +%llu\n", b.pressure,
           P ? "ok" : "REFUSED", S ? "ok" : "REFUSED", size_t(got ? n : 0), B ? "ok" : "REFUSED", b.refused_calls - refused);
    CHECK(P && S && got && n == 64 && B && b.refused_calls == refused);
    if (got) XMemFreePhysicalPages(n, pages);
    XMemFreeDefault(B, MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_HEAP_CACHEABLE, XALLOC_PAGESIZE_4KB, XALLOC_ALIGNMENT_16, 0));
    if (S) VirtualFree(S, 0, MEM_RELEASE);
    if (P) VirtualFree(P, 0, MEM_RELEASE);
    xl_mem_test_inject(XL_MEM_TEST_PRESSURE, 0);
}


// Graphics module 2026-11-29: pinned pools are opened as heaps over their view, where the host refuses VirtualProtect;
// the title's protection changes there are book-keeping: success, the query reports them, the view keeps working.
static void test_pinned_protect() {
    printf("pinned pools: the title's protection changes are book-keeping (recorded, reported, the host's view untouched)\n");
    const size_t SZ = 8 << 20;
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, 0x20003000, 0x283, 0x2404));
    CHECK(P && xl_mem_set_pinned(P, SZ, true));
    if (!P) return;
    DWORD old = 0;
    CHECK(VirtualProtect(P + (2 << 20) + 8192, 3 * 4096, PAGE_READONLY, &old) && old == PAGE_READWRITE);
    XMEM_BASIC_INFORMATION q{};
    CHECK(XMemVirtualQuery(GetCurrentProcess(), P + (2 << 20) + 8192, &q) && q.Protect == PAGE_READONLY && q.RegionSize == 3 * 4096 &&
          (q.State & MEM_COMMIT));
    CHECK(XMemVirtualQuery(GetCurrentProcess(), P, &q) && q.Protect == 0x2404 && q.RegionSize == (2 << 20) + 8192);
    CHECK(XMemVirtualQuery(GetCurrentProcess(), P + (2 << 20) + 5 * 4096, &q) && q.Protect == 0x2404);
    MEMORY_BASIC_INFORMATION m{};
    CHECK(VirtualQuery(P + (2 << 20) + 8192, &m, sizeof m) && m.Protect == PAGE_READWRITE);   // the host's view is as it was
    P[(2 << 20) + 8192] = 5;   // and the layer (and the title's CPU) can still write it
    CHECK(P[(2 << 20) + 8192] == 5);
    CHECK(VirtualProtect(P + (2 << 20), 4 << 20, PAGE_NOACCESS, &old) && old == PAGE_READWRITE);
    CHECK(VirtualProtect(P + (2 << 20) + 4096, 4096, PAGE_READWRITE, &old) && old == PAGE_NOACCESS);
    CHECK(XMemVirtualQuery(GetCurrentProcess(), P + (2 << 20), &q) && q.Protect == PAGE_NOACCESS && q.RegionSize == 4096);
    CHECK(XMemVirtualQuery(GetCurrentProcess(), P + (2 << 20) + 4096, &q) && q.Protect == 0x2404 && q.RegionSize == 4096);
    CHECK(VirtualProtect(P, SZ, PAGE_READWRITE, &old) && XMemVirtualQuery(GetCurrentProcess(), P + (3 << 20), &q) && q.Protect == 0x2404 &&
          q.RegionSize == SZ - (3 << 20));
    // a commit with another protection is recorded too
    CHECK(VirtualFree(P + (6 << 20), 2 << 20, MEM_DECOMMIT) && XMemVirtualAlloc(P + (6 << 20), 2 << 20, MEM_COMMIT, 0x283, 0x2402) == P + (6 << 20));
    CHECK(XMemVirtualQuery(GetCurrentProcess(), P + (6 << 20), &q) && q.Protect == 0x2402);
    CHECK(VirtualFree(P, 0, MEM_RELEASE));
    // an unpinned pool's protection is the host's, as before
    char* U = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, 0x20003000, 0x283, 0x2404));
    CHECK(U && VirtualProtect(U, 4096, PAGE_READONLY, &old) && VirtualQuery(U, &m, sizeof m) && m.Protect == PAGE_READONLY);
    CHECK(VirtualProtect(U, 4096, PAGE_READWRITE, &old) && VirtualFree(U, 0, MEM_RELEASE));
}

// 2026-12-02: the title's VirtualProtect with PAGE_NOCACHE / PAGE_WRITECOMBINE (or the console's GPU bits) reaches the
// host without them, as virtual_alloc does for its allocations: the pages stay cached. Counted. Control:
// XL_MEM_PROTECT_RAW=1 (the old path) must fail it.
static char* cpu_range(size_t bytes);
static ULONG_PTR one_page();
static void test_protect_uncached() {
    printf("protect_uncached: the title's VirtualProtect with PAGE_NOCACHE / PAGE_WRITECOMBINE keeps the host's pages cached\n");
    const uint64_t c0 = stats().title_protect_uncached;
    DWORD old = 0;
    MEMORY_BASIC_INFORMATION m{};
    // a private range (the host's own answer path)
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 1 << 20, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
    CHECK(P != nullptr);
    if (!P) return;
    CHECK(VirtualProtect(P, 4096, PAGE_READWRITE | PAGE_WRITECOMBINE, &old) && old == PAGE_READWRITE);
    CHECK(VirtualQuery(P, &m, sizeof m) && m.Protect == PAGE_READWRITE);
    CHECK(VirtualProtect(P + 8192, 4096, PAGE_READONLY | PAGE_NOCACHE, &old));
    CHECK(VirtualQuery(P + 8192, &m, sizeof m) && m.Protect == PAGE_READONLY);
    P[0] = 1;   // still writable and cached
    CHECK(P[0] == 1);
    // a mappable range with a page mapped (the view path, title_protects)
    char* R = cpu_range(4 << 20);
    ULONG_PTR pg = one_page();
    CHECK(R && pg && XMemMapPhysicalPages(R, 1, &pg));
    CHECK(VirtualProtect(R, K64, PAGE_READWRITE | PAGE_WRITECOMBINE, &old));
    CHECK(VirtualQuery(R, &m, sizeof m) && m.Protect == PAGE_READWRITE);
    // a value without those bits is passed on as it was (and not counted)
    CHECK(VirtualProtect(P + 16384, 4096, PAGE_READONLY, &old) && VirtualQuery(P + 16384, &m, sizeof m) && m.Protect == PAGE_READONLY);
    const uint64_t counted = stats().title_protect_uncached - c0;
    printf("  counted %llu calls with PAGE_NOCACHE / PAGE_WRITECOMBINE (want 3)\n", (unsigned long long)counted);
    CHECK(counted == 3);
    CHECK(R && XMemMapPhysicalPages(R, 1, nullptr) && XMemFreePhysicalPages(1, &pg) && VirtualFree(R, 0, MEM_RELEASE));
    CHECK(VirtualFree(P, 0, MEM_RELEASE));
}

static void test_audit3(const char* only) {
    auto want = [&](const char* name) { return !only || !strcmp(only, name); };
    if (want("piece_releasing")) test_piece_releasing();
    if (want("recommit")) test_recommit();
    if (want("audit_flight")) test_audit_in_flight();
    if (want("pin_race")) test_pin_race();
    if (want("unpin")) test_unpin_silent();
    if (want("exit_report")) test_exit_report();
    if (want("ranges_fault")) test_ranges_fault();
    if (want("log_bounds")) test_log_bounds();
    if (want("pairs")) test_callback_pairs();
    if (want("trace_writer")) test_trace_writer();
    if (want("pressure")) test_pressure_never_refuses();
    if (want("pinned_protect")) test_pinned_protect();
    if (want("protect_uncached")) test_protect_uncached();
}

static void test_audit2(const char* only) {
    auto want = [&](const char* name) { return !only || !strcmp(only, name); };
    if (want("stale_alias")) test_stale_alias(2);
    if (want("stale_map")) test_stale_map(2, true);
    if (want("stale_map_gpu")) test_stale_map(2, false);
    if (want("holdrace")) test_holdrace(2);
    if (want("arrays")) test_arrays(2);
    if (want("lost")) test_lost();
    if (want("journal_race")) test_journal_race(1);
    if (want("ensure")) test_ensure_race(1);
    if (want("writer_exit")) test_writer_exit(1);
    if (want("commit_race")) test_commit_race();
    if (want("unhold")) test_unhold_misuse();
    if (want("zombie_counter")) test_zombie_counter(1);
    if (want("lazyfail")) test_lazyfail();
    if (want("exit_stuck")) test_exit_stuck();
    if (want("version_spin")) test_version_spin(2);
    if (want("contracts")) test_contracts();
    if (want("query_reuse")) test_query_reuse(2);
}

// ---------------------------------------------------------------------------------------------------------------
// Design steps 0 and 1 (docs\unified-memory-design.md): classes, section-backed pools, 4 GiB windows, range events,
// pinning, the title's partition, the governor's budget, the ledger, the audit, the trace.
static bool crosses_4g(const void* p, size_t bytes) {
    return (uintptr_t(p) >> 32) != ((uintptr_t(p) + bytes - 1) >> 32);
}
static bool is_mapped_view(const void* p) {
    MEMORY_BASIC_INFORMATION m;
    return VirtualQuery(p, &m, sizeof m) && m.Type == MEM_MAPPED;
}

// Replay the low descriptor backing request while a host thread tries to reserve
// an unrelated part of the title window. Run in a bottom-up-ASLR-disabled child.
// The competing allocation reserves addresses only, with zero backing commit.
static int child_low_descriptors() {
    PROCESS_MITIGATION_ASLR_POLICY aslr{};
    CHECK(GetProcessMitigationPolicy(GetCurrentProcess(), ProcessASLRPolicy, &aslr, sizeof aslr) &&
          !aslr.EnableBottomUpRandomization);
    const Sys before = sys();
    void* table = XMemVirtualAlloc(nullptr, 0xb900000, 0x42000, 7, 1);
    CHECK(table && uintptr_t(table) < (1ull << 32));
    std::atomic<bool> stop{}, stolen{};
    std::atomic<unsigned> attempts{};
    std::thread host([&] {
        do {
            void* p = VirtualAlloc(reinterpret_cast<void*>(0xa0000000ull), 1ull << 30, MEM_RESERVE, PAGE_NOACCESS);
            ++attempts;
            if (p) {
                stolen = true;
                VirtualFree(p, 0, MEM_RELEASE);
                break;
            }
        } while (!stop);
    });
    while (!attempts.load()) SwitchToThread();
    const double start = now();
    unsigned sections = 0;
    for (unsigned n = 0; n < 256; ++n) {
        void* heap = XMemVirtualAlloc(nullptr, 3128 * 32, 0x20403000, 7, 0x22004);
        xl_mem_info info{};
        if (heap && uintptr_t(heap) + 2 * K64 <= (1ull << 32) && xl_mem_query(heap, &info) &&
            info.cls == XL_MEM_CLASS_SHARED_CACHED && info.range_section) ++sections;
        if (heap) VirtualFree(heap, 0, MEM_RELEASE);
    }
    stop = true;
    host.join();
    if (table) VirtualFree(table, 0, MEM_RELEASE);
    const Sys after = sys();
    printf("low descriptors: %u/256 section-backed 128 KiB heaps, %u host attempts, tail claimed %u, "
           "%.2f us per allocation/free, process commit %.1f -> %.1f MiB, system %.1f -> %.1f MiB\n",
           sections, attempts.load(), unsigned(stolen.load()), (now() - start) * 1e6 / 256,
           before.priv, after.priv, before.commit, after.commit);
    CHECK(sections == 256 && !stolen);
    return g_failed ? 1 : 0;
}

static void test_low_descriptors() {
    // Hold only the heap's two pages of address space, without commit. A
    // fixed-address retry separates ERROR_INVALID_ADDRESS from commit pressure.
    void* hole = XMemVirtualAlloc(nullptr, 3128 * 32, 0x20403000, 7, 0x22004);
    CHECK(hole && VirtualFree(hole, 0, MEM_RELEASE));
    if (!hole) return;
    void* block = VirtualAlloc(hole, 2 * K64, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(block == hole);
    if (!block) return;
    const Sys before = sys();
    SetLastError(0);
    void* blocked = XMemVirtualAlloc(hole, 3128 * 32, 0x20403000, 7, 0x22004);
    const DWORD error = GetLastError();
    VirtualFree(block, 0, MEM_RELEASE);
    void* recovered = XMemVirtualAlloc(hole, 3128 * 32, 0x20403000, 7, 0x22004);
    xl_mem_info info{};
    CHECK(!blocked && error == ERROR_INVALID_ADDRESS && recovered == hole && xl_mem_query(recovered, &info) && info.range_section);
    const Sys after = sys();
    printf("low descriptor: occupied %p, refused %p (error %lu), recovered %p; "
           "process commit %.1f -> %.1f MiB, system %.1f -> %.1f MiB\n",
           hole, blocked, error, recovered, before.priv, after.priv, before.commit, after.commit);
    if (recovered) VirtualFree(recovered, 0, MEM_RELEASE);
    // The title and the fixture use the same process creation policy.
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 64];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    swprintf_s(cmd, L"\"%s\" child low_descriptors", exe);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<char> storage(bytes);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) { CHECK(false); return; }
    DWORD64 policy = PROCESS_CREATION_MITIGATION_POLICY_BOTTOM_UP_ASLR_ALWAYS_OFF;
    PROCESS_INFORMATION pi{};
    bool started = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
        &policy, sizeof policy, nullptr, nullptr) && CreateProcessW(exe, cmd, nullptr, nullptr, FALSE,
        EXTENDED_STARTUPINFO_PRESENT | IDLE_PRIORITY_CLASS, nullptr, nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!started) { CHECK(false); return; }
    CloseHandle(pi.hThread);
    if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CHECK(code == 0);
}

static void test_classes() {
    printf("steps 0/1: the class of every kind of range the title makes; pools as one section; 4 GiB windows\n");
    struct Case { size_t size; DWORD type; ULONGLONG flags; DWORD protect; uint32_t cls; bool section; } cases[] = {
        {20 << 20, 0x20403000, 0x181, 0x4, XL_MEM_CLASS_CPU, false},                       // the title's CPU pool
        {64 << 20, 0x20402000, 0x21, 0x4, XL_MEM_CLASS_CPU_PAGED, false},                  // its CPU page reservation
        {64 << 20, 0x20402000, 0x3, 0x801, XL_MEM_CLASS_ALIAS, false},                     // its GPU-only reservation
        {64 << 20, 0x20003000, 0x183, 0x22004, XL_MEM_CLASS_SHARED_CACHED, true},          // cached coherent pool
        {64 << 20, 0x20003000, 0x283, 0x2404, XL_MEM_CLASS_SHARED_WC, true},               // write-combined pool
        {64 << 10, 0x20401000, 0x283, 0x42404, XL_MEM_CLASS_LAYER, false},                 // fence memory
        {2 << 20, 0x20403000, 0x7, 0x22004, XL_MEM_CLASS_SHARED_CACHED, true},             // 32-bit graphics block
        {600 << 20, 0x20402000, 0x23, 0x2004, XL_MEM_CLASS_PAGED_MIRRORED, false},         // large mappable graphics
        {64 << 20, 0x20402000, 0x27, 0x2404, XL_MEM_CLASS_PAGED_SHARED, false},            // small mappable graphics
        {2 << 20, 0x20003000, 0x3, PAGE_NOACCESS | 0x2000, XL_MEM_CLASS_GPU_ONLY, false},  // committed, no CPU access
    };
    xl_mem_stats s0 = stats();
    std::vector<char*> got;
    for (const Case& c : cases) {
        char* p = static_cast<char*>(XMemVirtualAlloc(nullptr, c.size, c.type, c.flags, c.protect));
        got.push_back(p);
        xl_mem_info info{};
        bool ok = p && xl_mem_query(p + 100, &info) && info.cls == c.cls && info.range_id > 0 && info.range_base == p;
        ok = ok && (c.section ? info.range_section != nullptr && info.range_section_offset == 100 && is_mapped_view(p)
                              : info.range_section == nullptr);
        if (!ok) printf("  class case flags %#llx protect %#lx: got %p class %s, section %p\n", c.flags, c.protect, p, xl_mem_class_name(info.cls),
                        info.range_section);
        CHECK(ok);
        if (p && (c.flags & 3) == 3) CHECK(!crosses_4g(p, c.size));
        if (p && c.section) memset(p, 0x11, c.size);   // the title's CPU writes its pool through the view
    }
    CHECK(!strcmp(xl_mem_class_name(XL_MEM_CLASS_SHARED_WC), "SHARED_WC") && !strcmp(xl_mem_class_name(99), "?"));
    // graphics pools are never placed across a multiple of 4 GiB; a large graphics reservation starts on one
    std::vector<char*> pools;
    for (int i = 0; i < 6; i++) {
        char* p = static_cast<char*>(XMemVirtualAlloc(nullptr, size_t(1536) << 20, 0x20002000, 0x283, 0x2404));   // reserve only
        CHECK(p && !crosses_4g(p, size_t(1536) << 20));
        pools.push_back(p);
    }
    char* big = static_cast<char*>(XMemVirtualAlloc(nullptr, size_t(6) << 30, 0x20402000, 0x3, 0x801));
    CHECK(big && !(uintptr_t(big) & ((1ull << 32) - 1)));
    for (char* p : pools) CHECK(VirtualFree(p, 0, MEM_RELEASE));
    CHECK(VirtualFree(big, 0, MEM_RELEASE));
    for (char* p : got) CHECK(!p || VirtualFree(p, 0, MEM_RELEASE));
    xl_mem_stats s1 = stats();
    CHECK(s1.ranges_now == s0.ranges_now && s1.private_bytes_now == s0.private_bytes_now);
}

static void test_sections() {
    printf("steps 0/1: a pool backed by one section: decommit and commit are book-keeping, pinning, release\n");
    xl_mem_stats s0 = stats();
    XMEM_WORKING_SET_STATISTICS w0{}, w{};
    XMemGetWorkingSetStatistics(XMEM_WORKING_SET_TITLE, &w0);
    const size_t SZ = 64 << 20;
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, SZ, 0x20003000, 0x283, 0x2404));
    xl_mem_info info{};
    CHECK(P && xl_mem_query(P, &info) && info.range_section && info.state == XL_MEM_AT_PRIVATE && info.here == P);
    memset(P, 0x22, SZ);
    CHECK(stats().private_bytes_now == s0.private_bytes_now + SZ);
    // the title decommits 4 MiB in the middle: the memory stays (a view cannot give pages back), the title's count goes down
    CHECK(VirtualFree(P + (8 << 20), 4 << 20, MEM_DECOMMIT));
    CHECK(readable(P + (9 << 20)) && P[(9 << 20) + 5] == 0x22);
    CHECK(stats().private_bytes_now == s0.private_bytes_now + SZ - (4 << 20));
    CHECK(XMemGetWorkingSetStatistics(XMEM_WORKING_SET_TITLE, &w) && w.GameUsed == w0.GameUsed + SZ - (4 << 20));
    XMEM_BASIC_INFORMATION q{};
    CHECK(XMemVirtualQuery(GetCurrentProcess(), P + (8 << 20) + 4096, &q) && (q.State & MEM_RESERVE) && q.RegionSize == (4 << 20) - 4096);
    CHECK(XMemVirtualQuery(GetCurrentProcess(), P, &q) && (q.State & MEM_COMMIT) && q.RegionSize == (8 << 20) && q.Protect == 0x2404);
    // a commit of 1 MiB inside it takes the whole 2 MiB page again; one of what is there is no change; MEM_RESET is nothing
    CHECK(XMemVirtualAlloc(P + (9 << 20), 1 << 20, MEM_COMMIT, 0x283, 0x2404) == P + (8 << 20));
    CHECK(stats().private_bytes_now == s0.private_bytes_now + SZ - (2 << 20));
    CHECK(XMemVirtualAlloc(P, 1 << 20, MEM_COMMIT, 0x283, 0x2404) == P && stats().private_bytes_now == s0.private_bytes_now + SZ - (2 << 20));
    CHECK(XMemVirtualAlloc(P, 1 << 20, MEM_RESET, 0x283, 0x2404) == P);
    // the title's own protection change on its pool works on the view
    DWORD old;
    CHECK(VirtualProtect(P, 4096, PAGE_READONLY, &old) && VirtualProtect(P, 4096, PAGE_READWRITE, &old));
    // pinning: the whole section range only
    xl_mem_budget b{};
    CHECK(xl_mem_set_pinned(P, SZ, true) && !xl_mem_set_pinned(P, SZ / 2, true) && !xl_mem_set_pinned(P + K64, SZ, true));
    xl_mem_get_budget(&b);
    CHECK(b.pinned_bytes == SZ);
    char* E = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    CHECK(E && !xl_mem_set_pinned(E, 4 << 20, true));   // private memory cannot be pinned (the host would refuse decommits)
    CHECK(VirtualFree(E, 0, MEM_RELEASE));
    CHECK(VirtualFree(P, 0, MEM_RELEASE) && !readable(P));   // released while pinned: the pin goes with it
    xl_mem_get_budget(&b);
    CHECK(b.pinned_bytes == 0);
    CHECK(stats().private_bytes_now == s0.private_bytes_now && stats().ranges_now == s0.ranges_now);
    // with GULFSTREAM_XMEM_SECTIONS=0 the same pool is private memory (checked by the class test's counterpart: env at load)
}

static std::vector<uint32_t> g_events;
static std::vector<xl_mem_range> g_event_ranges;
static int g_readable_at_release = -1;
static void on_range(void* context, uint32_t what, const xl_mem_range* range) {
    g_events.push_back(what);
    g_event_ranges.push_back(*range);
    if (what == XL_MEM_RANGE_RELEASING && range->range_section) {
        xl_mem_info info;
        // gone from the directory, still there in memory
        g_readable_at_release = !xl_mem_query(range->base, &info) && readable(range->base) && *static_cast<char*>(range->base) == 0x33;
    }
    (void)context;
}
static void test_events() {
    printf("steps 0/1: range events (created, split, releasing) and the list of ranges\n");
    size_t before = xl_mem_ranges(nullptr, 0);
    xl_mem_on_range(on_range, nullptr);
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, 0x20003000, 0x183, 0x22004));
    CHECK(P && g_events.size() == 1 && g_events[0] == XL_MEM_RANGE_CREATED && g_event_ranges[0].base == P &&
          g_event_ranges[0].cls == XL_MEM_CLASS_SHARED_CACHED && g_event_ranges[0].range_section && g_event_ranges[0].page_size == M2);
    xl_mem_info info{};
    CHECK(xl_mem_query(P, &info) && info.range_id == g_event_ranges[0].range_id);
    std::vector<xl_mem_range> list(before + 8);
    size_t n = xl_mem_ranges(list.data(), list.size());
    bool listed = false;
    for (size_t i = 0; i < n && i < list.size(); i++) listed |= list[i].base == P && list[i].range_id == info.range_id;
    CHECK(n == before + 1 && listed);
    memset(P, 0x33, 4096);
    CHECK(VirtualFree(P, 0, MEM_RELEASE));
    CHECK(g_events.size() == 2 && g_events[1] == XL_MEM_RANGE_RELEASING && g_event_ranges[1].base == P && g_readable_at_release == 1);
    // the title's placeholder cut in pieces: the whole goes (releasing), each piece comes (split)
    char* W = static_cast<char*>(XMemVirtualAlloc(nullptr, 8 << 20, 0x42000, 7, PAGE_NOACCESS));
    CHECK(W && VirtualFree(W, 2 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    char* A = static_cast<char*>(XMemVirtualAlloc(W, 2 << 20, 0x20406000, 0x27, 0x1004));
    CHECK(A == W && g_events.size() == 5 && g_events[2] == XL_MEM_RANGE_CREATED && g_events[3] == XL_MEM_RANGE_RELEASING &&
          g_event_ranges[3].base == W && g_event_ranges[3].size == (8 << 20) && g_events[4] == XL_MEM_RANGE_SPLIT && g_event_ranges[4].base == A &&
          g_event_ranges[4].cls == XL_MEM_CLASS_PAGED_SHARED);
    CHECK(VirtualFree(A, 2 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    CHECK(g_events.size() == 6 && g_events[5] == XL_MEM_RANGE_RELEASING);
    VirtualFree(W, 0, MEM_RELEASE);   // the rest of the title's own placeholder: the host's (no range of ours any more)
    xl_mem_on_range(nullptr, nullptr);
    char* Q = static_cast<char*>(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE));
    CHECK(Q && VirtualFree(Q, 0, MEM_RELEASE) && g_events.size() == 6);
    CHECK(xl_mem_ranges(nullptr, 0) == before);
}

// The title's partition (child: GULFSTREAM_TITLE_MB=256).
static int child_limit() {
    xl_mem_budget b{};
    xl_mem_get_budget(&b);
    if (b.title_limit != (256ull << 20)) return 10;
    int bad = 0;
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, 0x20003000, 0x283, 0x2404));   // 64 MiB of 256
    bad += !P;
    std::vector<ULONG_PTR> pages(4096);
    ULONG_PTR n = 4096;   // 256 MiB asked, 192 MiB left
    BOOL ok = XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data());
    bad += !(ok && n == 3072);
    ULONG_PTR one = 1, page;
    bad += !!XMemAllocatePhysicalPages(MEM_64K_PAGES, &one, &page) || one != 0;   // full: none
    bad += XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE) != nullptr;   // full: refused
    bad += XMemAllocDefault(100, MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_HEAP_CACHEABLE, XALLOC_PAGESIZE_4KB, XALLOC_ALIGNMENT_16, 0)) != nullptr;
    bad += !XMemFreePhysicalPages(1024, pages.data());   // 64 MiB back
    char* C = static_cast<char*>(XMemVirtualAlloc(nullptr, 32 << 20, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
    bad += !C;
    xl_mem_get_budget(&b);
    bad += b.title_now != (64ull << 20) + (2048ull << 16) + (32ull << 20) || b.refused_calls < 3 || b.title_peak != (256ull << 20);
    XMEM_WORKING_SET_STATISTICS w{};
    XMemGetWorkingSetStatistics(XMEM_WORKING_SET_TITLE, &w);
    bad += w.GameLimit != (256ull << 20) || w.GameUsed != b.title_now;
    VirtualFree(C, 0, MEM_RELEASE);
    VirtualFree(P, 0, MEM_RELEASE);
    XMemFreePhysicalPages(2048, pages.data() + 1024);
    xl_mem_get_budget(&b);
    bad += b.title_now != 0;
    return bad;
}
static void test_limit() {
    printf("steps 0/1: the title's partition (a child with GULFSTREAM_TITLE_MB=256)\n");
    bool timed_out;
    DWORD code = run_child("limit", L"GULFSTREAM_TITLE_MB", L"256", 30000, &timed_out);
    printf("  child: %lu checks failed%s\n", code, timed_out ? " (TIMED OUT)" : "");
    CHECK(code == 0 && !timed_out);
}

// XL_MEM_TRACE (child): the calls are in the file.
static int child_trace() {
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR pages[4];
    ULONG_PTR n = 4;
    XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages);
    XMemMapPhysicalPages(R, 4, pages);
    XMemMapPhysicalPages(R, 4, nullptr);
    XMemFreePhysicalPages(4, pages);
    VirtualFree(R, 0, MEM_RELEASE);
    return 0;   // the module writes the rest of the buffer at the process' end
}
static void test_trace() {
    printf("step 0: XL_MEM_TRACE (a child writes its calls)\n");
    wchar_t path[MAX_PATH];
    GetTempPathW(MAX_PATH, path);
    wcscat_s(path, L"xmem_trace_test.txt");
    DeleteFileW(path);
    bool timed_out;
    DWORD code = run_child("trace", L"XL_MEM_TRACE", path, 30000, &timed_out);
    static char text[1 << 16];
    DWORD got = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        ReadFile(f, text, sizeof text - 1, &got, nullptr);
        CloseHandle(f);
    }
    text[got] = 0;
    bool all = strstr(text, " VA ") && strstr(text, " PA ") && strstr(text, " MAP ") && strstr(text, " PF ") && strstr(text, " RELEASE ");
    printf("  child exit %lu, trace %lu bytes: %s\n", code, got, all ? "every call is there" : "CALLS MISSING");
    CHECK(code == 0 && !timed_out && all);
    DeleteFileW(path);
}

static void test_budget() {
    printf("step 1: the governor's budget (system commit, video memory) and the reports of the graphics module\n");
    VirtualFree(XMemVirtualAlloc(nullptr, K64, MEM_RESERVE | MEM_COMMIT, XMEM_CPU, PAGE_READWRITE), 0, MEM_RELEASE);   // starts the governor
    xl_mem_budget b{};
    // video memory only once the graphics module names its adapter (audit 3 #6): here the harness does, as it would
    IDXGIFactory6* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    DXGI_ADAPTER_DESC1 desc{};
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory6), reinterpret_cast<void**>(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter)))) {
        adapter->GetDesc1(&desc);
        xl_mem_set_adapter(desc.AdapterLuid.LowPart, desc.AdapterLuid.HighPart);
    }
    if (adapter) adapter->Release();
    if (factory) factory->Release();
    for (int i = 0; i < 80; i++) {
        xl_mem_get_budget(&b);
        if (b.governor_ticks > 3 && b.vram_budget) break;
        Sleep(50);
    }
    printf("  governor ticks %u: system commit %.1f of %.1f GiB, process %.2f GiB, video memory budget %.2f GiB (ours %.2f), pressure %u\n",
           b.governor_ticks, b.system_commit_now / 1073741824.0, b.system_commit_limit / 1073741824.0, b.process_commit / 1073741824.0,
           b.vram_budget / 1073741824.0, b.vram_usage / 1073741824.0, b.pressure);
    CHECK(b.governor_ticks > 0 && b.system_commit_limit >= b.system_commit_now && b.process_commit > 0);   // the level is the PC's
    CHECK(b.vram_budget > (1ull << 30) && b.vram_limit == b.vram_budget - (1ull << 30));
    xl_mem_report_commit(XL_COMMIT_VRAM_HEAPS, 64 << 20);
    xl_mem_get_budget(&b);
    CHECK(b.reported[XL_COMMIT_VRAM_HEAPS] == (64 << 20));
    xl_mem_report_commit(XL_COMMIT_VRAM_HEAPS, -(64 << 20));
    xl_mem_get_budget(&b);
    CHECK(b.reported[XL_COMMIT_VRAM_HEAPS] == 0 && b.title_limit == (13312ull << 20));
}

// Design D17 (d), the memory module's half: pools committed, decommitted in part, pinned, released, with heaps,
// pages and mappings around them, many times: afterwards the ledger equals its baseline, the process' commit is
// within 16 MiB of where it was, and the audit finds nothing.
static void test_ledger_cycles() {
    printf("step 0: the ledger after 200 cycles of pools, pages, mappings and heap blocks (design D17, pattern d)\n");
    // one cycle first: the directory's and the tables' high-water marks
    auto cycle = [](int i) {
        char* W = static_cast<char*>(XMemVirtualAlloc(nullptr, 32 << 20, 0x20003000, 0x283, 0x2404));
        char* C = static_cast<char*>(XMemVirtualAlloc(nullptr, 16 << 20, 0x20003000, 0x183, 0x22004));
        char* E = static_cast<char*>(XMemVirtualAlloc(nullptr, 8 << 20, MEM_RESERVE | MEM_64K_PAGES, XMEM_CPU, PAGE_READWRITE));
        char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 8 << 20, kReserve64, XMEM_GRAPHICS | XMEM_MAPPABLE, PAGE_READWRITE | 0x2000));
        char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 8 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
        if (!W || !C || !E || !R || !G) return false;
        memset(W, i, 1 << 20);
        VirtualFree(W + (4 << 20), 8 << 20, MEM_DECOMMIT);
        XMemVirtualAlloc(W + (6 << 20), 1 << 20, MEM_COMMIT, 0x283, 0x2404);
        xl_mem_set_pinned(C, 16 << 20, true);
        XMemVirtualAlloc(E + K64, 3 << 20, MEM_COMMIT, XMEM_CPU, PAGE_READWRITE);
        VirtualFree(E + K64, 1 << 20, MEM_DECOMMIT);
        ULONG_PTR pages[40];
        ULONG_PTR n = 40;
        XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages);
        XMemMapPhysicalPages(R, n, pages);
        xl_mem_alias(G, R, 16);
        XMemFreePhysicalPages(20, pages);   // zombies while mapped
        void* blocks[8];
        for (int k = 0; k < 8; k++) blocks[k] = XMemAlloc(100 + k * 3000, MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_HEAP_CACHEABLE, XALLOC_PAGESIZE_4KB, XALLOC_ALIGNMENT_64, 0));
        void* big = XMemAlloc(300 << 10, MAKE_XALLOC_ATTRIBUTES(128, 7, XALLOC_MEMTYPE_GRAPHICS_CACHEABLE, XALLOC_PAGESIZE_64KB, XALLOC_ALIGNMENT_64K, 0));
        for (int k = 0; k < 8; k++) XMemFree(blocks[k], MAKE_XALLOC_ATTRIBUTES(1, 0, XALLOC_MEMTYPE_HEAP_CACHEABLE, XALLOC_PAGESIZE_4KB, XALLOC_ALIGNMENT_64, 0));
        XMemFree(big, MAKE_XALLOC_ATTRIBUTES(128, 7, XALLOC_MEMTYPE_GRAPHICS_CACHEABLE, XALLOC_PAGESIZE_64KB, XALLOC_ALIGNMENT_64K, 0));
        VirtualFree(R, 0, MEM_RELEASE);
        XMemFreePhysicalPages(20, pages + 20);
        VirtualFree(G, 0, MEM_RELEASE);
        VirtualFree(E, 0, MEM_RELEASE);
        VirtualFree(C, 0, MEM_RELEASE);
        VirtualFree(W, 0, MEM_RELEASE);
        return true;
    };
    CHECK(cycle(0));
    xl_ledger_row base[64], after[64];
    size_t rows = xl_mem_ledger(base, 64);
    Sys a = sys();
    CHECK(xl_mem_audit() == 0);
    bool ok = true;
    for (int i = 1; i <= 200 && ok; i++) ok = cycle(i);
    CHECK(ok);
    CHECK(xl_mem_ledger(after, 64) == rows && rows < 64);
    int differ = 0;
    for (size_t i = 0; i < rows; i++) {
        if (after[i].title_driven && (after[i].objects_now != base[i].objects_now || after[i].bytes_now != base[i].bytes_now)) {
            printf("  %s: objects %lld -> %lld, bytes %lld -> %lld\n", after[i].name, (long long)base[i].objects_now, (long long)after[i].objects_now,
                   (long long)base[i].bytes_now, (long long)after[i].bytes_now);
            differ++;
        }
        if (!after[i].title_driven && after[i].bytes_now > base[i].bytes_now + (64 << 10)) {
            printf("  layer row %s grew: %lld -> %lld bytes\n", after[i].name, (long long)base[i].bytes_now, (long long)after[i].bytes_now);
            differ++;
        }
    }
    Sys b = sys();
    size_t audit = xl_mem_audit();
    uint64_t made = 0;
    for (size_t i = 0; i < rows; i++) made += after[i].created - base[i].created;
    printf("  200 cycles, %llu objects made and destroyed: title rows changed %d, process private %+.1f MiB, audit mismatches %zu\n",
           (unsigned long long)made, differ, b.priv - a.priv, audit);
    CHECK(differ == 0 && audit == 0 && b.priv - a.priv < 16 && made > 200 * 20);
}

// At the very end of the harness: everything the tests made is given back, so every title row is 0.
static void test_clean_end() {
    printf("step 0: a clean end: every title-driven row of the ledger is 0, the audit finds nothing\n");
    size_t leaks = xl_mem_ledger_leaks();
    size_t audit = xl_mem_audit();
    printf("  LEAK lines %zu, audit mismatches %zu\n", leaks, audit);
    CHECK(leaks == 0 && audit == 0);
}

static void test_steps01(const char* only) {
    auto want = [&](const char* name) { return !only || !strcmp(only, name); };
    if (want("low_descriptors")) test_low_descriptors();
    if (want("classes")) test_classes();
    if (want("sections")) test_sections();
    if (want("events")) test_events();
    if (want("limit")) test_limit();
    if (want("trace")) test_trace();
    if (want("budget")) test_budget();
    if (want("ledger")) test_ledger_cycles();
}

static void test_review(const char* only) {
    auto want = [&](const char* name) { return !only || !strcmp(only, name); };
    if (want("alias_refs")) test_alias_refs();
    if (want("reuse")) test_reuse(3);
    if (want("deadlock")) test_deadlock(3);
    if (want("fault")) test_fault_decides(3);
    if (want("hold")) test_hold(2);
    if (want("pin")) test_pin();
    if (want("placeholders")) test_placeholders();
    if (want("rollback")) test_rollback();
    if (want("bounds")) test_bounds();
    if (want("tables")) test_tables();
    if (want("lockcalls")) test_lock_calls();
    if (want("journal_runs")) test_journal_runs();
    if (want("unload")) test_unload();
    if (want("edges")) test_edges();
}

// ---------------------------------------------------------------------------------------------------------------
// Homes (docs\unified-memory-design.md 14.5): page groups, range homes of PAGED_SHARED ranges, home and map events.
static std::vector<xl_mem_home> g_home_events;
static std::vector<uint32_t> g_home_whats;
static int g_home_view_readable = -1;
static void on_home(void*, uint32_t what, const xl_mem_home* h) {
    g_home_events.push_back(*h);
    g_home_whats.push_back(what);
    if (what == XL_MEM_HOME_RELEASING) {
        g_home_view_readable = readable(h->view) && readable(static_cast<char*>(h->view) + h->size - 1);   // still there
    }
}
struct MapEvent {
    void* at;
    size_t pages;
    uint32_t range_id;
};
static std::vector<MapEvent> g_map_events;
static void on_map(void*, void* at, size_t pages, uint32_t range_id) { g_map_events.push_back({at, pages, range_id}); }

// Fable audit B1/S1 (2026-12-03): a group is at most 1 GiB (512 chunks); a refused group is tried again at half the
// size down to 128 chunks (256 MiB) before single chunks are taken.
static bool runs_consecutive(const ULONG_PTR* p, size_t from, size_t to) {
    bool ok = true;
    for (size_t i = from + 1; i < to; i++) ok &= p[i] == p[i - 1] + 16;
    return ok;
}
static uint32_t home_of_page(ULONG_PTR number, uint64_t* offset) {
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, K64, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    xl_mem_info info{};
    bool ok = R && XMemMapPhysicalPages(R, 1, &number) == R && xl_mem_query(R, &info);
    if (R) VirtualFree(R, 0, MEM_RELEASE);
    *offset = ok ? info.home_offset : ~0ull;
    return ok ? info.home : ~0u;
}
static void test_group_split_and_cap(const xl_mem_stats& s0) {
    // 1 GiB + 100 pages: one group of 512 chunks and one of 4 (the remainder is a small home of its own), no split
    {
        const ULONG_PTR want = 16384 + 100;
        std::vector<ULONG_PTR> pages(want);
        ULONG_PTR n = want;
        xl_mem_stats a = stats();
        CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == want);
        xl_mem_stats b = stats();
        CHECK(b.groups_now == a.groups_now + 2 && b.physical_chunks_now == a.physical_chunks_now + 512 + 4 &&
              b.group_splits == a.group_splits && b.group_failures == a.group_failures);
        CHECK(runs_consecutive(pages.data(), 0, 16384) && runs_consecutive(pages.data(), 16384, want));
        uint64_t o0, o1, o2;
        uint32_t h0 = home_of_page(pages[0], &o0), h1 = home_of_page(pages[16383], &o1), h2 = home_of_page(pages[16384], &o2);
        CHECK(h0 && h0 != ~0u && h0 == h1 && h2 && h2 != ~0u && h2 != h0 && o0 == 0 && o1 == 16383ull * K64 && o2 == 0);
        CHECK(XMemFreePhysicalPages(want, pages.data()));
        CHECK(stats().groups_now == a.groups_now && stats().physical_chunks_now == a.physical_chunks_now);
    }
    // one refusal: 157 chunks -> 128 (a split) + 29
    {
        const ULONG_PTR want = 5000;
        std::vector<ULONG_PTR> pages(want);
        ULONG_PTR n = want;
        xl_mem_stats a = stats();
        xl_mem_test_inject(XL_MEM_TEST_FAIL_GROUP, 1);
        CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == want);
        xl_mem_stats b = stats();
        CHECK(b.group_splits == a.group_splits + 1 && b.group_failures == a.group_failures + 1);
        CHECK(b.groups_now == a.groups_now + 2 && b.physical_chunks_now == a.physical_chunks_now + 128 + 29);
        CHECK(runs_consecutive(pages.data(), 0, 4096) && runs_consecutive(pages.data(), 4096, want));
        CHECK(XMemFreePhysicalPages(want, pages.data()));
    }
    // three refusals: 512 -> 256 -> 128 chunks (two splits), then 1024 pages from single chunks (home 0), then the
    // rest (18,976 pages) with the cap doubled after each group made (physgroup audit NIT): 128, 256, then 209 chunks
    {
        const ULONG_PTR want = 20000;   // 625 chunks: the first try is capped at 512
        std::vector<ULONG_PTR> pages(want);
        ULONG_PTR n = want;
        xl_mem_stats a = stats();
        xl_mem_test_inject(XL_MEM_TEST_FAIL_GROUP, 3);
        CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == want);
        xl_mem_stats b = stats();
        CHECK(b.group_splits == a.group_splits + 2 && b.group_failures == a.group_failures + 3);
        CHECK(b.groups_now == a.groups_now + 3 && b.physical_chunks_now == a.physical_chunks_now + 32 + 128 + 256 + 209);
        CHECK(b.group_no_home == a.group_no_home);
        uint64_t o;
        CHECK(home_of_page(pages[0], &o) == 0 && home_of_page(pages[1024], &o) != 0);
        CHECK(runs_consecutive(pages.data(), 1024, 1024 + 4096));
        CHECK(XMemFreePhysicalPages(want, pages.data()));
        xl_mem_test_inject(XL_MEM_TEST_FAIL_GROUP, 0);
    }
    CHECK(stats().groups_now == s0.groups_now && stats().physical_chunks_now == s0.physical_chunks_now &&
          stats().physical_pages_now == s0.physical_pages_now);
}

static void test_groups() {
    printf("14.5: page groups (a 5000-page allocation uses one section across the former 256 MiB boundary)\n");
    xl_mem_stats s0 = stats();
    g_home_events.clear();
    g_home_whats.clear();
    xl_mem_on_home(on_home, nullptr);
    const ULONG_PTR want = 5000;   // 156.25 chunks rounded up for the section
    std::vector<ULONG_PTR> pages(want);
    ULONG_PTR n = want;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == want);
    bool consecutive = true;
    for (ULONG_PTR i = 1; i < want; i++) consecutive &= pages[i] == pages[i - 1] + 16;
    CHECK(consecutive);
    xl_mem_stats s1 = stats();
    CHECK(s1.groups_now == s0.groups_now + 1 && s1.physical_chunks_now == s0.physical_chunks_now + 157);
    CHECK(g_home_events.size() == 1 && g_home_whats[0] == XL_MEM_HOME_CREATED && g_home_events[0].kind == XL_MEM_HOME_GROUP &&
          g_home_events[0].size == 157 * M2 && xl_mem_homes(nullptr, 0) >= 1);
    // Every mapped page's bytes are in one section, at its hand-out index times 64 KiB in the layer's view.
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 9600 * K64, 0x20402000, 0x23, 0x2004));   // 600 MiB: PAGED_MIRRORED
    CHECK(R && XMemMapPhysicalPages(R, want, pages.data()) == R);
    bool same = true, homes_right = true;
    for (ULONG_PTR i = 0; i < want; i += 97) {
        at64(R + i * K64, 24) = 0x7000 + i;
        xl_mem_info info{};
        bool q = xl_mem_query(R + i * K64 + 24, &info);
        xl_mem_home h{};
        bool g = q && xl_mem_home_get(info.home, &h);
        homes_right &= g && info.home == g_home_events[0].id && h.kind == XL_MEM_HOME_GROUP && info.home_offset == i * K64 + 24 &&
                       static_cast<char*>(h.view) + info.home_offset == info.here;
        same &= g && at64(static_cast<char*>(h.view) + info.home_offset) == 0x7000 + i;
    }
    CHECK(homes_right && same);
    // A partial free keeps the group and its chunks. The last free ends it.
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    CHECK(XMemFreePhysicalPages(2000, pages.data()));
    CHECK(stats().groups_now == s0.groups_now + 1 && stats().physical_chunks_now == s0.physical_chunks_now + 157);
    ULONG_PTR one = 1, page = 0;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &one, &page) && one == 1);   // a single page may come from a group's free chunk
    CHECK(XMemFreePhysicalPages(want - 2000, pages.data() + 2000));
    CHECK(XMemFreePhysicalPages(1, &page));
    xl_mem_stats s2 = stats();
    CHECK(s2.groups_now == s0.groups_now && s2.physical_chunks_now == s0.physical_chunks_now && s2.physical_pages_now == s0.physical_pages_now);
    CHECK(g_home_events.size() == 2 && g_home_whats[1] == XL_MEM_HOME_RELEASING &&
          g_home_view_readable == 1);
    // clusters from groups: whole chunks, 2 MiB aligned, mapped by 2 MiB units
    std::vector<ULONG_PTR> clusters(512);
    n = 512;
    CHECK(XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS, &n, clusters.data()) && n == 512 && stats().groups_now == s0.groups_now + 1);
    char* C = static_cast<char*>(XMemVirtualAlloc(nullptr, 16 * M2, MEM_RESERVE | MEM_2MB_PAGES, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    ULONG_PTR firsts[16];
    for (int i = 0; i < 16; i++) firsts[i] = clusters[i * 32];
    CHECK(C && XMemMapPhysicalPages(C, 16, firsts) == C);
    char* F = static_cast<char*>(XMemVirtualAlloc(nullptr, 512 * K64, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    CHECK(F && XMemMapPhysicalPages(F, 512, clusters.data()) == F);
    for (int i = 0; i < 512; i++) at64(F + i * K64, 8) = 0x9000 + i;
    CHECK(!memcmp(C, F, 16 * M2));
    CHECK(VirtualFree(C, 0, MEM_RELEASE) && VirtualFree(F, 0, MEM_RELEASE) && XMemFreePhysicalPages(512, clusters.data()));
    // with groups off (GULFSTREAM_XMEM_GROUPS=0) nothing of this happens: tested by the game's switch, not here
    xl_mem_on_home(nullptr, nullptr);
    CHECK(stats().groups_now == s0.groups_now && stats().physical_chunks_now == s0.physical_chunks_now);
    test_group_split_and_cap(s0);
    printf("  groups made %llu, refused %llu, split %llu\n", stats().groups_made - s0.groups_made, stats().group_failures - s0.group_failures,
           stats().group_splits - s0.group_splits);
}

static void test_homes() {
    printf("14.5: range homes (X3): the title's PAGED_SHARED placeholder, its pieces, fresh pages stored by address\n");
    xl_mem_stats s0 = stats();
    g_home_events.clear();
    g_home_whats.clear();
    g_map_events.clear();
    xl_mem_on_home(on_home, nullptr);
    xl_mem_on_map(on_map, nullptr);
    // the title's way (main, 2026-11-29): a placeholder (flags 7, no access), cut into pieces, each a PAGED_SHARED range
    char* W = static_cast<char*>(XMemVirtualAlloc(nullptr, 8 << 20, 0x42000, 7, PAGE_NOACCESS));
    CHECK(W && VirtualFree(W, 2 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    char* A = static_cast<char*>(XMemVirtualAlloc(W, 2 << 20, 0x20406000, 0x27, 0x1004));
    char* B = static_cast<char*>(XMemVirtualAlloc(W + (2 << 20), 6 << 20, 0x20406000, 0x27, 0x8404));
    CHECK(A == W && B == W + (2 << 20));
    CHECK(g_home_events.size() == 1 && g_home_events[0].kind == XL_MEM_HOME_RANGE && g_home_events[0].title_base == W &&
          g_home_events[0].size == (8 << 20) && stats().range_homes_now == s0.range_homes_now + 1);
    const uint32_t home = g_home_events.empty() ? 0 : g_home_events[0].id;
    // one batch of 128 fresh pages; B gets the first 96, A the last 32: the address order is not the page order
    std::vector<ULONG_PTR> pages(160);
    ULONG_PTR n = 160;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == 160);
    CHECK(XMemMapPhysicalPages(B, 96, pages.data()) == B && XMemMapPhysicalPages(A, 32, pages.data() + 96) == A);
    CHECK(stats().adopted == s0.adopted + 128 && stats().pages_homed == s0.pages_homed + 128);
    bool by_address = true;
    for (size_t i = 0; i < 128; i++) {
        char* at = W + i * K64;
        at64(at, 40) = 0xA000 + i;
        xl_mem_info info{};
        xl_mem_home h{};
        by_address &= xl_mem_query(at + 40, &info) && info.home == home && info.home_offset == i * K64 + 40 && xl_mem_home_get(home, &h) &&
                      static_cast<char*>(h.view) + info.home_offset == info.here && at64(static_cast<char*>(h.view) + i * K64, 40) == 0xA000 + i;
    }
    CHECK(by_address);
    CHECK(g_map_events.size() == 2 && g_map_events[0].at == B && g_map_events[0].pages == 96 && g_map_events[1].at == A &&
          g_map_events[1].pages == 32);
    // a page that was used before (mapped in a CPU range first) is not adopted: it stays in its chunk
    char* C = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 * K64, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    CHECK(C && XMemMapPhysicalPages(C, 1, &pages[128]) == C);
    at64(C) = 0xBEEF;
    CHECK(XMemMapPhysicalPages(B + 95 * K64, 1, &pages[128]));   // over a homed page (pages[95] stays homed: allocated)
    xl_mem_info info{};
    CHECK(xl_mem_query(B + 95 * K64, &info) && info.home != home && at64(B + 95 * K64) == 0xBEEF && stats().adopt_refused == s0.adopt_refused + 1);
    // the homed page shown elsewhere: the same bytes (its home's)
    CHECK(XMemMapPhysicalPages(C + K64, 1, &pages[95]) == C + K64 && at64(C + K64, 40) == 0xA000 + 127);   // B + 95 = W + 127 slots
    CHECK(xl_mem_query(C + K64, &info) && info.home == home && info.home_offset == 127 * K64);
    // a fresh page mapped where a homed page (still allocated) is stored: not adopted either (the slot is taken)
    CHECK(XMemMapPhysicalPages(B + 95 * K64, 1, &pages[129]));
    CHECK(xl_mem_query(B + 95 * K64, &info) && info.home != home && stats().adopt_refused == s0.adopt_refused + 2);
    // once pages[95] is freed (and unmapped everywhere) the slot is free: the next fresh page there is adopted
    CHECK(XMemMapPhysicalPages(C + K64, 1, nullptr) && XMemFreePhysicalPages(1, &pages[95]));
    CHECK(XMemMapPhysicalPages(B + 95 * K64, 1, &pages[130]) && xl_mem_query(B + 95 * K64, &info) && info.home == home &&
          info.home_offset == 127 * K64);
    // the pieces go (as the title gives them back); pages still allocated keep the home; their release ends it
    g_home_view_readable = -1;
    CHECK(VirtualFree(A, 2 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) && VirtualFree(B, 6 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    CHECK(stats().range_homes_now == s0.range_homes_now + 1 && g_home_whats.size() == 1);
    VirtualFree(W, 0, MEM_RELEASE);   // the title's own placeholder (the host's now)
    CHECK(VirtualFree(C, 0, MEM_RELEASE));
    std::vector<ULONG_PTR> rest;
    for (size_t i = 0; i < 160; i++) {
        if (i != 95) rest.push_back(pages[i]);
    }
    CHECK(XMemFreePhysicalPages(rest.size(), rest.data()));
    xl_mem_stats s1 = stats();
    CHECK(s1.range_homes_now == s0.range_homes_now && s1.pages_homed == s0.pages_homed && g_home_whats.size() == 2 &&
          g_home_whats[1] == XL_MEM_HOME_RELEASING && g_home_view_readable == 1);
    CHECK(s1.physical_pages_now == s0.physical_pages_now && s1.physical_chunks_now == s0.physical_chunks_now && s1.views_now == s0.views_now);
    // a plain PAGED_SHARED reservation (not a piece) is its own home; a released range with no page left ends it at once
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, 0x20402000, 0x27, 0x2004));
    CHECK(P && stats().range_homes_now == s0.range_homes_now + 1 && VirtualFree(P, 0, MEM_RELEASE) &&
          stats().range_homes_now == s0.range_homes_now);
    xl_mem_on_home(nullptr, nullptr);
    xl_mem_on_map(nullptr, nullptr);
}

// Adoption races: one thread maps fresh pages into a range home's range while another maps the same pages into a CPU
// range (and holds them): whatever wins, both views show the same bytes afterwards (one storage per page).
static void test_adopt_race() {
    printf("14.5: adoption against a second mapping and a hold of the same fresh page, 2 x 2000 rounds\n");
    char* S = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 * K64, 0x20402000, 0x27, 0x2004));
    char* C = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 * K64, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    CHECK(S && C);
    int bad = 0, adopted = 0;
    xl_mem_stats s0 = stats();
    s0.range_homes_now--;   // S's own (made above)
    for (int round = 0; round < 2000; round++) {
        ULONG_PTR page, n = 1;
        if (!XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, &page)) {
            bad++;
            break;
        }
        const int slot = round % 64;
        std::atomic<int> go{0};
        std::thread other([&] {
            go++;
            while (go < 2) _mm_pause();
            if (round & 1) {
                XMemMapPhysicalPages(C + slot * K64, 1, &page);
            } else {
                void* p = xl_mem_page_hold(page);
                if (p) xl_mem_page_unhold(page);
            }
        });
        go++;
        while (go < 2) _mm_pause();
        XMemMapPhysicalPages(S + slot * K64, 1, &page);
        other.join();
        at64(S + slot * K64, 64) = 0xC000 + round;
        if ((round & 1) && at64(C + slot * K64, 64) != uint64_t(0xC000 + round)) bad++;
        void* here = xl_mem_page_here(page);
        if (!here || at64(here, 64) != uint64_t(0xC000 + round)) bad++;
        XMemMapPhysicalPages(S + slot * K64, 1, nullptr);
        if (round & 1) XMemMapPhysicalPages(C + slot * K64, 1, nullptr);
        XMemFreePhysicalPages(1, &page);
    }
    adopted = int(stats().adopted - s0.adopted);
    printf("  rounds with different bytes in two views: %d; adopted %d of 2000\n", bad, adopted);
    CHECK(bad == 0 && adopted > 0);
    CHECK(VirtualFree(S, 0, MEM_RELEASE) && VirtualFree(C, 0, MEM_RELEASE));
    CHECK(stats().pages_homed == s0.pages_homed && stats().range_homes_now == s0.range_homes_now);
}

// Audit gpumem #4: the host refuses the unmap of a view while a host heap over it is not destroyed yet (error 87).
// Injected here for each kind of view a heap can be opened over (a section pool, a page group, a range home): the
// title's release succeeds after the bounded retry (about 250 ms), the books move the memory to home.zombie_views,
// the audit holds, the id of a home stays taken, and when the host lets go the governor's retry gives it all back.
static int64_t led_row(const char* name, bool bytes) {
    xl_ledger_row rows[256];
    size_t n = xl_mem_ledger(rows, 256);
    for (size_t i = 0; i < n && i < 256; i++) {
        if (!strcmp(rows[i].name, name)) return bytes ? rows[i].bytes_now : rows[i].objects_now;
    }
    return -1;
}
static void test_zombie_views() {
    printf("audit gpumem #4: zombie views (the host refuses an unmap for a while)\n");
    const xl_mem_stats s0 = stats();
    const int64_t z0 = led_row("home.zombie_views", false), sec0 = led_row("home.ram.section", true);
    xl_mem_test_inject(XL_MEM_TEST_FAIL_UNMAP, 1);
    const ULONGLONG t0 = GetTickCount64();
    char* P = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, 0x20003000, 0x183, 0x22004));   // a section pool
    CHECK(P && VirtualFree(P, 0, MEM_RELEASE));
    const ULONGLONG took = GetTickCount64() - t0;
    CHECK(led_row("home.zombie_views", false) == z0 + 1 && led_row("home.zombie_views", true) == (4 << 20) &&
          led_row("home.ram.section", true) == sec0);
    std::vector<ULONG_PTR> pages(256);   // a page group
    ULONG_PTR n = 256;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == 256);
    CHECK(stats().groups_now == s0.groups_now + 1 && XMemFreePhysicalPages(n, pages.data()));
    CHECK(led_row("home.zombie_views", false) == z0 + 2 && stats().groups_now == s0.groups_now);
    char* S = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, 0x20402000, 0x27, 0x2004));   // its range home
    CHECK(S && stats().range_homes_now == s0.range_homes_now + 1 && VirtualFree(S, 0, MEM_RELEASE));
    CHECK(led_row("home.zombie_views", false) == z0 + 3 && stats().range_homes_now == s0.range_homes_now);
    CHECK(xl_mem_audit() == 0);
    xl_mem_test_inject(XL_MEM_TEST_FAIL_UNMAP, 0);
    for (int i = 0; i < 400 && led_row("home.zombie_views", false) != z0; i++) {
        Sleep(10);   // the governor retries 4 times a second
    }
    const xl_mem_stats s1 = stats();
    printf("  a refused release took %llu ms; zombies after the pool, the group and the range home: 3; after the host let "
           "go: %lld\n",
           (unsigned long long)took, (long long)(led_row("home.zombie_views", false) - z0));
    CHECK(led_row("home.zombie_views", false) == z0 && led_row("home.zombie_views", true) == 0);
    CHECK(s1.physical_chunks_now == s0.physical_chunks_now && s1.physical_pages_now == s0.physical_pages_now);
    // the group's chunks and the homes' ids are free again: the same again works, with no zombie
    n = 256;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == 256 && XMemFreePhysicalPages(n, pages.data()));
    CHECK(led_row("home.zombie_views", false) == z0 && stats().groups_now == s0.groups_now && xl_mem_audit() == 0);
}

// Audit pagemap #3: a home's RELEASING (and the 250 ms unmap retry) must run outside every stripe. A page group's pages
// are freed while mapped (zombies), then unmapped: the unmap of the last one ends the group. While the callback waits
// (as the graphics module's bounded drain does), another thread reads an unmapped address of the same 2 MiB window;
// xmem's fault handler takes that window's stripe first. Its read must come back while the callback still waits.
static HANDLE g_sr_go, g_sr_done;
static std::atomic<int> g_sr_releasing, g_sr_returned;
static void on_home_stripe(void*, uint32_t what, const xl_mem_home*) {
    if (what != XL_MEM_HOME_RELEASING) return;
    g_sr_releasing++;
    SetEvent(g_sr_go);
    g_sr_returned = WaitForSingleObject(g_sr_done, 600) == WAIT_OBJECT_0;
}
static void test_stripe_releasing() {
    printf("audit pagemap #3: a home's release runs with no stripe held\n");
    g_sr_go = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_sr_done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_sr_releasing = 0;
    g_sr_returned = 0;
    std::vector<ULONG_PTR> pages(256);
    ULONG_PTR got = pages.size();
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &got, pages.data()) && got == pages.size());
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, 0x20402000, 0x23, 0x2004));   // PAGED_MIRRORED
    CHECK(R && XMemMapPhysicalPages(R, pages.size(), pages.data()) == R);
    xl_mem_on_home(on_home_stripe, nullptr);
    char* probe = R + 254 * K64;   // in the window of the last slot, unmapped before the last slot goes
    double probe_ms = 0;
    std::thread reader([&] {
        WaitForSingleObject(g_sr_go, 20000);
        const double t0 = now();
        (void)readable(probe);
        probe_ms = (now() - t0) * 1e3;
        SetEvent(g_sr_done);
    });
    CHECK(XMemFreePhysicalPages(pages.size(), pages.data()));   // mapped: zombies until unmapped
    CHECK(R && XMemMapPhysicalPages(R, pages.size(), nullptr) == R);
    if (!g_sr_releasing) SetEvent(g_sr_go);
    reader.join();
    xl_mem_on_home(nullptr, nullptr);
    printf("  RELEASING callbacks %d; a fault in the same 2 MiB window %s while the callback waited (%.1f ms)\n",
           g_sr_releasing.load(), g_sr_returned ? "returned" : "DID NOT return", probe_ms);
    CHECK(g_sr_releasing == 1 && g_sr_returned);
    CHECK(R && VirtualFree(R, 0, MEM_RELEASE));
    CloseHandle(g_sr_go);
    CloseHandle(g_sr_done);
    CHECK(xl_mem_audit() == 0);
}


// ---------------------------------------------------------------------------------------------------------------
// X4 (docs\unified-memory-design.md 15.6, steps B1-B3): the reverse map, the CPU write watch, kernel writes.
static xl_mem_watch_stats wst() {
    xl_mem_watch_stats w;
    xl_mem_get_watch_stats(&w);
    return w;
}
struct Dirty {
    void* at;
    uint32_t page;
    uint64_t sequence;
};
// The XL_MEM_CPU_DIRTY entries from *cursor up to the epoch now (waits for entries still being written).
static std::vector<Dirty> dirty_since(uint64_t* cursor) {
    std::vector<Dirty> out;
    const uint64_t target = xl_mem_epoch();
    xl_mem_change c[256];
    bool lost = false;
    for (int spins = 0; *cursor < target && spins < 100000; spins++) {
        size_t n = xl_mem_changes(cursor, c, 256, &lost);
        for (size_t i = 0; i < n; i++) {
            if (c[i].what == XL_MEM_CPU_DIRTY) out.push_back({c[i].address, c[i].page, c[i].sequence});
        }
        if (!n) Sleep(0);
    }
    if (lost) printf("  (journal lapped the reader)\n");
    return out;
}
static DWORD protection(const void* p) {
    MEMORY_BASIC_INFORMATION mi;
    return VirtualQuery(p, &mi, sizeof mi) && mi.State == MEM_COMMIT ? mi.Protect : 0;
}
static bool view_rw(const void* p) { return protection(p) == PAGE_READWRITE; }
static bool view_ro(const void* p) { return protection(p) == PAGE_READONLY; }
static ULONG_PTR one_page() {
    ULONG_PTR p = 0, n = 1;
    XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, &p);
    return n == 1 ? p : 0;
}
static char* cpu_range(size_t bytes) {
    return static_cast<char*>(XMemVirtualAlloc(nullptr, bytes, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
}

// B1: random map / remap / unmap / scatter / clusters / aliases / frees while mapped / range releases over a CPU range,
// a PAGED_SHARED range (range home) and a 2 MiB-unit range, pages from a page group, single chunks and clusters; the
// audit (reverse map = title view bytes / 64 KiB, kWatch, counts) after every round. `touch`: lazy views made by reads.
static int64_t g_rev_base_entries, g_rev_base_nodes;
static void rev_rounds(int rounds, bool touch) {
    const xl_mem_watch_stats w0 = wst();
    uint64_t seed = 4242;
    for (int round = 0; round < rounds; round++) {
        char* C = cpu_range(32 << 20);
        char* S = static_cast<char*>(XMemVirtualAlloc(nullptr, 32 << 20, kReserve64, XMEM_GRAPHICS | XMEM_MAPPABLE, PAGE_READWRITE | 0x22000));
        char* L = static_cast<char*>(XMemVirtualAlloc(nullptr, 8 << 20, MEM_RESERVE | MEM_2MB_PAGES, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
        char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 32 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
        CHECK(C && S && L && G);
        xl_mem_info info{};
        CHECK(S && xl_mem_query(S, &info) && info.cls == XL_MEM_CLASS_PAGED_SHARED);
        std::vector<ULONG_PTR> group(256), single(64), cluster(64);
        ULONG_PTR n = 256;
        CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, group.data()) && n == 256);
        for (auto& p : single) p = one_page();
        n = 64;
        CHECK(XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS, &n, cluster.data()) && n == 64);
        std::vector<ULONG_PTR> all;
        all.insert(all.end(), group.begin(), group.end());
        all.insert(all.end(), single.begin(), single.end());
        all.insert(all.end(), cluster.begin(), cluster.end());
        std::vector<ULONG_PTR> freed;
        auto pick = [&] { return all[rnd(seed) % all.size()]; };
        for (int op = 0; op < 3000; op++) {
            uint64_t r = rnd(seed);
            char* base = (r & 1) ? C : S;
            size_t slot = (r >> 8) % 500;
            switch ((r >> 4) % 10) {
            case 0: case 1: {
                ULONG_PTR p = pick();
                XMemMapPhysicalPages(base + slot * K64, 1, &p);
                break;
            }
            case 2: {   // a run of consecutive pages of the group
                size_t first = (r >> 20) % 240, count = 1 + (r >> 30) % 16;
                XMemMapPhysicalPages(base + slot * K64, count, group.data() + first);
                break;
            }
            case 3: {   // scatter over both ranges, maps and unmaps mixed
                PVOID where[8];
                ULONG_PTR what[8];
                for (int k = 0; k < 8; k++) {
                    uint64_t q = rnd(seed);
                    where[k] = ((q & 1) ? C : S) + ((q >> 8) % 500) * K64;
                    what[k] = (q >> 4) % 4 ? pick() : 0;
                }
                XMemMapPhysicalPagesScatter(where, 8, what);
                break;
            }
            case 4: XMemMapPhysicalPages(base + slot * K64, 1 + (r >> 30) % 32, nullptr); break;
            case 5: {   // clusters (and their pages one by one elsewhere: a page in a cluster view and a 64 KiB view)
                ULONG_PTR first = (r >> 20) & 1 ? cluster[32] : cluster[0];
                XMemMapPhysicalPages(L + ((r >> 24) % 4) * M2, 1, (r >> 28) % 3 ? &first : nullptr);
                break;
            }
            case 6: {   // one page at three addresses (a chain of nodes)
                ULONG_PTR p = pick();
                PVOID where[3] = {C + slot * K64, S + ((slot + 97) % 500) * K64, C + ((slot + 211) % 500) * K64};
                ULONG_PTR what[3] = {p, p, p};
                XMemMapPhysicalPagesScatter(where, 3, what);
                break;
            }
            case 7: xl_mem_alias(G + ((r >> 20) % 400) * K64, base + slot * K64, 1 + (r >> 30) % 8); break;   // not views
            case 8:
                if (touch) {
                    uint64_t v;
                    read64(base + slot * K64, &v);
                }
                break;
            case 9:
                if (op % 50 == 9 && !single.empty()) {   // free while mapped (a zombie until its last view goes)
                    ULONG_PTR p = single.back();
                    single.pop_back();
                    if (p && XMemFreePhysicalPages(1, &p)) freed.push_back(p);
                    auto it = std::find(all.begin(), all.end(), p);
                    if (it != all.end()) all.erase(it);
                }
                break;
            }
        }
        CHECK(xl_mem_audit() == 0);
        xl_mem_watch_stats w = wst();
        CHECK(int64_t(w.rev_entries) == led_row("views", true) / int64_t(K64));
        if (round == 0) {
            printf("  round 0: %llu reverse-map entries for %lld views (%lld MiB), %llu nodes\n", w.rev_entries, led_row("views", false),
                   led_row("views", true) >> 20, w.rev_nodes);
        }
        // the ranges go with their views in them (release_range), then the pages
        if (round & 1) {
            CHECK(VirtualFree(C, 0, MEM_RELEASE) && VirtualFree(S, 0, MEM_RELEASE));
            CHECK(xl_mem_audit() == 0);
            CHECK(VirtualFree(L, 0, MEM_RELEASE));
        } else {
            CHECK(VirtualFree(L, 0, MEM_RELEASE) && VirtualFree(S, 0, MEM_RELEASE) && VirtualFree(C, 0, MEM_RELEASE));
        }
        VirtualFree(G, 0, MEM_RELEASE);
        CHECK(XMemFreePhysicalPages(group.size(), group.data()) && XMemFreePhysicalPages(cluster.size(), cluster.data()));
        for (ULONG_PTR p : single) CHECK(XMemFreePhysicalPages(1, &p));
        w = wst();
        CHECK(xl_mem_audit() == 0 && w.rev_entries == w0.rev_entries && w.rev_nodes == w0.rev_nodes);
    }
    xl_mem_watch_stats w = wst();
    printf("  %d rounds: reverse map back to %llu entries, %llu nodes (row watch.rev_nodes %lld)\n", rounds, w.rev_entries, w.rev_nodes,
           led_row("watch.rev_nodes", false));
}
static int child_rev_lazy() {
    if (!lazy_mode()) return 2;
    rev_rounds(4, true);
    return g_failed ? 1 : 0;
}
static void test_rev() {
    printf("X4 B1: the reverse map (random mapping of every kind, audit after each round)\n");
    rev_rounds(8, false);
    bool timed_out;
    DWORD code = run_child("rev_lazy", L"GULFSTREAM_XMEM_LAZY", L"1", 120000, &timed_out);
    printf("  the same with lazy views (child): exit code %lu%s\n", code, timed_out ? " (TIMED OUT)" : "");
    CHECK(code == 0 && !timed_out);
}

// B2: one page at two addresses and an alias.
static void test_watch_basic() {
    printf("X4 B2 watch: one page at two addresses and an alias\n");
    char* R = cpu_range(16 << 20);
    char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 16 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    ULONG_PTR pg = one_page();
    const uint32_t P = index_of(pg);
    char* A = R;
    char* B = R + 100 * K64;   // another 2 MiB window: another stripe
    CHECK(R && G && pg && XMemMapPhysicalPages(A, 1, &pg) && XMemMapPhysicalPages(B, 1, &pg) && xl_mem_alias(G, A, 1));
    xl_mem_info info{};
    CHECK(xl_mem_query(A, &info) && info.here);
    char* here = static_cast<char*>(info.here);
    at64(A) = 1;
    const xl_mem_watch_stats w0 = wst();
    uint64_t cursor = xl_mem_epoch();
    CHECK(xl_mem_watch_add(&P, 1) == 1);
    CHECK(view_ro(A) && view_ro(B) && led_row("watch.pages", false) == 1);
    volatile uint64_t sink = at64(A, 8) + at64(B, 16);
    (void)sink;
    CHECK(wst().handler_faults == w0.handler_faults);   // reads never fault
    at64(A, 64) = 0x1111;                                // view 1: one fault, one entry
    xl_mem_watch_stats w1 = wst();
    CHECK(w1.handler_faults == w0.handler_faults + 1 && w1.hits == w0.hits + 1 && xl_mem_watch_hits() == w1.hits);
    std::vector<Dirty> d = dirty_since(&cursor);
    CHECK(d.size() == 1 && d[0].page == P && d[0].at == A);
    at64(A, 128) = 0x2222;   // the second write: nothing
    CHECK(wst().handler_faults == w1.handler_faults && view_rw(A) && view_ro(B));
    at64(B, 256) = 0x3333;   // view 2: a secondary fault, no entry
    xl_mem_watch_stats w2 = wst();
    CHECK(w2.handler_faults == w1.handler_faults + 1 && w2.secondary_faults == w1.secondary_faults + 1 && w2.hits == w1.hits);
    CHECK(dirty_since(&cursor).empty());
    CHECK(at64(here, 64) == 0x1111 && at64(here, 128) == 0x2222 && at64(here, 256) == 0x3333);   // the bytes, through the window
    CHECK(xl_mem_watch_add(&P, 1) == 1 && view_ro(A) && view_ro(B));                               // re-armed (count 2)
    at64(B, 512) = 0x4444;
    d = dirty_since(&cursor);
    CHECK(d.size() == 1 && d[0].at == B && d[0].page == P);
    xl_mem_watch_end(&P, 1);
    CHECK(view_ro(A));   // still counted: A keeps its watch
    xl_mem_watch_end(&P, 1);
    CHECK(view_rw(A) && view_rw(B) && led_row("watch.pages", false) == 0);
    xl_mem_watch_stats w3 = wst();
    at64(A, 8) = 5;
    at64(B, 8) = 6;
    CHECK(wst().handler_faults == w3.handler_faults && dirty_since(&cursor).empty());
    CHECK(w3.rev_entries == w0.rev_entries);   // the alias is not a view
    CHECK(xl_mem_audit() == 0);
    // the cost (15.7, informative here): arm 64 pages of one view each, then one write fault each
    std::vector<ULONG_PTR> many(64);
    for (auto& p : many) p = one_page();
    std::vector<uint32_t> idx;
    for (auto p : many) idx.push_back(index_of(p));
    CHECK(XMemMapPhysicalPages(R + 128 * K64, 64, many.data()));
    double t = now();
    CHECK(xl_mem_watch_add(idx.data(), 64) == 64);
    double arm = (now() - t) * 1e6 / 64;
    t = now();
    for (int i = 0; i < 64; i++) at64(R + (128 + i) * K64, 0) = i;
    double fault = (now() - t) * 1e6 / 64;
    t = now();
    xl_mem_watch_end(idx.data(), 64);
    double end = (now() - t) * 1e6 / 64;
    xl_mem_watch_stats w4 = wst();
    printf("  arm %.2f us a view, write fault round trip %.2f us, end %.2f us a page (handler: %llu faults, max %.1f us)\n", arm, fault, end,
           w4.handler_faults, w4.handler_ns_max / 1e3);
    dirty_since(&cursor);
    XMemMapPhysicalPages(R + 128 * K64, 64, nullptr);
    for (auto p : many) XMemFreePhysicalPages(1, &p);
    VirtualFree(R, 0, MEM_RELEASE);
    VirtualFree(G, 0, MEM_RELEASE);
    XMemFreePhysicalPages(1, &pg);
    CHECK(xl_mem_audit() == 0);
}

// newview: a view mapped after the arm comes up read-only and faults.
static void test_watch_newview() {
    printf("X4 B2 watch_newview: a view born under an armed page\n");
    char* R = cpu_range(8 << 20);
    ULONG_PTR pg = one_page();
    const uint32_t P = index_of(pg);
    CHECK(R && pg && XMemMapPhysicalPages(R, 1, &pg));
    const xl_mem_watch_stats w0 = wst();
    uint64_t cursor = xl_mem_epoch();
    CHECK(xl_mem_watch_add(&P, 1) == 1);
    char* B = R + 40 * K64;
    CHECK(XMemMapPhysicalPages(B, 1, &pg) && view_ro(B) && wst().views_born_protected == w0.views_born_protected + 1);
    at64(B, 24) = 7;
    std::vector<Dirty> d = dirty_since(&cursor);
    CHECK(d.size() == 1 && d[0].at == B && wst().handler_faults == w0.handler_faults + 1);
    at64(R, 24) = 8;   // the first view: a secondary fault
    CHECK(wst().secondary_faults == w0.secondary_faults + 1 && dirty_since(&cursor).empty());
    xl_mem_watch_end(&P, 1);
    CHECK(view_rw(R) && view_rw(B));
    XMemMapPhysicalPages(R, 1, nullptr);
    XMemMapPhysicalPages(B, 1, nullptr);
    XMemFreePhysicalPages(1, &pg);
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

// remap: the address shows an unwatched page: no fault; mapped back: fault.
static void test_queue_word() {
    printf("Deferred queue word across two remapped pages and a raw-VA negative control\n");
    char* va = cpu_range(8 << 20);
    ULONG_PTR pages[4] = {one_page(), one_page(), one_page(), one_page()};
    CHECK(va && XMemMapPhysicalPages(va, 2, pages));
    uint32_t watched[2] = {index_of(pages[0]), index_of(pages[1])};
    CHECK(xl_mem_watch_add(watched, 2) == 2);
    char* address = va + K64 - 4;
    xl_mem_word target;
    xl_mem_word_begin(address, 8, &target);
    CHECK(target.first == 4 && target.page[0] == watched[0] && target.page[1] == watched[1]);
    CHECK(XMemMapPhysicalPages(va, 2, pages + 2));
    uint64_t sentinel = 0x1234567887654321ull, value = 0xabcdeffe87654322ull;
    memcpy(address, &sentinel, 8);
    uint64_t cursor = xl_mem_epoch();
    CHECK(xl_mem_word_store(&target, address, value));
    CHECK(memcmp(address, &sentinel, 8) == 0);
    CHECK(memcmp(target.dest[0], &value, 4) == 0 && memcmp(target.dest[1], (char*)&value + 4, 4) == 0);
    auto changes = dirty_since(&cursor);
    CHECK(changes.size() == 2 && changes[0].page == watched[0] && changes[1].page == watched[1]);
    // Former completion logic, on harness-owned memory only.
    memcpy(address, &value, 8);
    CHECK(memcmp(address, &sentinel, 8) != 0);
    xl_mem_word_end(&target);
    xl_mem_watch_end(watched, 2);
    CHECK(XMemMapPhysicalPages(va, 2, nullptr));
    CHECK(XMemFreePhysicalPages(4, pages));
    CHECK(VirtualFree(va, 0, MEM_RELEASE));
    uint32_t local = 0;
    xl_mem_word_begin(&local, 4, &target);
    CHECK(xl_mem_word_store(&target, &local, 42) && local == 42);
    xl_mem_word_end(&target);
    CHECK(xl_mem_audit() == 0);
}

static void test_watch_remap() {
    printf("X4 B2 watch_remap: the address of a watched view shows another page, then the watched one again\n");
    char* R = cpu_range(8 << 20);
    ULONG_PTR p = one_page(), q = one_page();
    const uint32_t P = index_of(p);
    CHECK(R && p && q && XMemMapPhysicalPages(R, 1, &p));
    CHECK(xl_mem_watch_add(&P, 1) == 1 && view_ro(R));
    const xl_mem_watch_stats w0 = wst();
    uint64_t cursor = xl_mem_epoch();
    CHECK(XMemMapPhysicalPages(R, 1, &q) && view_rw(R));
    at64(R, 0) = 1;
    CHECK(wst().handler_faults == w0.handler_faults && dirty_since(&cursor).empty());
    CHECK(XMemMapPhysicalPages(R, 1, &p) && view_ro(R));
    at64(R, 0) = 2;
    std::vector<Dirty> d = dirty_since(&cursor);
    CHECK(d.size() == 1 && d[0].at == R && d[0].page == P && wst().handler_faults == w0.handler_faults + 1);
    xl_mem_watch_end(&P, 1);
    CHECK(view_rw(R));
    XMemMapPhysicalPages(R, 1, nullptr);
    XMemFreePhysicalPages(1, &p);
    XMemFreePhysicalPages(1, &q);
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

// free_reuse: an index freed while counted comes back NOT armed since audit X4 #3 (the free clears kArmed): the new
// owner's views are born writable, no fault, no entry; the count stays until its end, after which nothing changes either.
static void test_watch_free_reuse() {
    printf("X4 B2 watch_free_reuse: a page freed while counted, handed out again\n");
    char* R = cpu_range(8 << 20);
    std::vector<ULONG_PTR> chunk(32);   // a chunk of our own, so that the freed index is the lowest free one there
    ULONG_PTR n = 32;
    CHECK(R && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, chunk.data()) && n == 32);
    ULONG_PTR p = chunk[0];
    const uint32_t P = index_of(p);
    CHECK(XMemMapPhysicalPages(R, 1, &p) && xl_mem_watch_add(&P, 1) == 1);
    CHECK(XMemMapPhysicalPages(R, 1, nullptr) && XMemFreePhysicalPages(1, &chunk[0]));
    std::vector<ULONG_PTR> taken;
    ULONG_PTR back = 0;
    for (int i = 0; i < 4096 && !back; i++) {
        ULONG_PTR x = one_page();
        if (x == p) back = x; else taken.push_back(x);
    }
    CHECK(back == p);
    const xl_mem_watch_stats w0 = wst();
    uint64_t cursor = xl_mem_epoch();
    CHECK(XMemMapPhysicalPages(R + K64, 1, &back) && view_rw(R + K64));
    at64(R + K64, 0) = 3;
    CHECK(dirty_since(&cursor).empty() && wst().handler_faults == w0.handler_faults && wst().freed_disarmed > 0);
    xl_mem_watch_end(&P, 1);
    CHECK(XMemMapPhysicalPages(R + 2 * K64, 1, &back) && view_rw(R + 2 * K64));
    at64(R + 2 * K64, 0) = 4;
    CHECK(wst().handler_faults == w0.handler_faults && dirty_since(&cursor).empty());
    XMemMapPhysicalPages(R, 4, nullptr);
    chunk[0] = back;
    XMemFreePhysicalPages(32, chunk.data());
    for (ULONG_PTR x : taken) XMemFreePhysicalPages(1, &x);
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0 && led_row("watch.pages", false) == 0);
}

// pairs: add / end from 4 threads in any order (and a writer): counts end at 0, no view left read-only.
static void test_watch_pairs() {
    printf("X4 B2 watch_pairs: add / end from 4 threads in any order, a writer meanwhile\n");
    char* R = cpu_range(16 << 20);
    std::vector<ULONG_PTR> pages(64);
    ULONG_PTR n = 64;
    CHECK(R && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == 64);
    CHECK(XMemMapPhysicalPages(R, 64, pages.data()) && XMemMapPhysicalPages(R + 100 * K64, 32, pages.data()));
    std::vector<uint32_t> idx;
    for (auto p : pages) idx.push_back(index_of(p));
    const xl_mem_watch_stats w0 = wst();
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&, t] {
            uint64_t seed = 99 + t;
            for (int i = 0; i < 3000; i++) {
                uint32_t set[8];
                int k = 1 + int(rnd(seed) % 8);
                for (int j = 0; j < k; j++) set[j] = idx[rnd(seed) % idx.size()];
                xl_mem_watch_add(set, k);
                if (rnd(seed) & 1) SwitchToThread();
                // ended in another order than added
                for (int j = k; j-- > 0;) xl_mem_watch_end(&set[j], 1);
            }
        });
    }
    std::thread writer([&] {
        uint64_t seed = 5;
        while (!stop) {
            uint64_t r = rnd(seed);
            at64((r & 1) ? R + ((r >> 8) % 64) * K64 : R + (100 + (r >> 8) % 32) * K64, ((r >> 20) % 8192) * 8) = r;
        }
    });
    for (auto& t : threads) t.join();
    stop = true;
    writer.join();
    xl_mem_watch_stats w = wst();
    bool all_rw = true;
    for (int i = 0; i < 64; i++) all_rw &= view_rw(R + i * K64);
    for (int i = 0; i < 32; i++) all_rw &= view_rw(R + (100 + i) * K64);
    printf("  %llu adds, %llu arms, %llu hits, %llu secondary faults; pages counted %llu, unbalanced %llu, every view writable: %s\n",
           w.adds - w0.adds, w.arms - w0.arms, w.hits - w0.hits, w.secondary_faults - w0.secondary_faults, w.pages_counted,
           w.unbalanced_ends - w0.unbalanced_ends, all_rw ? "yes" : "NO");
    CHECK(all_rw && w.pages_counted == 0 && w.unbalanced_ends == w0.unbalanced_ends && led_row("watch.pages", false) == 0);
    CHECK(xl_mem_audit() == 0);
    XMemMapPhysicalPages(R, 160, nullptr);
    XMemFreePhysicalPages(64, pages.data());
    VirtualFree(R, 0, MEM_RELEASE);
}

// cluster: one page of a 2 MiB view.
static void test_watch_cluster() {
    printf("X4 B2 watch_cluster: one page of a 2 MiB cluster view\n");
    char* L = static_cast<char*>(XMemVirtualAlloc(nullptr, 4 << 20, MEM_RESERVE | MEM_2MB_PAGES, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    std::vector<ULONG_PTR> cl(32);
    ULONG_PTR n = 32;
    CHECK(L && XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS, &n, cl.data()) && n == 32 && XMemMapPhysicalPages(L, 1, &cl[0]));
    const uint32_t P = index_of(cl[5]);
    const xl_mem_watch_stats w0 = wst();
    uint64_t cursor = xl_mem_epoch();
    CHECK(xl_mem_watch_add(&P, 1) == 1 && view_ro(L + 5 * K64) && view_rw(L + 4 * K64) && view_rw(L + 6 * K64));
    at64(L + 6 * K64, 0) = 1;   // a neighbour in the same view: nothing
    CHECK(wst().handler_faults == w0.handler_faults);
    at64(L + 5 * K64, 8) = 2;
    std::vector<Dirty> d = dirty_since(&cursor);
    CHECK(d.size() == 1 && d[0].at == L + 5 * K64 && d[0].page == P && wst().handler_faults == w0.handler_faults + 1);
    CHECK(xl_mem_watch_add(&P, 1) == 1 && view_ro(L + 5 * K64));   // re-armed inside the cluster view
    CHECK(XMemMapPhysicalPages(L + M2, 1, &cl[0]) && view_ro(L + M2 + 5 * K64) && view_rw(L + M2 + 7 * K64));   // born armed
    at64(L + M2 + 5 * K64, 8) = 3;
    d = dirty_since(&cursor);
    CHECK(d.size() == 1 && d[0].at == L + M2 + 5 * K64);
    xl_mem_watch_end(&P, 1);
    xl_mem_watch_end(&P, 1);
    CHECK(view_rw(L + 5 * K64) && view_rw(L + M2 + 5 * K64));
    XMemMapPhysicalPages(L, 2, nullptr);
    XMemFreePhysicalPages(32, cl.data());
    VirtualFree(L, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

// lazy (child, GULFSTREAM_XMEM_LAZY=1): views made on first touch under an armed page come up read-only.
static int child_watch_lazy() {
    if (!lazy_mode()) return 2;
    char* R = cpu_range(8 << 20);
    ULONG_PTR pg = one_page();
    const uint32_t P = index_of(pg);
    CHECK(R && pg && XMemMapPhysicalPages(R, 1, &pg) && XMemMapPhysicalPages(R + 50 * K64, 1, &pg));
    CHECK(xl_mem_watch_add(&P, 1) == 1);
    uint64_t cursor = xl_mem_epoch();
    uint64_t v;
    CHECK(read64(R, &v) && view_ro(R));   // first touch by a read: the view, read-only
    at64(R, 8) = 1;
    std::vector<Dirty> d = dirty_since(&cursor);
    CHECK(d.size() == 1 && d[0].at == R);
    CHECK(xl_mem_watch_add(&P, 1) == 1);
    at64(R + 50 * K64, 8) = 2;   // first touch by a write: the view is made, then the write faults once more
    d = dirty_since(&cursor);
    CHECK(d.size() == 1 && d[0].at == R + 50 * K64);
    xl_mem_watch_end(&P, 1);
    xl_mem_watch_end(&P, 1);
    CHECK(view_rw(R) && view_rw(R + 50 * K64));
    XMemMapPhysicalPages(R, 64, nullptr);
    XMemFreePhysicalPages(1, &pg);
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
    return g_failed ? 1 : 0;
}
static void test_watch_lazy() {
    printf("X4 B2 watch_lazy: lazy views (child, GULFSTREAM_XMEM_LAZY=1)\n");
    bool timed_out;
    DWORD code = run_child("watch_lazy", L"GULFSTREAM_XMEM_LAZY", L"1", 30000, &timed_out);
    printf("  child: exit code %lu%s\n", code, timed_out ? " (TIMED OUT)" : "");
    CHECK(code == 0 && !timed_out);
}

// title_protect: the title's VirtualProtect over a watched view counts as a write; the view is never armed again; a
// fault on what the title protected goes to the title.
static void test_watch_title_protect() {
    printf("X4 B2 watch_title_protect: the title protects a watched view itself\n");
    char* R = cpu_range(8 << 20);
    ULONG_PTR pg = one_page();
    const uint32_t P = index_of(pg);
    char* A = R;
    char* B = R + 60 * K64;
    CHECK(R && pg && XMemMapPhysicalPages(A, 1, &pg) && XMemMapPhysicalPages(B, 1, &pg) && xl_mem_watch_add(&P, 1) == 1);
    const xl_mem_watch_stats w0 = wst();
    uint64_t cursor = xl_mem_epoch();
    DWORD old = 0;
    CHECK(VirtualProtect(A, K64, PAGE_READONLY, &old) && old == PAGE_READWRITE);   // through the patched import
    std::vector<Dirty> d = dirty_since(&cursor);
    CHECK(d.size() == 1 && d[0].at == A && wst().title_protect_hits == w0.title_protect_hits + 1);
    CHECK(!write64(A + 8, 1));   // the title's own protection: its fault reaches the title
    CHECK(VirtualProtect(A, K64, PAGE_READWRITE, &old) && write64(A + 8, 2) && wst().handler_faults == w0.handler_faults);
    CHECK(xl_mem_watch_add(&P, 1) == 0 && view_rw(A) && view_ro(B));   // A is never armed again; B is
    at64(B, 8) = 3;
    d = dirty_since(&cursor);
    CHECK(d.size() == 1 && d[0].at == B);
    xl_mem_watch_end(&P, 1);
    xl_mem_watch_end(&P, 1);
    CHECK(view_rw(A) && view_rw(B));
    XMemMapPhysicalPages(A, 1, nullptr);   // the view goes, kTitleProt with it: a new view there can be armed
    CHECK(XMemMapPhysicalPages(A, 1, &pg) && xl_mem_watch_add(&P, 1) == 1 && view_ro(A));
    xl_mem_watch_end(&P, 1);
    XMemMapPhysicalPages(R, 64, nullptr);
    XMemFreePhysicalPages(1, &pg);
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

// storm: 16 threads write one armed page at once: at most 16 faults, one entry.
static void test_watch_storm() {
    printf("X4 B2 watch_storm: 16 threads, one armed page\n");
    char* R = cpu_range(8 << 20);
    ULONG_PTR pg = one_page();
    const uint32_t P = index_of(pg);
    CHECK(R && pg && XMemMapPhysicalPages(R, 1, &pg) && xl_mem_watch_add(&P, 1) == 1);
    const xl_mem_watch_stats w0 = wst();
    uint64_t cursor = xl_mem_epoch();
    HANDLE go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::vector<std::thread> threads;
    for (int t = 0; t < 16; t++) {
        threads.emplace_back([&, t] {
            WaitForSingleObject(go, INFINITE);
            at64(R, size_t(t) * 4096) = 0x5700 + t;
        });
    }
    Sleep(20);
    SetEvent(go);
    for (auto& t : threads) t.join();
    CloseHandle(go);
    const xl_mem_watch_stats w = wst();
    std::vector<Dirty> d = dirty_since(&cursor);
    bool all = true;
    for (int t = 0; t < 16; t++) all &= at64(R, size_t(t) * 4096) == 0x5700u + t;
    printf("  %llu faults, %zu entries, all 16 writes there: %s\n", w.handler_faults - w0.handler_faults, d.size(), all ? "yes" : "NO");
    CHECK(w.handler_faults - w0.handler_faults <= 16 && w.handler_faults > w0.handler_faults && d.size() == 1 && all);
    xl_mem_watch_end(&P, 1);
    XMemMapPhysicalPages(R, 1, nullptr);
    XMemFreePhysicalPages(1, &pg);
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

// race: 4 writers on 256 pages (through their first view and through second views a remapper makes and takes away),
// an armer loop like the graphics module's reads (add, copy through the window, compare with the copy of the cycle
// before, then end the counts of the cycle before: a page under the loop never passes through 0). A page whose bytes
// changed between two copies without a CPU_DIRTY entry numbered at or after the epoch taken before the earlier add is a
// failure (I12).
static uint64_t g_race_failures;
// `control`: the counts of the cycle before end BEFORE the add (a page passes through 0 between two reads): writes in that
// gap are not watched, so the check must find failures (it proves the check can see a missed write).
static void test_watch_race(int seconds, bool control = false, bool sparse = false) {
    printf("X4 B2 watch_race: 4 writers, an armer, a remapper, 256 pages, %d s%s\n", seconds, control ? " (CONTROL: end before add)" : "");
    const int N = 256;
    char* R = cpu_range(32 << 20);
    char* R2 = cpu_range(32 << 20);
    std::vector<ULONG_PTR> pages(N);
    ULONG_PTR n = N;
    CHECK(R && R2 && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == N && XMemMapPhysicalPages(R, N, pages.data()));
    std::vector<uint32_t> idx(N);
    std::vector<const char*> here(N);
    for (int i = 0; i < N; i++) {
        idx[i] = index_of(pages[i]);
        here[i] = static_cast<const char*>(xl_mem_page_here(pages[i]));
    }
    const xl_mem_watch_stats w0 = wst();
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> writes{0}, refused{0}, remaps{0};
    // A race-free title does not write an address while it maps it (15.5: the ~1 us between a view's birth and its
    // protection is the title's own race): writers through the second views hold that slot's lock shared.
    std::vector<SRWLOCK> slot_lock(N, SRWLOCK_INIT);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&, t] {
            uint64_t seed = 1234 + t, count = 0;
            while (!stop) {
                uint64_t r = rnd(seed);
                const size_t i = r % N, off = ((r >> 16) % 8192) * 8;
                if ((r >> 40) & 3) {
                    at64(R + i * K64, off) = r;
                } else {
                    AcquireSRWLockShared(&slot_lock[i]);
                    if (!write64(R2 + i * K64 + off, r)) refused++;   // not mapped there just now
                    ReleaseSRWLockShared(&slot_lock[i]);
                }
                if (control || sparse) Sleep(1);   // sparse: each page written about 16 times a second
                if ((++count & 255) == 0) {
                    writes += 256;
                    Sleep(0);
                }
            }
        });
    }
    threads.emplace_back([&] {   // the remapper: second views come and go
        uint64_t seed = 777;
        std::vector<bool> mapped(N);
        while (!stop) {
            const size_t i = rnd(seed) % N;
            AcquireSRWLockExclusive(&slot_lock[i]);
            XMemMapPhysicalPages(R2 + i * K64, 1, mapped[i] ? nullptr : &pages[i]);
            ReleaseSRWLockExclusive(&slot_lock[i]);
            mapped[i] = !mapped[i];
            if ((++remaps & 7) == 0) SwitchToThread();
        }
    });
    std::vector<uint8_t> prev(size_t(N) * K64), cur(size_t(N) * K64);
    std::vector<uint64_t> last(N, 0);
    uint64_t cursor = xl_mem_epoch(), e_prev = 0, cycles = 0, failures = 0, entries = 0;
    const double until = now() + seconds;
    while (now() < until) {
        const uint64_t e = xl_mem_epoch();
        if (control && cycles) {   // sparse writers and a gap in which nothing is counted: writes there are missed
            xl_mem_watch_end(idx.data(), N);
            Sleep(1);
        }
        xl_mem_watch_add(idx.data(), N);
        for (int i = 0; i < N; i++) memcpy(cur.data() + size_t(i) * K64, here[i], K64);
        for (const Dirty& d : dirty_since(&cursor)) {
            for (int i = 0; i < N; i++) {
                if (idx[i] == d.page) last[i] = d.sequence;
            }
            entries++;
        }
        if (cycles) {
            for (int i = 0; i < N; i++) {
                if (memcmp(cur.data() + size_t(i) * K64, prev.data() + size_t(i) * K64, K64) && last[i] < e_prev) {
                    failures++;
                }
            }
            if (!control) {
                xl_mem_watch_end(idx.data(), N);   // the counts of the cycle before
            }
        }
        prev.swap(cur);
        e_prev = e;
        cycles++;
    }
    xl_mem_watch_end(idx.data(), N);
    stop = true;
    for (auto& t : threads) t.join();
    const xl_mem_watch_stats w = wst();
    XMemMapPhysicalPages(R2, N, nullptr);
    bool all_rw = true;
    for (int i = 0; i < N; i++) all_rw &= view_rw(R + i * K64);
    g_race_failures = failures;
    printf("  %llu cycles, %llu writes, %llu remaps, %llu entries, %llu faults (%llu secondary), %llu views born read-only: %llu FAILURES; "
           "every view writable after: %s\n",
           cycles, writes.load(), remaps.load(), entries, w.handler_faults - w0.handler_faults, w.secondary_faults - w0.secondary_faults,
           w.views_born_protected - w0.views_born_protected, failures, all_rw ? "yes" : "NO");
    CHECK((control ? failures > 0 : failures == 0) && cycles > 10 && all_rw && w.pages_counted == 0);
    CHECK(xl_mem_audit() == 0);
    XMemMapPhysicalPages(R, N, nullptr);
    XMemFreePhysicalPages(N, pages.data());
    VirtualFree(R, 0, MEM_RELEASE);
    VirtualFree(R2, 0, MEM_RELEASE);
}

// negatives: never-armed pages never fault; after end no fault and no read-only view; the title's own protection.
static void test_watch_negative() {
    printf("X4 B2 watch_neg: what must not happen\n");
    char* R = cpu_range(8 << 20);
    ULONG_PTR p = one_page(), q = one_page();
    const uint32_t P = index_of(p);
    CHECK(R && p && q && XMemMapPhysicalPages(R, 1, &p) && XMemMapPhysicalPages(R + K64, 1, &q));
    const xl_mem_watch_stats w0 = wst();
    uint64_t cursor = xl_mem_epoch();
    for (int i = 0; i < 1000; i++) at64(R + K64, (i % 8192) * 8) = i;   // never armed
    CHECK(xl_mem_watch_add(&P, 1) == 1);
    for (int i = 0; i < 1000; i++) at64(R + K64, (i % 8192) * 8) = i;   // its neighbour is
    CHECK(wst().handler_faults == w0.handler_faults);
    xl_mem_watch_end(&P, 1);
    CHECK(view_rw(R));
    at64(R, 0) = 1;
    CHECK(wst().handler_faults == w0.handler_faults && dirty_since(&cursor).empty());
    uint32_t bogus = 0x7fffffff;
    CHECK(xl_mem_watch_add(&bogus, 1) == 0);
    xl_mem_watch_end(&P, 1);   // an end without an add: counted, nothing changes
    CHECK(wst().unbalanced_ends == w0.unbalanced_ends + 1 && led_row("watch.pages", false) == 0);
    DWORD old;
    CHECK(VirtualProtect(R + K64, K64, PAGE_READONLY, &old) && !write64(R + K64, 5));   // the title's fault reaches it
    CHECK(VirtualProtect(R + K64, K64, PAGE_READWRITE, &old) && write64(R + K64, 6));
    CHECK(wst().handler_faults == w0.handler_faults);
    XMemMapPhysicalPages(R, 2, nullptr);
    XMemFreePhysicalPages(1, &p);
    XMemFreePhysicalPages(1, &q);
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

// B3 watch_kernel: ReadFile (through kernelbase's patched NtReadFile, audit X4 #3) into an armed page succeeds and leaves
// one entry (written when the call returned); ntdll's own NtReadFile into a read-only view fails with an access violation
// status without reaching the handler (W4).
static void test_watch_kernel() {
    printf("X4 B3 watch_kernel: kernel writes into an armed page\n");
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    GetTempFileNameW(dir, L"x4k", 0, path);
    std::vector<uint64_t> pattern(K64 / 8);
    for (size_t i = 0; i < pattern.size(); i++) pattern[i] = 0x4b00000000ull + i;
    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    DWORD got = 0;
    CHECK(h != INVALID_HANDLE_VALUE && WriteFile(h, pattern.data(), DWORD(K64), &got, nullptr) && got == K64);
    char* R = cpu_range(8 << 20);
    ULONG_PTR pg = one_page();
    const uint32_t P = index_of(pg);
    CHECK(R && pg && XMemMapPhysicalPages(R, 1, &pg) && xl_mem_watch_add(&P, 1) == 1 && view_ro(R));
    const xl_mem_watch_stats w0 = wst();
    uint64_t cursor = xl_mem_epoch();
    SetFilePointer(h, 0, nullptr, FILE_BEGIN);
    BOOL ok = ReadFile(h, R, DWORD(K64), &got, nullptr);   // the title's import: patched
    std::vector<Dirty> d = dirty_since(&cursor);
    const xl_mem_watch_stats w1 = wst();
    CHECK(ok && got == K64 && !memcmp(R, pattern.data(), K64));
    CHECK(d.size() == 1 && d[0].at == R && d[0].page == P && w1.kernel_write_hits == w0.kernel_write_hits + 1 &&
          w1.handler_faults == w0.handler_faults);
    CHECK(w1.kernel_calls == w0.kernel_calls + 1 && w1.kernel_done_dirty == w0.kernel_done_dirty + 1);
    CHECK(xl_mem_watch_add(&P, 1) == 1 && view_ro(R));   // armed again
    using NtReadFileFn = LONG(NTAPI*)(HANDLE, HANDLE, void*, void*, void*, void*, ULONG, LARGE_INTEGER*, ULONG*);
    NtReadFileFn host = reinterpret_cast<NtReadFileFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtReadFile"));
    ULONG_PTR iosb[2] = {};
    LARGE_INTEGER zero{};
    const LONG status = host ? host(h, nullptr, nullptr, nullptr, iosb, R, ULONG(K64), &zero, nullptr) : 0;
    const xl_mem_watch_stats w2 = wst();
    printf("  through kernelbase: %s, 1 entry; ntdll's own NtReadFile into the read-only view: status %#lx, handler calls %llu\n",
           ok ? "read" : "FAILED", status, w2.handler_faults - w1.handler_faults);
    CHECK(status == LONG(0xC0000005) && w2.handler_faults == w1.handler_faults && dirty_since(&cursor).empty());
    xl_mem_watch_end(&P, 1);
    xl_mem_watch_end(&P, 1);
    CHECK(view_rw(R));
    CloseHandle(h);
    XMemMapPhysicalPages(R, 1, nullptr);
    XMemFreePhysicalPages(1, &pg);
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

// ---------------------------------------------------------------------------------------------------------------
// Audit of X4 B1-B3 (2026-11-30; findings in xl-scratch\audit-x4\FINDINGS.md). Run by name only:
// `xmem_test test audit_x4` (all) or `test audit_x4_kernel_race | audit_x4_unbuffered | audit_x4_fread |
// audit_x4_protect_refused`. Every CHECK states the CORRECT behaviour (they failed before the fixes: 7 of 28); since the
// fixes they are part of the plain `test` run too.

// Findings 1 and 2: the announcement of a kernel write (D22) is not atomic with the write. The "title" reads a file
// through its patched ReadFile import into pages under a counted record while a layer thread runs the reader's
// protocol (epoch, add, copy through the window, end the cycle before), as the sync thread does at every submission.
//   cached read:      an arm between the announcement and the end of the kernel's copy makes the title's ReadFile fail
//                     (998) or come back short: `refused`.
//   unbuffered read:  the kernel locks the pages when the read is issued and fills them through its own mapping; an arm
//                     after that is not seen by anybody: the bytes change under an armed page without an entry
//                     numbered at or after the epoch of the read before (I12): `missed`.
// When to look for that entry (changed with the fixes): a kernel write is an interval, and its entry is written when the
// call returns (numbered after the kernel finished); a copy of the layer that overlapped the write sees changed bytes
// before any design can have journaled the rest of the write. So a change seen by cycle N is checked once every read
// that had started by the end of N's copy has returned: by then an entry numbered >= the epoch of cycle N - 1 must be
// there. (The audit's version looked at once and counted the not-yet-finished writes as missed.)
static void audit_x4_kernel_race(bool unbuffered, int seconds) {
    printf("audit X4 #%d: the title's ReadFile (%s) into watched pages while a layer thread re-arms them, %d s\n", unbuffered ? 2 : 1,
           unbuffered ? "FILE_FLAG_NO_BUFFERING" : "cached", seconds);
    const int N = unbuffered ? 64 : 256;
    const size_t bytes = size_t(N) * K64;
    wchar_t dir[MAX_PATH], path[2][MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    HANDLE h[2] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    {
        std::vector<uint64_t> pattern(bytes / 8);
        for (int f = 0; f < 2; f++) {
            GetTempFileNameW(dir, L"x4a", 0, path[f]);
            for (size_t i = 0; i < pattern.size(); i++) pattern[i] = (uint64_t(0xA0 + f) << 56) + i;
            HANDLE w = CreateFileW(path[f], GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            DWORD got = 0;
            CHECK(w != INVALID_HANDLE_VALUE && WriteFile(w, pattern.data(), DWORD(bytes), &got, nullptr) && got == bytes);
            FlushFileBuffers(w);
            CloseHandle(w);
            h[f] = CreateFileW(path[f], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               unbuffered ? FILE_FLAG_NO_BUFFERING : FILE_ATTRIBUTE_NORMAL, nullptr);
            CHECK(h[f] != INVALID_HANDLE_VALUE);
        }
    }
    char* R = cpu_range(32 << 20);
    std::vector<ULONG_PTR> pages(N);
    ULONG_PTR n = N;
    CHECK(R && XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data()) && n == ULONG_PTR(N) && XMemMapPhysicalPages(R, N, pages.data()));
    std::vector<uint32_t> idx(N);
    std::vector<const char*> here(N);
    for (int i = 0; i < N; i++) {
        idx[i] = index_of(pages[i]);
        here[i] = static_cast<const char*>(xl_mem_page_here(pages[i]));
    }
    const xl_mem_watch_stats w0 = wst();
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> reads{0}, refused{0}, short_reads{0}, wrong{0}, started{0};
    std::atomic<DWORD> first_error{0};
    std::thread reader([&] {   // the title's I/O thread
        for (int f = 0; !stop; f ^= 1) {
            SetFilePointer(h[f], 0, nullptr, FILE_BEGIN);
            DWORD got = 0;
            started++;
            const BOOL ok = ReadFile(h[f], R, DWORD(bytes), &got, nullptr);   // the title's import: patched (announced)
            const DWORD error = ok ? 0 : GetLastError();
            reads++;
            if (!ok) {
                refused++;
                DWORD z = 0;
                first_error.compare_exchange_strong(z, error);
            } else if (got != bytes) {
                short_reads++;
            } else {
                // a read that reported success left the file's bytes (read through the window: no fault, no watch)
                for (int i = 0; i < N; i += 37) {
                    if (at64(const_cast<char*>(here[i])) != (uint64_t(0xA0 + f) << 56) + uint64_t(i) * (K64 / 8)) wrong++;
                }
            }
            Sleep(2);   // sparse: a change nobody journaled is not covered by the next read's announcement
        }
    });
    std::vector<uint8_t> prev(bytes), cur(bytes);
    std::vector<uint64_t> last(N, 0);
    struct Change {
        int i;
        uint64_t need, after;   // an entry >= need once `after` reads have returned
    };
    std::vector<Change> open;
    uint64_t cursor = xl_mem_epoch(), e_prev = 0, cycles = 0, missed = 0, changes = 0, pace = 4242;
    auto settle = [&](bool all) {   // checks the changes whose reads have all returned (the count is read before the drain)
        const uint64_t returned = reads.load();
        for (const Dirty& d : dirty_since(&cursor)) {
            for (int i = 0; i < N; i++) {
                if (idx[i] == d.page) last[i] = d.sequence;
            }
        }
        size_t k = 0;
        for (const Change& c : open) {
            if (all || c.after <= returned) {
                missed += last[c.i] < c.need;
            } else {
                open[k++] = c;
            }
        }
        open.resize(k);
    };
    const double until = now() + seconds;
    while (now() < until) {
        const uint64_t e = xl_mem_epoch();
        xl_mem_watch_add(idx.data(), N);
        for (int i = 0; i < N; i++) memcpy(cur.data() + size_t(i) * K64, here[i], K64);
        const uint64_t began = started.load();
        settle(false);
        if (cycles) {
            for (int i = 0; i < N; i++) {
                if (memcmp(cur.data() + size_t(i) * K64, prev.data() + size_t(i) * K64, K64)) {
                    changes++;
                    if (last[i] < e_prev) open.push_back({i, e_prev, began});
                }
            }
            xl_mem_watch_end(idx.data(), N);
        }
        prev.swap(cur);
        e_prev = e;
        cycles++;
        // The sync thread arms once per submission, not in a tight loop: 0-4 ms to the next cycle (a spin: Sleep's
        // granularity is the timer's 15.6 ms).
        for (const double next = now() + double(rnd(pace) % 4000) * 1e-6; now() < next;) _mm_pause();
    }
    stop = true;
    reader.join();
    settle(true);
    xl_mem_watch_end(idx.data(), N);
    const xl_mem_watch_stats w = wst();
    printf("  %llu reads by the title: %llu REFUSED (first error %lu), %llu short, %llu with wrong bytes after success; %llu armer cycles: "
           "%llu page changes, %llu MISSED (no entry since the read before once the writes had returned); kernel-write hits %llu, "
           "ends over counted pages %llu, in-flight skips %llu, pending %llu\n",
           reads.load(), refused.load(), first_error.load(), short_reads.load(), wrong.load(), cycles, changes, missed,
           w.kernel_write_hits - w0.kernel_write_hits, w.kernel_done_dirty - w0.kernel_done_dirty, w.flight_skips - w0.flight_skips,
           w.kernel_pending - w0.kernel_pending);
    CHECK(reads > 10 && cycles > 10);
    CHECK(refused == 0 && short_reads == 0);   // the title's read must not fail because the layer watches the page
    CHECK(missed == 0 && wrong == 0);          // and what the kernel wrote must be journaled after it was written
    CloseHandle(h[0]);
    CloseHandle(h[1]);
    DeleteFileW(path[0]);
    DeleteFileW(path[1]);
    XMemMapPhysicalPages(R, N, nullptr);
    XMemFreePhysicalPages(N, pages.data());
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

// Finding 3: D22 patches the executable's own ReadFile* imports only. The title imports fread (and recv, recvfrom,
// WinHttpReadData); the C runtime reads a large request straight into the caller's buffer with ITS ReadFile import:
// nothing is announced, the kernel finds a read-only view (W4) and the title's fread fails.
static void audit_x4_fread() {
    printf("audit X4 #3: fread (the C runtime's own ReadFile) into an armed page\n");
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    GetTempFileNameW(dir, L"x4f", 0, path);
    std::vector<uint64_t> pattern(K64 / 8);
    for (size_t i = 0; i < pattern.size(); i++) pattern[i] = 0x4600000000ull + i;
    FILE* out = nullptr;
    _wfopen_s(&out, path, L"wb");
    CHECK(out && fwrite(pattern.data(), 1, K64, out) == K64);
    if (out) fclose(out);
    char* R = cpu_range(8 << 20);
    ULONG_PTR pg = one_page();
    const uint32_t P = index_of(pg);
    CHECK(R && pg && XMemMapPhysicalPages(R, 1, &pg) && xl_mem_watch_add(&P, 1) == 1 && view_ro(R));
    uint64_t cursor = xl_mem_epoch();
    FILE* in = nullptr;
    _wfopen_s(&in, path, L"rb");
    errno = 0;
    const size_t got = in ? fread(R, 1, K64, in) : 0;
    const int error = errno;
    const bool failed = in && ferror(in);
    if (in) fclose(in);
    std::vector<Dirty> d = dirty_since(&cursor);
    printf("  fread of 64 KiB into the armed page: %zu bytes (errno %d, ferror %d), %zu CPU_DIRTY entries, view %s\n", got, error, int(failed),
           d.size(), view_ro(R) ? "still read-only" : "writable");
    CHECK(got == K64 && !failed);   // the title's read must work
    xl_mem_info info{};
    CHECK(xl_mem_query(R, &info) && info.here && !memcmp(info.here, pattern.data(), K64));
    CHECK(d.size() == 1 && d[0].page == P);   // and be journaled
    xl_mem_watch_end(&P, 1);
    XMemMapPhysicalPages(R, 1, nullptr);
    XMemFreePhysicalPages(1, &pg);
    VirtualFree(R, 0, MEM_RELEASE);
    DeleteFileW(path);
    CHECK(xl_mem_audit() == 0);
}

// Finding 8: the title-protect rule marks every view under the call kTitleProt BEFORE the host's call; a call the host
// refuses (one VirtualProtect over two adjacent views: W2) changes nothing for the title, but its views are never armed
// again: the page stays unwatchable until the view goes.
static void audit_x4_protect_refused() {
    printf("audit X4 #8: a title VirtualProtect the host refuses still makes its views unwatchable\n");
    char* R = cpu_range(8 << 20);
    ULONG_PTR p = one_page(), q = one_page();
    const uint32_t P = index_of(p);
    CHECK(R && p && q && XMemMapPhysicalPages(R, 1, &p) && XMemMapPhysicalPages(R + K64, 1, &q));
    CHECK(xl_mem_watch_add(&P, 1) == 1 && view_ro(R));
    DWORD old = 0;
    SetLastError(0);
    const BOOL ok = VirtualProtect(R, 2 * K64, PAGE_READWRITE, &old);   // the title's import: patched
    const DWORD error = ok ? 0 : GetLastError();
    const size_t full = xl_mem_watch_add(&P, 1);
    printf("  the title's VirtualProtect over two views: %s (error %lu); the next add says %zu page fully watched, view %s\n",
           ok ? "accepted" : "refused", error, full, view_ro(R) ? "read-only" : "writable");
    CHECK(ok || (full == 1 && view_ro(R)));   // a refused call must leave the view watchable
    xl_mem_watch_end(&P, 1);
    xl_mem_watch_end(&P, 1);
    XMemMapPhysicalPages(R, 2, nullptr);
    XMemFreePhysicalPages(1, &p);
    XMemFreePhysicalPages(1, &q);
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

// Audit X4 #4 and #7 (no repro in the audit; the host's refusal is injected: XL_MEM_TEST_FAIL_PROTECT).
//   #4: a view born under an armed page whose protection is refused stays writable: the page counts as written (one
//       entry), is not armed any more, and the next add arms it fully.
//   #7: a lift the host refuses keeps kWatch; the retried store faults again and the next lift succeeds (the store
//       lands, one entry, the thread's last-error value is kept); a lift refused 8 times in a row gives the fault to
//       the title (its own __except sees the access violation).
static bool store_faults(char* p, uint64_t v) {   // true: the store's access violation reached this __except
    __try {
        *reinterpret_cast<volatile uint64_t*>(p) = v;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return true;
    }
    return false;
}
static void audit_x4_refused() {
    printf("audit X4 #4/#7: refused protections (injected)\n");
    char* R = cpu_range(8 << 20);
    ULONG_PTR pg = one_page();
    const uint32_t P = index_of(pg);
    CHECK(R && pg && XMemMapPhysicalPages(R, 1, &pg) && xl_mem_watch_add(&P, 1) == 1 && view_ro(R));
    // #4
    xl_mem_watch_stats w0 = wst();
    uint64_t cursor = xl_mem_epoch();
    xl_mem_test_inject(XL_MEM_TEST_FAIL_PROTECT, 1);
    CHECK(XMemMapPhysicalPages(R + 3 * K64, 1, &pg));   // a second view, born under the armed page: its protect refused
    xl_mem_test_inject(XL_MEM_TEST_FAIL_PROTECT, 0);
    std::vector<Dirty> d = dirty_since(&cursor);
    xl_mem_watch_stats w1 = wst();
    printf("  #4: view born writable %d, entries %zu, born refused %llu\n", int(view_rw(R + 3 * K64)), d.size(), w1.born_refused - w0.born_refused);
    CHECK(view_rw(R + 3 * K64) && d.size() == 1 && d[0].page == P && w1.born_refused == w0.born_refused + 1);
    CHECK(xl_mem_watch_add(&P, 1) == 1 && view_ro(R) && view_ro(R + 3 * K64));   // armed fully again
    xl_mem_watch_end(&P, 1);
    XMemMapPhysicalPages(R + 3 * K64, 1, nullptr);
    // #7 (a): one refusal, then the retry succeeds
    w0 = wst();
    cursor = xl_mem_epoch();
    xl_mem_test_inject(XL_MEM_TEST_FAIL_PROTECT, 1);
    SetLastError(4242);
    at64(R + 8) = 0x77;
    const DWORD kept = GetLastError();
    xl_mem_test_inject(XL_MEM_TEST_FAIL_PROTECT, 0);
    d = dirty_since(&cursor);
    w1 = wst();
    printf("  #7: store after one refused lift: landed %d, view writable %d, entries %zu, retries %llu, given up %llu, last error %lu\n",
           int(at64(R + 8) == 0x77), int(view_rw(R)), d.size(), w1.lift_retries - w0.lift_retries, w1.lift_given_up - w0.lift_given_up, kept);
    CHECK(at64(R + 8) == 0x77 && view_rw(R) && d.size() == 1 && w1.lift_retries == w0.lift_retries + 1 && w1.lift_given_up == w0.lift_given_up);
    CHECK(kept == 4242);
    // #7 (b): refused every time: after 8 tries the title's own handler gets the access violation
    CHECK(xl_mem_watch_add(&P, 1) == 1 && view_ro(R));
    w0 = wst();
    xl_mem_test_inject(XL_MEM_TEST_FAIL_PROTECT, 1000);
    const bool title_saw = store_faults(R + 16, 0x78);
    xl_mem_test_inject(XL_MEM_TEST_FAIL_PROTECT, 0);
    w1 = wst();
    printf("  #7: lift refused every time: the title's handler saw the fault %d, retries %llu, given up %llu\n", int(title_saw),
           w1.lift_retries - w0.lift_retries, w1.lift_given_up - w0.lift_given_up);
    CHECK(title_saw && w1.lift_given_up == w0.lift_given_up + 1 && w1.lift_retries == w0.lift_retries + 7);
    DWORD old;
    VirtualProtect(R, K64, PAGE_READWRITE, &old);   // what nobody lifts after giving up (the title's fault, as before X4)
    xl_mem_watch_end(&P, 1);
    xl_mem_watch_end(&P, 1);
    CHECK(view_rw(R));
    XMemMapPhysicalPages(R, 1, nullptr);
    XMemFreePhysicalPages(1, &pg);
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

// Audit X4 #3, the reuse window: a page freed while counted and armed is not armed any more, so the next owner's views
// are born writable (no fault); the count stays until its end.
static void audit_x4_free_disarm() {
    printf("audit X4 #3: a page freed while armed is disarmed at the free\n");
    char* R = cpu_range(8 << 20);
    ULONG_PTR pg = one_page();
    const uint32_t P = index_of(pg);
    CHECK(R && pg && XMemMapPhysicalPages(R, 1, &pg) && xl_mem_watch_add(&P, 1) == 1 && view_ro(R));
    const xl_mem_watch_stats w0 = wst();
    XMemMapPhysicalPages(R, 1, nullptr);
    XMemFreePhysicalPages(1, &pg);
    // take pages until the index comes back (the books hand out freed slots first)
    std::vector<ULONG_PTR> taken;
    ULONG_PTR again = 0;
    for (int i = 0; i < 64 && !again; i++) {
        ULONG_PTR q = one_page();
        if (!q) break;
        if (index_of(q) == P) again = q; else taken.push_back(q);
    }
    const xl_mem_watch_stats w1 = wst();
    bool born_rw = false;
    if (again) {
        CHECK(XMemMapPhysicalPages(R, 1, &again));
        born_rw = view_rw(R);
        XMemMapPhysicalPages(R, 1, nullptr);
    }
    printf("  freed while armed %llu; index back %d; the next owner's view born writable %d\n", w1.freed_disarmed - w0.freed_disarmed,
           int(again != 0), int(born_rw));
    CHECK(w1.freed_disarmed == w0.freed_disarmed + 1 && again && born_rw);
    xl_mem_watch_end(&P, 1);   // the count of the old record's read ends late: allowed (I13)
    if (again) XMemFreePhysicalPages(1, &again);
    if (!taken.empty()) XMemFreePhysicalPages(taken.size(), taken.data());
    VirtualFree(R, 0, MEM_RELEASE);
    CHECK(xl_mem_audit() == 0);
}

static void test_audit_x4(const char* only) {
    if (only && strncmp(only, "audit_x4", 8)) return;   // fixed: also part of the plain run
    auto want = [&](const char* name) { return !only || !strcmp(only, "audit_x4") || !strcmp(only, name); };
    if (want("audit_x4_kernel_race")) audit_x4_kernel_race(false, 3);
    if (want("audit_x4_unbuffered")) audit_x4_kernel_race(true, 3);
    if (want("audit_x4_fread")) audit_x4_fread();
    if (want("audit_x4_protect_refused")) audit_x4_protect_refused();
    if (want("audit_x4_refused")) audit_x4_refused();
    if (want("audit_x4_free_disarm")) audit_x4_free_disarm();
}

static void test_x4(const char* only) {
    auto want = [&](const char* name) { return !only || !strcmp(only, name) || (!strcmp(only, "watch") && !strncmp(name, "watch", 5)); };
    if (want("rev")) test_rev();
    if (want("watch_basic")) test_watch_basic();
    if (want("watch_newview")) test_watch_newview();
    if (want("queue_word")) test_queue_word();
    if (want("watch_remap")) test_watch_remap();
    if (want("watch_free_reuse")) test_watch_free_reuse();
    if (want("watch_pairs")) test_watch_pairs();
    if (want("watch_cluster")) test_watch_cluster();
    if (want("watch_lazy")) test_watch_lazy();
    if (want("watch_title_protect")) test_watch_title_protect();
    if (want("watch_storm")) test_watch_storm();
    if (want("watch_race")) {
        test_watch_race(5);
        test_watch_race(3, false, true);   // sparse writers: a missed write would show
    }
    if (want("watch_neg")) test_watch_negative();
    if (want("watch_kernel")) test_watch_kernel();
}

static int run_tests(const char* only) {
    if (!only) {
        test_pages();
        test_clusters();
        test_alias();
        test_virtual();
        test_alloc();
        test_journal();
        test_random(100000);
        test_commit();
    }
    test_review(only);
    test_audit2(only);
    test_steps01(only);
    test_audit3(only);
    if (!only || !strcmp(only, "groups")) test_groups();
    if (!only || !strcmp(only, "homes")) test_homes();
    if (!only || !strcmp(only, "adopt_race")) test_adopt_race();
    if (!only || !strcmp(only, "zombie_views")) test_zombie_views();
    if (!only || !strcmp(only, "stripe_release")) test_stripe_releasing();
    test_x4(only);
    test_audit_x4(only);
    if (!only) test_clean_end();
    xl_mem_stats s = stats();
    printf("%d checks, %d FAILED. left: %llu pages, %llu chunks, %llu views, %llu ranges, private %llu bytes, tables %llu KiB\n", g_checked, g_failed,
           s.physical_pages_now, s.physical_chunks_now, s.views_now, s.ranges_now, s.private_bytes_now, s.table_bytes >> 10);
    return g_failed ? 1 : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Stress. Three mappers with slots and pages of their own (random maps, runs, scatters, unmaps, frees while
// mapped), a "flipper" that keeps exchanging the page under 256 slots that four readers read all the time (two
// pages with the same content take turns: a reader must never fault and never see anything else), and a thread
// that aliases and resolves those slots.
static std::atomic<bool> g_stop;
static std::atomic<uint64_t> g_bad, g_reads, g_ops;
static std::atomic<uint32_t> g_bad_line[4];   // the first lines that counted something bad (stress)
static void bad_at(uint32_t line) {
    if (!g_bad++) g_bad_line[0] = line;
    for (auto& l : g_bad_line) { uint32_t z = 0; if (l == line || l.compare_exchange_strong(z, line)) break; }
}

static int run_stress(int seconds) {
    const int kStable = 256, kOwn = 4096, kOwnPages = 512, kMappers = 3, kReaders = 4;
    xl_mem_stats s0 = stats();
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 1ull << 30, kReserve64, XMEM_GRAPHICS | XMEM_MAPPABLE, PAGE_READWRITE | 0x22000));
    char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 64 << 20, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    std::vector<ULONG_PTR> twins(kStable * 2);
    ULONG_PTR n = twins.size();
    XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, twins.data());
    for (int i = 0; i < kStable; i++) {
        for (int t = 0; t < 2; t++) {
            XMemMapPhysicalPages(R + i * K64, 1, &twins[i * 2 + t]);
            for (int k = 0; k < 16; k++) at64(R + i * K64, k * 4096) = 0xfeed0000 + i;
        }
    }
    std::vector<std::thread> threads;
    threads.emplace_back([&] {   // the flipper
        uint64_t seed = 77;
        while (!g_stop) {
            int i = int(rnd(seed) % kStable);
            if (!XMemMapPhysicalPages(R + i * K64, 1, &twins[i * 2 + (rnd(seed) & 1)])) bad_at(1250);
            g_ops++;
        }
    });
    for (int t = 0; t < kReaders; t++) {
        threads.emplace_back([&, t] {
            uint64_t seed = 1000 + t;
            while (!g_stop) {
                __try {
                    for (int k = 0; k < 1000; k++) {
                        uint64_t r = rnd(seed);
                        int i = int(r % kStable);
                        if (at64(R + i * K64, ((r >> 20) % 16) * 4096) != 0xfeed0000u + i) bad_at(1262);
                    }
                    g_reads += 1000;
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    bad_at(1266);   // a reader faulted on memory that was mapped the whole time
                }
            }
        });
    }
    threads.emplace_back([&] {   // aliases of the stable slots, read through the window
        uint64_t seed = 5;
        while (!g_stop) {
            uint64_t r = rnd(seed);
            int i = int(r % (kStable - 4)), g = int((r >> 20) % 1000);
            if (!xl_mem_alias(G + g * K64, R + i * K64, 4)) bad_at(1276);
            xl_mem_span spans[4];
            size_t done;
            size_t count = xl_mem_resolve(G + g * K64, 4 * K64, spans, 4, &done);
            size_t offset = 0;
            for (size_t k = 0; k < count; k++) {
                for (size_t b = 0; b < spans[k].bytes; b += K64, offset += K64) {
                    if (!spans[k].here || (at64(spans[k].here, b) & 0xffff0000u) != 0xfeed0000u) bad_at(1283);
                }
            }
            if (done != 4 * K64) bad_at(1286);
            g_ops++;
        }
    });
    for (int m = 0; m < kMappers; m++) {
        threads.emplace_back([&, m] {
            uint64_t seed = 31 + m;
            char* base = R + (size_t(kStable) + size_t(m) * kOwn + 64) * K64;
            std::vector<ULONG_PTR> mine(kOwnPages);
            std::vector<int> slot(kOwn, -1);
            std::vector<int> held(kOwnPages, 1), maps(kOwnPages, 0), written(kOwnPages, 0);
            ULONG_PTR count = kOwnPages;
            XMemAllocatePhysicalPages(MEM_64K_PAGES, &count, mine.data());
            auto set = [&](int s, int p) {
                if (slot[s] >= 0) maps[slot[s]]--;
                slot[s] = p;
                if (p >= 0) maps[p]++;
            };
            auto check = [&](int s) {
                if (slot[s] < 0) return;
                int p = slot[s];
                uint64_t token = (uint64_t(m + 1) << 48) | (uint64_t(mine[p]) << 4);
                if (!written[p]) { at64(base + s * K64) = token; at64(base + s * K64, K64 - 8) = ~token; written[p] = 1; }
                if (at64(base + s * K64) != token || at64(base + s * K64, K64 - 8) != ~token) {
                    bad_at(1309);
                    xl_mem_info q{};
                    xl_mem_query(base + s * K64, &q);
                    printf("  mapper %d slot %d page %d (number %#llx, index %u): reads %#llx / %#llx, wants %#llx; query: state %u page %u, "
                           "window %#llx; held %d maps %d\n", m, s, p, (unsigned long long)mine[p], unsigned((mine[p] >> 4) - 0x1000),
                           (unsigned long long)at64(base + s * K64), (unsigned long long)at64(base + s * K64, K64 - 8),
                           (unsigned long long)token, q.state, q.page, q.here ? (unsigned long long)at64(static_cast<char*>(q.here) - q.page_offset) : 0ull,
                           held[p], maps[p]);
                }
            };
            while (!g_stop) {
                uint64_t r = rnd(seed);
                int op = int(r % 100), s = int((r >> 8) % kOwn), p = int((r >> 24) % kOwnPages), len = 1 + int((r >> 40) % 6);
                if (s + len > kOwn) len = kOwn - s;
                if (op < 55) {   // a page that is freed and shown nowhere is gone: its number may name another page
                    bool any_gone = false;
                    for (int i = 0; i < (op < 40 ? 1 : len); i++) any_gone |= !held[(p + i) % kOwnPages] && !maps[(p + i) % kOwnPages];
                    if (any_gone) continue;
                }
                if (op < 40) {
                    bool ok = XMemMapPhysicalPages(base + s * K64, 1, &mine[p]) != nullptr;
                    if (ok != (held[p] != 0 || slot[s] == p)) bad_at(1322);
                    if (ok) set(s, p);
                    check(s);
                } else if (op < 55) {
                    ULONG_PTR numbers[6];
                    for (int i = 0; i < len; i++) numbers[i] = mine[(p + i) % kOwnPages];
                    // Runs take held pages only: a run may free a page freed-while-mapped in the middle (its last
                    // mapping replaced by an earlier unit), another mapper may get that number at once, and a later
                    // unit would then rightly map that thread's page (the single map above tests refusals).
                    bool all = true;
                    for (int i = 0; i < len; i++) all &= held[(p + i) % kOwnPages] != 0;
                    if (!all) continue;
                    SetLastError(0);
                    bool ok = XMemMapPhysicalPages(base + s * K64, len, numbers) != nullptr;
                    if (ok != all) {
                        bad_at(1342);
                        printf("  mapper %d: run of %d at slot %d -> %d (want %d), error %lu\n", m, len, s, ok, all, GetLastError());
                    }
                    for (int i = 0; i < len; i++) { if (held[(p + i) % kOwnPages]) set(s + i, (p + i) % kOwnPages); check(s + i); }
                } else if (op < 75) {
                    if (!XMemMapPhysicalPages(base + s * K64, len, nullptr)) bad_at(1331);
                    for (int i = 0; i < len; i++) set(s + i, -1);
                } else if (op < 90) {
                    PVOID where[2] = {base + s * K64, base + ((s + 97) % kOwn) * K64};
                    ULONG_PTR numbers[2] = {held[p] ? mine[p] : 0, 0};
                    if (!XMemMapPhysicalPagesScatter(where, 2, numbers)) bad_at(1336);
                    set(s, held[p] ? p : -1);
                    set((s + 97) % kOwn, -1);
                    check(s);
                } else if (op < 95) {
                    if (held[p]) { if (!XMemFreePhysicalPages(1, &mine[p])) bad_at(1341); held[p] = 0; }
                } else if (!held[p] && !maps[p]) {
                    ULONG_PTR one = 1;
                    if (!XMemAllocatePhysicalPages(MEM_64K_PAGES, &one, &mine[p])) bad_at(1344);
                    held[p] = 1;
                    written[p] = 0;
                }
                g_ops++;
            }
            for (int s = 0; s < kOwn; s++) check(s);
            XMemMapPhysicalPages(base, kOwn, nullptr);
            for (int p = 0; p < kOwnPages; p++) if (held[p]) XMemFreePhysicalPages(1, &mine[p]);
        });
    }
    Sleep(seconds * 1000);
    g_stop = true;
    for (std::thread& t : threads) t.join();
    xl_mem_stats s = stats();
    printf("stress %d s: %llu calls, %llu reads, %llu BAD; faults waited out %llu; host calls: map %llu, unmap %llu, split %llu\n", seconds, g_ops.load(),
           g_reads.load(), g_bad.load(), s.fault_waits - s0.fault_waits, s.host_map - s0.host_map, s.host_unmap - s0.host_unmap, s.host_split - s0.host_split);
    VirtualFree(R, 0, MEM_RELEASE);
    VirtualFree(G, 0, MEM_RELEASE);
    XMemFreePhysicalPages(twins.size(), twins.data());
    s = stats();
    const size_t audit = xl_mem_audit();   // X4: with the reverse-map identities
    bool clean = s.physical_pages_now == s0.physical_pages_now && s.physical_chunks_now == s0.physical_chunks_now && s.views_now == s0.views_now &&
                 s.physical_pages_zombie == 0 && audit == 0;
    if (g_bad) printf("bad counted at lines %u %u %u %u of xmem_test.cpp\n", g_bad_line[0].load(), g_bad_line[1].load(), g_bad_line[2].load(), g_bad_line[3].load());
    printf("after: %llu pages, %llu chunks, %llu views, %llu zombies, audit mismatches %zu, reverse map %llu entries: %s\n", s.physical_pages_now,
           s.physical_chunks_now, s.views_now, s.physical_pages_zombie, audit, wst().rev_entries, clean ? "clean" : "NOT CLEAN");
    return g_bad.load() || !clean ? 1 : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Benchmark.
struct Lat {
    std::vector<float> v;
    void add(double seconds) { v.push_back(float(seconds * 1e6)); }
    void print(const char* what) {
        if (v.empty()) return;
        std::sort(v.begin(), v.end());
        double sum = 0;
        for (float x : v) sum += x;
        printf("    %-34s n %8zu  mean %7.2f us  p50 %7.2f  p99 %7.2f  p99.9 %8.2f  max %9.2f\n", what, v.size(), sum / v.size(), v[v.size() / 2],
               v[v.size() * 99 / 100], v[v.size() * 999 / 1000], v.back());
    }
};

static void bench_single() {
    printf("one thread, one call at a time (us per page unless said otherwise)\n");
    const int N = 16384;
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 24ull << 30, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    char* G = static_cast<char*>(XMemVirtualAlloc(nullptr, 24ull << 30, kReserve64, XMEM_GRAPHICS, PAGE_NOACCESS | 0x800));
    std::vector<ULONG_PTR> pages(N * 2);
    double t = now();
    ULONG_PTR n = N * 2;
    XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, pages.data());
    printf("    allocate 2 GiB of pages in one call: %.2f ms (%.3f us a page)\n", (now() - t) * 1e3, (now() - t) * 1e6 / (N * 2));
    xl_mem_stats s0 = stats();
    t = now();
    for (int i = 0; i < N; i++) XMemMapPhysicalPages(R + size_t(i) * K64, 1, &pages[i]);
    double first = (now() - t) * 1e6 / N;
    t = now();
    for (int i = 0; i < N; i++) XMemMapPhysicalPages(R + size_t(i) * K64, 1, nullptr);
    double unmap_cold = (now() - t) * 1e6 / N;
    t = now();
    for (int k = 0; k < 4; k++) for (int i = 0; i < N; i++) { XMemMapPhysicalPages(R + size_t(i) * K64, 1, &pages[i]); XMemMapPhysicalPages(R + size_t(i) * K64, 1, nullptr); }
    double pair = (now() - t) * 1e6 / (4 * N);
    volatile char sink = 0;
    t = now();
    for (int i = 0; i < N; i++) { char* p = R + size_t(i) * K64; XMemMapPhysicalPages(p, 1, &pages[i]); for (int k = 0; k < 16; k++) sink = p[k * 4096]; XMemMapPhysicalPages(p, 1, nullptr); }
    double pair_touched = (now() - t) * 1e6 / N;
    // the layer's way: map, write through the window (no faults: the window's pages are there), unmap
    t = now();
    for (int i = 0; i < N; i++) {
        char* p = R + size_t(i) * K64;
        XMemMapPhysicalPages(p, 1, &pages[i]);
        xl_mem_info info;
        xl_mem_query(p, &info);
        for (int k = 0; k < 16; k++) sink = static_cast<char*>(info.here)[k * 4096];
        XMemMapPhysicalPages(p, 1, nullptr);
    }
    double pair_window = (now() - t) * 1e6 / N;
    for (int i = 0; i < N; i++) XMemMapPhysicalPages(R + size_t(i) * K64, 1, &pages[i]);
    t = now();
    for (int i = 0; i < N; i++) XMemMapPhysicalPages(R + size_t(i) * K64, 1, &pages[N + i]);
    double replace = (now() - t) * 1e6 / N;
    t = now();
    for (int i = 0; i < N; i++) XMemMapPhysicalPages(R + size_t(i) * K64, 1, &pages[N + i]);
    double same = (now() - t) * 1e6 / N;
    XMemMapPhysicalPages(R, N, nullptr);
    xl_mem_stats s1 = stats();
    printf("    map a page (first time at its address: placeholder split + view)  %6.2f\n", first);
    printf("    unmap a page (never touched)                                      %6.2f\n", unmap_cold);
    printf("    map + unmap, never touched                                        %6.2f\n", pair);
    printf("    map + CPU touches all 16 host pages through the title's view + unmap  %6.2f\n", pair_touched);
    printf("    map + the layer touches them through its window instead + unmap   %6.2f\n", pair_window);
    printf("    map over a mapped page (exchange)                                 %6.2f\n", replace);
    printf("    map what is already there                                         %6.3f\n", same);
    printf("    (host calls in these: %llu maps, %llu unmaps, %llu splits, %.2f us each on average)\n", s1.host_map - s0.host_map, s1.host_unmap - s0.host_unmap,
           s1.host_split - s0.host_split, double(s1.host_ns - s0.host_ns) / 1e3 / double(s1.host_map - s0.host_map + s1.host_unmap - s0.host_unmap + s1.host_split - s0.host_split + 1));
    // runs and scatter batches
    t = now();
    for (int k = 0; k < 8; k++) for (int i = 0; i < N; i += 32) { XMemMapPhysicalPages(R + size_t(i) * K64, 32, &pages[i]); XMemMapPhysicalPages(R + size_t(i) * K64, 32, nullptr); }
    printf("    run of 32 pages: map + unmap, per page                            %6.2f\n", (now() - t) * 1e6 / (8 * N));
    std::vector<PVOID> where(N);
    for (int i = 0; i < N; i++) where[i] = R + size_t(i) * K64;
    t = now();
    for (int k = 0; k < 8; k++) for (int i = 0; i < N; i += 32) { XMemMapPhysicalPagesScatter(&where[i], 32, &pages[i]); XMemMapPhysicalPagesScatter(&where[i], 32, nullptr); }
    printf("    scatter of 32 pages: map + unmap, per page                        %6.2f\n", (now() - t) * 1e6 / (8 * N));
    // the GPU's copies and the questions of other modules
    XMemMapPhysicalPages(R, N, pages.data());
    t = now();
    for (int k = 0; k < 16; k++) for (int i = 0; i < N; i++) xl_mem_alias(G + size_t(i) * K64, R + size_t(i) * K64, 1);
    printf("    xl_mem_alias, one page a call                                     %6.3f\n", (now() - t) * 1e6 / (16 * N));
    t = now();
    for (int k = 0; k < 16; k++) for (int i = 0; i < N; i += 32) xl_mem_alias(G + size_t(i) * K64, R + size_t(i) * K64, 32);
    printf("    xl_mem_alias, 32 pages a call, per page                           %6.4f\n", (now() - t) * 1e6 / (16 * N));
    xl_mem_info info;
    t = now();
    for (int k = 0; k < 16; k++) for (int i = 0; i < N; i++) xl_mem_query(G + size_t(i) * K64, &info);
    printf("    xl_mem_query                                                      %6.4f\n", (now() - t) * 1e6 / (16 * N));
    xl_mem_span spans[64];
    t = now();
    for (int k = 0; k < 16; k++) for (int i = 0; i < N; i += 32) xl_mem_resolve(G + size_t(i) * K64, 32 * K64, spans, 64, nullptr);
    printf("    xl_mem_resolve of 2 MiB, per page                                 %6.4f\n", (now() - t) * 1e6 / (16 * N));
    XMemMapPhysicalPages(R, N, nullptr);
    t = now();
    XMemFreePhysicalPages(N * 2, pages.data());
    printf("    free 2 GiB of pages in one call: %.2f ms (%.3f us a page)\n", (now() - t) * 1e3, (now() - t) * 1e6 / (N * 2));
    VirtualFree(R, 0, MEM_RELEASE);
    VirtualFree(G, 0, MEM_RELEASE);
}

// The title's pattern: `mappers` threads map single pages at random addresses of a 24 GiB reservation, keep
// 2048 of them each and unmap the oldest; `readers` threads read memory that stays mapped. `rate` = maps a
// second over all mappers (0: as fast as they can). `touch`: the mapper reads all 16 host pages of what it mapped.
static void bench_pattern(int seconds, int mappers, int readers, int rate, bool touch) {
    const int kStable = 4096;   // 256 MiB the readers walk
    const int kPool = 8192;     // pages per mapper
    char* R = static_cast<char*>(XMemVirtualAlloc(nullptr, 24ull << 30, kReserve64, XMEM_CPU | XMEM_MAPPABLE, PAGE_READWRITE));
    std::vector<ULONG_PTR> stable(kStable);
    ULONG_PTR n = kStable;
    XMemAllocatePhysicalPages(MEM_64K_PAGES, &n, stable.data());
    XMemMapPhysicalPages(R, kStable, stable.data());
    memset(R, 1, size_t(kStable) * K64);
    std::atomic<bool> stop{false}, go{false};
    std::atomic<uint64_t> reads{0};
    std::vector<std::thread> threads;
    std::vector<Lat> map_lat(mappers), unmap_lat(mappers);
    for (int r = 0; r < readers; r++) {
        threads.emplace_back([&, r] {
            uint64_t seed = 99 + r, sum = 0, count = 0;
            while (!stop) {
                for (int k = 0; k < 256; k++) sum += *static_cast<volatile char*>(R + rnd(seed) % (size_t(kStable) * K64));
                count += 256;
                if (!(count & 0xffff)) { reads += 0x10000; }
            }
            reads += count & 0xffff;
            (void)sum;
        });
    }
    // readers alone first
    Sleep(500);
    uint64_t r0 = reads.load();
    Sleep(1000);
    double alone = double(reads.load() - r0);
    xl_mem_stats s0 = stats();
    for (int m = 0; m < mappers; m++) {
        threads.emplace_back([&, m] {
            uint64_t seed = 7 + m;
            std::vector<ULONG_PTR> pool(kPool);
            ULONG_PTR count = kPool;
            XMemAllocatePhysicalPages(MEM_64K_PAGES, &count, pool.data());
            const size_t slots = ((24ull << 30) / K64 - kStable) / mappers;
            char* base = R + (size_t(kStable) + size_t(m) * slots) * K64;
            std::vector<char*> ring(2048, nullptr);
            std::vector<uint8_t> used(slots, 0);
            size_t at = 0, page = 0;
            volatile char sink = 0;
            map_lat[m].v.reserve(4 << 20);
            unmap_lat[m].v.reserve(4 << 20);
            double interval = rate ? double(mappers) / rate : 0, due = now();
            while (!go) Sleep(0);
            while (!stop) {
                if (rate) {
                    while (now() < due) _mm_pause();
                    due += interval;
                }
                size_t s = rnd(seed) % slots;
                if (used[s]) continue;
                char* p = base + s * K64;
                if (ring[at]) {
                    double t = now();
                    XMemMapPhysicalPages(ring[at], 1, nullptr);
                    unmap_lat[m].add(now() - t);
                    used[size_t(ring[at] - base) / K64] = 0;
                }
                double t = now();
                if (!XMemMapPhysicalPages(p, 1, &pool[page])) {
                    printf("  MAP FAILED at %p (slot %zu, page %#zx): error %lu\n", p, s, size_t(pool[page]), GetLastError());
                    continue;
                }
                map_lat[m].add(now() - t);
                if (touch) for (int k = 0; k < 16; k++) sink = p[k * 4096];
                used[s] = 1;
                ring[at] = p;
                at = (at + 1) % ring.size();
                page = (page + 1) % kPool;
            }
            for (char* p : ring) if (p) XMemMapPhysicalPages(p, 1, nullptr);
            XMemFreePhysicalPages(kPool, pool.data());
        });
    }
    Sleep(300);
    go = true;
    r0 = reads.load();
    double t0 = now();
    Sleep(seconds * 1000);
    double with = double(reads.load() - r0) / (now() - t0);
    xl_mem_stats s1 = stats();
    stop = true;
    for (std::thread& t : threads) t.join();
    Lat maps, unmaps;
    for (int m = 0; m < mappers; m++) {
        maps.v.insert(maps.v.end(), map_lat[m].v.begin(), map_lat[m].v.end());
        unmaps.v.insert(unmaps.v.end(), unmap_lat[m].v.begin(), unmap_lat[m].v.end());
    }
    printf("  %d mappers %s, %s, %d readers: %.0f maps/s; readers %.1f M reads/s against %.1f M alone (%.0f %%); views alive %llu\n", mappers,
           rate ? "paced" : "flat out", touch ? "CPU touches each page" : "pages not touched by the CPU", readers, double(maps.v.size()) / seconds, with / 1e6,
           alone / 1e6, 100.0 * with / alone, s1.views_now - s0.views_now);
    maps.print("XMemMapPhysicalPages(1 page)");
    unmaps.print("XMemMapPhysicalPages(1 page, null)");
    XMemMapPhysicalPages(R, kStable, nullptr);
    XMemFreePhysicalPages(kStable, stable.data());
    VirtualFree(R, 0, MEM_RELEASE);
}

static int run_bench(int seconds) {
    printf("lazy views: %s\n", lazy_mode() ? "ON (GULFSTREAM_XMEM_LAZY=1)" : "off");
    bench_single();
    printf("the title's pattern (24 GiB reservation, single pages at random addresses, 2048 kept per mapper):\n");
    bench_pattern(seconds, 3, 4, 5000, false);
    bench_pattern(seconds, 3, 4, 5000, true);
    bench_pattern(seconds, 3, 4, 0, false);
    bench_pattern(seconds, 3, 4, 0, true);
    bench_pattern(seconds, 1, 4, 0, false);
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The host's primitives on their own: what the design rests on.
static int run_probe() {
    const SIZE_T G = SIZE_T(1) << 30;
    const int N = int(G / K64);
    HANDLE me = GetCurrentProcess();
    volatile char sink = 0;
    double t = now();
    std::vector<HANDLE> chunks(512);
    for (HANDLE& h : chunks) h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0, 2 << 20, nullptr);
    printf("section of 2 MiB (SEC_COMMIT): create %.2f us", (now() - t) * 1e6 / 512);
    t = now();
    for (HANDLE h : chunks) CloseHandle(h);
    printf(", close %.2f us\n", (now() - t) * 1e6 / 512);
    HANDLE s = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0, DWORD(G), nullptr);
    char* w = static_cast<char*>(MapViewOfFile3(s, nullptr, nullptr, 0, G, 0, PAGE_READWRITE, nullptr, 0));
    t = now();
    for (SIZE_T i = 0; i < G; i += 4096) w[i] = 1;
    printf("first touch of a committed section page (the host zeroes it): %.3f us per 4 KiB = %.1f us per 64 KiB page\n", (now() - t) * 1e6 / (G / 4096),
           (now() - t) * 1e6 / (G / K64));
    char* r = static_cast<char*>(VirtualAlloc2(nullptr, nullptr, G, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    Sys a = sys();
    t = now();
    for (int i = 0; i < N; i++) VirtualFree(r + SIZE_T(i) * K64, K64, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    double split = (now() - t) * 1e6 / N;
    t = now();
    for (int i = 0; i < N; i++) MapViewOfFile3(s, nullptr, r + SIZE_T(i) * K64, SIZE_T(i) * K64, K64, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
    double map = (now() - t) * 1e6 / N;
    Sys b = sys();
    t = now();
    for (SIZE_T i = 0; i < G; i += 4096) sink = r[i];
    double fault = (now() - t) * 1e6 / (G / 4096);
    t = now();
    for (int i = 0; i < N; i++) UnmapViewOfFile2(me, r + SIZE_T(i) * K64, MEM_PRESERVE_PLACEHOLDER);
    double unmap = (now() - t) * 1e6 / N;
    printf("view of 64 KiB on a placeholder: split %.2f us, MapViewOfFile3 %.2f us, UnmapViewOfFile2 %.2f us (after its 16 host pages were touched)\n", split, map, unmap);
    printf("soft fault on the first touch of a host page of a new view: %.3f us = %.1f us per 64 KiB page\n", fault, fault * 16);
    printf("16384 views of 64 KiB cost: kernel nonpaged %+.2f MiB (%.0f bytes a view), process private %+.2f MiB (page tables)\n", b.nonpaged - a.nonpaged,
           (b.nonpaged - a.nonpaged) * 1048576 / N, b.priv - a.priv);
    t = now();
    for (int k = 0; k < 4; k++) for (int i = 0; i < N; i++) { MapViewOfFile3(s, nullptr, r + SIZE_T(i) * K64, SIZE_T(i) * K64, K64, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0); UnmapViewOfFile2(me, r + SIZE_T(i) * K64, MEM_PRESERVE_PLACEHOLDER); }
    printf("steady state, 64 KiB view: map + unmap %.2f us untouched", (now() - t) * 1e6 / (4 * N));
    t = now();
    for (int i = 0; i < N; i++) { char* p = static_cast<char*>(MapViewOfFile3(s, nullptr, r + SIZE_T(i) * K64, SIZE_T(i) * K64, K64, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)); for (int j = 0; j < 16; j++) sink = p[j * 4096]; UnmapViewOfFile2(me, p, MEM_PRESERVE_PLACEHOLDER); }
    printf(", %.2f us with all 16 host pages touched\n", (now() - t) * 1e6 / N);
    // the alternative: one view per 2 MiB
    for (int i = 0; i < N / 32; i++) VirtualFree(r + SIZE_T(i) * M2, M2, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
    t = now();
    for (int k = 0; k < 16; k++) for (int i = 0; i < N / 32; i++) { MapViewOfFile3(s, nullptr, r + SIZE_T(i) * M2, SIZE_T(i) * M2, M2, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0); UnmapViewOfFile2(me, r + SIZE_T(i) * M2, MEM_PRESERVE_PLACEHOLDER); }
    printf("alternative, one view per 2 MiB run: map + unmap %.2f us untouched", (now() - t) * 1e6 / (16 * N / 32));
    t = now();
    for (int i = 0; i < N / 32; i++) { char* p = static_cast<char*>(MapViewOfFile3(s, nullptr, r + SIZE_T(i) * M2, SIZE_T(i) * M2, M2, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)); for (int j = 0; j < 512; j++) sink = p[j * 4096]; UnmapViewOfFile2(me, p, MEM_PRESERVE_PLACEHOLDER); }
    printf(", %.1f us with all 512 host pages touched (= %.2f us per 64 KiB)\n", (now() - t) * 1e6 / (N / 32), (now() - t) * 1e6 / N);
    // many small sections instead of one: does a view of a section that has no other title view cost more?
    {
        for (int i = 0; i < N / 32; i++) UnmapViewOfFile2(me, r + SIZE_T(i) * M2, 0);   // (placeholders gone: r is free now)
        char* r2 = static_cast<char*>(VirtualAlloc2(nullptr, nullptr, G, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
        const int C = 512;
        std::vector<HANDLE> small_sections(C);
        std::vector<char*> windows(C);
        for (int c = 0; c < C; c++) small_sections[c] = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0, 2 << 20, nullptr);
        for (int i = 0; i < N; i++) VirtualFree(r2 + SIZE_T(i) * K64, K64, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        for (int pass = 0; pass < 3; pass++) {
            if (pass == 1) for (int c = 0; c < C; c++) windows[c] = static_cast<char*>(MapViewOfFile3(small_sections[c], nullptr, nullptr, 0, 0, 0, PAGE_READWRITE, nullptr, 0));
            if (pass == 2) for (int c = 0; c < C; c++) windows[c][0] = 1;
            t = now();
            for (int i = 0; i < N; i++) { MapViewOfFile3(small_sections[i / 32], nullptr, r2 + SIZE_T(i) * K64, SIZE_T(i % 32) * K64, K64, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0); UnmapViewOfFile2(me, r2 + SIZE_T(i) * K64, MEM_PRESERVE_PLACEHOLDER); }
            printf("2 MiB sections, 64 KiB view map + unmap, %s: %.2f us\n", pass == 0 ? "no other view of the section" : pass == 1 ? "a second (window) view exists" : "the window view was touched", (now() - t) * 1e6 / N);
        }
    }
    // the alternatives that need a right this account does not have
    SIZE_T large = GetLargePageMinimum();
    void* lp = VirtualAlloc(nullptr, large, MEM_RESERVE | MEM_COMMIT | 0x20000000 /* MEM_LARGE_PAGES; xmem.h takes the name away */, PAGE_READWRITE);
    DWORD lp_error = GetLastError();
    ULONG_PTR frames[16];
    ULONG_PTR count = 16;
    BOOL awe = AllocateUserPhysicalPages(me, &count, frames);
    DWORD awe_error = GetLastError();
    printf("alternatives that need 'lock pages in memory': large pages (%zu KiB): %s (error %lu); AWE pages (what the console's own module uses, "
           "NtMapUserPhysicalPages): %s (error %lu)\n", large >> 10, lp ? "available" : "NOT available", lp ? 0 : lp_error, awe ? "available" : "NOT available",
           awe ? 0 : awe_error);
    // can a section's pages be given back one by one?
    BOOL decommit = VirtualFree(w, K64, MEM_DECOMMIT);
    DWORD decommit_error = GetLastError();
    void* reset = VirtualAlloc(w, K64, MEM_RESET, PAGE_READWRITE);
    printf("giving back single pages of a section: MEM_DECOMMIT on a view %s (error %lu), MEM_RESET %s: only closing the section frees its commit\n",
           decommit ? "works" : "refused", decommit ? 0 : decommit_error, reset ? "works" : "refused");
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char* mode = argc > 1 ? argv[1] : "test";
    SetEnvironmentVariableW(L"GULFSTREAM_XMEM_TEST", L"1");   // the harness's switch for xl_mem_test_inject
    if (!strcmp(mode, "child") && argc > 2) {
        if (!strcmp(argv[2], "lazyfail")) return child_lazyfail();
        if (!strcmp(argv[2], "exit_stuck")) return child_exit_stuck();
        if (!strcmp(argv[2], "low_descriptors")) return child_low_descriptors();
        if (!strcmp(argv[2], "limit")) return child_limit();
        if (!strcmp(argv[2], "trace")) return child_trace();
        if (!strcmp(argv[2], "recommit")) return child_recommit();
        if (!strcmp(argv[2], "limit_race")) return child_limit_race();
        if (!strcmp(argv[2], "unpin")) return child_unpin();
        if (!strcmp(argv[2], "exit_early") && argc > 3) return child_exit_early(atoi(argv[3]));
        if (!strcmp(argv[2], "ranges_fault")) return child_ranges_fault();
        if (!strcmp(argv[2], "log_bounds")) return child_log_bounds();
        if (!strcmp(argv[2], "trace_pipe")) return child_trace_pipe();
        if (!strcmp(argv[2], "rev_lazy")) return child_rev_lazy();
        if (!strcmp(argv[2], "watch_lazy")) return child_watch_lazy();
        return 2;
    }
    int seconds = argc > 2 && strcmp(mode, "test") ? atoi(argv[2]) : 0;
    if (!strcmp(mode, "test")) return run_tests(argc > 2 ? argv[2] : nullptr);
    if (!strcmp(mode, "stress")) return run_stress(seconds ? seconds : 10);
    if (!strcmp(mode, "bench")) return run_bench(seconds ? seconds : 3);
    if (!strcmp(mode, "probe")) return run_probe();
    if (!strcmp(mode, "race")) {   // X4: the watch race for longer (xmem_test race <seconds>)
        test_watch_race(seconds ? seconds : 10, argc > 3 && !strcmp(argv[3], "control"), argc > 3 && !strcmp(argv[3], "sparse"));
        printf("%d checks, %d FAILED; race failures %llu\n", g_checked, g_failed, (unsigned long long)g_race_failures);
        return g_failed ? 1 : 0;
    }
    if (!strcmp(mode, "bench1")) {   // the single-thread part of bench only
        bench_single();
        return 0;
    }
    if (!strcmp(mode, "pattern") && argc > 5) {
        bench_pattern(seconds, atoi(argv[3]), 4, atoi(argv[4]), atoi(argv[5]) != 0);
        return 0;
    }
    printf("xmem_test test | stress [seconds] | bench [seconds] | probe\n");
    return 2;
}
