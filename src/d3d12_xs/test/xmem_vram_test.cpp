// xmem_vram_test: the real xmem.dll and d3d12_xs.dll driven through their real entry points, with no title
// (docs\unified-memory-design.md D17, pattern (d): pools). Compiled against the console SDK's headers and linked
// against its d3d12_xs import library (whichever d3d12_xs.dll lies beside the exe: ours) and our xmem.lib.
//
// Every cycle: a pool is committed (SHARED_CACHED or SHARED_WC: one section in xmem), the graphics module opens it as
// a host heap on its worker; the CPU writes into it; buffers are placed in it at title addresses; a compute kernel
// reads one by a root SRV, writes one by a root UAV, writes a third through a UAV descriptor and reads a fourth through
// a raw placed SRV; the CPU checks every word through the title's own addresses (no copy anywhere); part of the pool is
// decommitted; everything is destroyed and the pool released (the graphics module lets go of it first, I3).
// Then 4 threads commit and release pools at random as fast as they can (a release may come while the heap is still
// being opened). Assertion: every title-driven ledger row of both modules is back at its baseline, both audits find
// nothing, process commit within 16 MiB of the baseline.
//
//   xmem_vram_test [--cycles N]       exit code 0: all held
//   xmem_vram_test --physgroup none|pfn|extent|value   the title's 65/319-page d16 target across page 8,192 (controls: 3)
//   xmem_vram_test --home-priority    a waited-for home opens before an older one (control XL_PAGED_DEMAND=0: 1)
//   xmem_vram_test --home-want        waited, then wanted by a bind, then oldest (controls XL_PAGED_DEMAND=0, XL_PAGED_WANT=0)
//   xmem_vram_test --home-reuse       a wait ends when its home went and the id came back (control ..._ANY_GENERATION=1)
//   xmem_vram_test --global-window <fixture>          raw title addresses through the directory (global_window_test)
//   xmem_vram_test --global-window-waits <fixture>    the directory's remaining waits without its lock, header exhaustion,
//                                                     > 64 parts in a chunk, teardown and reactivation, the watch
//   xmem_vram_test --global-window-waits-limit <fx>   a replay wait that never ends: the layer's named exit at the limit
//   xmem_vram_test --global-window-watch-limit <fx>   a submission stuck inside the directory, diagnostics hung: armed exit
//   xmem_vram_test --global-window-waits-locked <fx>  a change after prepare: the submit path waits without its submit lock
//   xmem_vram_test --global-window-flight <fixture>   the directory published while its readers are in flight on held
//                                     queues, without a wait (controls XL_RAW_TEST_EARLY=1, =2)
//   xmem_vram_test --root-far <fixture>               a root SRV read past its run (translator 132, XL_ROOT_FAR=all;
//                                     control XL_ROOT_FAR=direct: the first wrong dword at +room)
#include <d3d12_xs.h>
#include <xmem.h>

#include <psapi.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <string>
#include <vector>

#include "xl_ledger.h"
#include "xl_mem.h"
#include "xmem_vram_cs.h"
#include "xmem_vram_tex.h"
#include "xmem_vram_fill.h"
#include "xmem_vram_copy.h"
#include "xmem_vram_cbv.h"
#include "xmem_vram_r9e5_fill.h"
#include "xmem_vram_r9e5_read.h"
#include "xstest_d16_console.h"
#include "xstest_d16_half_mutation.h"
#include <emmintrin.h>
#include <smmintrin.h>
#include <xg_xs.h>

static int g_failed;
static bool g_step_b = true;   // XL_WC_POOL=ram: write-combined pools are RAM sections (step A)
#define CHECK(what)                                                     \
    do {                                                                \
        if (!(what)) {                                                  \
            printf("FAILED: %s (line %d)\n", #what, __LINE__);          \
            g_failed++;                                                 \
        }                                                               \
    } while (0)
#define CHECK_HR(what)                                                  \
    do {                                                                \
        HRESULT hr_ = (what);                                           \
        if (FAILED(hr_)) {                                              \
            printf("FAILED %#lx: %s (line %d)\n", hr_, #what, __LINE__); \
            return 1;                                                   \
        }                                                               \
    } while (0)

typedef size_t (*LedgerFn)(xl_ledger_row*, size_t);
typedef size_t (*CountFn)();
static void (*XsMemSettle)();
static LedgerFn XsMemLedger;
static CountFn XsMemAudit, XsMemLeaks;

static uint64_t commit_now() {
    PROCESS_MEMORY_COUNTERS_EX c{};
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&c, sizeof c);
    return c.PrivateUsage;
}

struct Rows {
    xl_ledger_row xs[64], xm[256];
    size_t nxs, nxm;
    void take() {
        nxs = XsMemLedger(xs, 64);
        nxm = xl_mem_ledger(xm, 256);
    }
};
// Title-driven rows that differ from the baseline (both modules).
static int compare(const Rows& base, const Rows& now, const char* when) {
    int bad = 0;
    for (size_t i = 0; i < now.nxs && i < base.nxs; i++) {
        if (now.xs[i].title_driven && (now.xs[i].objects_now != base.xs[i].objects_now || now.xs[i].bytes_now != base.xs[i].bytes_now)) {
            printf("  %s: d3d12_xs %s objects %lld -> %lld, bytes %lld -> %lld\n", when, now.xs[i].name,
                   (long long)base.xs[i].objects_now, (long long)now.xs[i].objects_now, (long long)base.xs[i].bytes_now,
                   (long long)now.xs[i].bytes_now);
            bad++;
        }
    }
    for (size_t i = 0; i < now.nxm && i < base.nxm; i++) {
        if (now.xm[i].title_driven && (now.xm[i].objects_now != base.xm[i].objects_now || now.xm[i].bytes_now != base.xm[i].bytes_now)) {
            printf("  %s: xmem %s objects %lld -> %lld, bytes %lld -> %lld\n", when, now.xm[i].name,
                   (long long)base.xm[i].objects_now, (long long)now.xm[i].objects_now, (long long)base.xm[i].bytes_now,
                   (long long)now.xm[i].bytes_now);
            bad++;
        }
    }
    return bad;
}

struct Gpu {
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    ID3D12CommandAllocator* allocator;
    ID3D12GraphicsCommandList* list;
    ID3D12Fence* fence;
    UINT64 value;
    ID3D12RootSignature* signature;
    ID3D12PipelineState* pipeline;
    ID3D12DescriptorHeap* heap;
    HANDLE event;
};

static D3D12_RESOURCE_DESC buffer(UINT64 bytes, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

// One cycle of pattern (d) on a pool at `P` of `bytes`.
static int one_pool_cycle(Gpu& g, char* P, size_t bytes, unsigned stamp, bool check = true) {
    const UINT words = 64 * 1024;   // 256 KiB per buffer
    const UINT64 kSrc = 0, kDst = 4 << 20, kTab = 8 << 20, kRaw = 12 << 20;
    unsigned* src = (unsigned*)(P + kSrc);
    unsigned* raw = (unsigned*)(P + kRaw);
    for (UINT i = 0; i < words; i++) {
        src[i] = i * 2654435761u;
        raw[i] = i ^ stamp;
        ((unsigned*)(P + kDst))[i] = 0;
        ((unsigned*)(P + kTab))[i] = 0;
    }
    ID3D12Resource *s = nullptr, *d = nullptr, *t = nullptr;
    D3D12_RESOURCE_DESC rd = buffer(words * 4, D3D12_RESOURCE_FLAG_NONE);
    D3D12_RESOURCE_DESC wd = buffer(words * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(P + kSrc), &rd, D3D12_RESOURCE_STATE_COMMON,
                                                   nullptr, IID_GRAPHICS_PPV_ARGS(&s))));
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(P + kDst), &wd, D3D12_RESOURCE_STATE_COMMON,
                                                   nullptr, IID_GRAPHICS_PPV_ARGS(&d))));
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(P + kTab), &wd, D3D12_RESOURCE_STATE_COMMON,
                                                   nullptr, IID_GRAPHICS_PPV_ARGS(&t))));
    if (!s || !d || !t) {
        return -1;
    }
    CHECK(s->GetGPUVirtualAddress() == (D3D12_GPU_VIRTUAL_ADDRESS)(P + kSrc));   // the console's rule: GPU = CPU address
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R32_TYPELESS;
    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = words;
    u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g.device->CreateUnorderedAccessView(t, nullptr, &u, cpu);
    D3D12_RESOURCE_DESC raw_resource = buffer(words * 4, D3D12_RESOURCE_FLAG_NONE);
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R32_TYPELESS;
    v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Buffer.NumElements = words;
    v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(P + kRaw);
    g.device->CreatePlacedRawShaderResourceViewX(&raw_resource, &v, {cpu.ptr + stride});

    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    ID3D12DescriptorHeap* heaps[1] = {g.heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(g.pipeline);
    g.list->SetComputeRootShaderResourceView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(P + kSrc));   // by title address
    g.list->SetComputeRootUnorderedAccessView(1, d->GetGPUVirtualAddress());
    UINT args[2] = {words, stamp};
    g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
    g.list->SetComputeRootDescriptorTable(3, gpu);
    g.list->SetComputeRootDescriptorTable(4, {gpu.ptr + stride});
    g.list->Dispatch(words / 64, 1, 1);
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    CHECK(g.fence->GetCompletedValue() >= g.value);
    int wrong = 0;
    for (UINT i = 0; i < words && wrong < 4; i++) {
        const unsigned got = ((const unsigned*)(P + kDst))[i], want = (i * 2654435761u) ^ stamp;
        const unsigned got2 = ((const unsigned*)(P + kTab))[i], want2 = (i ^ stamp) + 1;
        if (got != want || got2 != want2) {
            if (check) {
                printf("  word %u: root UAV %08x (want %08x), table UAV %08x (want %08x)\n", i, got, want, got2, want2);
            }
            wrong++;
        }
    }
    if (check) {
        CHECK(wrong == 0);
    }
    s->Release();
    d->Release();
    t->Release();
    (void)bytes;
    return wrong;
}

// --- page-mapped memory (docs\unified-memory-design.md 14.5; xs_paged.cpp) and the audit findings of gpumem ---
typedef size_t (*MapStatsFn)(uint64_t*, size_t);
static MapStatsFn XsAddressMapStats;
static uint64_t map_stat(int i) {   // 0 live, 1 retired (waiting for their frame), 2 reused, 3 reaped, 4 peak
    uint64_t v[5] = {};
    if (XsAddressMapStats) {
        XsAddressMapStats(v, 5);
    }
    return v[i];
}
static int64_t row_of(const char* name, bool bytes = false) {
    xl_ledger_row xs[64], xm[256];
    size_t nxs = XsMemLedger(xs, 64), nxm = xl_mem_ledger(xm, 256);
    for (size_t i = 0; i < nxs && i < 64; i++) {
        if (!strcmp(xs[i].name, name)) return bytes ? xs[i].bytes_now : xs[i].objects_now;
    }
    for (size_t i = 0; i < nxm && i < 256; i++) {
        if (!strcmp(xm[i].name, name)) return bytes ? xm[i].bytes_now : xm[i].objects_now;
    }
    return -1;
}
static std::vector<ULONG_PTR> pages_take(size_t n) {
    std::vector<ULONG_PTR> pages(n);
    ULONG_PTR got = n;
    CHECK(XMemAllocatePhysicalPages(MEM_64K_PAGES, &got, pages.data()) && got == n);
    pages.resize(got);
    return pages;
}
static void present(Gpu& g, int frames) {   // a present without planes: a frame point, retirement, nothing shown
    for (int i = 0; i < frames; i++) {
        g.queue->PresentX(0, nullptr, nullptr);
    }
}

// Waits (up to 10 s) until the zombie views are gone: the governor retries them 4 times a second, but this harness runs
// at idle priority beside the user's work, where a fixed sleep is not enough.
static bool zombies_gone() {
    for (int i = 0; i < 400 && row_of("home.zombie_views") != 0; i++) {
        Sleep(25);
    }
    return row_of("home.zombie_views") == 0;
}
// Diagnostic (XL_TEST_VM=1): committed private memory by allocation base, to name what grew in a step.
struct VmPiece { uintptr_t base; size_t bytes; };
static std::vector<VmPiece> vm_snapshot() {
    std::vector<VmPiece> out;
    MEMORY_BASIC_INFORMATION mi;
    for (char* at = nullptr; VirtualQuery(at, &mi, sizeof mi); at = (char*)mi.BaseAddress + mi.RegionSize) {
        if (mi.State == MEM_COMMIT && mi.Type == MEM_PRIVATE) {
            if (!out.empty() && out.back().base == (uintptr_t)mi.AllocationBase) {
                out.back().bytes += mi.RegionSize;
            } else {
                out.push_back({(uintptr_t)mi.AllocationBase, mi.RegionSize});
            }
        }
        if ((uintptr_t)at > ((uintptr_t)1 << 47)) break;
    }
    return out;
}
static void vm_diff(const std::vector<VmPiece>& a, const std::vector<VmPiece>& b) {
    for (const VmPiece& n : b) {
        size_t old = 0;
        for (const VmPiece& o : a) {
            if (o.base == n.base) old = o.bytes;
        }
        if (n.bytes > old + (256 << 10)) {
            size_t reserved = 0;
            MEMORY_BASIC_INFORMATION mi;
            for (char* at = (char*)n.base; VirtualQuery(at, &mi, sizeof mi) && (uintptr_t)mi.AllocationBase == n.base;
                 at = (char*)mi.BaseAddress + mi.RegionSize) {
                reserved += mi.RegionSize;
            }
            HANDLE heaps[256];
            DWORD nh = GetProcessHeaps(256, heaps);
            int heap = -1;
            for (DWORD i = 0; i < nh && i < 256; i++) {
                if ((uintptr_t)heaps[i] == n.base) heap = (int)i;
            }
            printf("    grew: allocation %p %+.2f MiB (now %.2f MiB of %.2f MiB reserved; %s %d)\n", (void*)n.base,
                   (n.bytes - old) / 1048576.0, n.bytes / 1048576.0, reserved / 1048576.0, heap >= 0 ? "process heap" : "not a heap",
                   heap);
        }
    }
}
static void commit_step(const char* what) {
    static uint64_t last;
    static Rows before;
    const uint64_t now = commit_now();
    Rows rows;
    rows.take();
    if (last) {
        printf("  process commit %+.1f MiB (%s)", ((int64_t)now - (int64_t)last) / 1048576.0, what);
        for (size_t i = 0; i < rows.nxs && i < before.nxs; i++) {   // every row of ours that moved by 1 MiB or more
            const int64_t d = rows.xs[i].bytes_now - before.xs[i].bytes_now;
            if (d >= (1 << 20) || d <= -(1 << 20)) printf("; d3d12_xs %s %+.1f MiB", rows.xs[i].name, d / 1048576.0);
        }
        for (size_t i = 0; i < rows.nxm && i < before.nxm; i++) {
            const int64_t d = rows.xm[i].bytes_now - before.xm[i].bytes_now;
            if (d >= (1 << 20) || d <= -(1 << 20)) printf("; xmem %s %+.1f MiB", rows.xm[i].name, d / 1048576.0);
        }
        printf("\n");
    }
    before = rows;
    last = now;
    static std::vector<VmPiece> vm;
    if (getenv("XL_TEST_VM")) {
        std::vector<VmPiece> v = vm_snapshot();
        if (!vm.empty()) vm_diff(vm, v);
        vm = v;
    }
}
// The process commit when the page-mapped tests start; leaks are checked against it. (Audit pagemap #5: before, it was
// taken after the first churn round, because the two 8 MiB zero buffers were made at the first unbacked bind there and
// grew the process commit by 16-18 MiB outside every ledger row; they are made with the device now, row zero_buffers.)
static uint64_t g_commit_warm;
static int64_t g_spare_warm;
// The bytes of the layer's spare VRAM blocks (one empty block kept per class and kind: accounted, not a leak). Since
// section 16 (branch onehome2) textures have blocks of their own, so the first general block of the run may be made
// (and kept as the spare) after the warm point; the check below leaves the spare row's growth out.
static int64_t spare_bytes() {
    Rows r;
    r.take();
    for (size_t i = 0; i < r.nxs; i++) {
        if (!strcmp(r.xs[i].name, "vram.spare_blocks")) {
            return r.xs[i].bytes_now;
        }
    }
    return 0;
}
static void paged_tests(Gpu& g) {
    const size_t M = 1 << 20;
    commit_step("start");
    g_commit_warm = commit_now();
    g_spare_warm = spare_bytes();
    // (a) A batch of 512 pages is one page group (xmem); mapped in order into a PAGED_MIRRORED range: pattern (d)
    // through the paged regions of the map, the CPU checks every word through the title's addresses (no copy).
    const int64_t home_bytes0 = row_of("paged.homes_as_heaps", true);
    std::vector<ULONG_PTR> A = pages_take(512), B = pages_take(512), C = pages_take(512);
    char* R = (char*)XMemVirtualAlloc(nullptr, 600 * M, 0x20402000, 0x23, 0x2004);
    xl_mem_info info{};
    CHECK(R && xl_mem_query(R, &info) && info.cls == XL_MEM_CLASS_PAGED_MIRRORED);
    const size_t half = A.size() / 2;
    CHECK(R && XMemMapPhysicalPages(R, half, A.data()) == R);
    CHECK(xl_mem_query(R, &info) && info.home != 0);
    const int64_t homes0 = row_of("paged.homes_as_heaps");
    const int64_t run_bytes0 = row_of("paged.run_heaps", true);
    int wrong = one_pool_cycle(g, R, 16 * M, 0x9A9E0000);
    printf("paged, a page group in a PAGED_MIRRORED range: %d words wrong; homes as heaps %lld -> %lld, paged regions %lld\n",
           wrong, (long long)homes0, (long long)row_of("paged.homes_as_heaps"), (long long)row_of("paged.regions"));
    CHECK(row_of("paged.homes_as_heaps") + row_of("paged.run_heaps") >= 1 && row_of("paged.regions") >= 1);
    const int64_t run_delta = row_of("paged.run_heaps", true) - run_bytes0;
    char pin[8]{};
    const bool run_views = xl_mem_run_heaps_validated &&
                           GetEnvironmentVariableA("XL_PAGED_PIN", pin, sizeof pin) == 3 && !strcmp(pin, "run");
    const ULONGLONG opened_by = GetTickCount64() + 10000;
    while (!run_views && row_of("paged.homes_as_heaps", true) - home_bytes0 < 96 * M && GetTickCount64() < opened_by)
        Sleep(1);
    const int64_t group_delta = row_of("paged.homes_as_heaps", true) - home_bytes0;
    printf("paged pin control: map 16 MiB of the first 32 MiB group, pinned delta run/all three groups %.1f/%.1f MiB\n",
           run_delta / double(M), group_delta / double(M));
    CHECK(run_delta == (run_views ? 16 * M : 0) && group_delta == (run_views ? 0 : 96 * M));
    CHECK(XMemMapPhysicalPages(R + 16 * M, half, A.data() + half) == R + 16 * M);
    ID3D12Resource* grown = nullptr;
    const auto across = buffer(2 * M, D3D12_RESOURCE_FLAG_NONE);
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(R + 15 * M), &across,
                                                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_GRAPHICS_PPV_ARGS(&grown))));
    if (grown) grown->Release();
    {
        // X4 B2 (design 15.1 W1 in the real modules): a page of that group, whose home the graphics module opened as a
        // host heap, armed through the title's view: read-only, one fault and one CPU_DIRTY entry for the title's write
        // (of the value that is there), writable again after the end; the layer's heap over the home is not touched.
        const uint32_t P = uint32_t((A[0] >> 4) - 0x1000);
        uint64_t cursor = xl_mem_epoch();
        const uint64_t hits0 = xl_mem_watch_hits();
        const size_t armed = xl_mem_watch_add(&P, 1);
        MEMORY_BASIC_INFORMATION before{}, after{};
        VirtualQuery(R, &before, sizeof before);
        volatile uint32_t* word = (volatile uint32_t*)(R + 64);
        *word = *word;
        xl_mem_change c[64];
        bool lost = false;
        size_t dirty = 0, n = xl_mem_changes(&cursor, c, 64, &lost);
        for (size_t i = 0; i < n; i++) dirty += c[i].what == XL_MEM_CPU_DIRTY && c[i].page == P && c[i].address == R;
        xl_mem_watch_end(&P, 1);
        VirtualQuery(R, &after, sizeof after);
        printf("paged, X4: a page of a group opened as a heap, armed: %zu armed, view %#lx -> %#lx, %zu entries, hits +%llu\n", armed,
               before.Protect, after.Protect, dirty, (unsigned long long)(xl_mem_watch_hits() - hits0));
        CHECK(armed == 1 && before.Protect == PAGE_READONLY && dirty == 1 && xl_mem_watch_hits() == hits0 + 1 && after.Protect == PAGE_READWRITE);
    }

    commit_step("after (a)");
    // (b) A PAGED_SHARED range (its own range home): fresh pages mapped in two halves out of order are stored by
    // address, so buffers across the two halves are one region; the buffers straddle the halves.
    char* W = (char*)XMemVirtualAlloc(nullptr, 32 * M, 0x20402000, 0x27, 0x2004);
    CHECK(W && xl_mem_query(W, &info) && info.cls == XL_MEM_CLASS_PAGED_SHARED);
    CHECK(W && XMemMapPhysicalPages(W, 256, B.data() + 256) == W && XMemMapPhysicalPages(W + 16 * M, 256, B.data()) == W + 16 * M);
    wrong = W ? one_pool_cycle(g, W + 16 * M - 128 * 1024, 16 * M, 0x9A9E1000) : -1;
    printf("paged, a range home (PAGED_SHARED, pages out of order, buffers across the halves): %d words wrong\n", wrong);

    commit_step("after (b)");
    // (c) Mapping churn while the GPU reads: one thread remaps 1 MiB pieces of R between A and C, the other runs
    // pattern (d) on R without checking (what it reads is the title's race); afterwards R shows A again and pattern
    // (d) must be exact: the regions followed every remap.
    // Four rounds of 750 ms, the process commit after each (it must not grow with the rounds): both, both again, the
    // dispatches alone, the remaps alone.
    static const char* const kRound[4] = {"churn and dispatches", "churn and dispatches again", "dispatches alone",
                                          "remaps alone"};
    // XL_TEST_CHURN_ROUNDS=n (stress, D30): n more rounds of both before the four, each checked; the rounds with wrong
    // words are counted.
    char extra_text[8]{};
    const int extra = GetEnvironmentVariableA("XL_TEST_CHURN_ROUNDS", extra_text, sizeof extra_text) ? atoi(extra_text) : 0;
    auto log = extra > 0 ? (void (*)())GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsLogCounters") : nullptr;
    if (log) log();   // start and end snapshots for "views past a run" during natural churn only
    int bad_rounds = 0;
    for (int round = 0; round < 4 + extra; round++) {
        std::atomic<bool> stop{false};
        std::atomic<int> remaps{0};
        const int kind = round < extra ? 0 : round - extra;
        const bool remap = kind != 2, dispatch = kind != 3;
        std::thread churn([&] {
            unsigned seed = 99 + round;
            while (!stop && remap) {
                seed = seed * 1103515245u + 12345u;
                const size_t piece = (seed >> 8) % 32;   // 1 MiB = 16 pages
                std::vector<ULONG_PTR>& from = (seed >> 20) & 1 ? C : A;
                XMemMapPhysicalPages(R + piece * M, 16, from.data() + piece * 16);
                remaps++;
            }
        });
        int cycles = 0;
        // At least 750 ms, and enough work on each side (the harness may be starved at idle priority), at most 20 s.
        const ULONGLONG from = GetTickCount64();
        while (GetTickCount64() - from < 750 ||
               (GetTickCount64() - from < 20000 && ((remap && remaps < 20000) || (dispatch && cycles < 1000)))) {
            if (dispatch) {
                one_pool_cycle(g, R, 32 * M, 0x9A9E2000 + cycles, false);
                cycles++;
            } else {
                Sleep(1);
            }
            present(g, 1);
        }
        stop = true;
        churn.join();
        CHECK(XMemMapPhysicalPages(R, A.size(), A.data()) == R);
        wrong = one_pool_cycle(g, R, 32 * M, 0x9A9E3000 + round);
        printf("paged, %s: %d remaps of 1 MiB while %d dispatches read and wrote the range; afterwards %d words wrong\n",
               kRound[kind], remaps.load(), cycles, wrong);
        bad_rounds += wrong != 0;
        CHECK(kind == 2 || remaps > 100);
        CHECK(kind == 3 || cycles > 4);
        commit_step(kRound[kind]);
    }
    printf("paged, churn: %d of %d rounds with wrong words\n", bad_rounds, 4 + extra);
    if (log) log();

    commit_step("after (c)");
    // (d) Release while bound: a dispatch reads R through a root SRV and a placed buffer (a held region) is alive while
    // the title unmaps R, frees its pages (the groups go: their heaps are closed after a drain) and releases R; the
    // placed buffer's reference keeps the host heap over the group's view, so xmem's unmap of that view is refused
    // until the buffer goes (a zombie view, audit #4), then the governor's retry ends it.
    ID3D12Resource* held = nullptr;
    D3D12_RESOURCE_DESC hd = buffer(256 * 1024, D3D12_RESOURCE_FLAG_NONE);
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(R + 2 * M), &hd, D3D12_RESOURCE_STATE_COMMON,
                                                   nullptr, IID_GRAPHICS_PPV_ARGS(&held))));
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(g.pipeline);
    g.list->SetComputeRootShaderResourceView(0, (D3D12_GPU_VIRTUAL_ADDRESS)R);
    g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(R + 4 * M));
    UINT args[2] = {64 * 1024, 7};
    g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
    ID3D12DescriptorHeap* heaps[1] = {g.heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootDescriptorTable(3, g.heap->GetGPUDescriptorHandleForHeapStart());
    g.list->SetComputeRootDescriptorTable(4, {g.heap->GetGPUDescriptorHandleForHeapStart().ptr +
                                              g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)});
    for (int i = 0; i < 64; i++) {
        g.list->Dispatch(1024, 1, 1);
    }
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    const uint64_t zombies_made0 = (uint64_t)row_of("home.zombie_views");
    CHECK(XMemMapPhysicalPages(R, A.size(), nullptr) == R);   // unmapped while the GPU may still read it
    CHECK(XMemFreePhysicalPages(A.size(), A.data()) && XMemFreePhysicalPages(C.size(), C.data()));
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    CHECK(g.fence->GetCompletedValue() >= g.value);
    const int64_t zombies_held = row_of("home.zombie_views");
    held->Release();
    zombies_gone();   // the governor retries zombie views 4 times a second
    printf("paged, release while bound: GPU done, zombie views while the placed buffer lived %lld (before %llu), after "
           "it went and 1 s %lld\n",
           (long long)zombies_held, (unsigned long long)zombies_made0, (long long)row_of("home.zombie_views"));
    CHECK(row_of("home.zombie_views") == 0);

    commit_step("after (d)");
    // The rest goes: W's pages and W.
    CHECK(W && VirtualFree(W, 0, MEM_RELEASE));
    CHECK(XMemFreePhysicalPages(B.size(), B.data()));
    present(g, 4);
    Sleep(300);
    CHECK(row_of("home.zombie_views") == 0);
    commit_step("after the rest went");
    printf("paged: at the end homes as heaps %lld, paged regions %lld (%lld bytes), xmem groups %lld, range homes %lld\n",
           (long long)row_of("paged.homes_as_heaps"), (long long)row_of("paged.regions"),
           (long long)row_of("paged.regions", true), (long long)row_of("home.ram.groups"), (long long)row_of("home.ram.range"));
}

// D30 (the table views of pattern (d) that wrote nothing, or read zeros, after a churn round under CPU load): a use of
// page-mapped memory while one of the title's mapping calls is half done. The remap of a piece back to A stops after
// `done` of its 16 pages (XL_MEM_TEST_PAUSE_MAP: the remapping thread preempted between two pages); a placed buffer
// made meanwhile makes the paged region there, which ends where the call stopped (the next slot still shows C); the
// call goes on, and its mapping event finds that region right (it is: only short). Pattern (d) afterwards needs 256 KiB
// from the piece's start: at 8 MiB its table UAV (before the fix: no host buffer, words 0), at 12 MiB its raw SRV (a
// null view, words 1). Control: XL_PAGED_GROW=0 (a region found for a use never grows at its end) must fail.
static int half_remap_test(Gpu& g, bool expect_short = false) {
    const size_t M = 1 << 20;
    SetEnvironmentVariableW(L"GULFSTREAM_XMEM_TEST", L"1");
    std::vector<ULONG_PTR> A = pages_take(512), C = pages_take(512);
    // Match the field fixture: a mirrored reservation exposes A and C as different page groups.
    // Only the first 32 MiB of this placeholder is mapped.
    char* R = (char*)XMemVirtualAlloc(nullptr, 600 * M, 0x20402000, 0x23, 0x2004);
    xl_mem_info info{};
    CHECK(R && XMemMapPhysicalPages(R, A.size(), A.data()) == R && xl_mem_query(R, &info) &&
          info.cls == XL_MEM_CLASS_PAGED_MIRRORED && info.home);
    if (!R || !info.home) {
        return -1;
    }
    const uint32_t home_a = info.home;
    one_pool_cycle(g, R, 32 * M, 0x9A9E4000);   // the regions exist, as after the title's first use
    int total = 0;
    const struct { size_t piece, done; const char* view; } cases[2] = {{8, 2, "table UAV"}, {12, 3, "raw SRV"}};
    for (const auto& c : cases) {
        char* piece = R + c.piece * M;
        CHECK(XMemMapPhysicalPages(piece, 16, C.data() + c.piece * 16) == piece);
        xl_mem_info other{};
        CHECK(xl_mem_query(piece, &other) && other.home && other.home != home_a);
        xl_mem_test_inject(XL_MEM_TEST_PAUSE_MAP, (uint32_t)c.done);
        void* mapped = nullptr;
        std::thread remap([&] { mapped = XMemMapPhysicalPages(piece, 16, A.data() + c.piece * 16); });
        // Paused: the last page done shows A, the next still C (bounded: the remap thread may start late at idle).
        xl_mem_info last{}, next{};
        bool paused = false;
        for (ULONGLONG from = GetTickCount64(); !paused && GetTickCount64() - from < 5000;) {
            paused = xl_mem_query(piece + (c.done - 1) * 65536, &last) && last.home == home_a &&
                     xl_mem_query(piece + c.done * 65536, &next) && next.home == other.home;
            if (!paused) Sleep(1);
        }
        ID3D12Resource* use = nullptr;
        const D3D12_RESOURCE_DESC probe_desc = buffer(64 * 1024, D3D12_RESOURCE_FLAG_NONE);
        CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)piece, &probe_desc, D3D12_RESOURCE_STATE_COMMON,
                                                        nullptr, IID_GRAPHICS_PPV_ARGS(&use))));
        if (use) use->Release();
        CHECK(xl_mem_query(piece + c.done * 65536, &next) && next.home == other.home);
        xl_mem_test_inject(XL_MEM_TEST_PAUSE_MAP, 0);
        remap.join();
        CHECK(mapped == piece);
        const unsigned stamp = 0x9A9E5000 + (unsigned)c.piece;
        const int wrong = one_pool_cycle(g, R, 32 * M, stamp, !expect_short);
        if (expect_short) {
            // The control must produce these two specific failures and preserve every root UAV word.
            const unsigned missing = c.piece == 8 ? 0u : 1u;
            const auto* root = (const unsigned*)(R + 4 * M);
            const auto* table = (const unsigned*)(R + 8 * M);
            unsigned different = 0;
            for (unsigned i = 0; i < 65536; ++i)
                different += root[i] != ((i * 2654435761u) ^ stamp) || table[i] != missing;
            printf("control at %zu MiB: expected table word %u, %u of 65536 root/table pairs differ\n",
                   c.piece, missing, different);
            CHECK(wrong > 0 && different == 0);
        }
        printf("paged, half-done remap (D30): piece at %zu MiB stopped after %zu of 16 pages (%s), a placed buffer made "
               "meanwhile; pattern (d) after it (its %s there): %d words wrong\n",
               c.piece, c.done, paused ? "paused" : "NOT paused", c.view, wrong);
        CHECK(paused);
        total += wrong;
    }
    if (total == 0) {
        // Leave an independently held one-page region between two holes. Once both holes show A again,
        // a single 256 KiB table UAV needs to grow, absorb the held neighbour, and grow again.
        const size_t first = 8 * M / 65536;
        char* at = R + 8 * M;
        for (size_t i : {1u, 3u})
            CHECK(XMemMapPhysicalPages(at + i * 65536, 1, C.data() + first + i) == at + i * 65536);
        ID3D12Resource* held = nullptr;
        const D3D12_RESOURCE_DESC page = buffer(65536, D3D12_RESOURCE_FLAG_NONE);
        CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(at + 2 * 65536), &page,
                      D3D12_RESOURCE_STATE_COMMON, nullptr, IID_GRAPHICS_PPV_ARGS(&held))));
        for (size_t i : {1u, 3u})
            CHECK(XMemMapPhysicalPages(at + i * 65536, 1, A.data() + first + i) == at + i * 65536);
        const int wrong = one_pool_cycle(g, R, 32 * M, 0x9A9E6000);
        CHECK(XsMemAudit() == 0);
        if (held) held->Release();
        CHECK(XsMemAudit() == 0);
        printf("paged, view across a held neighbour and two restored pages: %d words wrong\n", wrong);
        total += wrong;
    }
    CHECK(XMemMapPhysicalPages(R, A.size(), nullptr) == R);
    CHECK(XMemFreePhysicalPages(A.size(), A.data()) && XMemFreePhysicalPages(C.size(), C.data()));
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    present(g, 4);
    return total;
}

// Audit #4 by injection: the host refuses the unmap of a pool's view (as while a heap over it is not destroyed yet):
// the title's release succeeds after the bounded retry, the books move the section to home.zombie_views, the audit
// holds, and once the host lets go the governor's retry gives the memory back. The same for a page group's view.
static void zombie_tests() {
    SetEnvironmentVariableW(L"GULFSTREAM_XMEM_TEST", L"1");
    const size_t M = 1 << 20;
    char* P = (char*)XMemVirtualAlloc(nullptr, 8 * M, 0x20003000, 0x183, 0x22004);
    CHECK(P != nullptr);
    Sleep(300);   // opened by the module's worker
    xl_mem_test_inject(XL_MEM_TEST_FAIL_UNMAP, 1);
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    const BOOL ok = P && VirtualFree(P, 0, MEM_RELEASE);
    QueryPerformanceCounter(&b);
    const int64_t z1 = row_of("home.zombie_views"), zb = row_of("home.zombie_views", true);
    const size_t audit1 = xl_mem_audit();
    std::vector<ULONG_PTR> G = pages_take(256);   // a page group whose view goes while the unmap is refused
    CHECK(XMemFreePhysicalPages(G.size(), G.data()));
    const int64_t z2 = row_of("home.zombie_views");
    xl_mem_test_inject(XL_MEM_TEST_FAIL_UNMAP, 0);
    zombies_gone();
    printf("zombie views (audit #4): release %s in %.0f ms; zombies %lld (%lld MiB) after the pool, %lld after the group, "
           "%lld once the host lets go; xmem audit %zu then %zu\n",
           ok ? "succeeded" : "FAILED", (b.QuadPart - a.QuadPart) * 1e3 / f.QuadPart, (long long)z1, (long long)(zb >> 20),
           (long long)z2, (long long)row_of("home.zombie_views"), audit1, xl_mem_audit());
    CHECK(ok && z1 == 1 && zb == (int64_t)(8 * M) && z2 == 2 && audit1 == 0 && row_of("home.zombie_views") == 0);
    SetEnvironmentVariableW(L"GULFSTREAM_XMEM_TEST", nullptr);
}

// Audits #9 / #13: a removed region's slot of the address map is reused only after the frame it was removed in has
// retired on the title's queues (before: at once, rewritten field by field under lock-free readers).
static void retirement_tests(Gpu& g) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = buffer(64 * 1024, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* r = nullptr;
    auto make = [&] {
        ID3D12Resource* x = nullptr;
        CHECK(SUCCEEDED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                           IID_GRAPHICS_PPV_ARGS(&x))));
        return x;
    };
    r = make();
    const uint64_t retired0 = map_stat(1), reused0 = map_stat(2), reaped0 = map_stat(3);
    const uint64_t free0 = map_stat(3) - map_stat(2) + 0;   // slots on the free list now (reaped and not reused)
    r->Release();                                           // its slot: retired, not free
    const uint64_t retired1 = map_stat(1);
    // As many regions as there are free slots, and one more: the last must be a new slot, not the one just retired.
    std::vector<ID3D12Resource*> more;
    for (uint64_t i = 0; i <= free0 && i < 4096; i++) {
        more.push_back(make());
    }
    const uint64_t reused1 = map_stat(2) - free0;   // = reused0 if the retired slot was not handed out
    for (ID3D12Resource* x : more) {
        x->Release();
    }
    // frames with work on the queue, each waited for: the frame points complete, retired slots become free
    for (int i = 0; i < 4; i++) {
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        g.list->Close();
        ID3D12CommandList* lists[1] = {g.list};
        g.queue->ExecuteCommandLists(1, lists);
        g.queue->Signal(g.fence, ++g.value);
        if (g.fence->GetCompletedValue() < g.value) {
            g.fence->SetEventOnCompletion(g.value, g.event);
            WaitForSingleObject(g.event, 10000);
        }
        present(g, 1);
    }
    const uint64_t reaped1 = map_stat(3), reused_before = map_stat(2);
    r = make();
    const uint64_t reused2 = map_stat(2);
    r->Release();
    printf("address map retirement (audits #9, #13): %llu slots free, one retired (%llu -> %llu waiting); %zu new regions "
           "before any frame reused %llu of the free ones and not the retired one (%s); after 4 frames reaped %llu -> %llu, "
           "a new region reuses a slot (%llu -> %llu)\n",
           (unsigned long long)free0, (unsigned long long)retired0, (unsigned long long)retired1, more.size(),
           (unsigned long long)free0, reused1 == reused0 ? "right" : "WRONG", (unsigned long long)reaped0,
           (unsigned long long)reaped1, (unsigned long long)reused_before, (unsigned long long)reused2);
    CHECK(retired1 == retired0 + 1 && reused1 == reused0 && reaped1 > reaped0 && reused2 == reused_before + 1);
}

static double now_ms() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return double(c.QuadPart) * 1e3 / double(f.QuadPart);
}
static void run_list(Gpu& g) {
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 20000);
    }
    CHECK(g.fence->GetCompletedValue() >= g.value);
}
// GPU writes of `bytes` into title memory at P, `reps` times in one list (pieces of at most 256 MiB): best ms per rep.
static double gpu_fill(Gpu& g, ID3D12PipelineState* fill, char* P, uint64_t bytes, int reps, unsigned stamp) {
    double best = 1e30;
    for (int round = 0; round < 3; round++) {
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetPipelineState(fill);
        for (int r = 0; r < reps; r++) {
            for (uint64_t at = 0; at < bytes; at += 256ull << 20) {
                const uint64_t piece = bytes - at < (256ull << 20) ? bytes - at : (256ull << 20);
                g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(P + at));
                UINT args[2] = {(UINT)(piece / 16), stamp};
                g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
                const UINT groups = (UINT)((piece / 16 + 63) / 64);
                g.list->Dispatch(groups < 4096 ? groups : 4096, (groups + 4095) / 4096, 1);
            }
        }
        const double t = now_ms();
        run_list(g);
        const double ms = (now_ms() - t) / reps;
        best = ms < best ? ms : best;
    }
    return best;
}
// CPU writes from `threads` threads into [P, P + bytes): GiB/s (streaming stores, as a title fills write-combined memory).
static double cpu_fill(char* P, uint64_t bytes, int threads) {
    double best = 0;
    for (int round = 0; round < 3; round++) {
        std::vector<std::thread> t;
        const double from = now_ms();
        for (int k = 0; k < threads; k++) {
            t.emplace_back([=] {
                const uint64_t part = bytes / threads;
                __m128i v = _mm_set1_epi32(0x5a5a0000 + k + round);
                __m128i* p = (__m128i*)(P + part * k);
                for (uint64_t i = 0; i < part / 16; i++) {
                    _mm_stream_si128(p + i, v);
                }
                _mm_sfence();
            });
        }
        for (auto& x : t) {
            x.join();
        }
        const double gibs = double(bytes) / double(1ull << 30) / ((now_ms() - from) / 1e3);
        best = gibs > best ? gibs : best;
    }
    return best;
}

// CPU reads of [P, P + bytes) into cached memory: plain copy or SSE4.1 streaming loads (MOVNTDQA, the way to read
// write-combined memory: whole lines into the fill buffers instead of one uncached access per load). GiB/s.
static double cpu_read(const char* P, uint64_t bytes, bool streaming) {
    std::vector<char> to(bytes);
    const double from = now_ms();
    if (streaming) {
        const __m128i* s = (const __m128i*)P;
        __m128i* d = (__m128i*)to.data();
        for (uint64_t i = 0; i < bytes / 16; i += 4) {
            __m128i a = _mm_stream_load_si128((__m128i*)(s + i)), b = _mm_stream_load_si128((__m128i*)(s + i + 1));
            __m128i c = _mm_stream_load_si128((__m128i*)(s + i + 2)), e = _mm_stream_load_si128((__m128i*)(s + i + 3));
            _mm_store_si128(d + i, a);
            _mm_store_si128(d + i + 1, b);
            _mm_store_si128(d + i + 2, c);
            _mm_store_si128(d + i + 3, e);
        }
    } else {
        memcpy(to.data(), P, bytes);
    }
    return double(bytes) / double(1ull << 30) / ((now_ms() - from) / 1e3);
}

// Step B (design D5): the write-combined pool's home is video memory, the title's CPU view IS the heap's mapping.
static void step_b(Gpu& g, ID3D12PipelineState* fill) {
    const size_t kBig = 512ull << 20;
    // Only when this process may hold the video memory (2026-11-30, branch x4b): the three step-B device hangs of that
    // morning (TDR in ExecuteCommandLists, nvlddmkm 153 at 10:57:18, 11:05:00, 11:05:19) all fell inside another agent's
    // 240 s game runs, whose process held ~12 GiB of VRAM: the layer's VRAM limit was 1,811 / 1,793 MiB instead of
    // 14,185 (logs: "VRAM held now 512 of 1811 MiB") and the pool's Map took 0.0 ms instead of ~30. A pool the OS keeps
    // in system memory turns the step's 1 GiB of GPU writes in one list into seconds (writes to system memory measured
    // 0.09 GiB/s here): a TDR that resets the user's display. Alone on the GPU it passed 4 of 4 (x4b) and 1 of 1 (main).
    typedef uint64_t (*CounterFn)(const char*);
    static CounterFn counter = (CounterFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    const uint64_t limit_mb = counter ? counter("vram_limit_mb") : ~0ull;
    if (limit_mb != ~0ull && limit_mb < 4096) {
        printf("step B: SKIPPED: the layer's VRAM limit is %llu MiB now (another process holds the video memory); the "
               "step's GPU writes would run from system memory and could hang the GPU\n", (unsigned long long)limit_mb);
        return;
    }
    char* P = (char*)XMemVirtualAlloc(nullptr, kBig, 0x20003000, 0x283, 0x2404);
    CHECK(P != nullptr);
    if (!P) {
        return;
    }
    xl_mem_info info{};
    CHECK(xl_mem_query(P, &info) && info.cls == XL_MEM_CLASS_SHARED_WC);
    const bool provided = (info.kind & XL_MEM_PROVIDED) && (info.kind & XL_MEM_BAR);
    printf("step B: a 512 MiB write-combined pool at %p: %s\n", P, provided ? "video memory (GPU upload heap, provided)" : "NOT provided (RAM)");
    CHECK(provided && !info.range_section);
    CHECK((uintptr_t)P >= (1ull << 32) && (uintptr_t)P + kBig <= (1ull << 40) && ((uintptr_t)P >> 32) == (((uintptr_t)P + kBig - 1) >> 32));
    // The title's decommit / commit / protect there are book-keeping; XMemVirtualQuery reports them.
    CHECK(VirtualFree(P + (64 << 20), 2 << 20, MEM_DECOMMIT));
    XMEM_BASIC_INFORMATION mbi{};
    CHECK(XMemVirtualQuery(GetCurrentProcess(), P + (64 << 20), &mbi) && (mbi.State & MEM_RESERVE) && !(mbi.State & MEM_COMMIT));
    CHECK(XMemVirtualAlloc(P + (64 << 20), 2 << 20, MEM_COMMIT, 0x283, 0x2404) == P + (64 << 20));
    DWORD old = 0;
    CHECK(VirtualProtect(P + (66 << 20), 65536, PAGE_READONLY, &old));
    P[(66 << 20) + 5] = 1;   // the host's view keeps the range's protection: still writable (book-keeping only)
    // CPU writes from title threads, then the GPU sees them in place (one_pool_cycle checks every word both ways).
    const double cpu1 = cpu_fill(P, 256ull << 20, 1), cpu4 = cpu_fill(P, 256ull << 20, 4);
    one_pool_cycle(g, P, kBig, 0xB0B00000);
    // GPU writes: 256 MiB per rep, 4 reps in one list.
    const double gms = gpu_fill(g, fill, P + (256ull << 20), 256ull << 20, 4, 77);
    const unsigned* w = (const unsigned*)(P + (256ull << 20));
    CHECK(w[0] == 0 && w[1] == 77 && w[4 * 1000] == 1000 && w[4 * 1000 + 2] == (1000u ^ 77u));   // GPU writes seen by the CPU
    // The same in a RAM pool (step A, pinned section) for comparison: 16 MiB.
    // Its heap is opened on the module's worker: the fill waits for it (bounded, 10 s). Before, a fixed Sleep(300): on a
    // busy PC the heap opened 844 ms later (night4fix build, 2026-12-03 07:29), the fill's root UAV found no host buffer
    // and got the 8 MiB zero buffer, its 16 MiB of writes ran past it (MMU faults) and the GPU hung (TDR, two nvlddmkm
    // 153 resets). A pool that does not open in time is not written by the GPU at all.
    const uint64_t pins0 = counter ? counter("mem_pins_opened") : 0;
    char* R = (char*)XMemVirtualAlloc(nullptr, 64 << 20, 0x20003000, 0x183, 0x22004);
    const ULONGLONG open_deadline = GetTickCount64() + 10000;
    while (R && counter && counter("mem_pins_opened") <= pins0 && GetTickCount64() < open_deadline) Sleep(1);
    const bool r_open = R && counter && counter("mem_pins_opened") > pins0;
    if (!r_open) printf("step B: the RAM pool's heap did not open within 10 s: its GPU fill is left out\n");
    CHECK(r_open);
    const double rms = r_open ? gpu_fill(g, fill, R, 16 << 20, 1, 78) : 0;
    const double rcpu = R ? cpu_fill(R, 64 << 20, 4) : 0;
    printf("step B: CPU writes into the video-memory pool %.1f GiB/s (1 thread), %.1f GiB/s (4 threads); RAM pool %.1f GiB/s (4 threads)\n",
           cpu1, cpu4, rcpu);
    printf("step B: CPU reads of the video-memory pool: plain copy %.3f GiB/s, streaming loads %.3f GiB/s (16 MiB)\n",
           cpu_read(P, 16 << 20, false), cpu_read(P, 16 << 20, true));
    printf("step B: GPU writes into the video-memory pool %.1f GiB/s (256 MiB in %.3f ms); into a RAM pool %.2f GiB/s (16 MiB in %.1f ms)\n",
           0.25 / (gms / 1e3), gms, rms > 0 ? (1.0 / 64) / (rms / 1e3) : 0.0, rms);
    CHECK(0.25 / (gms / 1e3) > 5.0);   // VRAM: hundreds of GiB/s when the GPU is ours alone (RAM: 0.1)
    // Release while bound: a list writing the pool is submitted and the pool released at once; the module drains the
    // queues before the heap goes (I3); the device must stay well.
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(fill);
    g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)P);
    UINT args[2] = {(UINT)((256ull << 20) / 16), 5};
    g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
    g.list->Dispatch(4096, 64, 1);
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    CHECK(VirtualFree(P, 0, MEM_RELEASE));   // while the dispatch may still run
    g.queue->Signal(g.fence, ++g.value);
    g.fence->SetEventOnCompletion(g.value, g.event);
    WaitForSingleObject(g.event, 20000);
    CHECK(g.fence->GetCompletedValue() >= g.value);
    CHECK(!xl_mem_query(P, &info));
    if (R) {
        CHECK(VirtualFree(R, 0, MEM_RELEASE));
    }
}

typedef void (*SettleFn)();

// Fable audit S2 (2026-12-03): the page-home opener takes a home a title thread waits for before older ones. Home A
// (512 MiB, the larger) is queued first and B (32 MiB) after it; a title thread places a buffer on B and waits. While
// XL_PAGED_TEST_HOLD=1 the opener takes no home, so both are queued and the waiter counted before it chooses. B must
// open first; the wait is in B's per-home statistics, without a timeout; ledgers back at their baseline.
// Control: XL_PAGED_DEMAND=0 (oldest first): A opens first and this fails (exit 1).
static int home_priority_test(Gpu& g) {
    using Counter = uint64_t (*)(const char*);
    auto counter = (Counter)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    if (!counter || counter("paged_waiters") == ~0ull) return 2;
    const size_t M = 1 << 20;
    Rows baseline;
    baseline.take();
    SetEnvironmentVariableW(L"XL_PAGED_TEST_HOLD", L"1");
    {
        std::vector<ULONG_PTR> A = pages_take(8192), B = pages_take(512);
        CHECK(A.size() == 8192 && B.size() == 512);
        char* RA = (char*)XMemVirtualAlloc(nullptr, 600 * M, 0x20402000, 0x23, 0x2004);
        char* RB = (char*)XMemVirtualAlloc(nullptr, 600 * M, 0x20402000, 0x23, 0x2004);
        CHECK(RA && RB && XMemMapPhysicalPages(RA, 1, A.data()) == RA && XMemMapPhysicalPages(RB, B.size(), B.data()) == RB);
        xl_mem_info ia{}, ib{};
        CHECK(xl_mem_query(RA, &ia) && xl_mem_query(RB, &ib) && ia.home && ib.home && ia.home != ib.home);
        const std::string seq_a = "paged_open_seq:" + std::to_string(ia.home), seq_b = "paged_open_seq:" + std::to_string(ib.home);
        CHECK(counter(seq_a.c_str()) == 0 && counter(seq_b.c_str()) == 0);   // both queued, neither opened (held)
        ID3D12Resource* placed = nullptr;
        HRESULT hr = E_FAIL;
        double waited_ms = 0;
        std::thread title([&] {
            const auto d = buffer(16 * M, D3D12_RESOURCE_FLAG_NONE);
            const double t0 = now_ms();
            hr = g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(RB + M), &d, D3D12_RESOURCE_STATE_COMMON,
                                                 nullptr, IID_GRAPHICS_PPV_ARGS(&placed));
            waited_ms = now_ms() - t0;
        });
        const ULONGLONG queue_deadline = GetTickCount64() + 5000;
        while (counter("paged_waiters") < 1 && GetTickCount64() < queue_deadline) Sleep(1);
        const bool queued = counter("paged_waiters") >= 1;
        SetEnvironmentVariableW(L"XL_PAGED_TEST_HOLD", nullptr);
        title.join();
        const ULONGLONG open_deadline = GetTickCount64() + 10000;
        while ((counter(seq_a.c_str()) == 0 || counter(seq_b.c_str()) == 0) && GetTickCount64() < open_deadline) Sleep(1);
        const uint64_t a = counter(seq_a.c_str()), b = counter(seq_b.c_str());
        const std::string waits_b = "paged_home_waits:" + std::to_string(ib.home);
        const std::string timeouts_b = "paged_home_timeouts:" + std::to_string(ib.home);
        printf("home priority: waiter counted %d; open order A (512 MiB, queued first) %llu, B (32 MiB, waited for) %llu; "
               "the title thread waited %.1f ms; B: %llu waits, %llu timed out; longest wait %llu us\n",
               queued, a, b, waited_ms, counter(waits_b.c_str()), counter(timeouts_b.c_str()),
               counter("paged_longest_wait_us"));
        CHECK(queued && SUCCEEDED(hr) && placed);
        CHECK(a && b && b < a);
        CHECK(counter(waits_b.c_str()) == 1 && counter(timeouts_b.c_str()) == 0 && counter("paged_waiters") == 0);
        if (placed) placed->Release();
        CHECK(RA && VirtualFree(RA, 0, MEM_RELEASE));
        CHECK(RB && VirtualFree(RB, 0, MEM_RELEASE));
        CHECK(XMemFreePhysicalPages(A.size(), A.data()) && XMemFreePhysicalPages(B.size(), B.data()));
    }
    present(g, 3);
    XsMemSettle();
    CHECK(zombies_gone());
    Rows after;
    after.take();
    const int ledger = compare(baseline, after, "home priority teardown");
    const size_t audit = XsMemAudit();
    printf("home priority: ledger differences %d, audit mismatches %zu\n", ledger, audit);
    CHECK(ledger == 0 && audit == 0);
    return g_failed ? 1 : 0;
}

// Audit P1 (2026-12-03): a home a bind wanted while it was queued opens after homes with waiting title threads and
// before older ones. Homes A (512 MiB, queued first), W (32 MiB) and V (32 MiB) queue while XL_PAGED_TEST_HOLD=1; a
// root SRV bind at W's address finds W queued (it is remembered: paged_home_wanted), a title thread waits for V. Order
// must be V, W, A. Controls: XL_PAGED_DEMAND=0 (oldest first: A first) and XL_PAGED_WANT=0 (wants forgotten: A before W)
// fail (exit 1).
static int home_want_test(Gpu& g) {
    using Counter = uint64_t (*)(const char*);
    auto counter = (Counter)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    if (!counter || counter("paged_waiters") == ~0ull) return 2;
    const size_t M = 1 << 20;
    Rows baseline;
    baseline.take();
    SetEnvironmentVariableW(L"XL_PAGED_TEST_HOLD", L"1");
    {
        std::vector<ULONG_PTR> A = pages_take(8192), W = pages_take(512), V = pages_take(512);
        CHECK(A.size() == 8192 && W.size() == 512 && V.size() == 512);
        char* RA = (char*)XMemVirtualAlloc(nullptr, 600 * M, 0x20402000, 0x23, 0x2004);
        char* RW = (char*)XMemVirtualAlloc(nullptr, 600 * M, 0x20402000, 0x23, 0x2004);
        char* RV = (char*)XMemVirtualAlloc(nullptr, 600 * M, 0x20402000, 0x23, 0x2004);
        CHECK(RA && RW && RV && XMemMapPhysicalPages(RA, 1, A.data()) == RA &&
              XMemMapPhysicalPages(RW, W.size(), W.data()) == RW && XMemMapPhysicalPages(RV, V.size(), V.data()) == RV);
        xl_mem_info ia{}, iw{}, iv{};
        CHECK(xl_mem_query(RA, &ia) && xl_mem_query(RW, &iw) && xl_mem_query(RV, &iv) && ia.home && iw.home && iv.home &&
              ia.home != iw.home && iw.home != iv.home && ia.home != iv.home);
        auto name = [](const char* what, uint32_t id) { return std::string(what) + std::to_string(id); };
        CHECK(counter(name("paged_open_seq:", ia.home).c_str()) == 0 && counter(name("paged_open_seq:", iw.home).c_str()) == 0 &&
              counter(name("paged_open_seq:", iv.home).c_str()) == 0);   // all queued, none opened (held)
        // the bind: a root SRV at W's address, recorded (not executed)
        g.queue->Signal(g.fence, ++g.value);   // (the allocator is idle before its reset)
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 20000);
        CHECK_HR(g.allocator->Reset());
        CHECK_HR(g.list->Reset(g.allocator, nullptr));
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetComputeRootShaderResourceView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(RW + M));
        g.list->Close();
        const uint64_t wanted = counter(name("paged_home_wanted:", iw.home).c_str());
        ID3D12Resource* placed = nullptr;
        HRESULT hr = E_FAIL;
        std::thread title([&] {
            const auto d = buffer(16 * M, D3D12_RESOURCE_FLAG_NONE);
            hr = g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(RV + M), &d, D3D12_RESOURCE_STATE_COMMON,
                                                 nullptr, IID_GRAPHICS_PPV_ARGS(&placed));
        });
        const ULONGLONG queue_deadline = GetTickCount64() + 5000;
        while (counter("paged_waiters") < 1 && GetTickCount64() < queue_deadline) Sleep(1);
        const bool queued = counter("paged_waiters") >= 1;
        SetEnvironmentVariableW(L"XL_PAGED_TEST_HOLD", nullptr);
        title.join();
        const std::string sa = name("paged_open_seq:", ia.home), sw = name("paged_open_seq:", iw.home),
                          sv = name("paged_open_seq:", iv.home);
        const ULONGLONG open_deadline = GetTickCount64() + 10000;
        while ((!counter(sa.c_str()) || !counter(sw.c_str()) || !counter(sv.c_str())) && GetTickCount64() < open_deadline)
            Sleep(1);
        const uint64_t a = counter(sa.c_str()), w = counter(sw.c_str()), v = counter(sv.c_str());
        printf("home want: W wanted %llu, waiter counted %d; open order A (512 MiB, queued first) %llu, W (wanted by a "
               "bind) %llu, V (waited for) %llu\n", wanted, queued, a, w, v);
        CHECK(queued && SUCCEEDED(hr) && placed);
        CHECK(a && w && v && v < a && v < w);   // (also with XL_PAGED_WANT=0: the waiter first)
        CHECK(wanted == 1 && w < a);           // the want: W before the older A
        if (placed) placed->Release();
        CHECK(VirtualFree(RA, 0, MEM_RELEASE) && VirtualFree(RW, 0, MEM_RELEASE) && VirtualFree(RV, 0, MEM_RELEASE));
        CHECK(XMemFreePhysicalPages(A.size(), A.data()) && XMemFreePhysicalPages(W.size(), W.data()) &&
              XMemFreePhysicalPages(V.size(), V.data()));
    }
    present(g, 3);
    XsMemSettle();
    CHECK(zombies_gone());
    Rows after;
    after.take();
    const int ledger = compare(baseline, after, "home want teardown");
    const size_t audit = XsMemAudit();
    printf("home want: ledger differences %d, audit mismatches %zu\n", ledger, audit);
    CHECK(ledger == 0 && audit == 0);
    return g_failed ? 1 : 0;
}

// Audit P2 (2026-12-03): a title thread waits for queued home X (XL_PAGED_TEST_HOLD=1); X goes (its range released, its
// pages freed) and its id comes back as another home Y, queued too. The waiter must end at once (Y is not what it
// waited for: paged_wait_home_went), not wait for Y until its 3 s timeout. Control: XL_PAGED_TEST_ANY_GENERATION=1 (the
// check before P2: known and queued is enough) times out (exit 1).
static int home_reuse_test(Gpu& g) {
    using Counter = uint64_t (*)(const char*);
    auto counter = (Counter)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    if (!counter || counter("paged_wait_home_went") == ~0ull) return 2;
    const size_t M = 1 << 20;
    Rows baseline;
    baseline.take();
    SetEnvironmentVariableW(L"XL_PAGED_TEST_HOLD", L"1");
    {
        std::vector<ULONG_PTR> X = pages_take(512);
        char* RX = (char*)XMemVirtualAlloc(nullptr, 600 * M, 0x20402000, 0x23, 0x2004);
        CHECK(X.size() == 512 && RX && XMemMapPhysicalPages(RX, X.size(), X.data()) == RX);
        xl_mem_info ix{};
        CHECK(xl_mem_query(RX, &ix) && ix.home);
        const uint64_t went0 = counter("paged_wait_home_went"), timeouts0 = counter("paged_wait_timeouts");
        ID3D12Resource* placed = nullptr;
        double waited_ms = 0;
        std::atomic<bool> done{false};
        std::thread title([&] {
            const auto d = buffer(16 * M, D3D12_RESOURCE_FLAG_NONE);
            const double t0 = now_ms();
            g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(RX + M), &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                            IID_GRAPHICS_PPV_ARGS(&placed));
            waited_ms = now_ms() - t0;
            done = true;
        });
        const ULONGLONG queue_deadline = GetTickCount64() + 5000;
        while (counter("paged_waiters") < 1 && GetTickCount64() < queue_deadline) Sleep(1);
        const bool queued = counter("paged_waiters") >= 1;
        // X goes; its id comes back as Y (the lowest free id: the next group)
        CHECK(VirtualFree(RX, 0, MEM_RELEASE));
        CHECK(XMemFreePhysicalPages(X.size(), X.data()));
        const double gone_at = now_ms();
        std::vector<ULONG_PTR> Y;
        char* RY = nullptr;
        xl_mem_info iy{};
        for (int tries = 0; tries < 4 && !(iy.home == ix.home); ++tries) {
            if (RY) VirtualFree(RY, 0, MEM_RELEASE);
            if (!Y.empty()) XMemFreePhysicalPages(Y.size(), Y.data());
            Y = pages_take(512);
            RY = (char*)XMemVirtualAlloc(nullptr, 600 * M, 0x20402000, 0x23, 0x2004);
            iy = {};
            CHECK(RY && XMemMapPhysicalPages(RY, Y.size(), Y.data()) == RY && xl_mem_query(RY, &iy));
        }
        const double reused_at = now_ms() - gone_at;
        const ULONGLONG end_deadline = GetTickCount64() + 5000;
        while (!done && GetTickCount64() < end_deadline) Sleep(1);
        SetEnvironmentVariableW(L"XL_PAGED_TEST_HOLD", nullptr);
        title.join();
        const uint64_t went = counter("paged_wait_home_went") - went0, timeouts = counter("paged_wait_timeouts") - timeouts0;
        printf("home reuse: waiter counted %d; home %u went and came back as another home %s %.1f ms later; the waiter "
               "waited %.1f ms in all; waits ended because the home went %llu, timed out %llu\n", queued, ix.home,
               iy.home == ix.home ? "(id reused)" : "(NOT reused)", reused_at, waited_ms, went, timeouts);
        CHECK(queued && iy.home == ix.home);
        CHECK(went == 1 && timeouts == 0 && waited_ms < 2500);
        if (placed) placed->Release();
        CHECK(RY && VirtualFree(RY, 0, MEM_RELEASE));
        CHECK(XMemFreePhysicalPages(Y.size(), Y.data()));
    }
    present(g, 3);
    XsMemSettle();
    CHECK(zombies_gone());
    Rows after;
    after.take();
    const int ledger = compare(baseline, after, "home reuse teardown");
    const size_t audit = XsMemAudit();
    printf("home reuse: ledger differences %d, audit mismatches %zu\n", ledger, audit);
    CHECK(ledger == 0 && audit == 0);
    return g_failed ? 1 : 0;
}

// The title's own shape (Fable audit S3, 2026-12-03): its 24 MiB d16 target is pages 8,127-8,510 of one 11,360-page
// batch, 65 pages before page 8,192 (512 MiB into the group, so its host typed R32 UAV, whose first element counts from
// the group's host buffer, crosses element 2^27) and 319 after; a nested placement of 3,686,400 bytes aliases its pages
// 35 to 91. The fixture maps the same pages, places the target and the nested buffer at two title addresses, checks a
// fenced GPU copy of the CPU's words (target) and the d16 stores read back by the CPU through both addresses and by a
// GPU copy of the nested buffer, canaries on both sides, and the ledgers back at their baseline.
static int physgroup_test(Gpu& g, char* scratch, const char* mutation) {
    const bool pfn = !strcmp(mutation, "pfn"), extent = !strcmp(mutation, "extent"), value = !strcmp(mutation, "value");
    if (!pfn && !extent && !value && strcmp(mutation, "none")) return 2;
    using Counter = uint64_t (*)(const char*);
    auto counter = (Counter)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    if (!counter) return 2;
    constexpr size_t page = 65536, words_per_page = page / sizeof(uint32_t), split = 8192;
    constexpr size_t left = 65, right = 319, pages = left + right, words = pages * words_per_page;
    constexpr size_t first = split - left, alias_first = 35, alias_pages = 57;
    constexpr size_t nested_bytes = 3686400, nested_words = nested_bytes / sizeof(uint32_t);
    constexpr size_t tail = (pages - 1) * words_per_page, tail_elements = 37, boundary = left * words_per_page - 32;
    constexpr size_t logical_words = tail + tail_elements, logical_bytes = logical_words * sizeof(uint32_t);
    constexpr uint32_t copy_canary = 0x5B5B5B5Bu;
    auto release = [](auto* object) { if (object) object->Release(); };
    auto free_range = [](void* address) { if (address) CHECK(VirtualFree(address, 0, MEM_RELEASE)); };
    Rows baseline;
    baseline.take();
    {
        // The extra pages on both sides stay mapped as canaries.
        const size_t allocation_pages = pfn || extent || value ? split + right + 1 : 11360;  // 710 MiB title batch
        const double allocation_start = now_ms();
        auto backing = pages_take(allocation_pages);
        auto free_pages = [&](const ULONG_PTR*) { CHECK(XMemFreePhysicalPages(backing.size(), backing.data())); };
        std::unique_ptr<const ULONG_PTR, decltype(free_pages)> own_pages(backing.data(), free_pages);
        const size_t group_bytes = ((backing.size() + 31) & ~size_t(31)) * page;
        const int64_t start_pins = row_of("paged.homes_as_heaps", true);
        int64_t baseline_pins = 0;
        for (size_t i = 0; i < baseline.nxs && i < ARRAYSIZE(baseline.xs); ++i)
            if (!strcmp(baseline.xs[i].name, "paged.homes_as_heaps")) baseline_pins = baseline.xs[i].bytes_now;
        const ULONGLONG pin_deadline = GetTickCount64() + 10000;
        while (row_of("paged.homes_as_heaps", true) - baseline_pins < (int64_t)group_bytes &&
               GetTickCount64() < pin_deadline) Sleep(1);
        const auto before_map = row_of("paged.homes_as_heaps", true) - baseline_pins;
        printf("physgroup %s: eager pin before any mappings %lld bytes in %.1f ms (at allocation return %lld bytes)\n",
               mutation, before_map, now_ms() - allocation_start, start_pins - baseline_pins);
        CHECK(before_map == (int64_t)group_bytes);
        CHECK(backing.size() == allocation_pages);
        if (backing.size() != allocation_pages) return 2;

        std::vector<ULONG_PTR> order(backing.begin() + first - 1, backing.begin() + split + right + 1);
        if (pfn) order[left + 1] = backing[first - 2];
        constexpr size_t reservation = 600ull << 20;   // PAGED_MIRRORED: no adoption into a range home
        std::unique_ptr<char, decltype(free_range)> range(
            (char*)XMemVirtualAlloc(nullptr, reservation, 0x20402000, 0x23, 0x2004), free_range);
        std::unique_ptr<char, decltype(free_range)> alias(
            (char*)XMemVirtualAlloc(nullptr, reservation, 0x20402000, 0x23, 0x2004), free_range);
        if (!range || !alias || XMemMapPhysicalPages(range.get(), order.size(), order.data()) != range.get() ||
            XMemMapPhysicalPages(alias.get(), alias_pages, order.data() + 1 + alias_first) != alias.get()) return 2;
        auto* data = reinterpret_cast<uint32_t*>(range.get() + page);
        auto* nested = reinterpret_cast<const uint32_t*>(alias.get());
        xl_mem_info lo{}, hi{};
        CHECK(xl_mem_query(data + left * words_per_page - 1, &lo) &&
              xl_mem_query(data + left * words_per_page, &hi));
        const bool joins = lo.home != 0 && lo.home == hi.home && hi.home_offset == lo.home_offset + sizeof(uint32_t);
        printf("physgroup %s: former split homes %u/%u, byte offsets %#llx/%#llx, contiguous %d\n",
               mutation, lo.home, hi.home, lo.home_offset, hi.home_offset, joins);
        CHECK(joins == !pfn);
        // The boundary is 512 MiB into the home: element 2^27 of an R32 view over the home's host buffer.
        printf("physgroup %s: page %zu of the target at home offset %#llx (R32 element %#llx)\n", mutation, left,
               hi.home_offset, hi.home_offset / 4);
        CHECK(pfn || hi.home_offset == (uint64_t)split * page);
        auto pattern = [](size_t i) { return 0x61000000u | uint32_t(i); };
        for (size_t i = 0; i < words + 2 * words_per_page; ++i)
            reinterpret_cast<uint32_t*>(range.get())[i] = pattern(i);

        const auto placed_desc = buffer(logical_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ID3D12Resource* target = nullptr;
        CHECK_HR(g.device->CreatePlacedResourceX((uintptr_t)data, &placed_desc, D3D12_RESOURCE_STATE_COMMON,
                                                nullptr, IID_GRAPHICS_PPV_ARGS(&target)));
        std::unique_ptr<ID3D12Resource, decltype(release)> own_target(target, release);
        D3D12_HEAP_PROPERTIES props{};
        props.Type = D3D12_HEAP_TYPE_READBACK;
        const auto read_desc = buffer(logical_bytes, D3D12_RESOURCE_FLAG_NONE);
        ID3D12Resource* readback = nullptr;
        CHECK_HR(g.device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &read_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                    nullptr, IID_GRAPHICS_PPV_ARGS(&readback)));
        std::unique_ptr<ID3D12Resource, decltype(release)> own_readback(readback, release);
        const D3D12_RANGE empty{}, read{0, logical_bytes};
        void* mapped = nullptr;
        CHECK_HR(readback->Map(0, &empty, &mapped));
        memset(mapped, 0x5B, logical_bytes);
        readback->Unmap(0, &read);
        CHECK_HR(g.list->Reset(g.allocator, nullptr));
        g.list->CopyBufferRegion(readback, 0, target, 0, logical_bytes);
        run_list(g);
        if (g_failed) return 1;
        CHECK_HR(g.allocator->Reset());
        CHECK_HR(readback->Map(0, &read, &mapped));
        size_t wrong_read = 0, dirty_readback = 0;
        for (size_t i = 0; i < logical_words; ++i) {
            const auto word = static_cast<const uint32_t*>(mapped)[i];
            wrong_read += word != pattern(words_per_page + i);
            dirty_readback += word != copy_canary;
        }
        readback->Unmap(0, &empty);
        printf("physgroup %s: fenced CPU-to-GPU copy %zu differences / %zu words, readback writes %zu\n",
               mutation, wrong_read, logical_words, dirty_readback);
        CHECK(wrong_read == (pfn ? logical_words : 0) && dirty_readback == (pfn ? 0 : logical_words));

        D3D12_DESCRIPTOR_RANGE1 ranges[] = {
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 1}};
        D3D12_ROOT_PARAMETER1 param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable = {2, ranges};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC signature{};
        signature.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        signature.Desc_1_1.NumParameters = 1;
        signature.Desc_1_1.pParameters = &param;
        ID3DBlob* blob = nullptr;
        CHECK_HR(D3D12SerializeVersionedRootSignature(&signature, &blob, nullptr));
        std::unique_ptr<ID3DBlob, decltype(release)> own_blob(blob, release);
        ID3D12RootSignature* root = nullptr;
        CHECK_HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                               IID_GRAPHICS_PPV_ARGS(&root)));
        std::unique_ptr<ID3D12RootSignature, decltype(release)> own_root(root, release);
        auto pipeline = [&](D3D12_SHADER_BYTECODE code, ID3D12PipelineState** out) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = root;
            d.CS = code;
            return g.device->CreateComputePipelineState(&d, IID_GRAPHICS_PPV_ARGS(out));
        };
        const auto real = counter("real_pipelines");
        ID3D12PipelineState* nominal = nullptr;
        CHECK_HR(pipeline({xstest_d16_console, sizeof xstest_d16_console}, &nominal));
        std::unique_ptr<ID3D12PipelineState, decltype(release)> own_nominal(nominal, release);
        ID3D12PipelineState* mutant = nullptr;
        if (value) CHECK_HR(pipeline({xstest_d16_half_mutation, sizeof xstest_d16_half_mutation}, &mutant));
        std::unique_ptr<ID3D12PipelineState, decltype(release)> own_mutant(mutant, release);
        const ULONGLONG pipeline_deadline = GetTickCount64() + 20000;
        const auto needed = real + 1 + value;
        while (counter("real_pipelines") < needed && GetTickCount64() < pipeline_deadline) Sleep(1);
        if (counter("real_pipelines") != needed) return 2;

        auto* input = reinterpret_cast<uint32_t*>(scratch);
        for (UINT i = 0; i < 64; ++i) input[i] = ((0x9800u + i) << 16) | (0x3100u + i);
        const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto entry = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{g.heap->GetCPUDescriptorHandleForHeapStart().ptr + i * stride}; };
        const auto src_desc = buffer(64 * sizeof(uint32_t), D3D12_RESOURCE_FLAG_NONE);
        D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.NumElements = 64;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        srv.ResourceLocation = (uintptr_t)input;
        auto dispatch = [&](UINT slot, size_t start, UINT n, ID3D12PipelineState* shader) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R32_UINT;
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer.FirstElement = start;
            uav.Buffer.NumElements = n;
            g.device->CreateUnorderedAccessView(target, nullptr, &uav, entry(slot));
            g.device->CreatePlacedRawShaderResourceViewX(&src_desc, &srv, entry(slot + 1));
            CHECK_HR(g.list->Reset(g.allocator, nullptr));
            g.list->SetDescriptorHeaps(1, &g.heap);
            g.list->SetComputeRootSignature(root);
            g.list->SetPipelineState(shader);
            g.list->SetComputeRootDescriptorTable(0, {g.heap->GetGPUDescriptorHandleForHeapStart().ptr + slot * stride});
            g.list->Dispatch(1, 1, 1);
            run_list(g);
            if (g_failed) return 1;
            CHECK_HR(g.allocator->Reset());
            return 0;
        };
        const auto proven = counter("d16_proven"), refused = counter("d16_view_refused");
        if (dispatch(0, boundary, 64, nominal) ||
            dispatch(2, tail, UINT(tail_elements - extent), value ? mutant : nominal)) return 1;
        CHECK(counter("d16_proven") == proven + (pfn ? 0 : 2) && counter("d16_view_refused") == refused + (pfn ? 2 : 0));
        size_t wrong_writes = 0, wrong_alias = 0, wrong_canaries = 0;
        for (size_t i = 0; i < words + 2 * words_per_page; ++i) {
            auto expected = pattern(i);
            if (i >= words_per_page + boundary && i < words_per_page + boundary + 64)
                expected = input[i - words_per_page - boundary] & 0xffff;
            if (i >= words_per_page + tail && i < words_per_page + logical_words)
                expected = input[i - words_per_page - tail] & 0xffff;
            const auto actual = reinterpret_cast<const uint32_t*>(range.get())[i];
            wrong_writes += actual != expected;
            if (i >= words_per_page * (alias_first + 1) && i < words_per_page * (alias_first + 1 + alias_pages))
                wrong_alias += nested[i - words_per_page * (alias_first + 1)] != actual;
            if (i < words_per_page || i >= words_per_page + logical_words) wrong_canaries += actual != pattern(i);
        }
        const size_t expected_wrong = pfn ? 64 + tail_elements : extent ? 1 : value ? tail_elements : 0;
        printf("physgroup %s: d16 proven %llu, refused %llu, nominal write differences %zu, alias differences %zu, "
               "canary differences %zu\n", mutation, counter("d16_proven") - proven, counter("d16_view_refused") - refused,
               wrong_writes, wrong_alias, wrong_canaries);
        CHECK(wrong_writes == expected_wrong && !wrong_alias && !wrong_canaries);

        // GPU -> GPU -> CPU through the second address: the nested placement over the alias (its d16 words included).
        const auto nested_desc = buffer(nested_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ID3D12Resource* nested_buffer = nullptr;
        CHECK_HR(g.device->CreatePlacedResourceX((uintptr_t)alias.get(), &nested_desc, D3D12_RESOURCE_STATE_COMMON,
                                                nullptr, IID_GRAPHICS_PPV_ARGS(&nested_buffer)));
        std::unique_ptr<ID3D12Resource, decltype(release)> own_nested(nested_buffer, release);
        CHECK_HR(readback->Map(0, &empty, &mapped));
        memset(mapped, 0x5B, nested_bytes);
        readback->Unmap(0, &read);
        CHECK_HR(g.list->Reset(g.allocator, nullptr));
        g.list->CopyBufferRegion(readback, 0, nested_buffer, 0, nested_bytes);
        run_list(g);
        if (g_failed) return 1;
        CHECK_HR(g.allocator->Reset());
        CHECK_HR(readback->Map(0, &read, &mapped));
        size_t wrong_nested = 0, nested_canaries = 0;
        for (size_t i = 0; i < nested_words; ++i) {
            const auto word = static_cast<const uint32_t*>(mapped)[i];
            wrong_nested += word != reinterpret_cast<const uint32_t*>(range.get())[words_per_page * (alias_first + 1) + i];
            nested_canaries += word == copy_canary;
        }
        readback->Unmap(0, &empty);
        printf("physgroup %s: nested placement (%zu bytes over the alias) GPU copy %zu differences, %zu canaries left\n",
               mutation, nested_bytes, wrong_nested, nested_canaries);
        CHECK(pfn ? nested_canaries == nested_words : !wrong_nested && !nested_canaries);
        CHECK_HR(g.list->Reset(g.allocator, nullptr));
        CHECK_HR(g.list->Close());
    }
    present(g, 3);
    XsMemSettle();
    CHECK(zombies_gone());
    Rows after;
    after.take();
    const int ledger = compare(baseline, after, "physgroup teardown");
    const size_t audit = XsMemAudit();
    printf("physgroup %s: ledger differences %d, audit mismatches %zu\n", mutation, ledger, audit);
    CHECK(ledger == 0 && audit == 0);
    return g_failed ? 1 : pfn || extent || value ? 3 : 0;
}

static int64_t row_objects(const char* name) {
    xl_ledger_row rows[64];
    const size_t n = XsMemLedger(rows, 64);
    for (size_t i = 0; i < n && i < 64; i++) {
        if (!strcmp(rows[i].name, name)) {
            return rows[i].objects_now;
        }
    }
    return -1;
}

static D3D12_RESOURCE_DESC target_desc(UINT w, UINT h, DXGI_FORMAT f) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    return d;
}

// --gated-release (2026-12-02; the hazard XCL fixed for its own design in f5a57437, test idea from there, no code taken):
// nothing is released after a drain of the title's queues that timed out. The title's queue waits at a gate (a fence
// only the CPU signals, opened by the harness after ~9 s); behind the gate a list clears a target over the tile arena,
// reads a page home and a pinned pool and writes a write-combined pool in video memory (by root view and tables). While
// the gate is closed the title ends the target, releases the BAR pool and the pinned pool and frees the pages of the
// home (each drain of the module times out after 2 s). Asserted: while the gate is closed no target, pool or home is
// released and no tile goes back; once the gate is open and the queue has passed, exactly one of each goes (behind a
// point), the dispatch read the home's bytes, the device is well, the host debug layer (on) reported no
// OBJECT_DELETED_WHILE_STILL_IN_USE (#921), xmem's zombie views (refused unmaps while our heaps lived) end, audit 0.
// Control XL_DRAIN_TIMEOUT_FREE=1 (the code before): releases inside the closed gate, so the test FAILS; there the
// gated list names none of the released objects (a real use after the free would fault the GPU).
static int gated_release_test(Gpu& g) {
    typedef uint64_t (*CounterFn)(const char*);
    typedef uint32_t (*MessageCountFn)();
    typedef int (*MessageFn)(uint32_t, char*, uint32_t);
    HMODULE xs = GetModuleHandleW(L"d3d12_xs.dll");
    CounterFn counter = (CounterFn)GetProcAddress(xs, "XsTestCounter");
    MessageCountFn message_count = (MessageCountFn)GetProcAddress(xs, "XsTestMessageCount");
    MessageFn message = (MessageFn)GetProcAddress(xs, "XsTestMessage");
    if (!counter || !message_count || !message) {
        printf("this d3d12_xs.dll has no test exports\n");
        return 2;
    }
    char v[8] = {};
    const bool control = GetEnvironmentVariableA("XL_DRAIN_TIMEOUT_FREE", v, sizeof v) && v[0] == '1';
    printf("xmem_vram_test --gated-release%s\n", control ? " (control XL_DRAIN_TIMEOUT_FREE=1: expected to FAIL)" : "");
    const size_t M = 1 << 20;
    const UINT words = 16 * 1024;   // 64 KiB per buffer
    // The memory: a write-combined pool in video memory (XL_WC_POOL_MIN_MB=16, set by main), a pinned RAM pool, a page
    // group in a PAGED_MIRRORED range (its home opened by a use), a no-access range for a target over the arena, and a
    // pool that stays (where the dispatch writes what it read: checked after the gate).
    char* P = (char*)XMemVirtualAlloc(nullptr, 32 * M, 0x20003000, 0x283, 0x2404);
    char* Q = (char*)XMemVirtualAlloc(nullptr, 32 * M, 0x20003000, 0x183, 0x22004);
    char* out = (char*)XMemVirtualAlloc(nullptr, 4 * M, 0x20003000, 0x183, 0x22004);
    char* R = (char*)XMemVirtualAlloc(nullptr, 64 * M, 0x20402000, 0x23, 0x2004);
    char* A = (char*)XMemVirtualAlloc(nullptr, 64 * M, 0x20402000, 0x3, 0x801);
    std::vector<ULONG_PTR> pages = pages_take(16);
    xl_mem_info info{};
    CHECK(P && xl_mem_query(P, &info) && (info.kind & XL_MEM_BAR));
    CHECK(Q && out && R && A && pages.size() == 16);
    if (!P || !Q || !out || !R || !A || pages.size() != 16 || !(info.kind & XL_MEM_BAR)) {
        printf("gated release: the memory was not made as asked (BAR pool %s)\n", P && (info.kind & XL_MEM_BAR) ? "yes" : "no");
        return 1;
    }
    CHECK(XMemMapPhysicalPages(R, pages.size(), pages.data()) == R);
    for (UINT i = 0; i < words; i++) {
        ((unsigned*)R)[i] = i * 2654435761u;
        ((unsigned*)Q)[i] = i ^ 0x5A5A5A5Au;
        ((unsigned*)out)[i] = 0;
    }
    // The page home opens at its first use: a placed buffer there (a creation call waits for the home's heap).
    const uint64_t homes_opened0 = counter("paged_homes_opened");
    ID3D12Resource *use = nullptr, *tab = nullptr, *dst = nullptr;
    D3D12_RESOURCE_DESC rd = buffer(words * 4, D3D12_RESOURCE_FLAG_NONE);
    D3D12_RESOURCE_DESC wd = buffer(words * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)R, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_GRAPHICS_PPV_ARGS(&use))));
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)P, &wd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_GRAPHICS_PPV_ARGS(&tab))));
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)out, &wd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_GRAPHICS_PPV_ARGS(&dst))));
    for (int i = 0; i < 100 && counter("mem_pins_opened") < 2; i++) {   // Q and out are opened on the module's worker
        Sleep(20);
    }
    const D3D12_RESOURCE_DESC td = target_desc(256, 256, DXGI_FORMAT_R8G8B8A8_UNORM);
    ID3D12Resource* T = nullptr;
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)A, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                   IID_GRAPHICS_PPV_ARGS(&T))));
    ID3D12DescriptorHeap* rtv = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    CHECK(SUCCEEDED(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&rtv))));
    if (!use || !tab || !dst || !T || !rtv) {
        return 1;
    }
    g.device->CreateRenderTargetView(T, nullptr, rtv->GetCPUDescriptorHandleForHeapStart());
    const int64_t tiles_row0 = row_objects("targets.tiles");
    printf("gated release: page home opened %llu, pinned pools opened %llu, arena tiles %lld\n",
           (unsigned long long)(counter("paged_homes_opened") - homes_opened0), (unsigned long long)counter("mem_pins_opened"),
           (long long)tiles_row0);
    CHECK(counter("paged_homes_opened") > homes_opened0);
    // Descriptors: table 3 = a UAV of the BAR pool's buffer, table 4 = a raw SRV of the pinned pool.
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R32_TYPELESS;
    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = words;
    u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g.device->CreateUnorderedAccessView(tab, nullptr, &u, {cpu.ptr + 8 * stride});
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_TYPELESS;
    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Buffer.NumElements = words;
    sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    sv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)Q;
    D3D12_RESOURCE_DESC raw_resource = buffer(words * 4, D3D12_RESOURCE_FLAG_NONE);
    g.device->CreatePlacedRawShaderResourceViewX(&raw_resource, &sv, {cpu.ptr + 9 * stride});

    // The gate, and behind it the work that names everything that is about to go.
    ID3D12Fence* gate = nullptr;
    CHECK(SUCCEEDED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&gate))));
    if (!gate) {
        return 1;
    }
    struct Opener {
        ID3D12Fence* gate;
        HANDLE stop;
    } bound{gate, CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HANDLE opener = CreateThread(nullptr, 0, [](void* p) -> DWORD {   // a bound: the gate opens by itself after 30 s
        Opener* o = (Opener*)p;
        if (WaitForSingleObject(o->stop, 30000) == WAIT_TIMEOUT) {
            o->gate->Signal(1);
        }
        return 0;
    }, &bound, 0, nullptr);
    const uint32_t messages0 = message_count();
    const uint64_t targets0 = counter("home_targets_released"), pools0 = counter("home_pools_released"),
                   pins0 = counter("mem_pins_closed"), homes0 = counter("paged_homes_closed"),
                   timeouts0 = counter("drain_timeouts"), deferred0 = counter("point_releases_deferred");
    const int64_t zombies0 = row_of("home.zombie_views");
    g.queue->Wait(gate, 1);
    if (!control) {
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        const FLOAT red[4] = {1, 0, 0, 1};
        g.list->ClearRenderTargetView(rtv->GetCPUDescriptorHandleForHeapStart(), red, 0, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {g.heap};
        g.list->SetDescriptorHeaps(1, heaps);
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetPipelineState(g.pipeline);
        g.list->SetComputeRootShaderResourceView(0, (D3D12_GPU_VIRTUAL_ADDRESS)R);     // the page home
        g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)out);  // stays
        UINT args[2] = {words, 0x13579BDFu};
        g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
        g.list->SetComputeRootDescriptorTable(3, {gpu.ptr + 8 * stride});           // the BAR pool (written)
        g.list->SetComputeRootDescriptorTable(4, {gpu.ptr + 9 * stride});           // the pinned pool (read)
        g.list->Dispatch(words / 64, 1, 1);
        g.list->Close();
        ID3D12CommandList* lists[1] = {g.list};
        g.queue->ExecuteCommandLists(1, lists);
    }
    g.queue->Signal(g.fence, ++g.value);
    // While the gate is closed: the title ends all of it.
    const ULONGLONG t0 = GetTickCount64();
    use->Release();
    tab->Release();
    T->Release();
    CHECK(VirtualFree(P, 0, MEM_RELEASE));                              // the BAR pool: a drain (times out)
    CHECK(VirtualFree(Q, 0, MEM_RELEASE));                              // the pinned pool: a drain (times out)
    CHECK(XMemMapPhysicalPages(R, pages.size(), nullptr) == R);
    CHECK(XMemFreePhysicalPages(pages.size(), pages.data()));          // the group's last page: the home goes (a drain)
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    Sleep(1100);
    present(g, 1);   // the target ended over a second ago, no frame retired: a drain of the arena (times out)
    const bool closed = g.fence->GetCompletedValue() < g.value;
    const uint64_t targets1 = counter("home_targets_released") - targets0, pools1 = counter("home_pools_released") - pools0,
                   pins1 = counter("mem_pins_closed") - pins0, homes1 = counter("paged_homes_closed") - homes0;
    const int64_t tiles_row1 = row_objects("targets.tiles");
    printf("gated release: %.1f s with the gate closed (still closed: %s), drains timed out %llu, releases behind a point %llu "
           "(waiting %llu), zombie views %lld -> %lld\n", (GetTickCount64() - t0) / 1e3, closed ? "yes" : "NO",
           (unsigned long long)(counter("drain_timeouts") - timeouts0),
           (unsigned long long)(counter("point_releases_deferred") - deferred0),
           (unsigned long long)counter("point_releases_waiting"), (long long)zombies0, (long long)row_of("home.zombie_views"));
    printf("  released while closed: targets %llu, BAR pools %llu, pinned pools %llu, page homes %llu; arena tiles %lld -> %lld\n",
           (unsigned long long)targets1, (unsigned long long)pools1, (unsigned long long)pins1, (unsigned long long)homes1,
           (long long)tiles_row0, (long long)tiles_row1);
    CHECK(closed);
    CHECK(counter("drain_timeouts") - timeouts0 >= 4);
    CHECK(targets1 == 0 && pools1 == 0 && pins1 == 0 && homes1 == 0);
    CHECK(tiles_row1 == tiles_row0);
    CHECK(counter("point_releases_deferred") - deferred0 == 3);
    // The audits count what is deferred (drainfix audit N2): no mismatch while the releases wait.
    const size_t audit_closed = XsMemAudit();
    printf("gated release: audit while the releases wait %zu\n", audit_closed);
    CHECK(audit_closed == 0);
    // The gate opens: the queue goes on, the points complete, everything goes once.
    gate->Signal(1);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    CHECK(g.fence->GetCompletedValue() >= g.value);
    for (int i = 0; i < 50; i++) {
        present(g, 1);   // frame points: the releases behind points run, the arena's ended targets go
        if (counter("home_targets_released") - targets0 >= 1 && counter("point_releases_waiting") == 0) {
            break;
        }
        Sleep(100);
    }
    const uint64_t targets2 = counter("home_targets_released") - targets0, pools2 = counter("home_pools_released") - pools0,
                   pins2 = counter("mem_pins_closed") - pins0, homes2 = counter("paged_homes_closed") - homes0;
    const bool zombies_end = zombies_gone();
    printf("gated release: after the gate: released targets %llu, BAR pools %llu, pinned pools %llu, page homes %llu; waiting "
           "%llu; arena tiles %lld; zombie views gone: %s\n", (unsigned long long)targets2, (unsigned long long)pools2,
           (unsigned long long)pins2, (unsigned long long)homes2, (unsigned long long)counter("point_releases_waiting"),
           (long long)row_objects("targets.tiles"), zombies_end ? "yes" : "NO");
    CHECK(targets2 == 1 && pools2 == 1 && pins2 == 1 && homes2 == 1);
    CHECK(counter("point_releases_waiting") == 0);
    CHECK(row_objects("targets.tiles") < tiles_row0);
    CHECK(zombies_end);
    if (!control) {
        int wrong = 0;
        for (UINT i = 0; i < words; i++) {
            wrong += ((const unsigned*)out)[i] != ((i * 2654435761u) ^ 0x13579BDFu);
        }
        printf("gated release: the dispatch behind the gate read the page home: %d of %u words wrong\n", wrong, words);
        CHECK(wrong == 0);
    }
    const HRESULT removed = g.device->GetDeviceRemovedReason();
    uint32_t deleted_in_use = 0, total = message_count() - messages0;
    for (uint32_t i = messages0; i < message_count(); i++) {
        char text[200];
        const int id = message(i, text, sizeof text);
        deleted_in_use += id == 921;
        if (i < messages0 + 12) {
            printf("  debug layer #%d: %.150s\n", id, text);
        }
    }
    printf("gated release: device %s (%#lx); debug layer messages %u, OBJECT_DELETED_WHILE_STILL_IN_USE %u\n",
           removed == S_OK ? "well" : "REMOVED", removed, total, deleted_in_use);
    CHECK(removed == S_OK);
    CHECK(deleted_in_use == 0);
    SetEvent(bound.stop);
    WaitForSingleObject(opener, INFINITE);
    CloseHandle(opener);
    CloseHandle(bound.stop);
    gate->Release();
    dst->Release();
    rtv->Release();
    CHECK(VirtualFree(out, 0, MEM_RELEASE));
    CHECK(VirtualFree(A, 0, MEM_RELEASE));
    XsMemSettle();
    const size_t audit = XsMemAudit();
    printf("gated release: audit %zu\n", audit);
    CHECK(audit == 0);
    printf("%s (%d failed checks)%s\n", g_failed ? "FAILED" : "passed", g_failed, control ? " (control)" : "");
    return g_failed ? 1 : 0;
}

// --map-gate (2026-12-02, XCL comparison item 2): the layer's tile-mapping queue is behind a gate (XL_TEST_MAP_GATE_MS=
// 4000, set by main: its first mappings wait for a fence a thread of the module signals after 4 s; its CPU wait gives up
// after 50 ms). A target over the arena is made (its mappings and discard queued behind the gate); a second target
// meanwhile gets memory of its own (the queue's list is still in use). The first is ended at once and frames retire:
// it is not released before the tile-mapping queue has passed its value. Then a title submission (a clear of the
// second target) must wait on the GPU for that queue: its fence stays open until the gate opens. After the gate: the
// target goes once, its tiles come back, no OBJECT_DELETED_WHILE_STILL_IN_USE, device well, audit 0.
// Control XL_MAP_QUEUE_OLD=1 (the code before: no GPU wait, map_value ignored): the title's fence completes while the
// gate is closed, so the test FAILS; there the first target is ended only after the gate (its early release would free
// a resource the gated queue still maps). Then a second target over the arena behind a second gate (drainfix audit S1):
// a second CPU timeout and a second GPU wait. Control XL_MAP_QUEUE_EVENT_WAIT=1 (the auto-reset event wait before the
// audit: the first wait's late signal ends the second at once) FAILS there.
// --texture-probe (2026-12-02, XCL comparison item 3; main sets XL_TEXTURE_PROBE=1 unless XL_TEXTURE_PROBE is given):
// (a) a raw view 64 KiB into a render target placed elsewhere is counted as overlapping and inside it, a raw view
// beside it is not; (b) a raw texture in a pinned pool is uploaded (its bytes hashed), then the GPU copies other bytes
// over it (a copy into a placed buffer: no journal entry), and after 310 presents the worker's probe counts it as
// changed without a journal entry. Control XL_TEXTURE_PROBE=0 (the switch off, as on main: nothing measured) FAILS.
static int texture_probe_test(Gpu& g) {
    typedef uint64_t (*CounterFn)(const char*);
    CounterFn counter = (CounterFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    if (!counter) {
        printf("this d3d12_xs.dll has no test exports\n");
        return 2;
    }
    char v[8] = {};
    const bool control = GetEnvironmentVariableA("XL_TEXTURE_PROBE", v, sizeof v) && v[0] != '1';
    printf("xmem_vram_test --texture-probe%s\n", control ? " (control XL_TEXTURE_PROBE=0: expected to FAIL)" : "");
    const size_t M = 1 << 20;
    char* A = (char*)XMemVirtualAlloc(nullptr, 64 * M, 0x20402000, 0x3, 0x801);
    char* Q = (char*)XMemVirtualAlloc(nullptr, 32 * M, 0x20003000, 0x183, 0x22004);
    CHECK(A && Q);
    if (!A || !Q) {
        return 1;
    }
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    // (a)
    const D3D12_RESOURCE_DESC rt = target_desc(256, 256, DXGI_FORMAT_R8G8B8A8_UNORM);
    ID3D12Resource* T = nullptr;
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)A, &rt, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                   IID_GRAPHICS_PPV_ARGS(&T))));
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = 64;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    const uint64_t views0 = counter("probe_views"), overlap0 = counter("probe_overlap"), inside0 = counter("probe_inside");
    sv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(A + 64 * 1024);   // inside the target's 256 KiB
    g.device->CreatePlacedRawShaderResourceViewX(&td, &sv, {cpu.ptr + 20 * stride});
    sv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(A + 8 * M);       // beside it
    g.device->CreatePlacedRawShaderResourceViewX(&td, &sv, {cpu.ptr + 21 * stride});
    const uint64_t views = counter("probe_views") - views0, overlap = counter("probe_overlap") - overlap0,
                   inside = counter("probe_inside") - inside0;
    printf("texture probe (a): raw views %llu, over a target placed elsewhere %llu, wholly inside %llu\n",
           (unsigned long long)views, (unsigned long long)overlap, (unsigned long long)inside);
    CHECK(views == 2 && overlap == 1 && inside == 1);
    // (b)
    for (int i = 0; i < 100 && counter("mem_pins_opened") < 1; i++) {
        Sleep(20);
    }
    char* texels = Q + 4 * M;
    for (unsigned i = 0; i < 64 * 64; i++) {
        ((unsigned*)texels)[i] = i * 2654435761u;
        ((unsigned*)(Q + M))[i] = ~(i * 40503u);
    }
    const uint64_t hashed0 = counter("probe_hashed");
    sv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)texels;
    g.device->CreatePlacedRawShaderResourceViewX(&td, &sv, {cpu.ptr + 22 * stride});
    for (int i = 0; i < 500 && counter("probe_hashed") == hashed0; i++) {
        Sleep(20);
    }
    const bool uploaded = counter("probe_hashed") > hashed0;
    Sleep(200);   // the upload's copy completes (the record turns current)
    ID3D12Resource *S = nullptr, *D = nullptr;
    const D3D12_RESOURCE_DESC bd = buffer(64 * 64 * 4, D3D12_RESOURCE_FLAG_NONE);
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(Q + M), &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_GRAPHICS_PPV_ARGS(&S))));
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)texels, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_GRAPHICS_PPV_ARGS(&D))));
    if (!S || !D) {
        return 1;
    }
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    g.list->CopyBufferRegion(D, 0, S, 0, 64 * 64 * 4);   // the GPU writes the texels: nothing tells the layer
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    CHECK(((const unsigned*)texels)[5] == ~(5u * 40503u));
    const uint64_t runs0 = counter("probe_runs"), unseen0 = counter("probe_unjournaled"), checked0 = counter("probe_checked");
    for (int i = 0; i < 310; i++) {
        present(g, 1);   // every 300 presents the worker re-hashes
    }
    for (int i = 0; i < 250 && counter("probe_runs") == runs0; i++) {
        Sleep(20);
    }
    Sleep(100);
    const uint64_t runs = counter("probe_runs") - runs0, checked = counter("probe_checked") - checked0,
                   unseen = counter("probe_unjournaled") - unseen0;
    printf("texture probe (b): upload hashed %s; probes %llu, records checked %llu, changed without a journal entry %llu "
           "(same %llu, with an entry %llu, unreadable %llu)\n", uploaded ? "yes" : "NO", (unsigned long long)runs,
           (unsigned long long)checked, (unsigned long long)unseen, (unsigned long long)counter("probe_same"),
           (unsigned long long)counter("probe_journaled"), (unsigned long long)counter("probe_unreadable"));
    CHECK(uploaded);
    CHECK(runs >= 1 && checked >= 1 && unseen >= 1);
    S->Release();
    D->Release();
    T->Release();
    CHECK(VirtualFree(Q, 0, MEM_RELEASE));
    CHECK(VirtualFree(A, 0, MEM_RELEASE));
    CHECK(g.device->GetDeviceRemovedReason() == S_OK);
    printf("%s (%d failed checks)%s\n", g_failed ? "FAILED" : "passed", g_failed, control ? " (control)" : "");
    return g_failed ? 1 : 0;
}

static int map_gate_test(Gpu& g) {
    typedef uint64_t (*CounterFn)(const char*);
    typedef uint32_t (*MessageCountFn)();
    typedef int (*MessageFn)(uint32_t, char*, uint32_t);
    HMODULE xs = GetModuleHandleW(L"d3d12_xs.dll");
    CounterFn counter = (CounterFn)GetProcAddress(xs, "XsTestCounter");
    MessageCountFn message_count = (MessageCountFn)GetProcAddress(xs, "XsTestMessageCount");
    MessageFn message = (MessageFn)GetProcAddress(xs, "XsTestMessage");
    if (!counter || !message_count || !message) {
        printf("this d3d12_xs.dll has no test exports\n");
        return 2;
    }
    char v[8] = {};
    const bool control = GetEnvironmentVariableA("XL_MAP_QUEUE_OLD", v, sizeof v) && v[0] == '1';
    const bool event_control = GetEnvironmentVariableA("XL_MAP_QUEUE_EVENT_WAIT", v, sizeof v) && v[0] == '1';
    printf("xmem_vram_test --map-gate%s\n", control         ? " (control XL_MAP_QUEUE_OLD=1: expected to FAIL)"
                                            : event_control ? " (control XL_MAP_QUEUE_EVENT_WAIT=1: expected to FAIL)"
                                                            : "");
    const size_t M = 1 << 20;
    char* A = (char*)XMemVirtualAlloc(nullptr, 64 * M, 0x20402000, 0x3, 0x801);
    CHECK(A != nullptr);
    if (!A) {
        return 1;
    }
    const uint32_t messages0 = message_count();
    const uint64_t timeouts0 = counter("home_mq_timeouts"), waits0 = counter("home_mq_gpu_waits"),
                   refused0 = counter("home_mq_behind_refused"), released0 = counter("home_targets_released"),
                   held0 = counter("home_gone_map_held");
    const int64_t tiles0 = row_objects("targets.tiles");
    const ULONGLONG t0 = GetTickCount64();
    const D3D12_RESOURCE_DESC td = target_desc(256, 256, DXGI_FORMAT_R8G8B8A8_UNORM);
    ID3D12Resource *T0 = nullptr, *T1 = nullptr;
    ID3D12DescriptorHeap* rtv = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    CHECK(SUCCEEDED(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&rtv))));
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)A, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                   IID_GRAPHICS_PPV_ARGS(&T0))));
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 16 * M), &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                   nullptr, IID_GRAPHICS_PPV_ARGS(&T1))));
    if (!T0 || !T1 || !rtv) {
        return 1;
    }
    const UINT rtv_stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const D3D12_CPU_DESCRIPTOR_HANDLE r0 = rtv->GetCPUDescriptorHandleForHeapStart(), r1 = {r0.ptr + rtv_stride};
    g.device->CreateRenderTargetView(T0, nullptr, r0);   // realised over the arena: its mappings wait at the gate
    const int64_t tiles1 = row_objects("targets.tiles");
    g.device->CreateRenderTargetView(T1, nullptr, r1);   // the queue is behind: memory of its own
    printf("map gate: CPU waits timed out %llu, refused while behind %llu, arena tiles %lld -> %lld -> %lld\n",
           (unsigned long long)(counter("home_mq_timeouts") - timeouts0), (unsigned long long)(counter("home_mq_behind_refused") - refused0),
           (long long)tiles0, (long long)tiles1, (long long)row_objects("targets.tiles"));
    CHECK(counter("home_mq_timeouts") - timeouts0 == 1);
    CHECK(counter("home_mq_behind_refused") - refused0 == 1);
    CHECK(tiles1 > tiles0 && row_objects("targets.tiles") == tiles1);
    // The first target ends; frames retire (nothing submitted): it must stay until the mapping queue has passed.
    if (!control) {
        T0->Release();
        T0 = nullptr;
        for (int i = 0; i < 6; i++) {
            present(g, 1);
            Sleep(50);
        }
        XsMemSettle();   // a drain that gets through (the title's queue is idle): still not before the mappings
    }
    const uint64_t released1 = counter("home_targets_released") - released0, held1 = counter("home_gone_map_held") - held0;
    const int64_t tiles2 = row_objects("targets.tiles");
    // A title submission now: it must wait on the GPU for the tile-mapping queue.
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    const FLOAT green[4] = {0, 1, 0, 1};
    g.list->ClearRenderTargetView(r1, green, 0, nullptr);
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    Sleep(300);
    const bool waited = g.fence->GetCompletedValue() < g.value;
    const double closed_s = (GetTickCount64() - t0) / 1e3;
    printf("map gate: %.1f s after the first mapping: ended target released %llu, held for the mapping queue %llu, arena tiles "
           "%lld; the title's submission %s (GPU waits for the mapping queue %llu)\n", closed_s, (unsigned long long)released1,
           (unsigned long long)held1, (long long)tiles2, waited ? "waits" : "DID NOT WAIT",
           (unsigned long long)(counter("home_mq_gpu_waits") - waits0));
    CHECK(closed_s < 3.5);   // (the gate opens 4 s after the first mapping)
    CHECK(waited);
    CHECK(counter("home_mq_gpu_waits") - waits0 == 1);
    if (!control) {
        CHECK(released1 == 0 && held1 > 0 && tiles2 == tiles1);
    }
    // The gate opens by itself: the queue goes on, then the target goes once.
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    CHECK(g.fence->GetCompletedValue() >= g.value);
    if (T0) {
        // The control ends it only now, after the gate (its title fence completed early: the gate's time is waited out,
        // or gone_run, which ignores map_value there, would free it under the gated mappings).
        while (GetTickCount64() < t0 + 4500) {
            Sleep(50);
        }
        T0->Release();
        T0 = nullptr;
    }
    for (int i = 0; i < 50 && counter("home_targets_released") - released0 < 1; i++) {
        present(g, 1);
        Sleep(100);
    }
    const uint64_t released2 = counter("home_targets_released") - released0;
    printf("map gate: after the gate: released %llu, arena tiles %lld\n", (unsigned long long)released2,
           (long long)row_objects("targets.tiles"));
    CHECK(released2 == 1 && row_objects("targets.tiles") == tiles0);
    // The second gate (drainfix audit S1): the first wait's late completion (the gate opened after its CPU wait had timed
    // out) must not end the next wait. A second target over the arena, its mappings behind a gate of their own: its CPU
    // wait times out again and the title's next submission waits on the GPU again. Control XL_MAP_QUEUE_EVENT_WAIT=1 (one
    // auto-reset event, as before the audit): the event still carries the first wait's signal, the wait ends at once,
    // nothing is published, the title's clear runs before the mappings: FAILS here.
    Sleep(100);   // (the late signal is set by now: the gate opened over half a second ago)
    const uint64_t timeouts3 = counter("home_mq_timeouts"), waits3 = counter("home_mq_gpu_waits"),
                   released3 = counter("home_targets_released");
    ID3D12Resource* T2 = nullptr;
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(A + 32 * M), &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                   nullptr, IID_GRAPHICS_PPV_ARGS(&T2))));
    if (!T2) {
        return 1;
    }
    const ULONGLONG t2 = GetTickCount64();
    const D3D12_CPU_DESCRIPTOR_HANDLE r2 = {r0.ptr + 2 * rtv_stride};
    g.device->CreateRenderTargetView(T2, nullptr, r2);   // over the arena again: its mappings wait at gate 2
    const int64_t tiles3 = row_objects("targets.tiles");
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    g.list->ClearRenderTargetView(r2, green, 0, nullptr);
    g.list->Close();
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    Sleep(300);
    const bool waited2 = g.fence->GetCompletedValue() < g.value;
    const uint64_t timed_out2 = counter("home_mq_timeouts") - timeouts3, gpu_waits2 = counter("home_mq_gpu_waits") - waits3;
    printf("map gate (second gate): CPU waits timed out %llu, the title's submission %s (GPU waits %llu), arena tiles %lld -> %lld\n",
           (unsigned long long)timed_out2, waited2 ? "waits" : "DID NOT WAIT", (unsigned long long)gpu_waits2, (long long)tiles0,
           (long long)tiles3);
    CHECK(GetTickCount64() - t2 < 3500);
    CHECK(timed_out2 == 1);
    CHECK(waited2);
    CHECK(gpu_waits2 == 1);
    CHECK(tiles3 > tiles0);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    CHECK(g.fence->GetCompletedValue() >= g.value);
    while (GetTickCount64() < t2 + 4500) {   // (the controls' fence completed early: the gate's time is waited out)
        Sleep(50);
    }
    T2->Release();
    for (int i = 0; i < 50 && counter("home_targets_released") - released3 < 1; i++) {
        present(g, 1);
        Sleep(100);
    }
    const uint64_t released4 = counter("home_targets_released") - released3;
    printf("map gate (second gate): after it: released %llu, arena tiles %lld\n", (unsigned long long)released4,
           (long long)row_objects("targets.tiles"));
    CHECK(released4 == 1 && row_objects("targets.tiles") == tiles0);
    const HRESULT removed = g.device->GetDeviceRemovedReason();
    uint32_t deleted_in_use = 0, total = message_count() - messages0;
    for (uint32_t i = messages0; i < message_count(); i++) {
        char text[200];
        const int id = message(i, text, sizeof text);
        deleted_in_use += id == 921;
        if (i < messages0 + 12) {
            printf("  debug layer #%d: %.150s\n", id, text);
        }
    }
    printf("map gate: device %s (%#lx); debug layer messages %u, OBJECT_DELETED_WHILE_STILL_IN_USE %u\n",
           removed == S_OK ? "well" : "REMOVED", removed, total, deleted_in_use);
    CHECK(removed == S_OK);
    CHECK(deleted_in_use == 0);
    T1->Release();
    rtv->Release();
    CHECK(VirtualFree(A, 0, MEM_RELEASE));
    XsMemSettle();
    const size_t audit = XsMemAudit();
    printf("map gate: audit %zu\n", audit);
    CHECK(audit == 0);
    printf("%s (%d failed checks)%s\n", g_failed ? "FAILED" : "passed", g_failed, control || event_control ? " (control)" : "");
    return g_failed ? 1 : 0;
}

// Aliased targets (design D5.3 / step 3, xs_home.cpp part 2): targets placed at overlapping addresses of a no-access
// reservation share tiles by title page; disjoint ones never do.
static void arena_test(Gpu& g, ID3D12PipelineState* tex_pipeline) {
    const size_t kRange = 256ull << 20;
    char* R = (char*)XMemVirtualAlloc(nullptr, kRange, 0x20402000, 0x3, 0x801);   // as the title's 24 GiB one, smaller
    char* pool = (char*)XMemVirtualAlloc(nullptr, 32 << 20, 0x20003000, 0x183, 0x22004);   // where the GPU writes what it read
    CHECK(R && pool);
    if (!R || !pool) {
        return;
    }
    xl_mem_info info{};
    CHECK(xl_mem_query(R, &info) && info.cls == XL_MEM_CLASS_ALIAS);
    Sleep(300);   // the RAM pool is opened on the module's worker
    const int64_t tiles0 = row_objects("targets.tiles");
    ID3D12DescriptorHeap* rtv = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    CHECK(SUCCEEDED(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&rtv))));
    const UINT rtv_stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_RESOURCE_DESC td = target_desc(1024, 1024, DXGI_FORMAT_R8G8B8A8_UNORM);   // 4 MiB on both sides
    // A and B at the same address, C right behind (disjoint), D across the end of A and the start of C.
    const size_t offsets[4] = {0, 0, 4 << 20, 2 << 20};
    ID3D12Resource* t[4] = {};
    for (int i = 0; i < 4; i++) {
        CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(R + offsets[i]), &td,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_GRAPHICS_PPV_ARGS(&t[i]))));
        if (t[i]) {
            g.device->CreateRenderTargetView(t[i], nullptr, {rtv->GetCPUDescriptorHandleForHeapStart().ptr + i * rtv_stride});
        }
    }
    const int64_t tiles = row_objects("targets.tiles") - tiles0;
    printf("aliasing: 4 targets of 4 MiB at offsets 0, 0, 4, 2 MiB use %lld tiles of 64 KiB (%.1f MiB; %d without sharing; the "
           "pages they cover: 128)\n", (long long)tiles, tiles / 16.0, 4 * 64);
    CHECK(tiles >= 128 && tiles <= 136);
    // Disjoint targets keep their own bytes: clear C, then A and B; C must still show its colour, texel by texel.
    const FLOAT red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1}, blue[4] = {0.25f, 0.5f, 0.75f, 1};
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    D3D12_CPU_DESCRIPTOR_HANDLE h0 = rtv->GetCPUDescriptorHandleForHeapStart();
    g.list->ClearRenderTargetView({h0.ptr + 2 * rtv_stride}, blue, 0, nullptr);
    g.list->ClearRenderTargetView({h0.ptr + 0 * rtv_stride}, red, 0, nullptr);
    g.list->ClearRenderTargetView({h0.ptr + 1 * rtv_stride}, green, 0, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = t[2];
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    g.list->ResourceBarrier(1, &b);
    // C read through a raw placed SRV of its address (it shows the target's host texture) into the RAM pool.
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(R + offsets[2]);
    g.device->CreatePlacedRawShaderResourceViewX(&td, &v, {cpu.ptr + 3 * stride});
    ID3D12DescriptorHeap* heaps[1] = {g.heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(tex_pipeline);
    g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)pool);
    g.list->SetComputeRootDescriptorTable(3, gpu);
    g.list->SetComputeRootDescriptorTable(4, {gpu.ptr + 3 * stride});   // table 4 entry 0: the raw SRV in slot 3
    g.list->Dispatch(8, 8, 1);   // the kernel's 64 x 64 texels
    run_list(g);
    int wrong = 0;
    const unsigned want = 0xFFBF8040u;   // (0.25, 0.5, 0.75, 1) as RGBA8: 0x40, 0x80, 0xBF, 0xFF
    for (unsigned i = 0; i < 64 * 64; i++) {
        const unsigned got = ((const unsigned*)pool)[i];
        for (int c = 0; c < 32; c += 8) {   // one step of rounding per channel (0.5 * 255)
            const int d = int((got >> c) & 255) - int((want >> c) & 255);
            if (d < -1 || d > 1) {
                wrong++;
                break;
            }
        }
    }
    printf("aliasing: the disjoint target C after clears of A and B (which share tiles): %d of 4096 texels changed (first %08x)\n",
           wrong, ((const unsigned*)pool)[0]);
    CHECK(wrong == 0);
    // What rendering into a target over the arena costs against one of its own: 200 clears of a 4K RGBA16F target.
    D3D12_RESOURCE_DESC big = target_desc(3840, 2160, DXGI_FORMAT_R16G16B16A16_FLOAT);
    ID3D12Resource* arena = nullptr;
    ID3D12Resource* own = nullptr;
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(R + (64 << 20)), &big, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                   nullptr, IID_GRAPHICS_PPV_ARGS(&arena))));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    CHECK(SUCCEEDED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &big, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_GRAPHICS_PPV_ARGS(&own))));
    double ms[2] = {0, 0};
    for (int k = 0; k < 2 && arena && own; k++) {
        g.device->CreateRenderTargetView(k ? own : arena, nullptr, {h0.ptr + 4 * rtv_stride});
        double best = 1e30;
        for (int round = 0; round < 3; round++) {
            g.allocator->Reset();
            g.list->Reset(g.allocator, nullptr);
            for (int c = 0; c < 200; c++) {
                const FLOAT color[4] = {c / 200.0f, 0, 0, 1};
                g.list->ClearRenderTargetView({h0.ptr + 4 * rtv_stride}, color, 0, nullptr);
            }
            const double from = now_ms();
            run_list(g);
            const double took = now_ms() - from;
            best = took < best ? took : best;
        }
        ms[k] = best;
    }
    printf("aliasing: 200 clears of a 4K RGBA16F target: over the arena (reserved, tiles) %.2f ms, memory of its own %.2f ms\n", ms[0], ms[1]);
    // Release while bound: clears submitted, every target destroyed at once; the tiles go only after the GPU is done.
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    for (int i = 0; i < 4; i++) {
        g.list->ClearRenderTargetView({h0.ptr + i * rtv_stride}, red, 0, nullptr);
    }
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    for (int i = 0; i < 4; i++) {
        if (t[i]) {
            t[i]->Release();
        }
    }
    if (arena) {
        arena->Release();
    }
    if (own) {
        own->Release();
    }
    g.queue->Signal(g.fence, ++g.value);
    g.fence->SetEventOnCompletion(g.value, g.event);
    WaitForSingleObject(g.event, 10000);
    CHECK(g.fence->GetCompletedValue() >= g.value);
    rtv->Release();
    XsMemSettle();
    const int64_t left = row_objects("targets.tiles") - tiles0;
    printf("aliasing: after the targets ended: %lld tiles left, tile heaps %lld\n", (long long)left, (long long)row_objects("vram.block.targets"));
    CHECK(left == 0);
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    CHECK(VirtualFree(pool, 0, MEM_RELEASE));
}

// --raw-target (srvfix, 2026-12-05): a raw R9G9B9E5_SHAREDEXP SRV of a GPU-written R32_UINT texture made BEFORE the
// texture's first UAV, as the title makes the views of its light targets (they are copied into its tables every frame).
// The texture is placed at a title address of a no-access reservation (a record; its host object follows at first use),
// then the raw SRV of its address is written into entry 5, then its UAV into entry 4; a kernel stores 4,096 32-bit
// patterns through the UAV, a second one loads every texel through the raw SRV and stores the three decoded channels'
// bits. Every channel must equal the R9G9B9E5 decode of its pattern (exact: mantissa * 2^(exponent - 24)), and the SRV's
// entry must carry the float class (what typed_views_ok compares with a program's float declaration).
// Before srvfix the view was a null R32_UINT stand-in: class "unsigned integer" (the world refused ~130 dispatches per
// frame as "float typed SRV bound to an unsigned integer view") and zeros. Control (build.cmd): XL_RAW_TARGET_REALIZE=0
// must fail both checks.
// srvfix2 S2: an alias is placed at the same address FIRST (R32_UINT with unordered access, 32 x 128: another
// description), so the first live target there is the alias; the raw view must bind the 64 x 64 target of its own
// description (the alias stays without a host object: one realisation for the view, and the decoded channels exact;
// the alias would read texels x >= 32 out of its bounds). Negative case: a raw TEXTURE3D view of the same address (no
// target there has that description) stays null (the R32_UINT stand-in's class), is counted, and realises nothing.
// Control (build.cmd): XL_TARGET_ALIAS_MATCH=0 (the first live target, srvfix's choice) must fail (the negative case is
// skipped there: the alias' host texture would get a 3D view).
typedef uint32_t (*ViewClassFn)(SIZE_T);
static int raw_target_test(Gpu& g, ID3D12PipelineState* fill, ID3D12PipelineState* read, ViewClassFn view_class) {
    const size_t kRange = 64ull << 20;
    char* R = (char*)XMemVirtualAlloc(nullptr, kRange, 0x20402000, 0x3, 0x801);   // as the title's no-access reservation
    char* pool = (char*)XMemVirtualAlloc(nullptr, 32 << 20, 0x20003000, 0x183, 0x22004);   // where the GPU writes what it read
    CHECK(R && pool && fill && read && view_class);
    if (!R || !pool || !fill || !read || !view_class) {
        return 1;
    }
    Sleep(300);   // the RAM pool is opened on the module's worker
    ID3D12Device11* device11 = nullptr;
    CHECK(SUCCEEDED(g.device->QueryInterface(IID_GRAPHICS_PPV_ARGS(&device11))));
    D3D12_RESOURCE_DESC1 td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = 64;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32_UINT;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    typedef uint64_t (*CounterFn)(const char*);
    const CounterFn counter = (CounterFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    CHECK(counter != nullptr);
    if (!counter) {
        return 1;
    }
    char alias_match[4] = {};
    const bool control_first = GetEnvironmentVariableA("XL_TARGET_ALIAS_MATCH", alias_match, 4) == 1 && alias_match[0] == '0';   // control only: the first live target at an address (srvfix2 S2)
    D3D12_RESOURCE_DESC1 ad = td;   // the alias: same address, format and flags, another extent
    ad.Width = 32;
    ad.Height = 128;
    ID3D12Resource *alias = nullptr, *texture = nullptr;
    CHECK(device11 && SUCCEEDED(device11->CreatePlacedResourceX1((D3D12_GPU_VIRTUAL_ADDRESS)R, &ad, D3D12_BARRIER_LAYOUT_COMMON,
                                                                 nullptr, IID_GRAPHICS_PPV_ARGS(&alias))));
    CHECK(device11 && SUCCEEDED(device11->CreatePlacedResourceX1((D3D12_GPU_VIRTUAL_ADDRESS)R, &td, D3D12_BARRIER_LAYOUT_COMMON,
                                                                 nullptr, IID_GRAPHICS_PPV_ARGS(&texture))));
    if (!texture || !alias) {
        return 1;
    }
    const uint64_t realized0 = counter("views_target_realized"), no_match0 = counter("texture_views_target_no_match"),
                   arena0 = counter("views_target_realized_arena_bytes"), own0 = counter("views_target_realized_own_bytes");
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    // 1. The raw view first: the texture has no host object yet.
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)R;
    g.device->CreatePlacedRawShaderResourceViewX((const D3D12_RESOURCE_DESC*)&td, &v, {cpu.ptr + 5 * stride});
    const uint32_t cls = view_class(cpu.ptr + 5 * stride);
    printf("raw target: class of the raw R9G9B9E5 view made before the target's first UAV: %s (%u)\n",
           cls == 1 ? "float" : cls == 2 ? "unsigned integer" : "none", cls);
    CHECK(cls == 1);
    const uint64_t realized = counter("views_target_realized") - realized0;
    printf("raw target: targets realised for the raw view %llu (arena %llu bytes, own %llu bytes), the alias placed first "
           "at the same address\n", (unsigned long long)realized,
           (unsigned long long)(counter("views_target_realized_arena_bytes") - arena0),
           (unsigned long long)(counter("views_target_realized_own_bytes") - own0));
    CHECK(realized == 1);
    // 2. Its UAV, then the patterns through it.
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R32_UINT;
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.device->CreateUnorderedAccessView(texture, nullptr, &u, {cpu.ptr + 4 * stride});
    const unsigned stamp = 0x5EED0000u;
    ID3D12DescriptorHeap* heaps[1] = {g.heap};
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(fill);
    const UINT args[2] = {64 * 64, stamp};
    g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
    g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)pool);
    g.list->SetComputeRootDescriptorTable(3, {gpu.ptr + 4 * stride});
    g.list->SetComputeRootDescriptorTable(4, {gpu.ptr + 5 * stride});
    g.list->Dispatch(8, 8, 1);
    run_list(g);   // (the list boundary orders the UAV stores before the loads; the texture stays in COMMON)
    memset(pool, 0xCD, 64 * 64 * 12);
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(read);
    g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
    g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)pool);
    g.list->SetComputeRootDescriptorTable(3, {gpu.ptr + 4 * stride});
    g.list->SetComputeRootDescriptorTable(4, {gpu.ptr + 5 * stride});
    g.list->Dispatch(8, 8, 1);
    run_list(g);
    // 3. Every channel against the decode (R9G9B9E5: three 9-bit mantissas, a 5-bit exponent with bias 15, no hidden bit).
    int wrong = 0, nonzero = 0;
    uint32_t first_got = 0, first_want = 0;
    for (unsigned i = 0; i < 64 * 64; i++) {
        const uint32_t word = (i * 2654435761u) ^ (i << 7) ^ stamp;
        const int exponent = int(word >> 27);
        for (unsigned c = 0; c < 3; c++) {
            const float want_value = ldexpf(float((word >> (9 * c)) & 511), exponent - 24);
            uint32_t want, got = ((const uint32_t*)pool)[i * 3 + c];
            memcpy(&want, &want_value, 4);
            nonzero += want != 0;
            if (got != want) {
                if (!wrong) first_got = got, first_want = want;
                wrong++;
            }
        }
    }
    printf("raw target: %d of %d decoded channels differ (%d expected nonzero; first wrong: got %08x, want %08x)\n", wrong,
           64 * 64 * 3, nonzero, first_got, first_want);
    CHECK(wrong == 0 && nonzero > 0);
    CHECK(view_class(cpu.ptr + 5 * stride) == 1);
    // 4. (srvfix2 S2, negative) A raw TEXTURE3D view of the same address: no target there has its description.
    if (!control_first) {
        D3D12_RESOURCE_DESC d3{};
        d3.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        d3.Width = d3.Height = 64;
        d3.DepthOrArraySize = d3.MipLevels = 1;
        d3.Format = DXGI_FORMAT_R32_UINT;
        d3.SampleDesc.Count = 1;
        d3.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v3 = v;
        v3.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        v3.Texture3D = {};
        v3.Texture3D.MipLevels = 1;
        const uint64_t realized1 = counter("views_target_realized"), no_match1 = counter("texture_views_target_no_match");
        g.device->CreatePlacedRawShaderResourceViewX(&d3, &v3, {cpu.ptr + 6 * stride});
        const uint64_t no_match = counter("texture_views_target_no_match") - no_match1;
        const uint32_t cls3 = view_class(cpu.ptr + 6 * stride);
        printf("raw target: a raw TEXTURE3D view of the address (no target of that description): counted as without a "
               "target of its description %llu, realised %llu, class %s (%u)\n", (unsigned long long)no_match,
               (unsigned long long)(counter("views_target_realized") - realized1),
               cls3 == 1 ? "float" : cls3 == 2 ? "unsigned integer (the null stand-in)" : "none", cls3);
        CHECK(no_match >= 1);
        CHECK(counter("views_target_realized") == realized1);
        CHECK(cls3 == 2);
        CHECK(counter("texture_views_target_no_match") - no_match0 == no_match);   // (the 2D view matched)
    }
    alias->Release();
    texture->Release();
    device11->Release();
    g.queue->Signal(g.fence, ++g.value);
    g.fence->SetEventOnCompletion(g.value, g.event);
    WaitForSingleObject(g.event, 10000);
    XsMemSettle();
    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    CHECK(VirtualFree(pool, 0, MEM_RELEASE));
    return g_failed ? 1 : 0;
}

// Targets inside a write-combined pool homed in video memory map the POOL'S OWN tiles (design 14.7, D5.3): two at the
// same address share them, a disjoint one keeps its texels, no arena tiles are taken for keyed pages. Targets in
// page-mapped memory share arena tiles by PHYSICAL page wherever the pages are mapped. And the layer's reads of the
// pool (home::bar_read): the bytes, and their speed against a plain CPU read of BAR memory.
typedef bool (*HomeReadFn)(const void*, size_t, void*);
static HomeReadFn XsHomeRead;
static void pool_targets_test(Gpu& g, ID3D12PipelineState* tex_pipeline) {
    const size_t kPoolBytes = 512ull << 20;
    char* P = (char*)XMemVirtualAlloc(nullptr, kPoolBytes, 0x20003000, 0x283, 0x2404);
    char* out = (char*)XMemVirtualAlloc(nullptr, 32 << 20, 0x20003000, 0x183, 0x22004);   // where the GPU writes what it read
    xl_mem_info info{};
    CHECK(P && out && xl_mem_query(P, &info) && (info.kind & XL_MEM_BAR));
    if (!P || !out || !(info.kind & XL_MEM_BAR)) {
        return;
    }
    Sleep(300);
    // (a) Reads.
    {
        const size_t kRead = 8 << 20;
        std::vector<uint32_t> want(kRead / 4), got(kRead / 4);
        for (size_t i = 0; i < want.size(); i++) {
            want[i] = (uint32_t)(i * 2654435761u) ^ 0x5EED5EEDu;
        }
        memcpy(P + (64 << 20), want.data(), kRead);
        if (XsHomeRead) {
            XsHomeRead(P + (64 << 20), kRead, got.data());   // the first read makes the copy queue and readback buffer
        }
        double from = now_ms();
        const bool ok = XsHomeRead && XsHomeRead(P + (64 << 20), kRead, got.data());
        const double gpu_ms = now_ms() - from;
        CHECK(ok && !memcmp(want.data(), got.data(), kRead));
        std::vector<uint32_t> piece(16384);
        from = now_ms();
        const bool ok2 = XsHomeRead && XsHomeRead(P + (64 << 20) + 4096 + 12, 65536 - 12, piece.data());
        const double stream_ms = now_ms() - from;
        CHECK(ok2 && !memcmp((const char*)want.data() + 4096 + 12, piece.data(), 65536 - 12));
        from = now_ms();
        memcpy(got.data(), P + (64 << 20), 1 << 20);   // a plain CPU read of BAR memory (1 MiB only: it is slow)
        const double plain_ms = now_ms() - from;
        for (size_t kib : {192, 512, 2048}) {   // the round trip against the bytes (reads from 128 KiB go through the GPU)
            double best = 1e30;
            for (int k = 0; k < 5; k++) {
                const double t0 = now_ms();
                XsHomeRead(P + (64 << 20), kib << 10, got.data());
                const double t = now_ms() - t0;
                best = t < best ? t : best;
            }
            printf("pool reads: %zu KiB through the GPU %.3f ms (%.2f GiB/s)\n", kib, best, (kib / 1048576.0) / (best / 1e3));
        }
        printf("pool reads: 8 MiB through the GPU %.2f ms (%.2f GiB/s), 64 KiB with streaming loads %.3f ms (%.2f GiB/s), plain CPU "
               "read %.2f GiB/s; bytes %s\n", gpu_ms, 8 / 1024.0 / (gpu_ms / 1e3), stream_ms, (64 / 1048576.0) / (stream_ms / 1e3),
               1 / 1024.0 / (plain_ms / 1e3), ok && !memcmp(want.data(), got.data(), 1 << 20) ? "right" : "WRONG");
    }
    // (b) Targets on the pool's own tiles.
    const int64_t tiles0 = row_objects("targets.tiles");
    ID3D12DescriptorHeap* rtv = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    CHECK(SUCCEEDED(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&rtv))));
    const UINT rtv_stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE h0 = rtv->GetCPUDescriptorHandleForHeapStart();
    D3D12_RESOURCE_DESC td = target_desc(1024, 1024, DXGI_FORMAT_R8G8B8A8_UNORM);
    const size_t offsets[3] = {128 << 20, 128 << 20, (128 << 20) + (4 << 20)};
    ID3D12Resource* t[3] = {};
    for (int i = 0; i < 3; i++) {
        CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(P + offsets[i]), &td,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_GRAPHICS_PPV_ARGS(&t[i]))));
        if (t[i]) {
            g.device->CreateRenderTargetView(t[i], nullptr, {h0.ptr + i * rtv_stride});
        }
    }
    const int64_t arena_tiles = row_objects("targets.tiles") - tiles0;
    printf("pool targets: 3 targets of 4 MiB in the video-memory pool (two at one address) take %lld arena tiles (keyed pages are "
           "the pool's own)\n", (long long)arena_tiles);
    CHECK(arena_tiles <= 8);
    const FLOAT red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1}, blue[4] = {0.25f, 0.5f, 0.75f, 1};
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    g.list->ClearRenderTargetView({h0.ptr + 2 * rtv_stride}, blue, 0, nullptr);
    g.list->ClearRenderTargetView({h0.ptr + 0 * rtv_stride}, red, 0, nullptr);
    g.list->ClearRenderTargetView({h0.ptr + 1 * rtv_stride}, green, 0, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = t[2];
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    g.list->ResourceBarrier(1, &b);
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(P + offsets[2]);
    g.device->CreatePlacedRawShaderResourceViewX(&td, &v, {cpu.ptr + 3 * stride});
    ID3D12DescriptorHeap* heaps[1] = {g.heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(tex_pipeline);
    g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)out);
    g.list->SetComputeRootDescriptorTable(3, gpu);
    g.list->SetComputeRootDescriptorTable(4, {gpu.ptr + 3 * stride});
    g.list->Dispatch(8, 8, 1);
    run_list(g);
    int wrong = 0;
    const unsigned want = 0xFFBF8040u;
    for (unsigned i = 0; i < 64 * 64; i++) {
        const unsigned got = ((const unsigned*)out)[i];
        for (int c = 0; c < 32; c += 8) {
            const int d = int((got >> c) & 255) - int((want >> c) & 255);
            if (d < -1 || d > 1) {
                wrong++;
                break;
            }
        }
    }
    printf("pool targets: the disjoint target after clears of the two that share the pool's tiles: %d of 4096 texels changed\n", wrong);
    CHECK(wrong == 0);
    // What rendering costs on the pool's memory (a GPU upload heap) against an arena tile and memory of its own.
    D3D12_RESOURCE_DESC big = target_desc(3840, 2160, DXGI_FORMAT_R16G16B16A16_FLOAT);
    ID3D12Resource* on_pool = nullptr;
    ID3D12Resource* own = nullptr;
    CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(P + (256 << 20)), &big, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                   nullptr, IID_GRAPHICS_PPV_ARGS(&on_pool))));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    CHECK(SUCCEEDED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &big, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_GRAPHICS_PPV_ARGS(&own))));
    double ms[2] = {0, 0};
    for (int k = 0; k < 2 && on_pool && own; k++) {
        g.device->CreateRenderTargetView(k ? own : on_pool, nullptr, {h0.ptr + 4 * rtv_stride});
        double best = 1e30;
        for (int round = 0; round < 3; round++) {
            g.allocator->Reset();
            g.list->Reset(g.allocator, nullptr);
            for (int c = 0; c < 200; c++) {
                const FLOAT color[4] = {c / 200.0f, 0, 0, 1};
                g.list->ClearRenderTargetView({h0.ptr + 4 * rtv_stride}, color, 0, nullptr);
            }
            const double from = now_ms();
            run_list(g);
            const double took = now_ms() - from;
            best = took < best ? took : best;
        }
        ms[k] = best;
    }
    printf("pool targets: 200 clears of a 4K RGBA16F target: on the pool's own video memory %.2f ms, memory of its own %.2f ms\n", ms[0],
           ms[1]);
    // (c) Page-mapped targets keyed by physical page: the same 64 pages mapped at two addresses, a target over each.
    std::vector<ULONG_PTR> pages = pages_take(64);
    char* M1 = (char*)XMemVirtualAlloc(nullptr, 600ull << 20, 0x20402000, 0x23, 0x2004);
    CHECK(M1 && xl_mem_query(M1, &info) && info.cls == XL_MEM_CLASS_PAGED_MIRRORED);
    ID3D12Resource* m[2] = {};
    int64_t paged_tiles = -1;
    if (M1 && pages.size() == 64) {
        CHECK(XMemMapPhysicalPages(M1, 64, pages.data()) == M1);
        CHECK(XMemMapPhysicalPages(M1 + (64 << 20), 64, pages.data()) == M1 + (64 << 20));
        const int64_t before = row_objects("targets.tiles");
        for (int i = 0; i < 2; i++) {
            CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(M1 + (i ? (64 << 20) : 0)), &td,
                                                           D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_GRAPHICS_PPV_ARGS(&m[i]))));
            if (m[i]) {
                g.device->CreateRenderTargetView(m[i], nullptr, {h0.ptr + (5 + i) * rtv_stride});   // realised at first use
            }
        }
        paged_tiles = row_objects("targets.tiles") - before;
        printf("paged targets: two 4 MiB targets over the same 64 physical pages at two addresses take %lld tiles (%d without "
               "keying by page)\n", (long long)paged_tiles, 128);
        CHECK(paged_tiles >= 64 && paged_tiles <= 72);
    }
    // The end: everything goes, the tiles too.
    for (ID3D12Resource* r : {t[0], t[1], t[2], on_pool, own, m[0], m[1]}) {
        if (r) {
            r->Release();
        }
    }
    rtv->Release();
    XsMemSettle();
    const int64_t left = row_objects("targets.tiles") - tiles0;
    printf("pool targets: after the targets ended %lld tiles left\n", (long long)left);
    CHECK(left == 0);
    if (M1) {
        XMemMapPhysicalPages(M1, 64, nullptr);
        XMemMapPhysicalPages(M1 + (64 << 20), 64, nullptr);
        CHECK(VirtualFree(M1, 0, MEM_RELEASE));
    }
    if (!pages.empty()) {
        CHECK(XMemFreePhysicalPages(pages.size(), pages.data()));
    }
    CHECK(VirtualFree(P, 0, MEM_RELEASE));
    CHECK(VirtualFree(out, 0, MEM_RELEASE));
}

// --- audit pagemap (Fable, main 7ea65c7): findings 1, 2 (5 is checked in main) ---
// Binds by title address of `src` (root SRV) and `dst` (root UAV) in R, a dispatch, the CPU checks dst: words wrong.
static int bind_cycle(Gpu& g, char* R, size_t src_at, size_t dst_at, unsigned stamp) {
    const UINT words = 64 * 1024;
    unsigned* src = (unsigned*)(R + src_at);
    unsigned* dst = (unsigned*)(R + dst_at);
    for (UINT i = 0; i < words; i++) {
        src[i] = i * 2654435761u;
        dst[i] = 0;
    }
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    ID3D12DescriptorHeap* heaps[1] = {g.heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.signature);
    g.list->SetPipelineState(g.pipeline);
    g.list->SetComputeRootShaderResourceView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(R + src_at));
    g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(R + dst_at));
    UINT args[2] = {words, stamp};
    g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    g.list->SetComputeRootDescriptorTable(3, gpu);
    g.list->SetComputeRootDescriptorTable(4, {gpu.ptr + stride});
    g.list->Dispatch(words / 64, 1, 1);
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    int wrong = 0;
    for (UINT i = 0; i < words; i++) {
        wrong += dst[i] != ((i * 2654435761u) ^ stamp);
    }
    return wrong;
}
static void frames_with_work(Gpu& g, int n) {   // frames whose points complete: retired region slots become free
    for (int i = 0; i < n; i++) {
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        g.list->Close();
        ID3D12CommandList* lists[1] = {g.list};
        g.queue->ExecuteCommandLists(1, lists);
        g.queue->Signal(g.fence, ++g.value);
        if (g.fence->GetCompletedValue() < g.value) {
            g.fence->SetEventOnCompletion(g.value, g.event);
            WaitForSingleObject(g.event, 10000);
        }
        present(g, 1);
    }
}
static void audit_pagemap_tests(Gpu& g) {
    const size_t M = 1 << 20;
    xl_mem_info info{};
    // #1: one thread, in order: a mapping call that changed 1 MiB of a run has returned, then binds by title address into
    // the rest of the run and a dispatch. Before: the event took the whole region out and the first binds after it went
    // to the zero buffers. Then the run's first slot changes: binds behind it must still reach the title's memory.
    {
        std::vector<ULONG_PTR> A = pages_take(512), C = pages_take(32);
        char* R = (char*)XMemVirtualAlloc(nullptr, 600 * M, 0x20402000, 0x23, 0x2004);
        CHECK(R && xl_mem_query(R, &info));
        CHECK(R && XMemMapPhysicalPages(R, A.size(), A.data()) == R);
        const int warm = R ? one_pool_cycle(g, R, 32 * M, 0x51510000) : -1;
        const int w0 = R ? bind_cycle(g, R, 0, 4 * M, 0x51510001) : -1;
        const int64_t bytes0 = row_of("paged.regions", true);
        CHECK(R && XMemMapPhysicalPages(R + 20 * M, 16, C.data()) == R + 20 * M);
        const int64_t bytes1 = row_of("paged.regions", true);
        const int w1 = R ? bind_cycle(g, R, 0, 4 * M, 0x51510002) : -1;
        CHECK(R && XMemMapPhysicalPages(R, 1, C.data() + 16) == R);   // the run's first slot
        const int w2 = R ? bind_cycle(g, R, 4 * M, 16 * M, 0x51510003) : -1;
        printf("audit pagemap #1: warm-up %d words wrong; binds before any remap %d wrong; paged regions %.1f MiB, after a "
               "remap of 1 MiB at 20 MiB %.1f MiB; the first binds after it %d wrong; after a remap of the run's first slot %d "
               "wrong (of 65536 each)\n",
               warm, w0, bytes0 / 1048576.0, bytes1 / 1048576.0, w1, w2);
        CHECK(w0 == 0 && w1 == 0 && w2 == 0);
        CHECK(bytes1 >= (int64_t)(20 * M));   // the part before the changed slot stayed in the map
        if (R) {
            XMemMapPhysicalPages(R, 512, nullptr);
            XMemFreePhysicalPages(A.size(), A.data());
            XMemFreePhysicalPages(C.size(), C.data());
            VirtualFree(R, 0, MEM_RELEASE);
        }
    }
    // #2: a placed buffer outlives its pool; the pool's region slot is retired, reaped and taken by a paged region that
    // another placed buffer Y holds. The first buffer's release must not take Y's hold: Y's region record must stay when
    // the run's first slot is unmapped (the region leaves the map; its record stays while Y holds it). The control
    // releases the pool's buffer before its old slot is anything else.
    for (int control = 0; control < 2; control++) {
        char* P = (char*)XMemVirtualAlloc(nullptr, 4 * M, 0x20003000, 0x183, 0x22004);
        CHECK(P != nullptr);
        Sleep(600);   // the pool's heap is opened on the module's worker
        D3D12_RESOURCE_DESC d64 = buffer(64 * 1024, D3D12_RESOURCE_FLAG_NONE);
        ID3D12Resource *X = nullptr, *Y = nullptr;
        const int64_t b0 = row_of("buffer.range_of_pool");
        g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)P, &d64, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                        IID_GRAPHICS_PPV_ARGS(&X));
        const bool x_attached = row_of("buffer.range_of_pool") == b0 + 1;
        CHECK(P && VirtualFree(P, 0, MEM_RELEASE));   // the pool goes while its buffer lives
        frames_with_work(g, 5);                       // its region slot: retired -> free
        if (control && X) {
            X->Release();
            X = nullptr;
        }
        const uint64_t reused0 = map_stat(2);
        std::vector<ULONG_PTR> B = pages_take(64);
        char* R = (char*)XMemVirtualAlloc(nullptr, 64 * M, 0x20402000, 0x23, 0x2004);
        CHECK(R && XMemMapPhysicalPages(R, 64, B.data()) == R);
        g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(R + 2 * M), &d64, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                        IID_GRAPHICS_PPV_ARGS(&Y));
        const uint64_t reused1 = map_stat(2);
        if (X) {
            X->Release();   // its index names the slot Y's region has now
            X = nullptr;
        }
        const int64_t regions0 = row_of("paged.regions");
        const uint64_t retired0 = map_stat(1);
        CHECK(R && XMemMapPhysicalPages(R, 1, nullptr) == R);   // the first slot of Y's run: the region leaves the map
        const int64_t regions1 = row_of("paged.regions");
        const uint64_t retired1 = map_stat(1);
        const bool stayed = regions1 == regions0 && retired1 == retired0;
        const size_t bad = XsMemAudit();
        printf("audit pagemap #2 (%s): pool buffer attached %s, slots reused %llu -> %llu; Y's region record %s; d3d12_xs "
               "audit %zu\n",
               control ? "control" : "pool buffer released after its slot was reused", x_attached ? "yes" : "NO",
               (unsigned long long)reused0, (unsigned long long)reused1,
               stayed ? "stayed (held)" : "WAS REMOVED (Y's hold was taken)", bad);
        CHECK(x_attached && stayed && bad == 0);
        if (Y) Y->Release();
        CHECK(XsMemAudit() == 0);
        if (R) {
            XMemMapPhysicalPages(R, 64, nullptr);
            XMemFreePhysicalPages(B.size(), B.data());
            VirtualFree(R, 0, MEM_RELEASE);
        }
    }
}

// A real console shader with root constants holding title pointers. The private window is
// supplied by the module. A remapped (out-of-window) page must never expose either home.
static int global_window_test(Gpu& g, const char* path) {
    FILE* file = nullptr;
    if (fopen_s(&file, path, "rb") || !file) return 2;
    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    rewind(file);
    if (size <= 0 || size > 65536) { fclose(file); return 2; }
    std::vector<uint8_t> code(size);
    const bool read = fread(code.data(), 1, size, file) == (size_t)size;
    fclose(file);
    if (!read) return 2;
    D3D12_ROOT_PARAMETER1 p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants.Num32BitValues = 4;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.pParameters = p;
    rs.Desc_1_1.NumParameters = 2;
    ID3DBlob* blob = nullptr;
    CHECK_HR(D3D12SerializeVersionedRootSignature(&rs, &blob, nullptr));
    CHECK_HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&g.signature)));
    blob->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = g.signature;
    cd.CS = {code.data(), code.size()};
    CHECK_HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&g.pipeline)));
    auto* pool = (uint32_t*)XMemVirtualAlloc(nullptr, 512ull << 20, 0x20003000, 0x283, 0x2404);
    auto* paged = (uint32_t*)XMemVirtualAlloc(nullptr, 2*65536, 0x20402000, 0x23, 0x2004);
    auto* cached = (uint32_t*)XMemVirtualAlloc(nullptr, 4ull<<20, 0x20003000, 0x183, 0x22004);
    xl_mem_info info{};
    if (!pool || !cached || !paged || !xl_mem_query(pool, &info) || !(info.kind & XL_MEM_BAR)) return 2;
    auto pages = pages_take(512);
    auto chunk_pages = pages_take(1);
    if (pages.size() != 512 || chunk_pages.size()!=1) return 2;
    auto record = [&](const void* src, void* dst) {
        const UINT64 args[] = {(UINT64)(uintptr_t)src, (UINT64)(uintptr_t)dst};
        if (FAILED(g.allocator->Reset()) || FAILED(g.list->Reset(g.allocator, nullptr))) return false;
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetComputeRoot32BitConstants(0, 4, args, 0);
        // Builder records can live in allocator uploads outside xmem. Bind a
        // record with known pointer fields for the recording-time trace.
        auto* fields = static_cast<UINT64*>(static_cast<ID3D12GraphicsCommandList8*>(g.list)->AllocateFromCommandAllocatorX(72, 16));
        if (!fields) return false;
        fields[0] = args[0];
        fields[3] = args[1];
        fields[8] = args[0];
        _mm_sfence();
        g.list->SetComputeRootShaderResourceView(1, reinterpret_cast<UINT64>(fields));
        g.list->SetPipelineState(g.pipeline);
        g.list->Dispatch(1, 1, 1);
        return SUCCEEDED(g.list->Close());
    };
    auto submit = [&]() {
        ID3D12CommandList* lists[] = {g.list};
        g.queue->ExecuteCommandLists(1, lists);
        if (FAILED(g.queue->Signal(g.fence, ++g.value)) ||
            FAILED(g.fence->SetEventOnCompletion(g.value, g.event))) return false;
        return WaitForSingleObject(g.event, 5000) == WAIT_OBJECT_0 && g.fence->GetCompletedValue() == g.value;
    };
    const uint32_t mask = 0x17a458eb;
    for (unsigned k=0;k<4;++k) pool[k] = 0x12345678+k;
    cached[0] = 0;
    _mm_sfence();
    const uint64_t deadline = GetTickCount64() + 10000;
    do {
        if (!record(pool,cached) || !submit()) return 1;
        if (cached[0] == (pool[0] ^ mask)) break;
        Sleep(10);
    } while (GetTickCount64() < deadline);
    for (unsigned k=0;k<4;++k) CHECK(cached[k] == (pool[k] ^ mask));
    uint32_t* cross = paged + 65536/4-2;
    CHECK(record(cross,cached));
    for (unsigned i = 0; i < 3; ++i) {
        ULONG_PTR targets[] = {pages[i],i==2 ? chunk_pages[0] : pages[400-i]};
        if (XMemMapPhysicalPages(paged, 2, targets) != paged) return 2;
        if (i==2) CHECK(xl_mem_query(paged+65536/4,&info) && !info.home && info.section);
        for (unsigned k=0;k<4;++k) cross[k] = 0xcafe0000 + i*4+k;
        _mm_sfence();
        CHECK(submit()); // same closed list, mapping changed after recording
        for (unsigned k=0;k<4;++k) CHECK(cached[k] == (cross[k] ^ mask));
    }
    auto* alias = (uint32_t*)XMemVirtualAlloc(nullptr, 2*65536, 0x20402000, 0x3, 0x801);
    if (!alias) return 2;
    CHECK(xl_mem_alias(alias, paged, 2));
    CHECK(xl_mem_query(alias, &info) && !(info.kind & XL_MEM_GPU_READ) &&
          info.gpu_access == (XL_MEM_GPU_READ | XL_MEM_GPU_WRITE));
    CHECK(record(alias+65536/4-2,cached) && submit());
    for (unsigned k=0;k<4;++k) CHECK(cached[k] == (cross[k] ^ mask));
    CHECK(xl_mem_alias(alias,nullptr,2));
    CHECK(submit());
    for (unsigned k=0;k<4;++k) CHECK(cached[k] == mask);
    CHECK(VirtualFree(alias,0,MEM_RELEASE));
    CHECK(record(pool,cross) && submit());
    for (unsigned k=0;k<4;++k) CHECK(cross[k] == (pool[k] ^ mask));
    CHECK(XMemMapPhysicalPages(paged+65536/4,1,nullptr) == paged+65536/4);
    cross[0]=cross[1]=0x11223344;
    CHECK(submit());
    CHECK(cross[0]==0x11223344 && cross[1]==0x11223344);
    CHECK(g.allocator->Reset() == S_OK);
    CHECK(VirtualFree(paged, 0, MEM_RELEASE));
    CHECK(XMemFreePhysicalPages(pages.size(), pages.data()));
    CHECK(VirtualFree(pool, 0, MEM_RELEASE));
    CHECK(VirtualFree(cached, 0, MEM_RELEASE));
    CHECK(XMemFreePhysicalPages(chunk_pages.size(), chunk_pages.data()));
    g.pipeline->Release();
    g.signature->Release();
    printf("global window: BAR, pinned RAM, cross-page vector, group and chunk remaps, alias and a hole on recorded lists: %d failed checks\n", g_failed);
    return g_failed ? 1 : 0;
}


// xmem_vram_test --root-far (translator 132, src\shader\README.md "Root views past their run (132)"). A root SRV at
// A + 0xffe0 of a page-mapped range whose pages P0 (at A) and P2 (at A + 64 KiB) are not neighbours in their home: the
// bind resolves 32 bytes (the run ends with P0); P1, P0's neighbour in the home, is mapped elsewhere and holds a marker.
// Four lanes copy 64 bytes of the view (root_far.hlsl): 32 from P0 through the host view, 32 from P2 through the
// directory. (a) P2's bytes were written by the GPU earlier in the same list; (b) P2 remapped to another page between two
// submissions of one closed list; (c) P2 unmapped: 0. Control XL_ROOT_FAR=direct (compute not routed): the host view
// reads P1's marker, the first wrong dword at +32 (the room).
static int root_far_test(Gpu& g, const char* path) {
    FILE* file = nullptr;
    if (fopen_s(&file, path, "rb") || !file) return 2;
    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    rewind(file);
    if (size <= 0 || size > 65536) { fclose(file); return 2; }
    std::vector<uint8_t> code(size);
    const bool read = fread(code.data(), 1, size, file) == (size_t)size;
    fclose(file);
    if (!read) return 2;
    D3D12_ROOT_PARAMETER1 p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants.Num32BitValues = 4;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.pParameters = p;
    rs.Desc_1_1.NumParameters = 2;
    ID3DBlob* blob = nullptr;
    CHECK_HR(D3D12SerializeVersionedRootSignature(&rs, &blob, nullptr));
    CHECK_HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&g.signature)));
    blob->Release();
    // The program as an offline pipeline: the ACO cook xdxc appends to its container (part ACCC: XPSF with the packet,
    // the code and the stage metadata), the title's form of this root view (NUM_RECORDS -1, OOB_SELECT 3, the address
    // words as bound). The container's own native code builds the descriptor with the stride bit in word 1 and
    // OOB_SELECT 1, which the translator keeps on the direct path by name (src\shader\README.md, "Root views past their
    // run (132)"); as xshader offline --accc does.
    auto u32 = [&](size_t o) {
        uint32_t v = 0;
        if (o + 4 <= code.size()) memcpy(&v, code.data() + o, 4);
        return v;
    };
    void* parts[8]{};
    UINT part_bytes[8]{};
    for (uint32_t i = 0, n = u32(28); u32(0) == 0x43425844 && i < n && i < 64; i++) {
        const uint32_t o = u32(32 + 4 * i), bytes = u32(o + 4);
        if (u32(o) != 0x43434341 || o + 8ull + bytes > code.size() || u32(o + 8) != 0x58505346) continue;
        for (uint32_t k = 0, count = u32(o + 16); k < count && k < 64; k++) {
            const uint32_t type = u32(o + 24 + 16 * k), at = u32(o + 28 + 16 * k), size = u32(o + 32 + 16 * k);
            if (type < 8 && at + (uint64_t)size <= bytes) parts[type] = code.data() + o + 8 + at, part_bytes[type] = size;
        }
    }
    if (!parts[0] || !parts[6] || !parts[7]) { printf("root far: %s has no ACO cook\n", path); return 2; }
    D3D12XBOX_DESERIALIZE_COMPUTE_PIPELINE_STATE cd{};
    cd.pRootSignature = g.signature;
    cd.pPacket = parts[0];
    cd.PacketSize = part_bytes[0];
    cd.CS.pGpuInstructions = parts[6];
    cd.CS.GpuInstructionsSize = part_bytes[6];
    cd.CS.pMetaData = parts[7];
    cd.CS.MetaDataSize = part_bytes[7];
    CHECK_HR(g.device->DeserializeComputePipelineStateX(&cd, IID_GRAPHICS_PPV_ARGS(&g.pipeline)));
    auto* paged = (uint32_t*)XMemVirtualAlloc(nullptr, 2 * 65536, 0x20402000, 0x23, 0x2004);
    auto* other = (uint32_t*)XMemVirtualAlloc(nullptr, 65536, 0x20402000, 0x23, 0x2004);
    auto* cached = (uint32_t*)XMemVirtualAlloc(nullptr, 4ull << 20, 0x20003000, 0x183, 0x22004);
    if (!paged || !other || !cached) return 2;
    // 512 pages: one page group whose home holds them in order (P1 follows P0 there). A PAGED_SHARED placeholder stores
    // FRESH pages by address in its range home (P0 and P2 would lie together there: room past 64 KiB, nothing to test);
    // pages that were used before stay in their group, as in the title's runs of one page. So the four are touched first.
    auto pages = pages_take(512);
    if (pages.size() != 512) return 2;
    for (unsigned k = 0; k < 4; ++k) {
        if (!xl_mem_page_here(pages[k])) return 2;
    }
    ULONG_PTR run[] = {pages[0], pages[2]};
    if (XMemMapPhysicalPages(paged, 2, run) != paged || XMemMapPhysicalPages(other, 1, &pages[1]) != other) return 2;
    uint32_t* view = paged + 0xffe0 / 4;
    uint32_t* source = cached + (1u << 20) / 4;
    for (unsigned k = 0; k < 8; ++k) view[k] = 0xa0000000u + k;               // P0's last 32 bytes
    for (unsigned k = 0; k < 16384; ++k) other[k] = 0x5a5a0000u + k;          // P1: the marker
    for (unsigned k = 0; k < 16; ++k) source[k] = 0xc0000000u + k, cached[k] = 0;
    for (unsigned k = 0; k < 8; ++k) paged[16384 + k] = 0xeeeeeeeeu;          // P2 before the GPU write
    _mm_sfence();
    auto record = [&](bool write) {
        if (FAILED(g.allocator->Reset()) || FAILED(g.list->Reset(g.allocator, nullptr))) return false;
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetPipelineState(g.pipeline);
        g.list->SetComputeRootShaderResourceView(1, reinterpret_cast<UINT64>(view));
        if (write) {   // (a) the GPU writes P2's first 32 bytes (and 32 more) before the read
            const UINT64 args[] = {(UINT64)(uintptr_t)source, (UINT64)(uintptr_t)(paged + 16384)};
            g.list->SetComputeRoot32BitConstants(0, 4, args, 0);
            g.list->Dispatch(1, 1, 1);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            g.list->ResourceBarrier(1, &b);
        }
        const UINT64 args[] = {0, (UINT64)(uintptr_t)cached};
        g.list->SetComputeRoot32BitConstants(0, 4, args, 0);
        g.list->Dispatch(1, 1, 1);
        return SUCCEEDED(g.list->Close());
    };
    auto submit = [&]() {
        ID3D12CommandList* lists[] = {g.list};
        g.queue->ExecuteCommandLists(1, lists);
        if (FAILED(g.queue->Signal(g.fence, ++g.value)) || FAILED(g.fence->SetEventOnCompletion(g.value, g.event))) return false;
        return WaitForSingleObject(g.event, 5000) == WAIT_OBJECT_0 && g.fence->GetCompletedValue() == g.value;
    };
    // the first dword of the 16 read that differs from `expect` (16: none), by its byte offset from the view
    auto first_wrong = [&](const char* what, const uint32_t (&expect)[16]) {
        unsigned k = 0;
        while (k < 16 && cached[k] == expect[k]) ++k;
        printf("root far %s: %s", what, k == 16 ? "all 16 dwords right\n" : "first wrong dword at +");
        if (k < 16) printf("%u (read %#010x, want %#010x)\n", k * 4, cached[k], expect[k]);
        return k;
    };
    uint32_t want[16];
    for (unsigned k = 0; k < 8; ++k) want[k] = 0xa0000000u + k, want[8 + k] = 0xc0000000u + k;
    // the pipeline is built on the layer's builder threads: dispatches recorded before it is ready are left out by name
    // (as global_window_test, record and submit until the destination shows the first dword, at most 10 s)
    const uint64_t deadline = GetTickCount64() + 10000;
    do {
        if (!record(true) || !submit()) return 1;
        if (cached[0] == want[0]) break;
        Sleep(10);
    } while (GetTickCount64() < deadline);
    CHECK(first_wrong("(a) P2 written by the GPU earlier in the list", want) == 16);
    // (b) one closed list, P2 remapped to another page between its submissions
    for (unsigned k = 0; k < 16; ++k) cached[k] = 0;
    CHECK(record(false) && submit());
    CHECK(first_wrong("(b) before the remap", want) == 16);
    CHECK(XMemMapPhysicalPages(paged + 16384, 1, &pages[3]) == paged + 16384);
    for (unsigned k = 0; k < 8; ++k) paged[16384 + k] = 0xd0000000u + k, want[8 + k] = 0xd0000000u + k;
    _mm_sfence();
    CHECK(submit());
    CHECK(first_wrong("(b) after the remap", want) == 16);
    // (c) P2 unmapped: its dwords read 0
    CHECK(XMemMapPhysicalPages(paged + 16384, 1, nullptr) == paged + 16384);
    for (unsigned k = 0; k < 8; ++k) want[8 + k] = 0;
    CHECK(submit());
    CHECK(first_wrong("(c) P2 unmapped", want) == 16);
    // (d) (rootfar2, Fable audit of rootfar finding 1) a host signature change between the bind and the dispatch: the
    // view's far constants are zero under the new signature (and the host's root view is undefined), so the dispatch is
    // left out by name until the view is bound again ("root view past its run not bound under the host signature"),
    // never run reading title address 0 + o. Then the view bound twice with the same values (the second is not given
    // again, audit finding 3): all 16 dwords right.
    {
        D3D12_ROOT_PARAMETER1 q[3]{};
        q[0] = p[0];
        q[1] = p[1];
        q[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        q[2].Constants.ShaderRegister = 1;
        q[2].Constants.Num32BitValues = 1;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs2 = rs;
        rs2.Desc_1_1.pParameters = q;
        rs2.Desc_1_1.NumParameters = 3;
        ID3DBlob* blob2 = nullptr;
        ID3D12RootSignature* other_signature = nullptr;
        CHECK_HR(D3D12SerializeVersionedRootSignature(&rs2, &blob2, nullptr));
        CHECK_HR(g.device->CreateRootSignature(0, blob2->GetBufferPointer(), blob2->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&other_signature)));
        blob2->Release();
        CHECK(XMemMapPhysicalPages(paged + 16384, 1, &pages[3]) == paged + 16384);
        for (unsigned k = 0; k < 8; ++k) want[8 + k] = paged[16384 + k];
        auto unbound = [&](bool bind_again) {
            if (FAILED(g.allocator->Reset()) || FAILED(g.list->Reset(g.allocator, nullptr))) return false;
            g.list->SetComputeRootSignature(g.signature);
            g.list->SetPipelineState(g.pipeline);
            g.list->SetComputeRootShaderResourceView(1, reinterpret_cast<UINT64>(view));
            g.list->SetComputeRootSignature(other_signature);   // another host signature: the arguments are unset
            g.list->SetComputeRootSignature(g.signature);
            if (bind_again) {
                g.list->SetComputeRootShaderResourceView(1, reinterpret_cast<UINT64>(view));
                g.list->SetComputeRootShaderResourceView(1, reinterpret_cast<UINT64>(view));
            }
            const UINT64 args[] = {0, (UINT64)(uintptr_t)cached};
            g.list->SetComputeRoot32BitConstants(0, 4, args, 0);
            g.list->Dispatch(1, 1, 1);
            return SUCCEEDED(g.list->Close());
        };
        for (unsigned k = 0; k < 16; ++k) cached[k] = 0x77777777u;
        _mm_sfence();
        CHECK(unbound(false) && submit());
        unsigned untouched = 0;
        for (unsigned k = 0; k < 16; ++k) untouched += cached[k] == 0x77777777u;
        printf("root far (d) a signature change without a new bind: %s\n",
               untouched == 16 ? "left out (destination untouched)" : "RAN");
        CHECK(untouched == 16);
        CHECK(unbound(true) && submit());
        CHECK(first_wrong("(d) bound again (twice) after the signature change", want) == 16);
        other_signature->Release();
    }
    CHECK(g.allocator->Reset() == S_OK);
    CHECK(XMemMapPhysicalPages(paged, 1, nullptr) == paged && XMemMapPhysicalPages(other, 1, nullptr) == other);
    CHECK(VirtualFree(paged, 0, MEM_RELEASE) && VirtualFree(other, 0, MEM_RELEASE) && VirtualFree(cached, 0, MEM_RELEASE));
    CHECK(XMemFreePhysicalPages(pages.size(), pages.data()));
    g.pipeline->Release();
    g.signature->Release();
    printf("root far: %d failed checks\n", g_failed);
    return g_failed ? 1 : 0;
}

// xmem_vram_test --global-window-flight (branch site4, 2026-12-04; d3d12_xs README "Raw-window directory: publication
// without a wait"). The raw-window directory is published while lists that read earlier directories are in flight on
// several queues, and the submitting thread never waits for them.
// Two of three direct queues are HELD by a GPU Wait of the test (a title fence the test signals from the CPU). Every
// round maps another physical page at the same title address (a directory change; the pages lie in different 2 MiB
// chunks, so buffers, their home slots and the directory's own chunk views come and go), writes a marker through it
// and submits a list that copies the marker (console fixture, global_window.hlsl): rounds go to the held queues and
// to the free one in turn. Queue A's rounds re-record ONE list object on a fresh allocator each time (its table
// header is given up while its execution is in flight); queue B's rounds are lists of their own (headers held side by
// side). Asserted:
//   - no ExecuteCommandLists takes longer than 1 s and the directory counts no wait (before: the second publication
//     waited 5 s for the held queue's reader and ended the process);
//   - the free queue's list reads the page of its own round at once;
//   - the held lists have not run; after their queue is released each one read the page of ITS round (the directory
//     of its own submission), although up to 35 directories were published behind it;
//   - headers, home slots and chunk views were released behind their readers (counted), and everything is back at
//     zero when the lists are gone (no leak);
//   - a CPU wait of ours that runs out on a held queue (a drain, 2 s) names the queue's blocker: the title's own Wait;
//     and so does the module's own check for queues without progress, without any wait of ours.
// Both with a private descriptor heap per allocator (no view heap bound) and in a title heap shared by every list.
//   - lists cut at a wait (two host lists per execution) read one directory in both parts although another thread
//     changes it between them, and no submission waits for the first part.
// Controls (build.cmd; each must fail with "read another directory"): XL_RAW_TEST_EARLY=1 (a header and its directory
// copy are reused while their readers are in flight), =2 (a home slot is given another buffer while batches that may
// read it are in flight), =4 (a later part of a cut list takes the directory as it is then), =8 (home slots that leave
// the directory between the parts of a cut list are not pinned). None frees memory early: the control reads wrong
// bytes, never a freed buffer.
static int global_pipeline(Gpu& g, const char* path) {
    FILE* file = nullptr;
    if (fopen_s(&file, path, "rb") || !file) return 2;
    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    rewind(file);
    if (size <= 0 || size > 65536) { fclose(file); return 2; }
    std::vector<uint8_t> code(size);
    const bool read = fread(code.data(), 1, size, file) == (size_t)size;
    fclose(file);
    if (!read) return 2;
    D3D12_ROOT_PARAMETER1 p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants.Num32BitValues = 4;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.pParameters = p;
    rs.Desc_1_1.NumParameters = 2;
    ID3DBlob* blob = nullptr;
    CHECK_HR(D3D12SerializeVersionedRootSignature(&rs, &blob, nullptr));
    CHECK_HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&g.signature)));
    blob->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = g.signature;
    cd.CS = {code.data(), code.size()};
    CHECK_HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&g.pipeline)));
    return 0;
}
static int global_flight_test(Gpu& g, const char* path) {
    typedef uint64_t (*CounterFn)(const char*);
    const CounterFn counter = (CounterFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    if (!counter || counter("raw_waits") == ~0ull || counter("stall_parked_title") == ~0ull) return 2;
    setvbuf(stdout, nullptr, _IONBF, 0);   // (a run the launcher has to end must still show how far it got)
    if (const int made = global_pipeline(g, path)) return made;
    const uint32_t mask = 0x17a458eb, untouched = 0xdeadbeef;
    const unsigned kRounds = 30, kLate = 6, kChunks = 4;
    auto* cached = (uint32_t*)XMemVirtualAlloc(nullptr, 4ull << 20, 0x20003000, 0x183, 0x22004);
    auto* paged = (uint32_t*)XMemVirtualAlloc(nullptr, 2 * 65536, 0x20402000, 0x23, 0x2004);
    if (!cached || !paged) return 2;
    // 128 pages in one call: below a page group (256), so they come from single 2 MiB chunks (32 pages each).
    std::vector<ULONG_PTR> all = pages_take(32 * kChunks);
    // The range has a home of its own that takes the first fresh page mapped at each of its two addresses (xmem's range
    // homes): two pages are spent on that, so that every page mapped there afterwards stays in its chunk.
    if (all.size() < 8 || XMemMapPhysicalPages(paged, 2, all.data()) != paged) return 2;
    // The chunk of each other page, as the graphics module names it (xl_mem_info.page / 32), by mapping it once.
    std::vector<std::pair<uint32_t, std::vector<ULONG_PTR>>> by_chunk;
    for (size_t i = 2; i < all.size(); ++i) {
        ULONG_PTR page = all[i];
        xl_mem_info info{};
        if (XMemMapPhysicalPages(paged, 1, &page) != paged || !xl_mem_query(paged, &info) || info.home || !info.section) {
            printf("global window flight: a physical page is not a page of a single chunk (page %#llx: home %u, section %p, "
                   "state %u, class %u, physical page %u)\n",
                   (unsigned long long)page, info.home, (void*)info.section, info.state, info.cls, info.page);
            return 2;
        }
        size_t c = 0;
        while (c < by_chunk.size() && by_chunk[c].first != info.page / 32) c++;
        if (c == by_chunk.size()) by_chunk.push_back({info.page / 32, {}});
        by_chunk[c].second.push_back(page);
    }
    const unsigned rounds_all = 2 * (kRounds + kLate + 3) + 1;
    // The order of use: round-robin over the first three chunks, so a page's chunk differs from its neighbours'.
    std::vector<ULONG_PTR> order;
    for (size_t i = 0; by_chunk.size() >= 3 && order.size() < rounds_all; ++i) {
        if (i >= by_chunk[0].second.size() || i >= by_chunk[1].second.size() || i >= by_chunk[2].second.size()) break;
        for (size_t c = 0; c < 3; ++c) order.push_back(by_chunk[c].second[i]);
    }
    if (order.size() < rounds_all) {
        printf("global window flight: the physical pages do not lie in three chunks with room (%zu chunks, %zu pages usable)\n",
               by_chunk.size(), order.size());
        return 2;
    }
    unsigned taken = 0;
    auto next_page = [&]() { return order[taken++]; };   // another physical page, of another chunk than the one before
    ID3D12CommandQueue* q[3]{};
    ID3D12Fence *hold[2]{}, *done[3]{};
    UINT64 done_value[3]{}, hold_value = 0;
    D3D12XBOX_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    for (auto& queue : q) CHECK_HR(g.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&queue)));
    for (auto& f : hold) CHECK_HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&f)));
    for (auto& f : done) CHECK_HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&f)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    auto record = [&](ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator, ID3D12DescriptorHeap* heap,
                      const void* src, void* dst) {
        const UINT64 args[] = {(UINT64)(uintptr_t)src, (UINT64)(uintptr_t)dst};
        if (FAILED(list->Reset(allocator, nullptr))) return false;
        if (heap) list->SetDescriptorHeaps(1, &heap);
        list->SetComputeRootSignature(g.signature);
        list->SetComputeRoot32BitConstants(0, 4, args, 0);
        auto* fields = static_cast<UINT64*>(static_cast<ID3D12GraphicsCommandList8*>(list)->AllocateFromCommandAllocatorX(72, 16));
        if (!fields) return false;
        fields[0] = args[0];
        fields[3] = args[1];
        fields[8] = args[0];
        _mm_sfence();
        list->SetComputeRootShaderResourceView(1, reinterpret_cast<UINT64>(fields));
        list->SetPipelineState(g.pipeline);
        list->Dispatch(1, 1, 1);
        return SUCCEEDED(list->Close());
    };
    auto finish = [&](unsigned qi, DWORD ms) {
        if (FAILED(q[qi]->Signal(done[qi], ++done_value[qi])) ||
            FAILED(done[qi]->SetEventOnCompletion(done_value[qi], g.event))) return false;
        return WaitForSingleObject(g.event, ms) == WAIT_OBJECT_0 && done[qi]->GetCompletedValue() >= done_value[qi];
    };
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    double slowest_ms = 0;
    auto execute = [&](unsigned qi, ID3D12GraphicsCommandList* list) {
        LARGE_INTEGER from, to;
        ID3D12CommandList* lists[] = {list};
        QueryPerformanceCounter(&from);
        q[qi]->ExecuteCommandLists(1, lists);
        QueryPerformanceCounter(&to);
        slowest_ms = (std::max)(slowest_ms, (to.QuadPart - from.QuadPart) * 1000.0 / frequency.QuadPart);
    };
    // Until the fixture's pipeline is built and the pools are open: the free queue copies a marker.
    {
        ULONG_PTR page = next_page();
        if (XMemMapPhysicalPages(paged, 1, &page) != paged) return 2;
        xl_mem_info info{};
        CHECK(xl_mem_query(paged, &info) && !info.home && info.section);   // a page of a chunk, not of a home
        for (unsigned k = 0; k < 4; ++k) paged[k] = 0x0badf00d + k;
        cached[0] = 0;
        _mm_sfence();
        const uint64_t deadline = GetTickCount64() + 10000;
        do {
            if (FAILED(g.allocator->Reset()) || !record(g.list, g.allocator, nullptr, paged, cached)) return 1;
            execute(2, g.list);
            if (!finish(2, 5000)) return 1;
            if (cached[0] == (paged[0] ^ mask)) break;
            Sleep(10);
        } while (GetTickCount64() < deadline);
        if (cached[0] != (paged[0] ^ mask)) { printf("global window flight: the fixture never ran\n"); return 1; }
    }
    struct Flying { unsigned round, queue; uint32_t* dst; uint32_t marker; };
    unsigned other_directory = 0, slot = 4;   // 64-byte destination slots in the cached pool
    for (unsigned mode = 0; mode < 2; ++mode) {
        ID3D12DescriptorHeap* heap = nullptr;
        if (mode) {
            D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
            CHECK_HR(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&heap)));
        }
        const uint64_t waits0 = counter("raw_waits"), cpu_raw0 = counter("cpu_waits_raw"), cpu_own0 = counter("cpu_waits_own"),
                       published0 = counter("raw_publications"), behind_h0 = counter("raw_behind_headers"),
                       behind_s0 = counter("raw_behind_slots"), behind_c0 = counter("raw_behind_chunks"),
                       refused0 = counter("raw_refused"), parked0 = counter("stall_parked_title"),
                       timeouts0 = counter("cpu_wait_timeouts");
        slowest_ms = 0;
        ++hold_value;
        CHECK_HR(q[0]->Wait(hold[0], hold_value));   // queues A and B are parked until the test signals
        CHECK_HR(q[1]->Wait(hold[1], hold_value));
        std::vector<ID3D12CommandAllocator*> allocators;
        std::vector<ID3D12GraphicsCommandList*> lists;
        ID3D12GraphicsCommandList* shared = nullptr;
        std::vector<Flying> flying;
        unsigned wrong_now = 0;
        auto round = [&](unsigned r, unsigned qi) {
            ULONG_PTR page = next_page();
            if (XMemMapPhysicalPages(paged, 1, &page) != paged) return false;
            const uint32_t marker = 0x5a000000u | (mode << 20) | (r << 8);
            for (unsigned k = 0; k < 4; ++k) paged[k] = marker + k;
            uint32_t* dst = cached + 16 * slot++;
            for (unsigned k = 0; k < 4; ++k) dst[k] = untouched;
            _mm_sfence();
            ID3D12GraphicsCommandList* list = g.list;
            if (qi == 2) {
                if (FAILED(g.allocator->Reset()) || !record(g.list, g.allocator, heap, paged, dst)) return false;
            } else {
                ID3D12CommandAllocator* allocator = nullptr;
                if (FAILED(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&allocator)))) return false;
                allocators.push_back(allocator);
                ID3D12GraphicsCommandList*& mine = qi == 0 ? shared : lists.emplace_back(nullptr);
                if (!mine) {
                    if (FAILED(g.device->CreateCommandListX(&ld, allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&mine)))) return false;
                    mine->Close();
                }
                list = mine;
                if (!record(list, allocator, heap, paged, dst)) return false;   // (queue A: the one list, re-recorded)
            }
            execute(qi, list);
            if (qi == 2 || !hold[qi]) {
                if (!finish(qi, 5000)) return false;
                for (unsigned k = 0; k < 4; ++k) wrong_now += dst[k] != ((marker + k) ^ mask);
            } else {
                flying.push_back({r, qi, dst, marker});
            }
            return true;
        };
        bool ran = true;
        for (unsigned r = 0; ran && r < kRounds; ++r) ran = round(r, r % 3);
        CHECK(ran);
        unsigned started = 0;
        for (const Flying& f : flying) started += f.dst[0] != untouched;
        const uint64_t peak = counter("raw_peak_headers"), held_now = counter("raw_headers");
        printf("global window flight (%s): %u directories published in %u rounds, %zu lists in flight on two held queues "
               "(%u of them ran early), slowest ExecuteCommandLists %.2f ms; directory waits %llu, CPU waits of the "
               "directory %llu, of site 4 %llu; table headers held %llu (peak %llu); the free queue read another "
               "directory in %u words\n",
               mode ? "one title heap" : "private heaps", (unsigned)(counter("raw_publications") - published0), kRounds,
               flying.size(), started, slowest_ms, (unsigned long long)(counter("raw_waits") - waits0),
               (unsigned long long)(counter("cpu_waits_raw") - cpu_raw0), (unsigned long long)(counter("cpu_waits_own") - cpu_own0),
               (unsigned long long)held_now, (unsigned long long)peak, wrong_now);
        CHECK(started == 0);
        CHECK(slowest_ms < 1000.0);
        CHECK(counter("raw_waits") == waits0 && counter("cpu_waits_raw") == cpu_raw0 && counter("cpu_waits_own") == cpu_own0);
        CHECK(counter("raw_publications") - published0 >= kRounds);
        CHECK(counter("raw_refused") == refused0);
        CHECK(held_now >= kRounds / 3 * 2);   // every list in flight keeps its header: 10 given up by the one list, 10 held
        CHECK(wrong_now == 0);
        if (!mode) {
            // A CPU wait of ours on the held queues runs out (the harness' drain, 2 s): the report names the blocker.
            XsMemSettle();
            const uint64_t parked = counter("stall_parked_title") - parked0;
            printf("global window flight: a drain of the held queues timed out (%llu CPU waits ran out); the stall report "
                   "named a title Wait as the blocker of %llu queues\n",
                   (unsigned long long)(counter("cpu_wait_timeouts") - timeouts0), (unsigned long long)parked);
            CHECK(counter("cpu_wait_timeouts") > timeouts0);
            CHECK(parked >= 1);
            // The same without any wait of ours: a queue without progress for XL_STALL_REPORT_S (1 here, set by the
            // launcher; default 10) is reported by the module's own check.
            for (const ULONGLONG until = GetTickCount64() + 20000; !counter("stall_idle_reports") && GetTickCount64() < until;) {
                Sleep(50);
            }
            printf("global window flight: queues without progress reported by the module's check: %llu\n",
                   (unsigned long long)counter("stall_idle_reports"));
            CHECK(counter("stall_idle_reports") >= 1);
        }
        auto verify = [&](unsigned qi) {
            unsigned wrong = 0;
            for (const Flying& f : flying) {
                if (f.queue != qi) continue;
                bool same = true;
                for (unsigned k = 0; k < 4; ++k) same = same && f.dst[k] == ((f.marker + k) ^ mask);
                if (!same) {
                    if (wrong++ < 4) {
                        printf("  round %u on queue %c read %08x %08x, its own page holds %08x %08x\n", f.round, 'A' + qi,
                               f.dst[0] ^ mask, f.dst[1] ^ mask, f.marker, f.marker + 1);
                    }
                }
            }
            return wrong;
        };
        // Queue B is released: its lists read the directory of their own submission. Queue A stays held.
        hold[1]->Signal(hold_value);
        CHECK(finish(1, 10000));
        const unsigned wrong_b = verify(1);
        unsigned a_started = 0;
        for (const Flying& f : flying) a_started += f.queue == 0 && f.dst[0] != untouched;
        CHECK(a_started == 0);
        // More directories while queue A's lists are still in flight (queue B and the free queue, both read at once).
        ID3D12Fence* const held_b = hold[1];
        hold[1] = nullptr;
        ran = true;
        for (unsigned r = 0; ran && r < kLate; ++r) ran = round(kRounds + r, 1 + r % 2);
        hold[1] = held_b;
        CHECK(ran);
        CHECK(wrong_now == 0);
        hold[0]->Signal(hold_value);
        CHECK(finish(0, 10000));
        const unsigned wrong_a = verify(0);
        other_directory += wrong_a + wrong_b + wrong_now;
        printf("global window flight (%s): in-flight lists that read another directory than their submission's: queue A "
               "%u of %u, queue B %u of %u; released behind their readers: %llu headers, %llu home slots, %llu chunk "
               "views; binds refused %llu\n",
               mode ? "one title heap" : "private heaps", wrong_a, kRounds / 3, wrong_b, kRounds / 3,
               (unsigned long long)(counter("raw_behind_headers") - behind_h0),
               (unsigned long long)(counter("raw_behind_slots") - behind_s0),
               (unsigned long long)(counter("raw_behind_chunks") - behind_c0),
               (unsigned long long)(counter("raw_refused") - refused0));
        CHECK(wrong_a == 0 && wrong_b == 0);
        CHECK(counter("raw_behind_headers") - behind_h0 >= kRounds / 3 - 1);
        CHECK(counter("raw_behind_slots") > behind_s0 && counter("raw_behind_chunks") > behind_c0);
        CHECK(counter("raw_waits") == waits0 && counter("cpu_waits_raw") == cpu_raw0);
        // Lists cut at a wait while the directory changes between their parts. Another thread maps one of three pages
        // (of three chunks) at a second address, about every 150 us. Each list reads that address in its first part
        // (before the wait) and in its second (after it): both parts must read ONE directory, whichever it was, so
        // both copies agree, and no submission waits for the first part. Before the gate of the second part is opened,
        // a list on another queue publishes the directory once more: a home slot that left the directory between the
        // parts must not have been given to the page mapped now (controls XL_RAW_TEST_EARLY=4, =8).
        unsigned two_directories = 0;
        {
            static volatile UINT64 gate, written;
            uint32_t* churn = paged + 65536 / 4;
            ULONG_PTR x[3] = {next_page(), next_page(), next_page()};
            for (unsigned i = 0; i < 3; ++i) {
                CHECK(XMemMapPhysicalPages(churn, 1, &x[i]) == churn);
                for (unsigned k = 0; k < 4; ++k) churn[k] = (0x77000000u | (mode << 20) | (i << 8)) + k;
            }
            _mm_sfence();
            std::atomic<bool> stop{false};
            std::thread remapper([&] {
                LARGE_INTEGER from, now;
                for (unsigned i = 0; !stop.load(std::memory_order_relaxed); ++i) {
                    XMemMapPhysicalPages(churn, 1, &x[i % 3]);
                    QueryPerformanceCounter(&from);
                    do {
                        QueryPerformanceCounter(&now);
                    } while ((now.QuadPart - from.QuadPart) * 1000000 / frequency.QuadPart < 150);
                }
            });
            ID3D12CommandAllocator* extra_allocator = nullptr;
            ID3D12GraphicsCommandList* extra = nullptr;
            CHECK_HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&extra_allocator)));
            CHECK_HR(g.device->CreateCommandListX(&ld, extra_allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&extra)));
            extra->Close();
            const uint64_t kept0 = counter("raw_parts_kept"), cut0 = counter("cut_lists_submitted"), w0 = counter("raw_waits");
            uint32_t *dst_a = cached + 16 * slot++, *dst_b = cached + 16 * slot++, *dst_x = cached + 16 * slot++;
            const unsigned kCuts = 200;
            unsigned strangers = 0;
            bool cut_ok = true;
            for (unsigned it = 0; cut_ok && it < kCuts; ++it) {
                dst_a[0] = dst_b[0] = untouched;
                _mm_sfence();
                cut_ok = SUCCEEDED(g.allocator->Reset()) && SUCCEEDED(g.list->Reset(g.allocator, nullptr));
                if (!cut_ok) break;
                if (heap) g.list->SetDescriptorHeaps(1, &heap);
                g.list->SetComputeRootSignature(g.signature);
                auto* fields = static_cast<UINT64*>(static_cast<ID3D12GraphicsCommandList8*>(g.list)->AllocateFromCommandAllocatorX(72, 16));
                if (!fields) { cut_ok = false; break; }
                fields[0] = fields[8] = (UINT64)(uintptr_t)churn;
                fields[3] = (UINT64)(uintptr_t)dst_a;
                _mm_sfence();
                g.list->SetComputeRootShaderResourceView(1, reinterpret_cast<UINT64>(fields));
                g.list->SetPipelineState(g.pipeline);
                const UINT64 first_part[] = {(UINT64)(uintptr_t)churn, (UINT64)(uintptr_t)dst_a};
                g.list->SetComputeRoot32BitConstants(0, 4, first_part, 0);
                g.list->Dispatch(1, 1, 1);
                // (a write after work, then a wait: where the layer cuts the host list, xs_cut.cpp)
                g.list->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&written, it + 1, D3D12XBOX_FLUSH_NONE,
                                                     D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
                g.list->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&gate, D3D12_COMPARISON_FUNC_GREATER_EQUAL, it + 1,
                                        D3D12XBOX_WAIT_FLAG_NONE);
                const UINT64 second_part[] = {(UINT64)(uintptr_t)churn, (UINT64)(uintptr_t)dst_b};
                g.list->SetComputeRoot32BitConstants(0, 4, second_part, 0);
                g.list->Dispatch(1, 1, 1);
                cut_ok = SUCCEEDED(g.list->Close());
                if (!cut_ok) break;
                execute(2, g.list);   // the first part runs; the second is parked at its gate
                // The first part has completed (its write is done): from here on only the second part reads what the
                // execution's directory names, and the other thread has had time to map another page.
                for (const ULONGLONG until = GetTickCount64() + 2000; written != it + 1 && GetTickCount64() < until;) {
                    SwitchToThread();
                }
                cut_ok = written == it + 1 && SUCCEEDED(extra_allocator->Reset()) &&
                         record(extra, extra_allocator, heap, paged, dst_x);
                if (!cut_ok) break;
                execute(1, extra);    // the directory once more (as the other thread has it by now)
                cut_ok = finish(1, 5000);
                gate = it + 1;        // the gate opens: the second part runs
                cut_ok = cut_ok && finish(2, 5000);
                const uint32_t a = dst_a[0] ^ mask, b = dst_b[0] ^ mask;
                const bool known = (a & 0xfffff0ff) == (0x77000000u | (mode << 20)) && (a >> 8 & 15) < 3;
                strangers += !known;
                if (a != b) {
                    if (two_directories++ < 4) {
                        printf("  cut list %u: its first part read %08x, its second %08x at the same address\n", it, a, b);
                    }
                }
            }
            stop = true;
            remapper.join();
            CHECK(cut_ok);
            printf("global window flight (%s): %u lists cut at a wait while another thread remapped a page they read: "
                   "executions of cut lists %llu, later parts that kept their first part's directory across a change "
                   "%llu, cut lists whose parts read two directories %u, first parts that read neither page %u, "
                   "directory waits %llu, slowest ExecuteCommandLists %.2f ms\n",
                   mode ? "one title heap" : "private heaps", kCuts, (unsigned long long)(counter("cut_lists_submitted") - cut0),
                   (unsigned long long)(counter("raw_parts_kept") - kept0), two_directories, strangers,
                   (unsigned long long)(counter("raw_waits") - w0), slowest_ms);
            CHECK(counter("cut_lists_submitted") - cut0 >= kCuts);
            CHECK(counter("raw_parts_kept") > kept0);   // (a change did fall between two parts)
            CHECK(two_directories == 0);   // (a first part that read neither page saw the address between two mappings)
            CHECK(counter("raw_waits") == w0 && slowest_ms < 1000.0);
            other_directory += two_directories;
            CHECK(XMemMapPhysicalPages(churn, 1, nullptr) == churn);
            extra->Release();
            extra_allocator->Release();
        }
        // Everything has run: the lists and allocators go, and with them every header, buffer and chunk view.
        CHECK(finish(2, 5000));
        if (shared) shared->Release();
        for (auto* l : lists) l->Release();
        for (auto* a : allocators) a->Release();
        CHECK(g.allocator->Reset() == S_OK);
        if (heap) heap->Release();
        XsMemSettle();   // (everything is asked to go; at presents the directory keeps its buffers for a few seconds)
        printf("global window flight (%s): after the lists went: table headers held %llu, directory buffers %llu (%llu "
               "bytes), chunk views %llu, heaps with headers %llu\n",
               mode ? "one title heap" : "private heaps", (unsigned long long)counter("raw_headers"),
               (unsigned long long)counter("raw_buffers"), (unsigned long long)counter("raw_metadata"),
               (unsigned long long)counter("raw_chunks"), (unsigned long long)counter("raw_tables"));
        CHECK(counter("raw_headers") == 0 && counter("raw_buffers") == 0 && counter("raw_metadata") == 0);
        CHECK(counter("raw_chunks") == 0 && counter("raw_tables") == 0);
    }
    CHECK(XMemMapPhysicalPages(paged, 1, nullptr) == paged);
    CHECK(VirtualFree(paged, 0, MEM_RELEASE));
    CHECK(XMemFreePhysicalPages(all.size(), all.data()));
    CHECK(VirtualFree(cached, 0, MEM_RELEASE));
    for (auto* f : hold) f->Release();
    for (auto* f : done) f->Release();
    for (auto* queue : q) queue->Release();
    g.pipeline->Release();
    g.signature->Release();
    printf("global window flight: directories published behind held queues without a wait; lists that read another "
           "directory: %u; %d failed checks\n", other_directory, g_failed);
    return g_failed ? 1 : 0;
}

// xmem_vram_test --global-window-waits (site4 fix round, 2026-12-05; audit of site4: S1-S6). The waits that remain in
// the raw-window directory, the paths the flight fixture does not reach, and the watch:
//   1. S1, the deadlock shape: recording R runs on queue A, parked by a GPU Wait of the test; the directory changes; a
//      second thread executes R again (no Reset): the one wait that remains for a replay. Meanwhile the main thread
//      submits a list that reads the directory on queue B (must return at once and read its own page), waits 1 s and
//      only then releases A. Before S1 the wait held the directory's lock: B's submission stood still behind it until
//      the wait's limit ended the process. Asserted: the wait is counted once (raw_waits_replay), held no queue's
//      submit lock, B's ExecuteCommandLists < 1 s, R's second execution read the new page.
//      Control (build.cmd): XL_RAW_TEST_EARLY=16 (wait with the lock held, as before) with XL_RAW_WAIT_LIMIT_S=3 must
//      end the process by the named failure. --global-window-waits-limit: A is never released; the layer must end the
//      process at XL_RAW_WAIT_LIMIT_S=3 with its named failure (exit 13).
//   2. S4: a remap to the same page keeps the revision; a replay across it waits for nothing.
//   3. S6.3: more recordings than table headers behind a held queue: binds refused by name and counted, no wait, and
//      binds work again after the release.
//   4. S2: one ExecuteCommandLists with 140 lists, empty ones (nothing for the host) between 70 that read the
//      directory: more than 64 parts in one host chunk; every reader reads its page.
//   5. S6.5 and S5: presents without any recording: tables and buffers go after their idle presents, the directory is
//      taken down and no queue fence stays referenced; a recording afterwards activates it again and reads right.
//   6. S3: with XL_RAW_TEST_STALL_MS (set by the launcher) the first submission sleeps inside the directory; the census
//      thread's watch reports it (raw_stuck_reports).
// --global-window-watch-limit (re-audit S3, 2026-12-05): the first submission stays inside the directory for 30 s, the
//   limit is 3 s and the watch's diagnostics never return (XL_RAW_TEST_WATCH_HANG): only the exit the watch armed BEFORE
//   them can end the process, by name (exit 13). Control XL_RAW_TEST_EARLY=32 (no armed exit): the child does not end
//   by the layer.
// --global-window-waits-locked (re-audit S2; XS_WAITS_LOCKED, GPU timing on: the submit path that holds the queue's
//   submit lock): recording R runs on held queue A; R is executed again and right after its prepare (XsTestRawAfterPrepare)
//   the directory changes. The submit path finds under its submit lock that begin would wait, lets the lock go and waits
//   in prepare: a frame point (it takes A's submit lock) taken by the thread that later releases A must return at once.
//   Control XL_RAW_TEST_EARLY=64 (no ready check, begin waits under A's submit lock) with XL_RAW_WAIT_LIMIT_S=3: the
//   frame point stands still, the process ends by the named failure.
static std::atomic<bool> g_hook_armed;
static uint32_t* g_hook_paged;
static ULONG_PTR g_hook_page;
static uint32_t g_hook_marker;
static void after_prepare_hook() {
    if (!g_hook_armed.exchange(false)) return;
    if (XMemMapPhysicalPages(g_hook_paged, 1, &g_hook_page) != g_hook_paged) return;
    for (unsigned k = 0; k < 4; ++k) g_hook_paged[k] = g_hook_marker + k;
    _mm_sfence();
}
static int global_waits_test(Gpu& g, const char* path) {
    typedef uint64_t (*CounterFn)(const char*);
    typedef void (*FramePointFn)();
    const CounterFn counter = (CounterFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    const FramePointFn frame_point = (FramePointFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestFramePoint");
    if (!counter || !frame_point || counter("raw_waits_queue_locked") == ~0ull) return 2;
    setvbuf(stdout, nullptr, _IONBF, 0);
    char env[16];
    const bool never_release = GetEnvironmentVariableA("XS_WAITS_NEVER_RELEASE", env, sizeof env) && env[0] == '1';
    const bool stall_test = GetEnvironmentVariableA("XL_RAW_TEST_STALL_MS", env, sizeof env) && atoi(env) > 0;
    if (const int made = global_pipeline(g, path)) return made;
    const uint32_t mask = 0x17a458eb, untouched = 0xdeadbeef;
    auto* cached = (uint32_t*)XMemVirtualAlloc(nullptr, 4ull << 20, 0x20003000, 0x183, 0x22004);
    auto* paged = (uint32_t*)XMemVirtualAlloc(nullptr, 2 * 65536, 0x20402000, 0x23, 0x2004);
    if (!cached || !paged) return 2;
    std::vector<ULONG_PTR> all = pages_take(40);
    if (all.size() < 40 || XMemMapPhysicalPages(paged, 2, all.data()) != paged) return 2;   // (the range's own home)
    unsigned taken = 2, slot = 4;
    auto map_page = [&](ULONG_PTR page, uint32_t marker) {
        if (XMemMapPhysicalPages(paged, 1, &page) != paged) return false;
        for (unsigned k = 0; k < 4; ++k) paged[k] = marker + k;
        _mm_sfence();
        return true;
    };
    auto fresh_dst = [&]() {
        uint32_t* dst = cached + 16 * slot++;
        for (unsigned k = 0; k < 4; ++k) dst[k] = untouched;
        _mm_sfence();
        return dst;
    };
    auto read_ok = [&](const uint32_t* dst, uint32_t marker) {
        bool same = true;
        for (unsigned k = 0; k < 4; ++k) same = same && dst[k] == ((marker + k) ^ mask);
        return same;
    };
    ID3D12CommandQueue* q[2]{};
    ID3D12Fence *hold = nullptr, *done[2]{};
    UINT64 done_value[2]{}, hold_value = 0;
    D3D12XBOX_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    for (auto& queue : q) CHECK_HR(g.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&queue)));
    CHECK_HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&hold)));
    for (auto& f : done) CHECK_HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&f)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    auto record = [&](ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator, ID3D12DescriptorHeap* heap,
                      const void* src, void* dst) {
        const UINT64 args[] = {(UINT64)(uintptr_t)src, (UINT64)(uintptr_t)dst};
        if (FAILED(list->Reset(allocator, nullptr))) return false;
        if (heap) list->SetDescriptorHeaps(1, &heap);
        list->SetComputeRootSignature(g.signature);
        list->SetComputeRoot32BitConstants(0, 4, args, 0);
        auto* fields = static_cast<UINT64*>(static_cast<ID3D12GraphicsCommandList8*>(list)->AllocateFromCommandAllocatorX(72, 16));
        if (!fields) return false;
        fields[0] = args[0];
        fields[3] = args[1];
        fields[8] = args[0];
        _mm_sfence();
        list->SetComputeRootShaderResourceView(1, reinterpret_cast<UINT64>(fields));
        list->SetPipelineState(g.pipeline);
        list->Dispatch(1, 1, 1);
        return SUCCEEDED(list->Close());
    };
    auto finish = [&](unsigned qi, DWORD ms) {
        if (FAILED(q[qi]->Signal(done[qi], ++done_value[qi])) ||
            FAILED(done[qi]->SetEventOnCompletion(done_value[qi], g.event))) return false;
        return WaitForSingleObject(g.event, ms) == WAIT_OBJECT_0 && done[qi]->GetCompletedValue() >= done_value[qi];
    };
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    auto execute_ms = [&](unsigned qi, UINT n, ID3D12CommandList* const* lists) {
        LARGE_INTEGER from, to;
        QueryPerformanceCounter(&from);
        q[qi]->ExecuteCommandLists(n, lists);
        QueryPerformanceCounter(&to);
        return (to.QuadPart - from.QuadPart) * 1000.0 / frequency.QuadPart;
    };
    auto new_list = [&](ID3D12CommandAllocator** allocator, ID3D12GraphicsCommandList** list) {
        if (FAILED(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(allocator)))) return false;
        if (FAILED(g.device->CreateCommandListX(&ld, *allocator, nullptr, IID_GRAPHICS_PPV_ARGS(list)))) return false;
        (*list)->Close();
        return true;
    };
    // Warm-up: queue B copies a marker until the fixture's pipeline runs (and, with XL_RAW_TEST_STALL_MS, the first
    // submission sleeps inside the directory: the watch must report it).
    const uint64_t stuck0 = counter("raw_stuck_reports");
    {
        if (!map_page(all[taken++], 0x0badf00d)) return 2;
        uint32_t* dst = fresh_dst();
        const uint64_t deadline = GetTickCount64() + 15000;
        do {
            ID3D12CommandList* lists[] = {g.list};
            if (FAILED(g.allocator->Reset()) || !record(g.list, g.allocator, nullptr, paged, dst)) return 1;
            execute_ms(1, 1, lists);
            if (!finish(1, 10000)) return 1;
            if (read_ok(dst, 0x0badf00d)) break;
            Sleep(10);
        } while (GetTickCount64() < deadline);
        if (!read_ok(dst, 0x0badf00d)) { printf("global window waits: the fixture never ran\n"); return 1; }
    }
    if (stall_test) {
        for (const ULONGLONG until = GetTickCount64() + 5000; counter("raw_stuck_reports") == stuck0 && GetTickCount64() < until;) Sleep(50);
        printf("global window waits (S3): a submission held inside the directory (XL_RAW_TEST_STALL_MS) was reported by "
               "the watch %llu times\n", (unsigned long long)(counter("raw_stuck_reports") - stuck0));
        CHECK(counter("raw_stuck_reports") > stuck0);
    }
    if (GetEnvironmentVariableA("XS_WAITS_LOCKED", env, sizeof env) && env[0] == '1') {
        typedef void (*HookFn)(void (*)());
        const HookFn set_hook = (HookFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestRawAfterPrepare");
        if (!set_hook || counter("raw_ready_refusals") == ~0ull) return 2;
        const uint64_t replay0 = counter("raw_waits_replay"), qlocked0 = counter("raw_waits_queue_locked"),
                       ready0 = counter("raw_ready_refusals");
        ID3D12CommandAllocator* ra = nullptr;
        ID3D12GraphicsCommandList* R = nullptr;
        CHECK(new_list(&ra, &R));
        ++hold_value;
        CHECK_HR(q[0]->Wait(hold, hold_value));   // queue A parked until this thread lets it go
        const uint32_t m1 = 0x71000000, m2 = 0x72000000;
        CHECK(map_page(all[taken++], m1));
        uint32_t* dst_r = fresh_dst();
        CHECK(record(R, ra, nullptr, paged, dst_r));
        ID3D12CommandList* rl[] = {R};
        execute_ms(0, 1, rl);                       // in flight, parked
        g_hook_paged = paged;
        g_hook_page = all[taken++];
        g_hook_marker = m2;
        g_hook_armed = true;
        set_hook(after_prepare_hook);               // the change falls between R's prepare and its submission
        double replay_ms = 0;
        std::thread replayer([&] { replay_ms = execute_ms(0, 1, rl); });
        for (const ULONGLONG until = GetTickCount64() + 5000; counter("raw_waits_replay") == replay0 && GetTickCount64() < until;) Sleep(5);
        const bool waiting = counter("raw_waits_replay") == replay0 + 1;
        Sleep(100);
        LARGE_INTEGER from, to;
        QueryPerformanceCounter(&from);
        frame_point();                              // takes A's submit lock
        QueryPerformanceCounter(&to);
        const double point_ms = (to.QuadPart - from.QuadPart) * 1000.0 / frequency.QuadPart;
        Sleep(200);
        CHECK(hold->Signal(hold_value) == S_OK);
        replayer.join();
        set_hook(nullptr);
        CHECK(finish(0, 10000));
        const bool r_right = read_ok(dst_r, m2);
        printf("global window waits (locked): the replay %s; a frame point meanwhile took %.2f ms; waits with A's submit "
               "lock held %llu, submissions that let the submit lock go first %llu; the replay took %.0f ms and read %s\n",
               waiting ? "waited (counted)" : "DID NOT WAIT", point_ms,
               (unsigned long long)(counter("raw_waits_queue_locked") - qlocked0),
               (unsigned long long)(counter("raw_ready_refusals") - ready0), replay_ms,
               r_right ? "the new page" : "ANOTHER PAGE");
        CHECK(waiting && point_ms < 1000.0 && r_right);
        CHECK(counter("raw_waits_queue_locked") == qlocked0 && counter("raw_ready_refusals") > ready0);
        R->Release();
        ra->Release();
        printf("global window waits (locked): %d failed checks\n", g_failed);
        return g_failed ? 1 : 0;
    }
    // 1. S1: the replay wait without the lock (the deadlock shape).
    {
        const uint64_t replay0 = counter("raw_waits_replay"), waits0 = counter("raw_waits"),
                       qlocked0 = counter("raw_waits_queue_locked"), cpu0 = counter("cpu_waits_raw");
        ID3D12CommandAllocator *ra = nullptr, *ba = nullptr;
        ID3D12GraphicsCommandList *R = nullptr, *B = nullptr;
        CHECK(new_list(&ra, &R) && new_list(&ba, &B));
        ++hold_value;
        CHECK_HR(q[0]->Wait(hold, hold_value));   // queue A is parked until the main thread lets it go
        const uint32_t m1 = 0x61000000, m2 = 0x62000000;
        CHECK(map_page(all[taken++], m1));
        uint32_t* dst_r = fresh_dst();
        CHECK(record(R, ra, nullptr, paged, dst_r));
        ID3D12CommandList* rl[] = {R};
        execute_ms(0, 1, rl);                       // in flight, parked; it reads page 1 when it runs
        CHECK(map_page(all[taken++], m2));          // the directory changes
        double replay_ms = 0;
        std::thread replayer([&] { replay_ms = execute_ms(0, 1, rl); });   // R again, no Reset: the replay wait
        for (const ULONGLONG until = GetTickCount64() + 5000; counter("raw_waits_replay") == replay0 && GetTickCount64() < until;) Sleep(5);
        const bool waiting = counter("raw_waits_replay") == replay0 + 1;
        printf("global window waits (S1): a recording executed again across a change behind a held queue %s\n",
               waiting ? "waits (counted)" : "DID NOT WAIT");
        CHECK(waiting);
        if (never_release) {
            // --global-window-waits-limit: nobody lets A go. The layer must end the process at XL_RAW_WAIT_LIMIT_S.
            Sleep(30000);
            printf("global window waits: the layer did not end the process at its wait limit\n");
            TerminateProcess(GetCurrentProcess(), 1);
        }
        uint32_t* dst_b = fresh_dst();
        CHECK(record(B, ba, nullptr, paged, dst_b));
        ID3D12CommandList* bl[] = {B};
        const double b_ms = execute_ms(1, 1, bl);   // another queue, a list that reads the directory, while R waits
        const bool b_done = finish(1, 5000);
        const bool b_right = read_ok(dst_b, m2);
        Sleep(1000);
        CHECK(hold->Signal(hold_value) == S_OK);    // only now: R's first execution runs, the replay goes on
        replayer.join();
        CHECK(finish(0, 10000));
        const bool r_right = read_ok(dst_r, m2);
        printf("global window waits (S1): while the replay waited, queue B's submission took %.2f ms (%s, read %s); the "
               "replay's ExecuteCommandLists %.0f ms and read %s; waits %llu (replay %llu, with a submit lock held %llu), "
               "CPU waits of the directory %llu\n",
               b_ms, b_done ? "done" : "NOT DONE", b_right ? "its page" : "ANOTHER PAGE", replay_ms,
               r_right ? "the new page" : "ANOTHER PAGE", (unsigned long long)(counter("raw_waits") - waits0),
               (unsigned long long)(counter("raw_waits_replay") - replay0),
               (unsigned long long)(counter("raw_waits_queue_locked") - qlocked0),
               (unsigned long long)(counter("cpu_waits_raw") - cpu0));
        CHECK(b_ms < 1000.0 && b_done && b_right);
        CHECK(replay_ms >= 900.0 && replay_ms < 20000.0 && r_right);
        CHECK(counter("raw_waits_replay") == replay0 + 1 && counter("raw_waits") == waits0 + 1);
        CHECK(counter("raw_waits_queue_locked") == qlocked0);
        // 2. S4: another page mapped and the page before mapped back, with no submission between: the mappings changed
        // (a dirty range), the directory did not. A replay across it in flight waits for nothing. (The same page mapped
        // again is no change at all: the paged module drops it before the directory sees it.)
        const uint64_t kept0 = counter("raw_kept_revisions"), pub0 = counter("raw_publications");
        ++hold_value;
        CHECK_HR(q[0]->Wait(hold, hold_value));
        execute_ms(0, 1, rl);                       // R in flight again (reads page 2)
        ULONG_PTR same = all[taken - 1], other = all[taken++];
        CHECK(XMemMapPhysicalPages(paged, 1, &other) == paged);
        CHECK(XMemMapPhysicalPages(paged, 1, &same) == paged);
        const double again_ms = execute_ms(0, 1, rl);
        const uint64_t kept = counter("raw_kept_revisions") - kept0, published = counter("raw_publications") - pub0;
        CHECK(hold->Signal(hold_value) == S_OK);
        CHECK(finish(0, 10000));
        printf("global window waits (S4): another page and back: rebuilds that kept the revision %llu, new "
               "revisions %llu; the replay across it took %.2f ms, waits %llu\n",
               (unsigned long long)kept, (unsigned long long)published, again_ms,
               (unsigned long long)(counter("raw_waits") - waits0 - 1));
        CHECK(kept >= 1 && published == 0);
        CHECK(counter("raw_waits") == waits0 + 1 && again_ms < 1000.0);
        CHECK(read_ok(dst_r, m2));
        R->Release();
        B->Release();
        ra->Release();
        ba->Release();
    }
    // 3. S6.3: more recordings than table headers behind a held queue (one title heap: one table for all).
    ID3D12DescriptorHeap* heap = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    CHECK_HR(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&heap)));
    {
        const uint64_t full0 = counter("raw_header_full"), refused0 = counter("raw_refused"), waits0 = counter("raw_waits");
        const uint32_t m3 = 0x63000000;
        CHECK(map_page(all[taken++], m3));
        ++hold_value;
        CHECK_HR(q[0]->Wait(hold, hold_value));
        const unsigned kBehind = 100, kMore = 40;
        std::vector<ID3D12CommandAllocator*> allocators(kBehind + kMore + 1, nullptr);
        std::vector<ID3D12GraphicsCommandList*> lists(kBehind + kMore + 1, nullptr);
        std::vector<uint32_t*> dsts;
        bool made = true;
        double slowest = 0;
        for (unsigned i = 0; made && i < kBehind; ++i) {
            made = new_list(&allocators[i], &lists[i]) && record(lists[i], allocators[i], heap, paged, fresh_dst());
            ID3D12CommandList* one[] = {lists[i]};
            if (made) slowest = (std::max)(slowest, execute_ms(0, 1, one));
            // The recording ends while its execution is in flight: its header goes behind its reader.
            made = made && SUCCEEDED(lists[i]->Reset(allocators[i], nullptr)) && SUCCEEDED(lists[i]->Close());
        }
        LARGE_INTEGER from, to;
        QueryPerformanceCounter(&from);
        for (unsigned i = kBehind; made && i < kBehind + kMore; ++i) {
            dsts.push_back(fresh_dst());
            made = new_list(&allocators[i], &lists[i]) && record(lists[i], allocators[i], heap, paged, dsts.back());
        }
        QueryPerformanceCounter(&to);
        const double record_ms = (to.QuadPart - from.QuadPart) * 1000.0 / frequency.QuadPart;
        const uint64_t full = counter("raw_header_full") - full0, refused = counter("raw_refused") - refused0;
        printf("global window waits (S6.3): %u recordings behind a held queue, then %u more: table headers peak %llu, "
               "binds refused for none free %llu (refused %llu), %.1f ms for the %u recordings, slowest "
               "ExecuteCommandLists %.2f ms, waits %llu\n",
               kBehind, kMore, (unsigned long long)counter("raw_peak_headers"), (unsigned long long)full,
               (unsigned long long)refused, record_ms, kMore, slowest,
               (unsigned long long)(counter("raw_waits") - waits0));
        CHECK(made);
        CHECK(full >= 1 && refused == full);
        CHECK(record_ms < 2000.0 && slowest < 1000.0 && counter("raw_waits") == waits0);
        CHECK(hold->Signal(hold_value) == S_OK);
        CHECK(finish(0, 10000));
        for (unsigned i = 0; i < kBehind + kMore; ++i) {
            if (lists[i]) lists[i]->Release();
            if (allocators[i]) allocators[i]->Release();
        }
        // After the release a recording binds again (its header free behind the passed readers) and reads its page.
        ID3D12CommandAllocator* a = nullptr;
        ID3D12GraphicsCommandList* l = nullptr;
        uint32_t* dst = fresh_dst();
        const uint64_t refused1 = counter("raw_refused");
        CHECK(new_list(&a, &l) && record(l, a, heap, paged, dst));
        ID3D12CommandList* one[] = {l};
        execute_ms(1, 1, one);
        CHECK(finish(1, 5000));
        printf("global window waits (S6.3): after the release a new recording %s and read %s\n",
               counter("raw_refused") == refused1 ? "bound" : "WAS REFUSED", read_ok(dst, m3) ? "its page" : "ANOTHER PAGE");
        CHECK(counter("raw_refused") == refused1 && read_ok(dst, m3));
        l->Release();
        a->Release();
    }
    // 4. S2: more than 64 parts in one host chunk (empty lists between the readers).
    {
        const uint32_t m4 = 0x64000000;
        CHECK(map_page(all[taken++], m4));
        ID3D12CommandAllocator* a = nullptr;
        CHECK_HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&a)));
        const unsigned kReaders = 70;
        std::vector<ID3D12GraphicsCommandList*> lists(2 * kReaders, nullptr);
        std::vector<ID3D12CommandList*> batch;
        std::vector<uint32_t*> dsts;
        bool made = a != nullptr;
        for (unsigned i = 0; made && i < 2 * kReaders; ++i) {
            made = SUCCEEDED(g.device->CreateCommandListX(&ld, a, nullptr, IID_GRAPHICS_PPV_ARGS(&lists[i])));
            if (!made) break;
            if (i % 2 == 0) {
                made = SUCCEEDED(lists[i]->Close());   // nothing in it: no host list (host_empty)
            } else {
                lists[i]->Close();
                dsts.push_back(fresh_dst());
                made = record(lists[i], a, heap, paged, dsts.back());
            }
            batch.push_back(lists[i]);
        }
        CHECK(made);
        const uint64_t executes0 = counter("host_executes");
        if (made) execute_ms(1, (UINT)batch.size(), batch.data());
        CHECK(finish(1, 5000));
        unsigned wrong = 0;
        for (auto* d : dsts) wrong += !read_ok(d, m4);
        printf("global window waits (S2): one ExecuteCommandLists with %zu lists (%u read the directory, the others are "
               "empty): host calls %llu, readers that read another page %u\n",
               batch.size(), kReaders, (unsigned long long)(counter("host_executes") - executes0), wrong);
        CHECK(wrong == 0 && dsts.size() == kReaders);
        for (auto* l : lists) if (l) l->Release();
        if (a) a->Release();
    }
    // 5. S6.5 and S5: presents without recordings; the directory goes after its idle presents, then comes back.
    {
        CHECK(g.allocator->Reset() == S_OK);
        for (unsigned i = 0; i < 2 * 120 + 8; ++i) frame_point();
        const uint64_t tables = counter("raw_tables"), buffers = counter("raw_buffers"), chunks = counter("raw_chunks"),
                       fences = counter("raw_reader_fences");
        printf("global window waits (S6.5): after %u presents without a recording: heaps with headers %llu, directory "
               "buffers %llu, chunk views %llu, queue fences referenced by readers %llu\n",
               2 * 120 + 8, (unsigned long long)tables, (unsigned long long)buffers, (unsigned long long)chunks,
               (unsigned long long)fences);
        CHECK(tables == 0 && buffers == 0 && chunks == 0 && fences == 0);
        const uint32_t m5 = 0x65000000;
        CHECK(map_page(all[taken++], m5));
        uint32_t* dst = fresh_dst();
        ID3D12CommandList* one[] = {g.list};
        CHECK(record(g.list, g.allocator, heap, paged, dst));
        execute_ms(1, 1, one);
        CHECK(finish(1, 5000));
        printf("global window waits (S6.5): the directory taken down and activated again: a new recording read %s\n",
               read_ok(dst, m5) ? "its page" : "ANOTHER PAGE");
        CHECK(read_ok(dst, m5));
        CHECK(g.allocator->Reset() == S_OK);
    }
    heap->Release();
    XsMemSettle();
    printf("global window waits: after everything went: table headers held %llu, directory buffers %llu, chunk views "
           "%llu, heaps with headers %llu, queue fences referenced by readers %llu\n",
           (unsigned long long)counter("raw_headers"), (unsigned long long)counter("raw_buffers"),
           (unsigned long long)counter("raw_chunks"), (unsigned long long)counter("raw_tables"),
           (unsigned long long)counter("raw_reader_fences"));
    CHECK(counter("raw_headers") == 0 && counter("raw_buffers") == 0 && counter("raw_chunks") == 0);
    CHECK(counter("raw_tables") == 0 && counter("raw_reader_fences") == 0);
    CHECK(XMemMapPhysicalPages(paged, 1, nullptr) == paged);
    CHECK(VirtualFree(paged, 0, MEM_RELEASE));
    CHECK(XMemFreePhysicalPages(all.size(), all.data()));
    CHECK(VirtualFree(cached, 0, MEM_RELEASE));
    hold->Release();
    for (auto* f : done) f->Release();
    for (auto* queue : q) queue->Release();
    g.pipeline->Release();
    g.signature->Release();
    printf("global window waits: %d failed checks\n", g_failed);
    return g_failed ? 1 : 0;
}

// The title launcher gives BAR mappings a low address by disabling bottom-up
// randomization in its child. Exercise exactly that placement policy in this test.
static int launch_global_test(const char* shader, const char* child = "--global-window-child") {
    char exe[MAX_PATH];
    if (!GetModuleFileNameA(nullptr, exe, MAX_PATH)) return 2;
    std::string args = "\"" + std::string(exe) + "\" " + child + " \"" + shader + "\"";
    if (!strcmp(child, "--global-window-flight-child")) SetEnvironmentVariableA("XL_STALL_REPORT_S", "1");
    if (!strcmp(child, "--global-window-waits-child")) {
        SetEnvironmentVariableA("XL_STALL_REPORT_S", "1");
        char v[16];
        // The watch's test (S3): only when no wait limit is given (a 2.5 s stall must stay below it).
        if (!GetEnvironmentVariableA("XL_RAW_WAIT_LIMIT_S", v, sizeof v)) SetEnvironmentVariableA("XL_RAW_TEST_STALL_MS", "2500");
    }
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<unsigned char> storage(bytes);
    STARTUPINFOEXA si{};
    si.StartupInfo.cb = sizeof si;
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) return 2;
    DWORD64 policy = PROCESS_CREATION_MITIGATION_POLICY_BOTTOM_UP_ASLR_ALWAYS_OFF;
    PROCESS_INFORMATION pi{};
    bool started = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
        &policy, sizeof policy, nullptr, nullptr) && CreateProcessA(exe, args.data(), nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | IDLE_PRIORITY_CLASS, nullptr, nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!started) { printf("global window child creation failed (%lu)\n", GetLastError()); return 2; }
    CloseHandle(pi.hThread);
    DWORD code = 2;
    if (WaitForSingleObject(pi.hProcess, 120000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else { TerminateProcess(pi.hProcess, 2); WaitForSingleObject(pi.hProcess, 5000); }
    CloseHandle(pi.hProcess);
    return (int)code;
}

// Root views exact or refused by name (branch rootview, 2026-12-03; xs_list.cpp XS_ROOT_VIEW). Before, a root view whose
// title address resolved to no host buffer got the 8 MiB zero buffer and its dispatch ran: a root UAV into a pool still
// being opened wrote into that scratch buffer (16 MiB ran past its end: MMU faults, TDR, two nvlddmkm 153, 62aefc7).
// (a) a root UAV into a pool whose heap is held unopened (XL_POOL_TEST_HOLD): the bind waits for the open and the
//     dispatch writes the title's memory (byte-compared);
// (b) a root UAV at an address no host buffer covers (a plain VirtualAlloc) and (c) at a null address, both read by the
//     program: the dispatch is left out by name (counters);
// (d) a null root SRV the program does not read (fill_cs reads parameters 1 and 2: its PSV0): the dispatch runs;
// (e) a root CBV not on 256 bytes: classified (counter);
// (f) the cost of a resolved root view bind (ns per call, 1,000,000 binds on an open list);
// audit fixes (2026-12-03): (g) the wait's bound is the pool's (a second bind into a pool whose wait ran out returns at
// once), (h) placeholders follow the host's root signature (two title signatures of one blob), (i) a null root SRV the
// program reads (refused; XL_ROOT_VIEW_NULL_READONLY=placeholder: runs on zeros), (j) the memo per (pipeline,
// placeholders) is forgotten on SetPipelineState and on a bind, (k) the cost of a dispatch with an unread placeholder.
// Audit 2 (2026-12-03): (g2) the bound is the stall's (four pools queued behind one held open cost one bound), (l) a null
// root CBV the program reads (XL_ROOT_VIEW_NULL_READONLY=placeholder admits CBVs only; placeholder_srv SRVs too) and a
// mixed refusal that names the UAV.
// Controls (build.cmd), each must fail: XL_ROOT_VIEW_ZERO=1 (the old behaviour) fails (a), (b) and (c);
// XL_POOL_WAIT_PER_CALL=1 fails (g); XL_POOL_WAIT_PER_POOL=1 fails (g2); XL_ROOT_PLACEHOLDER_BY_TITLE=1 fails (h). Every GPU write here is 1 MiB or less:
// in the control they land in the 8 MiB zero buffer, never past its end.
static int root_view_test(Gpu& g, ID3DBlob* blob) {
    typedef uint64_t (*CounterFn)(const char*);
    const CounterFn counter = (CounterFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    if (!counter || counter("root_view_null") == ~0ull || counter("mem_bind_waits") == ~0ull) return 2;
    char control[4] = {};
    const bool zero = GetEnvironmentVariableA("XL_ROOT_VIEW_ZERO", control, sizeof control) && control[0] == '1';
    // the fill pipeline (fill_cs: target = root UAV 1, words and stamp = constants 2)
    const uint64_t real = counter("real_pipelines");
    ID3D12PipelineState* fill = nullptr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = g.signature;
    cd.CS = {xmem_vram_fill, sizeof xmem_vram_fill};
    CHECK_HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&fill)));
    for (ULONGLONG until = GetTickCount64() + 20000; counter("real_pipelines") <= real && GetTickCount64() < until;) Sleep(1);
    if (counter("real_pipelines") <= real) {
        printf("root views: the fill pipeline was not built\n");
        fill->Release();
        return 2;
    }
    for (ULONGLONG until = GetTickCount64() + 10000; counter("mem_pins_pending") && GetTickCount64() < until;) Sleep(1);
    auto dispatch = [&](uint64_t srv, uint64_t uav, uint32_t bytes, unsigned stamp) {
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetPipelineState(fill);
        if (srv != ~0ull) g.list->SetComputeRootShaderResourceView(0, srv);
        g.list->SetComputeRootUnorderedAccessView(1, uav);
        UINT args[2] = {bytes / 16, stamp};
        g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
        g.list->Dispatch((bytes / 16 + 63) / 64, 1, 1);
        run_list(g);
    };
    auto mismatches = [](const char* at, uint32_t bytes, unsigned stamp) {
        const uint32_t* w = (const uint32_t*)at;
        size_t bad = 0;
        for (uint32_t i = 0; i < bytes / 16; i++) {
            bad += w[4 * i] != i || w[4 * i + 1] != stamp || w[4 * i + 2] != (i ^ stamp) || w[4 * i + 3] != ~i;
        }
        return bad;
    };
    const uint32_t M = 1 << 20;

    // (a) a pool whose heap is still being opened
    SetEnvironmentVariableW(L"XL_POOL_TEST_HOLD", L"1");
    const uint64_t opened0 = counter("mem_pins_opened"), waits0 = counter("mem_bind_waits");
    char* R = (char*)XMemVirtualAlloc(nullptr, 16 * M, 0x20003000, 0x183, 0x22004);
    CHECK(R != nullptr);
    if (!R) {
        SetEnvironmentVariableW(L"XL_POOL_TEST_HOLD", nullptr);
        fill->Release();
        return 1;
    }
    Sleep(50);
    const bool held = counter("mem_pins_opened") == opened0 && counter("mem_pins_pending") >= 1;
    double released_ms = 0;
    std::thread opener([&] {   // lets the worker open the pool once the bind waits for it (or after 1 s: the control)
        const double t0 = now_ms();
        for (ULONGLONG until = GetTickCount64() + 1000; !counter("mem_bind_waiters") && GetTickCount64() < until;) Sleep(1);
        Sleep(50);
        released_ms = now_ms() - t0;
        SetEnvironmentVariableW(L"XL_POOL_TEST_HOLD", nullptr);
    });
    const double bind0 = now_ms();
    dispatch(~0ull, (D3D12_GPU_VIRTUAL_ADDRESS)R, M, 0x51);
    const double bind_ms = now_ms() - bind0;
    opener.join();
    for (ULONGLONG until = GetTickCount64() + 5000; counter("mem_pins_opened") == opened0 && GetTickCount64() < until;) Sleep(1);
    const size_t bad_a = mismatches(R, M, 0x51);
    const uint64_t waits = counter("mem_bind_waits") - waits0;
    printf("root views (a): pool held unopened %s; the bind waited %llu time(s), the list took %.1f ms (hold released after "
           "%.1f ms); 1 MiB written by the root UAV: %zu of %u elements wrong\n", held ? "yes" : "NO",
           (unsigned long long)waits, bind_ms, released_ms, bad_a, M / 16);
    CHECK(held);
    CHECK(waits == 1);
    CHECK(bad_a == 0);

    // (b) an address no host buffer covers, read by the program
    char* plain = (char*)VirtualAlloc(nullptr, M, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    const uint64_t region0 = counter("root_view_region"), refused_region0 = counter("root_view_refused_region");
    dispatch(~0ull, (D3D12_GPU_VIRTUAL_ADDRESS)plain, 64 * 1024, 0x52);
    const uint64_t region = counter("root_view_region") - region0, refused_region = counter("root_view_refused_region") - refused_region0;
    printf("root views (b): a root UAV at a plain host allocation: classified %llu, dispatches left out by name %llu\n",
           (unsigned long long)region, (unsigned long long)refused_region);
    CHECK(region == 1);
    CHECK(refused_region == 1);
    VirtualFree(plain, 0, MEM_RELEASE);

    // (c) a null address read by the program
    const uint64_t null0 = counter("root_view_null"), refused_null0 = counter("root_view_refused_null");
    dispatch(~0ull, 0, 64 * 1024, 0x53);
    const uint64_t nulls = counter("root_view_null") - null0, refused_null = counter("root_view_refused_null") - refused_null0;
    printf("root views (c): a null root UAV: classified %llu, dispatches left out by name %llu\n",
           (unsigned long long)nulls, (unsigned long long)refused_null);
    CHECK(nulls == 1);
    CHECK(refused_null == 1);

    // (d) a null root SRV the program does not read: it runs, and its UAV is the title's memory
    const uint64_t unread0 = counter("root_view_unread"), refused_d0 = counter("root_view_refused_null");
    memset(R + 2 * M, 0, M);
    dispatch(0, (D3D12_GPU_VIRTUAL_ADDRESS)(R + 2 * M), M, 0x54);
    const size_t bad_d = mismatches(R + 2 * M, M, 0x54);
    const uint64_t unread = counter("root_view_unread") - unread0, refused_d = counter("root_view_refused_null") - refused_d0;
    printf("root views (d): a null root SRV the program does not read: ran %llu, left out %llu, %zu of %u elements wrong\n",
           (unsigned long long)unread, (unsigned long long)refused_d, bad_d, M / 16);
    CHECK(unread == 1 && refused_d == 0 && bad_d == 0);

    // (e) a root CBV not on 256 bytes (a signature with a root CBV; no pipeline: the bind only)
    {
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
        rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rs.Desc_1_1.NumParameters = 1;
        rs.Desc_1_1.pParameters = &p;
        ID3DBlob *blob = nullptr, *errors = nullptr;
        ID3D12RootSignature* cbv_root = nullptr;
        CHECK(SUCCEEDED(D3D12SerializeVersionedRootSignature(&rs, &blob, &errors)));
        if (blob) CHECK(SUCCEEDED(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                                 IID_GRAPHICS_PPV_ARGS(&cbv_root))));
        const uint64_t mis0 = counter("root_view_misaligned");
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        g.list->SetComputeRootSignature(cbv_root);
        g.list->SetComputeRootConstantBufferView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(R + 4 * M + 16));
        g.list->SetComputeRootConstantBufferView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(R + 4 * M + 256));
        run_list(g);
        const uint64_t mis = counter("root_view_misaligned") - mis0;
        printf("root views (e): root CBVs at +16 and +256 bytes: %llu classified as not on 256 bytes\n", (unsigned long long)mis);
        CHECK(mis == 1);
        if (cbv_root) cbv_root->Release();
        if (blob) blob->Release();
        if (errors) errors->Release();
    }

    // the copy pipeline (copy_cs: reads root SRV 0, writes root UAV 1; words and stamp = constants 2)
    ID3D12PipelineState* copy = nullptr;
    {
        const uint64_t real1 = counter("real_pipelines");
        D3D12_COMPUTE_PIPELINE_STATE_DESC cc{};
        cc.pRootSignature = g.signature;
        cc.CS = {xmem_vram_copy, sizeof xmem_vram_copy};
        CHECK_HR(g.device->CreateComputePipelineState(&cc, IID_GRAPHICS_PPV_ARGS(&copy)));
        for (ULONGLONG until = GetTickCount64() + 20000; counter("real_pipelines") <= real1 && GetTickCount64() < until;) Sleep(1);
        CHECK(counter("real_pipelines") > real1);
    }
    // XL_ROOT_VIEW_NULL_READONLY: 1 = placeholder (null root CBVs run), 2 = placeholder_srv (null root SRVs too)
    char null_readonly[24] = {};
    const int readonly_level =
        !GetEnvironmentVariableA("XL_ROOT_VIEW_NULL_READONLY", null_readonly, sizeof null_readonly) ? 0
        : !strcmp(null_readonly, "placeholder")                                                    ? 1
        : !strcmp(null_readonly, "placeholder_srv")                                                ? 2
                                                                                                   : 0;
    const bool readonly_switch = readonly_level != 0;
    auto timed = [&](auto&& what) {
        const double t0 = now_ms();
        what();
        return now_ms() - t0;
    };

    // (g) the wait's bound is the pool's, not the bind's (audit SHOULD-FIX 2): a pool held unopened past the bound
    //     (XL_POOL_TEST_WAIT_MS=300): the first bind waits 300 ms and is refused; the second returns at once (counted).
    //     Then the pool opens and a third bind writes the title's memory. Control XL_POOL_WAIT_PER_CALL=1: the second
    //     bind waits again (late == 0).
    {
        SetEnvironmentVariableW(L"XL_POOL_TEST_WAIT_MS", L"300");
        SetEnvironmentVariableW(L"XL_POOL_TEST_HOLD", L"1");
        const uint64_t opened1 = counter("mem_pins_opened");
        char* S = (char*)XMemVirtualAlloc(nullptr, 16 * M, 0x20003000, 0x183, 0x22004);
        CHECK(S != nullptr);
        if (S) {
            Sleep(50);
            const bool held_g = counter("mem_pins_opened") == opened1 && counter("mem_pins_pending") >= 1;
            const uint64_t t0 = counter("mem_bind_wait_timeouts"), late0 = counter("mem_bind_wait_late"),
                           pool0 = counter("root_view_pool"), refused0 = counter("root_view_refused_pool");
            const double first_ms = timed([&] { dispatch(~0ull, (D3D12_GPU_VIRTUAL_ADDRESS)S, 64 * 1024, 0x61); });
            const double second_ms = timed([&] { dispatch(~0ull, (D3D12_GPU_VIRTUAL_ADDRESS)(S + M), 64 * 1024, 0x62); });
            const uint64_t timeouts = counter("mem_bind_wait_timeouts") - t0, late = counter("mem_bind_wait_late") - late0,
                           pool = counter("root_view_pool") - pool0, refused_pool = counter("root_view_refused_pool") - refused0;
            SetEnvironmentVariableW(L"XL_POOL_TEST_HOLD", nullptr);
            for (ULONGLONG until = GetTickCount64() + 5000; counter("mem_pins_opened") == opened1 && GetTickCount64() < until;) Sleep(1);
            memset(S + 2 * M, 0, M);
            dispatch(~0ull, (D3D12_GPU_VIRTUAL_ADDRESS)(S + 2 * M), M, 0x63);
            const size_t bad_g = mismatches(S + 2 * M, M, 0x63);
            printf("root views (g): pool held unopened %s past a 300 ms bound: first bind's list %.1f ms, second %.1f ms; "
                   "waits that ran out %llu, binds not waited for again (the pool's bound had run out) %llu; classified "
                   "\"pool not open\" %llu, left out %llu; after the open: %zu of %u elements wrong\n",
                   held_g ? "yes" : "NO", first_ms, second_ms, (unsigned long long)timeouts, (unsigned long long)late,
                   (unsigned long long)pool, (unsigned long long)refused_pool, bad_g, M / 16);
            CHECK(held_g);
            CHECK(timeouts == 1);
            CHECK(late == 1);
            CHECK(first_ms >= 250);
            CHECK(second_ms < 150);
            CHECK(pool == 2 && refused_pool == 2);
            CHECK(bad_g == 0);
            CHECK(VirtualFree(S, 0, MEM_RELEASE));
        }
        SetEnvironmentVariableW(L"XL_POOL_TEST_HOLD", nullptr);
        SetEnvironmentVariableW(L"XL_POOL_TEST_WAIT_MS", nullptr);
    }

    // (g2) the bound is the STALL's (audit 2 SHOULD A): four pools queued behind one held open (XL_POOL_TEST_HOLD), one
    //      list binding a root UAV into each: the first bind waits the 300 ms bound, the three others return at once
    //      (their pools were pending behind the same open), so the list costs about one bound, not four. Control
    //      XL_POOL_WAIT_PER_POOL=1 (only the pool waited for is marked late): every bind waits its own bound (~1.2 s).
    {
        SetEnvironmentVariableW(L"XL_POOL_TEST_WAIT_MS", L"300");
        SetEnvironmentVariableW(L"XL_POOL_TEST_HOLD", L"1");
        const uint64_t opened2 = counter("mem_pins_opened");
        const int kPools = 4;
        char* P[kPools] = {};
        bool all = true;
        for (int i = 0; i < kPools; i++) {
            P[i] = (char*)XMemVirtualAlloc(nullptr, 16 * M, 0x20003000, 0x183, 0x22004);
            all = all && P[i];
        }
        CHECK(all);
        if (all) {
            Sleep(50);
            const uint64_t pending = counter("mem_pins_pending");
            const bool held_g2 = counter("mem_pins_opened") == opened2 && pending >= (uint64_t)kPools;
            const uint64_t t0 = counter("mem_bind_wait_timeouts"), late0 = counter("mem_bind_wait_late"),
                           refused0 = counter("root_view_refused_pool");
            const double from = now_ms();
            g.allocator->Reset();
            g.list->Reset(g.allocator, nullptr);
            g.list->SetComputeRootSignature(g.signature);
            g.list->SetPipelineState(fill);
            UINT args[2] = {4, 0x65};   // 64 bytes each (left out anyway)
            g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
            for (int i = 0; i < kPools; i++) {
                g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)P[i]);
                g.list->Dispatch(1, 1, 1);
            }
            const double stall_ms = now_ms() - from;   // the recording thread's time: the binds' waits
            run_list(g);
            const uint64_t stall_timeouts = counter("mem_bind_wait_timeouts") - t0,
                           stall_late = counter("mem_bind_wait_late") - late0,
                           stall_refused = counter("root_view_refused_pool") - refused0;
            SetEnvironmentVariableW(L"XL_POOL_TEST_HOLD", nullptr);
            for (ULONGLONG until = GetTickCount64() + 10000;
                 counter("mem_pins_opened") < opened2 + kPools && GetTickCount64() < until;) Sleep(1);
            printf("root views (g2): %d pools queued behind one held open %s (pending %llu), one list binding a root UAV into "
                   "each past a 300 ms bound: recording took %.1f ms; waits that ran out %llu, binds not waited for again "
                   "%llu, dispatches left out %llu; pools opened after the hold %llu\n", kPools, held_g2 ? "yes" : "NO",
                   (unsigned long long)pending, stall_ms, (unsigned long long)stall_timeouts,
                   (unsigned long long)stall_late, (unsigned long long)stall_refused,
                   (unsigned long long)(counter("mem_pins_opened") - opened2));
            CHECK(held_g2);
            CHECK(stall_timeouts == 1 && stall_late == kPools - 1);
            CHECK(stall_ms >= 250 && stall_ms < 300 + 150);
            CHECK(stall_refused == kPools);
        }
        for (int i = 0; i < kPools; i++) {
            if (P[i]) CHECK(VirtualFree(P[i], 0, MEM_RELEASE));
        }
        SetEnvironmentVariableW(L"XL_POOL_TEST_HOLD", nullptr);
        SetEnvironmentVariableW(L"XL_POOL_TEST_WAIT_MS", nullptr);
    }

    // (h) placeholders follow the HOST's root signature (audit SHOULD-FIX 3): a second title signature from the same
    //     blob is the same host signature, whose arguments the host keeps; a null root UAV bound under the first is
    //     still bound under the second, so the dispatch that reads it is left out. Control
    //     XL_ROOT_PLACEHOLDER_BY_TITLE=1 (the title's pointer, as before): it runs (into the zero buffer, 64 bytes).
    {
        ID3D12RootSignature* twin = nullptr;
        CHECK_HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&twin)));
        const uint64_t refused0 = counter("root_view_refused_null"), unread0 = counter("root_view_unread");
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetPipelineState(fill);
        g.list->SetComputeRootUnorderedAccessView(1, 0);
        g.list->SetComputeRootSignature(twin);   // the same blob: the same host signature, the host keeps the null UAV
        UINT args[2] = {4, 0x81};
        g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
        g.list->Dispatch(1, 1, 1);
        run_list(g);
        const uint64_t refused = counter("root_view_refused_null") - refused0, ran = counter("root_view_unread") - unread0;
        printf("root views (h): a null root UAV bound, then a second title signature of the same blob: left out %llu, ran "
               "%llu\n", (unsigned long long)refused, (unsigned long long)ran);
        CHECK(refused == 1 && ran == 0);
        twin->Release();
    }

    // (i) a null root SRV the program reads (copy_cs). Default and XL_ROOT_VIEW_NULL_READONLY=placeholder (CBVs only):
    //     left out by name. =placeholder_srv: it runs on the zero buffer (every word = 0 ^ stamp), counted apart; (c)
    //     above (a null root UAV) stays left out.
    {
        const uint32_t bytes = 64 * 1024;
        memset(R + 5 * M, 0xab, bytes);
        const uint64_t refused0 = counter("root_view_refused_null"), null0 = counter("root_view_null_read");
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetPipelineState(copy);
        g.list->SetComputeRootShaderResourceView(0, 0);
        g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(R + 5 * M));
        UINT args[2] = {bytes / 4, 0x71};
        g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
        g.list->Dispatch((bytes / 4 + 63) / 64, 1, 1);
        run_list(g);
        const uint32_t* w = (const uint32_t*)(R + 5 * M);
        size_t stamped = 0, untouched = 0;
        for (uint32_t i = 0; i < bytes / 4; i++) {
            stamped += w[i] == 0x71;
            untouched += w[i] == 0xabababab;
        }
        const uint64_t refused = counter("root_view_refused_null") - refused0, null_read = counter("root_view_null_read") - null0;
        printf("root views (i): a null root SRV the program reads (XL_ROOT_VIEW_NULL_READONLY %s): left out %llu, ran "
               "reading the placeholder %llu; words 0 ^ stamp %zu, untouched %zu of %u\n", readonly_switch ? null_readonly : "unset",
               (unsigned long long)refused, (unsigned long long)null_read, stamped, untouched, bytes / 4);
        if (readonly_level == 2) CHECK(refused == 0 && null_read == 1 && stamped == bytes / 4);
        else CHECK(refused == 1 && null_read == 0 && untouched == bytes / 4);
    }

    // (j) the check is memoised per (pipeline, placeholders) and forgotten when either changes (audit SHOULD-FIX 4):
    //     null SRV 0 bound, fill (does not read it) runs; copy set (reads it): left out (placeholder_srv: runs); fill
    //     again runs; a null UAV 1 bound: left out. A memo that survived SetPipelineState or the bind would let both run.
    {
        const uint64_t refused0 = counter("root_view_refused_null"), unread0 = counter("root_view_unread"),
                       null0 = counter("root_view_null_read");
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        g.list->SetComputeRootSignature(g.signature);
        g.list->SetPipelineState(fill);
        g.list->SetComputeRootShaderResourceView(0, 0);
        g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(R + 6 * M));
        UINT args[2] = {4, 0x91};
        g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
        g.list->Dispatch(1, 1, 1);    // runs: fill does not read parameter 0
        g.list->SetPipelineState(copy);
        g.list->Dispatch(1, 1, 1);    // copy reads it: left out (the switch: runs)
        g.list->SetPipelineState(fill);
        g.list->Dispatch(1, 1, 1);    // runs
        g.list->SetComputeRootUnorderedAccessView(1, 0);
        g.list->Dispatch(1, 1, 1);    // fill reads the null UAV: left out
        run_list(g);
        const uint64_t refused = counter("root_view_refused_null") - refused0, unread = counter("root_view_unread") - unread0,
                       null_read = counter("root_view_null_read") - null0;
        printf("root views (j): memo: left out %llu, ran not reading a placeholder %llu, ran reading a null SRV %llu\n",
               (unsigned long long)refused, (unsigned long long)unread, (unsigned long long)null_read);
        if (readonly_level == 2) CHECK(refused == 1 && unread == 2 && null_read == 1);
        else CHECK(refused == 2 && unread == 2 && null_read == 0);
    }

    // (l) a null root CBV the program reads (cbv_cs; its own signature: 0 root CBV, 1 root UAV, 2 constants). Default:
    //     left out by name. XL_ROOT_VIEW_NULL_READONLY=placeholder or placeholder_srv: it runs on the zero buffer (every
    //     word = 0 ^ stamp; a CBV addresses at most 64 KiB, inside the 8 MiB buffer). Then the UAV is null too: left out
    //     under every value, and with the opt-in the refusal names the UAV (counted by kind), not the admitted CBV below
    //     it (audit 2 NIT C; without the switch the CBV refuses too, and it is the lowest).
    {
        D3D12_ROOT_PARAMETER1 lp[3]{};
        lp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        lp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        lp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        lp[2].Constants.Num32BitValues = 2;
        lp[2].Constants.ShaderRegister = 1;   // (b0 is the root CBV; the host program's registers follow xs_rootsig.h)
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
        rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rs.Desc_1_1.NumParameters = 3;
        rs.Desc_1_1.pParameters = lp;
        ID3DBlob *lblob = nullptr, *lerrors = nullptr;
        ID3D12RootSignature* cbv_sig = nullptr;
        ID3D12PipelineState* cbv = nullptr;
        CHECK(SUCCEEDED(D3D12SerializeVersionedRootSignature(&rs, &lblob, &lerrors)));
        if (lblob) CHECK(SUCCEEDED(g.device->CreateRootSignature(0, lblob->GetBufferPointer(), lblob->GetBufferSize(),
                                                                  IID_GRAPHICS_PPV_ARGS(&cbv_sig))));
        if (cbv_sig) {
            const uint64_t real2 = counter("real_pipelines");
            D3D12_COMPUTE_PIPELINE_STATE_DESC lc{};
            lc.pRootSignature = cbv_sig;
            lc.CS = {xmem_vram_cbv, sizeof xmem_vram_cbv};
            CHECK(SUCCEEDED(g.device->CreateComputePipelineState(&lc, IID_GRAPHICS_PPV_ARGS(&cbv))));
            for (ULONGLONG until = GetTickCount64() + 20000; counter("real_pipelines") <= real2 && GetTickCount64() < until;) Sleep(1);
            CHECK(counter("real_pipelines") > real2);
        }
        if (cbv) {
            const uint32_t bytes = 64 * 1024;
            memset(R + 9 * M, 0xab, bytes);
            const uint64_t refused0 = counter("root_view_refused_null"), null0 = counter("root_view_null_read"),
                           uav0 = counter("root_view_refused_null_uav"), cbv0 = counter("root_view_refused_null_cbv");
            g.allocator->Reset();
            g.list->Reset(g.allocator, nullptr);
            g.list->SetComputeRootSignature(cbv_sig);
            g.list->SetPipelineState(cbv);
            g.list->SetComputeRootConstantBufferView(0, 0);
            g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(R + 9 * M));
            UINT args[2] = {bytes / 4, 0xb1};
            g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
            g.list->Dispatch((bytes / 4 + 63) / 64, 1, 1);   // reads the null CBV
            g.list->SetComputeRootUnorderedAccessView(1, 0);
            g.list->Dispatch(1, 1, 1);                        // reads the null CBV and the null UAV (64 threads, 256 bytes)
            run_list(g);
            const uint32_t* w = (const uint32_t*)(R + 9 * M);
            size_t stamped = 0, untouched = 0;
            for (uint32_t i = 0; i < bytes / 4; i++) {
                stamped += w[i] == 0xb1;
                untouched += w[i] == 0xabababab;
            }
            const uint64_t refused = counter("root_view_refused_null") - refused0, null_read = counter("root_view_null_read") - null0,
                           refused_uav = counter("root_view_refused_null_uav") - uav0,
                           refused_cbv = counter("root_view_refused_null_cbv") - cbv0;
            printf("root views (l): a null root CBV the program reads (XL_ROOT_VIEW_NULL_READONLY %s): left out %llu (naming "
                   "the CBV %llu, the UAV %llu), ran reading the placeholder %llu; words 0 ^ stamp %zu, untouched %zu of %u\n",
                   readonly_switch ? null_readonly : "unset", (unsigned long long)refused, (unsigned long long)refused_cbv,
                   (unsigned long long)refused_uav, (unsigned long long)null_read, stamped, untouched, bytes / 4);
            if (readonly_switch) CHECK(refused == 1 && refused_uav == 1 && refused_cbv == 0 && null_read == 1 && stamped == bytes / 4);
            else CHECK(refused == 2 && refused_cbv == 2 && refused_uav == 0 && null_read == 0 && untouched == bytes / 4);
        }
        if (cbv) cbv->Release();
        if (cbv_sig) cbv_sig->Release();
        if (lblob) lblob->Release();
        if (lerrors) lerrors->Release();
    }

    // (k) the cost of recording a dispatch with an unread placeholder bound (the memo) against none bound
    {
        const int kDispatches = 100000;
        double ms[2] = {1e30, 1e30};
        for (int round = 0; round < 6; round++) {   // alternating, best of 3 each (the first lists warm the host's)
            const int with = round & 1;
            g.allocator->Reset();
            g.list->Reset(g.allocator, nullptr);
            g.list->SetComputeRootSignature(g.signature);
            g.list->SetPipelineState(fill);
            g.list->SetComputeRootShaderResourceView(0, with ? 0 : (D3D12_GPU_VIRTUAL_ADDRESS)(R + 7 * M));
            g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(R + 7 * M));
            UINT args[2] = {0, 0xa1};   // (no thread writes: 0 words)
            g.list->SetComputeRoot32BitConstants(2, 2, args, 0);
            const double t0 = now_ms();
            for (int i = 0; i < kDispatches; i++) g.list->Dispatch(1, 1, 1);
            ms[with] = (std::min)(ms[with], now_ms() - t0);
            g.list->Close();
        }
        printf("root views (k): %d dispatches recorded: %.1f ns each without a placeholder, %.1f ns each with an unread "
               "one bound\n", kDispatches, ms[0] * 1e6 / kDispatches, ms[1] * 1e6 / kDispatches);
    }

    // (f) the cost of a resolved root view bind
    {
        const int kBinds = 1000000;
        g.allocator->Reset();
        g.list->Reset(g.allocator, nullptr);
        g.list->SetComputeRootSignature(g.signature);
        const double t0 = now_ms();
        for (int i = 0; i < kBinds; i++) {
            g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(R + ((i & 255) << 12)));
        }
        const double ms = now_ms() - t0;
        g.list->Close();
        printf("root views (f): %d resolved root UAV binds: %.1f ns per bind (with the host's call)\n", kBinds, ms * 1e6 / kBinds);
    }

    CHECK(VirtualFree(R, 0, MEM_RELEASE));
    fill->Release();
    if (copy) copy->Release();
    printf("root views: %s%s%s (%d failed checks)\n", g_failed ? "FAILED" : "passed", zero ? " with XL_ROOT_VIEW_ZERO=1" : "",
           readonly_level == 2 ? " with XL_ROOT_VIEW_NULL_READONLY=placeholder_srv"
           : readonly_switch   ? " with XL_ROOT_VIEW_NULL_READONLY=placeholder"
                               : "", g_failed);
    return g_failed ? 1 : 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    int cycles = 40;
    for (int i = 1; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--cycles")) {
            cycles = atoi(argv[i + 1]);
        }
    }
    {
        char v[16];
        g_step_b = !(GetEnvironmentVariableA("XL_WC_POOL", v, sizeof v) && !_stricmp(v, "ram"));
    }
    if (argc == 3 && !strcmp(argv[1], "--global-window")) return launch_global_test(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--root-far")) {   // (translator 132) routed compute: XL_ROOT_FAR=all unless set
        char v[16];
        if (!GetEnvironmentVariableA("XL_ROOT_FAR", v, sizeof v)) SetEnvironmentVariableA("XL_ROOT_FAR", "all");
        return launch_global_test(argv[2], "--root-far-child");
    }
    if (argc == 3 && !strcmp(argv[1], "--global-window-flight")) return launch_global_test(argv[2], "--global-window-flight-child");
    if (argc == 3 && !strcmp(argv[1], "--global-window-waits")) return launch_global_test(argv[2], "--global-window-waits-child");
    if (argc == 3 && !strcmp(argv[1], "--global-window-waits-locked")) {
        SetEnvironmentVariableA("XS_WAITS_LOCKED", "1");
        char v[MAX_PATH];
        if (!GetEnvironmentVariableA("XL_RAW_WAIT_LIMIT_S", v, sizeof v)) SetEnvironmentVariableA("XL_RAW_WAIT_LIMIT_S", "60");
        if (GetModuleFileNameA(nullptr, v, MAX_PATH)) {   // GPU timing on: the submit path with the submit lock
            std::string timing(v);
            timing = timing.substr(0, timing.find_last_of("\\/") + 1) + "xmem_vram_test_locked_timing.csv";
            SetEnvironmentVariableA("XL_D3D_GPU_TIMING", timing.c_str());
        }
        return launch_global_test(argv[2], "--global-window-waits-child");
    }
    if (argc == 3 && !strcmp(argv[1], "--global-window-watch-limit")) {
        // The submission stays inside the directory past the limit and the watch's diagnostics hang: the armed exit.
        SetEnvironmentVariableA("XL_RAW_WAIT_LIMIT_S", "3");
        SetEnvironmentVariableA("XL_RAW_TEST_STALL_MS", "30000");
        SetEnvironmentVariableA("XL_RAW_TEST_WATCH_HANG", "1");
        const int code = launch_global_test(argv[2], "--global-window-waits-child");
        printf("global window watch (limit): the child ended with %d (%s)\n", code,
               code == ERROR_INVALID_DATA ? "ended by the watch's armed exit, as it must" : "NOT the layer's named exit");
        return code == ERROR_INVALID_DATA ? 0 : 1;
    }
    if (argc == 3 && !strcmp(argv[1], "--global-window-waits-limit")) {
        // The replay wait never ends (nobody releases the queue): the layer must end the process at its limit, by name.
        SetEnvironmentVariableA("XS_WAITS_NEVER_RELEASE", "1");
        SetEnvironmentVariableA("XL_RAW_WAIT_LIMIT_S", "3");
        const int code = launch_global_test(argv[2], "--global-window-waits-child");
        printf("global window waits (limit): the child ended with %d (%s)\n", code,
               code == ERROR_INVALID_DATA ? "ended by the layer at its wait limit, as it must" : "NOT the layer's named exit");
        return code == ERROR_INVALID_DATA ? 0 : 1;
    }
    const bool flight = argc == 3 && !strcmp(argv[1], "--global-window-flight-child");
    const bool waits = argc == 3 && !strcmp(argv[1], "--global-window-waits-child");
    const bool root_far = argc == 3 && !strcmp(argv[1], "--root-far-child");
    const bool global = flight || waits || root_far || (argc == 3 && !strcmp(argv[1], "--global-window-child"));
    if (argc > 1 && !strcmp(argv[1], "--spill")) {
        // A child with XL_VRAM_LIMIT_MB=1024 set by the parent: a 2048 MiB write-combined pool must stay RAM (a counted
        // spill), a 512 MiB one must still get video memory.
        D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
        D3D12ConfigureVirtualMemoryX(&memory);
        char* big = (char*)XMemVirtualAlloc(nullptr, 2048ull << 20, 0x20003000, 0x283, 0x2404);
        char* small_pool = (char*)XMemVirtualAlloc(nullptr, 512 << 20, 0x20003000, 0x283, 0x2404);
        xl_mem_info a{}, b{};
        CHECK(big && xl_mem_query(big, &a) && !(a.kind & XL_MEM_PROVIDED) && a.range_section);
        CHECK(small_pool && xl_mem_query(small_pool, &b) && (b.kind & XL_MEM_BAR));
        printf("spill child: 2048 MiB pool %s, 512 MiB pool %s\n", a.kind & XL_MEM_PROVIDED ? "in video memory" : "in RAM (spill)",
               b.kind & XL_MEM_PROVIDED ? "in video memory" : "in RAM");
        if (big) VirtualFree(big, 0, MEM_RELEASE);
        if (small_pool) VirtualFree(small_pool, 0, MEM_RELEASE);
        return g_failed ? 1 : 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--texture-probe")) {
        char probe[4];
        if (!GetEnvironmentVariableA("XL_TEXTURE_PROBE", probe, sizeof probe)) {
            SetEnvironmentVariableA("XL_TEXTURE_PROBE", "1");   // (the control sets it to 0)
        }
    }
    if (argc > 1 && (!strcmp(argv[1], "--home-priority") || !strcmp(argv[1], "--home-want") ||
                     !strcmp(argv[1], "--home-reuse") || !strcmp(argv[1], "--root-view"))) {
        SetEnvironmentVariableW(L"GULFSTREAM_XMEM_TEST", L"1");   // before the module starts: XL_PAGED_TEST_HOLD is read
    }
    if (argc > 1 && !strcmp(argv[1], "--map-gate")) {
        // Before the module reads them: the tile-mapping queue's first mappings wait 4 s at a gate; debug layer on.
        SetEnvironmentVariableA("XL_TEST_MAP_GATE_MS", "4000");
        SetEnvironmentVariableA("XL_D3D_DEBUG", "1");
    }
    if (argc > 1 && !strcmp(argv[1], "--gated-release")) {
        // Before the module reads them (the host device is made at D3D12ConfigureVirtualMemoryX): a small write-combined
        // pool gets video memory, and the host debug layer is on.
        SetEnvironmentVariableA("XL_WC_POOL_MIN_MB", "16");
        SetEnvironmentVariableA("XL_D3D_DEBUG", "1");
    }
    HMODULE xs = LoadLibraryW(L"d3d12_xs.dll");
    if (argc > 1 && !strcmp(argv[1], "--tile-queue-retry")) {
        auto retry = reinterpret_cast<int (*)()>(GetProcAddress(xs, "XsTestMapQueueRetry"));
        const int bits = retry ? retry() : 0;
        printf("tile queue: injected failure %d, partial candidate passed former readiness check %d, "
               "published state empty %d, complete retry %d\n", bits & 1, (bits >> 1) & 1,
               (bits >> 2) & 1, (bits >> 3) & 1);
        return bits == 15 ? 0 : 1;
    }
    XsMemLedger = (LedgerFn)GetProcAddress(xs, "XsMemLedger");
    XsMemAudit = (CountFn)GetProcAddress(xs, "XsMemAudit");
    XsMemLeaks = (CountFn)GetProcAddress(xs, "XsMemLeaks");
    XsMemSettle = (SettleFn)GetProcAddress(xs, "XsMemSettle");
    XsAddressMapStats = (MapStatsFn)GetProcAddress(xs, "XsAddressMapStats");
    XsHomeRead = (HomeReadFn)GetProcAddress(xs, "XsHomeRead");
    if (!XsMemLedger || !XsMemAudit || !XsMemLeaks || !XsMemSettle) {
        printf("this d3d12_xs.dll has no ledger exports\n");
        return 2;
    }
    printf("xmem_vram_test: %d cycles of pattern (d), then 4 threads committing and releasing pools\n", cycles);
    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    D3D12ConfigureVirtualMemoryX(&memory);
    // A pool that exists before the device (as the title's: D4.5).
    const size_t kPool = 32 << 20;
    char* early = (char*)XMemVirtualAlloc(nullptr, kPool, 0x20003000, 0x183, 0x22004);
    CHECK(early != nullptr);

    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    Gpu g{};
    CHECK_HR(D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&g.device)));
    D3D12XBOX_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(g.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&g.queue)));
    CHECK_HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&g.allocator)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(g.device->CreateCommandListX(&ld, g.allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&g.list)));
    g.list->Close();
    CHECK_HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&g.fence)));
    g.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (global) {
        const int result = flight ? global_flight_test(g, argv[2]) : waits ? global_waits_test(g, argv[2])
                         : root_far ? root_far_test(g, argv[2]) : global_window_test(g, argv[2]);
        g.list->Release(); g.allocator->Release(); g.fence->Release(); g.queue->Release();
        CloseHandle(g.event);
        VirtualFree(early, 0, MEM_RELEASE);
        g.device->Release();
        return result;
    }
    D3D12_DESCRIPTOR_RANGE1 uav_range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_RANGE1 srv_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
    D3D12_ROOT_PARAMETER1 p[5]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[2].Constants.Num32BitValues = 2;
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[3].DescriptorTable = {1, &uav_range};
    p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[4].DescriptorTable = {1, &srv_range};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.NumParameters = 5;
    rs.Desc_1_1.pParameters = p;
    ID3DBlob *blob = nullptr, *errors = nullptr;
    CHECK_HR(D3D12SerializeVersionedRootSignature(&rs, &blob, &errors));
    CHECK_HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&g.signature)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = g.signature;
    cd.CS = {xmem_vram_cs, sizeof xmem_vram_cs};
    CHECK_HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&g.pipeline)));
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    CHECK_HR(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&g.heap)));
    // The pipeline is built on the module's pool: wait until a dispatch runs (the first cycle checks the result).
    Sleep(500);
    // Audit pagemap #5: the zero buffers for root views at unbacked addresses exist with the device, in a row of their own.
    printf("zero buffers with the device: %lld (%.1f MiB)\n", (long long)row_of("zero_buffers (layer)"),
           row_of("zero_buffers (layer)", true) / 1048576.0);
    CHECK(row_of("zero_buffers (layer)") == 2 && row_of("zero_buffers (layer)", true) == (int64_t)(16 << 20));
    if ((argc == 3 && !strcmp(argv[1], "--physgroup")) ||
        (argc == 2 && (!strcmp(argv[1], "--home-priority") || !strcmp(argv[1], "--home-want") ||
                       !strcmp(argv[1], "--home-reuse")))) {
        const int result = argc == 3                           ? physgroup_test(g, early, argv[2])
                           : !strcmp(argv[1], "--home-want")  ? home_want_test(g)
                           : !strcmp(argv[1], "--home-reuse") ? home_reuse_test(g)
                                                              : home_priority_test(g);
        g.list->Release(); g.allocator->Release(); g.fence->Release(); g.queue->Release();
        g.heap->Release(); g.pipeline->Release(); g.signature->Release();
        CloseHandle(g.event);
        blob->Release();
        CHECK(VirtualFree(early, 0, MEM_RELEASE));
        g.device->Release();
        return g_failed ? 1 : result;
    }
    if (argc > 1 && (!strcmp(argv[1], "--gated-release") || !strcmp(argv[1], "--map-gate") ||
                     !strcmp(argv[1], "--texture-probe"))) {   // build.cmd: each and its control
        const int result = !strcmp(argv[1], "--map-gate")        ? map_gate_test(g)
                           : !strcmp(argv[1], "--texture-probe") ? texture_probe_test(g)
                                                                 : gated_release_test(g);
        g.heap->Release();
        g.pipeline->Release();
        g.signature->Release();
        g.list->Release();
        g.allocator->Release();
        g.fence->Release();
        g.queue->Release();
        CloseHandle(g.event);
        blob->Release();
        CHECK(VirtualFree(early, 0, MEM_RELEASE));
        g.device->Release();
        return result ? result : g_failed ? 1 : 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--root-view")) {   // build.cmd runs it and its control (XL_ROOT_VIEW_ZERO=1)
        const int result = root_view_test(g, blob);
        g.heap->Release();
        g.pipeline->Release();
        g.signature->Release();
        g.list->Release();
        g.allocator->Release();
        g.fence->Release();
        g.queue->Release();
        CloseHandle(g.event);
        blob->Release();
        CHECK(VirtualFree(early, 0, MEM_RELEASE));
        g.device->Release();
        return result ? result : g_failed ? 1 : 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--raw-target")) {   // srvfix: build.cmd runs it and its control (XL_RAW_TARGET_REALIZE=0)
        ID3D12PipelineState *fill = nullptr, *read = nullptr;
        cd.CS = {xmem_vram_r9e5_fill, sizeof xmem_vram_r9e5_fill};
        CHECK(SUCCEEDED(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&fill))));
        cd.CS = {xmem_vram_r9e5_read, sizeof xmem_vram_r9e5_read};
        CHECK(SUCCEEDED(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&read))));
        Sleep(500);   // (built on the module's pool, as the main pipeline)
        raw_target_test(g, fill, read, (ViewClassFn)GetProcAddress(xs, "XsTestViewClass"));
        if (fill) fill->Release();
        if (read) read->Release();
        g.heap->Release();
        g.pipeline->Release();
        g.signature->Release();
        g.list->Release();
        g.allocator->Release();
        g.fence->Release();
        g.queue->Release();
        CloseHandle(g.event);
        blob->Release();
        CHECK(VirtualFree(early, 0, MEM_RELEASE));
        g.device->Release();
        printf("%s (%d failed checks)\n", g_failed ? "FAILED" : "passed", g_failed);
        return g_failed ? 1 : 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--half-remap")) {   // D30 alone: build.cmd runs it and its control
        half_remap_test(g, argc == 3 && !strcmp(argv[2], "--expect-short"));
        g.heap->Release();
        g.pipeline->Release();
        g.signature->Release();
        g.list->Release();
        g.allocator->Release();
        g.fence->Release();
        g.queue->Release();
        CloseHandle(g.event);
        blob->Release();
        CHECK(VirtualFree(early, 0, MEM_RELEASE));
        g.device->Release();
        printf("%s (%d failed checks)\n", g_failed ? "FAILED" : "passed", g_failed);
        return g_failed ? 1 : 0;
    }

    // Cycle 0 on the pool made before the device (its heap was opened by the worker when the device came).
    one_pool_cycle(g, early, kPool, 0xA5A50000);
    CHECK(VirtualFree(early, 0, MEM_RELEASE));
    // The texture path (D8): texels laid out in a pool by the console SDK's own layout library, a raw placed SRV of
    // them, a kernel that loads every texel; the host texture must hold exactly the texels (one upload, de-tiled by
    // xg_xs). Then the texels change and the module is told (as DirectStorage tells it, xl_mem_wrote): one re-upload.
    {
        typedef HRESULT(__cdecl * CreateFn)(const XG_RESOURCE_DESC*, XGTextureAddressComputer**);
        HMODULE xg = LoadLibraryW(L"xg_xs.dll");
        CreateFn create = xg ? (CreateFn)GetProcAddress(xg, "XGCreateTextureComputer") : nullptr;
        CHECK(create != nullptr);
        ID3D12PipelineState* tex_pipeline = nullptr;
        cd.CS = {xmem_vram_tex, sizeof xmem_vram_tex};
        CHECK(SUCCEEDED(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&tex_pipeline))));
        char* P = (char*)XMemVirtualAlloc(nullptr, kPool, 0x20003000, 0x283, 0x2404);
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = td.Height = 64;
        td.DepthOrArraySize = td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        XGTextureAddressComputer* computer = nullptr;
        XG_RESOURCE_DESC xd;
        memcpy(&xd, &td, sizeof xd);
        CHECK(create && SUCCEEDED(create(&xd, &computer)));
        Sleep(300);   // the pool's heap is opened on the module's worker; the texture path does not need it
        for (int round = 0; round < 2 && computer && P && tex_pipeline; round++) {
            unsigned linear[64 * 64];
            for (unsigned i = 0; i < 64 * 64; i++) {
                linear[i] = (i * 2654435761u) ^ (round ? 0xA5A5A5A5u : 0u);
            }
            char* texels = P + (20 << 20);
            CHECK(SUCCEEDED(computer->CopyIntoSubresource(texels, 0, 0, linear, 64 * 4, 64 * 64 * 4)));
            CHECK(memcmp(texels, linear, sizeof linear) != 0 || round > 9);   // tiled: not the linear order (usually)
            const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
            D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
            if (round == 0) {
                D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
                v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                v.Texture2D.MipLevels = 1;
                v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)texels;
                g.device->CreatePlacedRawShaderResourceViewX(&td, &v, {cpu.ptr + 2 * stride});
            } else {
                xl_mem_wrote(texels, computer->GetResourceSizeBytes());   // as DirectStorage reports its writes
            }
            // The upload worker de-tiles and copies; until its texture is ready the view's slot reads as a null view. Read
            // until the texels are there, bounded (10 s): on a busy PC (an Idle-priority build) the worker may get no
            // processor for a while; a fixed Sleep(100) failed the check there.
            int wrong = 4096;
            for (const ULONGLONG until = GetTickCount64() + 10000; wrong && GetTickCount64() < until;) {
                ID3D12Resource* d = nullptr;
                D3D12_RESOURCE_DESC wd = buffer(64 * 64 * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(P + (24 << 20)), &wd,
                                                               D3D12_RESOURCE_STATE_COMMON, nullptr, IID_GRAPHICS_PPV_ARGS(&d))));
                g.allocator->Reset();
                g.list->Reset(g.allocator, nullptr);
                ID3D12DescriptorHeap* heaps[1] = {g.heap};
                g.list->SetDescriptorHeaps(1, heaps);
                g.list->SetComputeRootSignature(g.signature);
                g.list->SetPipelineState(tex_pipeline);
                g.list->SetComputeRootShaderResourceView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(P + (24 << 20)));
                g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(P + (24 << 20)));
                g.list->SetComputeRootDescriptorTable(3, gpu);
                g.list->SetComputeRootDescriptorTable(4, {gpu.ptr + 2 * stride});
                g.list->Dispatch(8, 8, 1);
                g.list->Close();
                ID3D12CommandList* lists[1] = {g.list};
                g.queue->ExecuteCommandLists(1, lists);
                g.queue->Signal(g.fence, ++g.value);
                if (g.fence->GetCompletedValue() < g.value) {
                    g.fence->SetEventOnCompletion(g.value, g.event);
                    WaitForSingleObject(g.event, 10000);
                }
                wrong = 0;
                for (unsigned i = 0; i < 64 * 64; i++) {
                    wrong += ((const unsigned*)(P + (24 << 20)))[i] != linear[i];
                }
                d->Release();
                if (wrong) {
                    Sleep(20);
                }
            }
            printf("texture path, %s: %d of 4096 texels differ\n", round ? "after a reported write (re-upload)" : "first upload",
                   wrong);
            CHECK(wrong == 0);
        }
        // Host textures are made on the module's worker (xs_texture.cpp): a raw view's slot holds a null view until its
        // texture is complete, then the worker writes the view there and into every slot a copy carried it to; a write
        // of the title into such a slot always wins over the worker's. Checked here with 32 textures of 256 x 256 in
        // three slot situations; the calling thread's time per raw view is printed.
        if (computer && P && tex_pipeline) {
            const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
            D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
            ID3D12DescriptorHeap* staging_heap = nullptr;   // CPU-only, as titles keep their views before copying them
            D3D12_DESCRIPTOR_HEAP_DESC sd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            CHECK(SUCCEEDED(g.device->CreateDescriptorHeap(&sd, IID_GRAPHICS_PPV_ARGS(&staging_heap))));
            D3D12_RESOURCE_DESC big = td;
            big.Width = big.Height = 256;
            XG_RESOURCE_DESC bxd;
            memcpy(&bxd, &big, sizeof bxd);
            XGTextureAddressComputer* bc = nullptr;
            CHECK(SUCCEEDED(create(&bxd, &bc)));
            const UINT64 tex_bytes = (bc->GetResourceSizeBytes() + 65535) & ~65535ull;
            std::vector<unsigned> lin(256 * 256);
            auto texels_of = [&](int k) { return P + (2 << 20) + k * tex_bytes; };
            for (int k = 0; k < 32; k++) {
                for (unsigned i = 0; i < 256 * 256; i++) lin[i] = (i * 2654435761u) ^ (k * 0x01010101u);
                CHECK(SUCCEEDED(bc->CopyIntoSubresource(texels_of(k), 0, 0, lin.data(), 256 * 4, 256 * 256 * 4)));
            }
            auto view_of = [&](int k) {
                D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
                v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                v.Texture2D.MipLevels = 1;
                v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)texels_of(k);
                return v;
            };
            // Slots 8..39: textures 0..31 (the timing). Texture 1 goes to slot 40 by a copy from the CPU-only heap;
            // slot 41 gets texture 2's view, then at once texture 0's (the title's last write must stay).
            double most = 0, sum = 0;
            LARGE_INTEGER f, a, b;
            QueryPerformanceFrequency(&f);
            for (int k = 0; k < 32; k++) {
                D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v = view_of(k);
                QueryPerformanceCounter(&a);
                g.device->CreatePlacedRawShaderResourceViewX(&big, &v, {cpu.ptr + (8 + k) * stride});
                QueryPerformanceCounter(&b);
                const double us = (b.QuadPart - a.QuadPart) * 1e6 / f.QuadPart;
                sum += us;
                most = us > most ? us : most;
            }
            printf("texture path: %.1f us per raw view on the calling thread (most %.1f us, 32 new textures of 256 x 256)\n",
                   sum / 32, most);
            D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v1 = view_of(1), v2 = view_of(2), v0 = view_of(0);
            D3D12_CPU_DESCRIPTOR_HANDLE scpu = staging_heap->GetCPUDescriptorHandleForHeapStart();
            // A new address for texture 1's bytes is not needed: the same record, a second slot in another heap.
            g.device->CreatePlacedRawShaderResourceViewX(&big, &v1, {scpu.ptr + 3 * stride});
            g.device->CopyDescriptorsSimple(1, {cpu.ptr + 40 * stride}, {scpu.ptr + 3 * stride}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.device->CreatePlacedRawShaderResourceViewX(&big, &v2, {cpu.ptr + 41 * stride});
            g.device->CreatePlacedRawShaderResourceViewX(&big, &v0, {cpu.ptr + 41 * stride});
            // The worker makes, de-tiles, copies and then writes the slots: each slot is read until it shows its texture,
            // bounded (10 s for all; was a fixed Sleep(300), too short on a busy PC).
            ID3D12Resource* d = nullptr;
            D3D12_RESOURCE_DESC wd = buffer(64 * 64 * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            CHECK(SUCCEEDED(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(P + (24 << 20)), &wd,
                                                           D3D12_RESOURCE_STATE_COMMON, nullptr, IID_GRAPHICS_PPV_ARGS(&d))));
            auto read_slot = [&](UINT slot, int k) {
                g.allocator->Reset();
                g.list->Reset(g.allocator, nullptr);
                ID3D12DescriptorHeap* heaps[1] = {g.heap};
                g.list->SetDescriptorHeaps(1, heaps);
                g.list->SetComputeRootSignature(g.signature);
                g.list->SetPipelineState(tex_pipeline);
                g.list->SetComputeRootShaderResourceView(0, (D3D12_GPU_VIRTUAL_ADDRESS)(P + (24 << 20)));
                g.list->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)(P + (24 << 20)));
                g.list->SetComputeRootDescriptorTable(3, gpu);
                g.list->SetComputeRootDescriptorTable(4, {gpu.ptr + slot * stride});
                g.list->Dispatch(8, 8, 1);
                g.list->Close();
                ID3D12CommandList* lists[1] = {g.list};
                g.queue->ExecuteCommandLists(1, lists);
                g.queue->Signal(g.fence, ++g.value);
                if (g.fence->GetCompletedValue() < g.value) {
                    g.fence->SetEventOnCompletion(g.value, g.event);
                    WaitForSingleObject(g.event, 10000);
                }
                int wrong = 0;
                for (unsigned y = 0; y < 64; y++) {
                    for (unsigned x = 0; x < 64; x++) {
                        const unsigned want = ((y * 256 + x) * 2654435761u) ^ (k * 0x01010101u);
                        wrong += ((const unsigned*)(P + (24 << 20)))[y * 64 + x] != want;
                    }
                }
                return wrong;
            };
            const ULONGLONG settle_until = GetTickCount64() + 10000;
            auto settled = [&](UINT slot, int k) {
                int w = read_slot(slot, k);
                while (w && GetTickCount64() < settle_until) {
                    Sleep(20);
                    w = read_slot(slot, k);
                }
                return w;
            };
            int wrong = 0;
            for (int k = 0; k < 32; k++) wrong += settled(8 + k, k);
            printf("texture path, 32 textures made on the worker: %d texels differ\n", wrong);
            CHECK(wrong == 0);
            wrong = settled(40, 1);
            printf("texture path, a slot copied while its texture was not ready: %d of 4096 texels differ\n", wrong);
            CHECK(wrong == 0);
            wrong = settled(41, 0);
            printf("texture path, a slot the title wrote again before the worker was done: %d of 4096 texels differ\n", wrong);
            CHECK(wrong == 0);
            d->Release();
            bc->Release();
            staging_heap->Release();
        }
        if (computer) {
            computer->Release();
        }
        if (tex_pipeline) {
            tex_pipeline->Release();
        }
        if (P) {
            VirtualFree(P, 0, MEM_RELEASE);
        }
    }

    if (g_step_b) {
        ID3D12PipelineState* fill = nullptr;
        cd.CS = {xmem_vram_fill, sizeof xmem_vram_fill};
        CHECK(SUCCEEDED(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&fill))));
        Sleep(300);   // pipelines are built on the module's pool
        if (fill) {
            step_b(g, fill);
            fill->Release();
        }
    }
    {
        ID3D12PipelineState* texp = nullptr;
        cd.CS = {xmem_vram_tex, sizeof xmem_vram_tex};
        CHECK(SUCCEEDED(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&texp))));
        Sleep(300);   // pipelines are built on the module's pool
        if (texp) {
            arena_test(g, texp);
            if (g_step_b) {
                pool_targets_test(g, texp);
            }
            texp->Release();
        }
    }
    Sleep(1500);   // the texture's host texture goes with its pool (deferred: a second without presents)
    Rows base;
    base.take();
    const uint64_t commit_base = commit_now();

    for (int c = 0; c < cycles; c++) {
        const bool wc = c & 1;
        char* P = (char*)XMemVirtualAlloc(nullptr, kPool, 0x20003000, wc ? 0x283 : 0x183, wc ? 0x2404 : 0x22004);
        CHECK(P != nullptr);
        if (!P) {
            break;
        }
        xl_mem_info info{};
        CHECK(xl_mem_query(P, &info) && info.cls == (wc ? XL_MEM_CLASS_SHARED_WC : XL_MEM_CLASS_SHARED_CACHED) &&
              info.range_section != nullptr);   // 32 MiB: below the provider's 256 MiB, a RAM section either way
        one_pool_cycle(g, P, kPool, 0x5eed0000u + c);
        // The title decommits part of a pinned pool (book-keeping in xmem) and commits it again.
        CHECK(VirtualFree(P + (16 << 20), 2 << 20, MEM_DECOMMIT));
        CHECK(XMemVirtualAlloc(P + (16 << 20), 2 << 20, MEM_COMMIT, wc ? 0x283 : 0x183, wc ? 0x2404 : 0x22004) == P + (16 << 20));
        CHECK(VirtualFree(P, 0, MEM_RELEASE));
    }
    Rows after;
    after.take();
    int differ = compare(base, after, "after the cycles");
    CHECK(differ == 0);
    printf("pattern (d): %d cycles, %d title-driven rows away from the baseline\n", cycles, differ);

    // Pools committed and released from 4 threads, with no GPU work: releases while the heap is being opened.
    std::atomic<int> made{0};
    std::vector<std::thread> threads;
    DWORD handles0 = 0, handles1 = 0;   // audit #11: a cancelled pin lost its duplicated section handle
    GetProcessHandleCount(GetCurrentProcess(), &handles0);
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&, t] {
            unsigned seed = 1234 + t;
            for (int i = 0; i < 25; i++) {
                seed = seed * 1103515245u + 12345u;
                const size_t size = size_t(2 + (seed >> 16) % 15) << 20;   // 2..16 MiB
                const bool wc = (seed >> 8) & 1;
                char* P = (char*)XMemVirtualAlloc(nullptr, size, 0x20003000, wc ? 0x283 : 0x183, wc ? 0x2404 : 0x22004);
                if (!P) {
                    continue;
                }
                memset(P, t, 4096);
                if ((seed >> 4) & 1) {
                    Sleep((seed >> 20) % 4);
                }
                VirtualFree(P, 0, MEM_RELEASE);
                made++;
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    Sleep(200);
    GetProcessHandleCount(GetCurrentProcess(), &handles1);
    Rows stress;
    stress.take();
    differ = compare(base, stress, "after the threads");
    CHECK(differ == 0);
    printf("threads: %d pools committed and released, %d title-driven rows away from the baseline; handles %lu -> %lu\n",
           made.load(), differ, handles0, handles1);
    CHECK(handles1 <= handles0 + 2);

    const int64_t commit_threads = (int64_t)commit_now() - (int64_t)commit_base;
    printf("process commit after the pools: %+.1f MiB against the baseline\n", commit_threads / 1048576.0);
    CHECK(commit_threads < (16 << 20));

    // Page-mapped memory, the audit's findings, zombie views, the address map's retirement.
    paged_tests(g);
    half_remap_test(g);
    commit_step("after the half-done remaps");
    audit_pagemap_tests(g);
    commit_step("after the audit cases of pagemap");
    zombie_tests();
    commit_step("after the zombie views");
    retirement_tests(g);
    present(g, 4);
    commit_step("after the retirement and 4 presents");
    Sleep(300);
    Rows paged_end;
    paged_end.take();
    differ = compare(base, paged_end, "after the page-mapped tests");
    CHECK(differ == 0);
    printf("page-mapped tests: %d title-driven rows away from the baseline\n", differ);
    const size_t xs_bad = XsMemAudit(), xm_bad = xl_mem_audit();
    CHECK(xs_bad == 0 && xm_bad == 0);
    const int64_t commit_delta = (int64_t)commit_now() - (int64_t)g_commit_warm - (spare_bytes() - g_spare_warm);
    printf("audits: d3d12_xs %zu, xmem %zu mismatches; process commit %+.1f MiB since the first churn round\n", xs_bad, xm_bad,
           commit_delta / 1048576.0);
    CHECK(commit_delta < (16 << 20));

    // The end: everything of the device goes back; then the title-driven rows of both modules must be 0.
    g.heap->Release();
    g.pipeline->Release();
    g.signature->Release();
    g.list->Release();
    g.allocator->Release();
    g.fence->Release();
    g.queue->Release();
    g.device->Release();
    blob->Release();
    const size_t leaks = XsMemLeaks();
    printf("at the end: %zu LEAK lines of d3d12_xs (title-driven rows not at 0)\n", leaks);
    CHECK(leaks == 0);
    if (g_step_b) {
        char self[MAX_PATH];
        GetModuleFileNameA(nullptr, self, MAX_PATH);
        char line[MAX_PATH + 16];
        _snprintf_s(line, sizeof line, _TRUNCATE, "\"%s\" --spill", self);
        SetEnvironmentVariableA("XL_VRAM_LIMIT_MB", "1024");
        STARTUPINFOA si{sizeof si};
        PROCESS_INFORMATION pi{};
        DWORD code = 99;
        if (CreateProcessA(nullptr, line, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 60000);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        }
        SetEnvironmentVariableA("XL_VRAM_LIMIT_MB", nullptr);
        printf("budget: the child with a VRAM limit of 1024 MiB ended with %lu (0: the big pool stayed RAM, counted)\n", code);
        CHECK(code == 0);
    }
    printf("%s (%d failed checks)\n", g_failed ? "FAILED" : "PASSED", g_failed);
    return g_failed ? 1 : 0;
}
