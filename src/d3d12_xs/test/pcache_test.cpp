// pcache_test: the pipeline cache file and the journal of d3d12_xs (xs_pcache.cpp) against a real host device, each
// "start" a child process of this program (the file's whole point is what one process leaves for the next). Built from
// xs_pcache.cpp + xs_translate.cpp directly (no title, no console device); the compute pipelines are one tiny program
// under root signatures that differ by an unused root constant, so that each index is another host pipeline.
//
// Cases (audit of 2026-11-29 in brackets):
//   race      [6]  a release that takes the count to 0 and an acquire + release of the same name in between
//                  (XL_PCACHE_TEST_RELEASE_PAUSE_MS widens the window): the host pipeline is released exactly once.
//   identity  [13] two titles (executables of other names) have two files; the second compiles.
//   merge     [13] two processes that read the same file and save in turn: the file holds both sets.
//   backoff   [13] a save that cannot rename backs off: at most 6 attempts in 3 s with a base of 100 ms (was ~30).
//   compact   [13] entries no start used for KEEP starts are dropped while the kept ones are NOT loaded in the
//                  process that writes; the next start loads all kept ones.
//   remap     [13] the new file cannot be mapped after a save: the entries keep their sources (no compile after).
//   header    [13] a changed header field (not covered by the old hashes) makes the file refused; an entry out of
//                  bounds (with index and header hashes made right) is left out, the others load.
//   dxil      [15] DXIL interning: unsigned modules (zero digest) of the same size with different bytes stay apart;
//                  equal digests with different bytes stay apart; equal bytes are one copy. The PSO key
//                  also distinguishes shader bytes under a shared header digest.
//   journal        records survive the process, root signatures come back in their order, a torn tail is cut off.
//   builder-order  first binds overtake background work and keep their order when the pool is busy (no GPU).
//   builder-reserve a pending first bind runs while a cold background job holds the regular worker (no GPU).
//   meter          the import-table meter (xs_meter.cpp) on this program as the "compiler": heap, re-allocation and
//                  VirtualAlloc bytes per thread and in all, the peak; CRT allocations are not compiler memory.
//   lane           the heavy lane (xs_meter.cpp) with this program as the "compiler": a second compile that passes
//                  the light limit waits for the heavy one to end; CONTROL: without the lane it does not wait; the
//                  watchdog lets it go when the heavy one stops allocating; a compile over the hard limit is parked
//                  (it holds what it took, the next one goes on).
//   runaway        a pipeline on the runaway list is not compiled by the next start (CONTROL: another one is).
//   gate           the compile gate's memory budget against the real driver (xs_compile.cpp): 4 threads compile 32
//                  pipelines; with a 1 MiB compiler budget at most one compile runs at a time, and the driver's compiler
//                  memory is measured and given back; CONTROL: with a budget of 100 GiB compiles do overlap (the test
//                  can see what the budget prevents). Also the rule itself (compile_gate_decide) case by case.
#include "xs.h"
#include "xs_pcache.h"
#include "xs_translate.h"
#include "xs_meter.h"

#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "pcache_test_cs.h"

namespace xs {
bool g_world_profile = false;
void profile_compile(uint64_t) {} // this harness measures the compiler gate directly

Host g_host;
double tsc_ms(uint64_t ticks) {
    static const double ms_per_tick = [] {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        const uint64_t t0 = __rdtsc();
        do QueryPerformanceCounter(&b);
        while (b.QuadPart - a.QuadPart < f.QuadPart / 100);
        return (double)(b.QuadPart - a.QuadPart) * 1e3 / (double)f.QuadPart / (double)(__rdtsc() - t0);
    }();
    return ticks * ms_per_tick;
}
}  // namespace xs

using namespace xs;
static int g_failed, g_checks;
#define CHECK(x)                                                                \
    do {                                                                        \
        ++g_checks;                                                             \
        if (!(x)) {                                                             \
            ++g_failed;                                                         \
            printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #x);             \
        }                                                                       \
    } while (0)

// ---- the host device and the test pipelines ----------------------------------------------------------------------
using CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, host::D3D_FEATURE_LEVEL, REFIID, void**);
using SerializeFn = HRESULT(WINAPI*)(const host::D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, host::ID3DBlob**, host::ID3DBlob**);
static SerializeFn g_serialize;

static bool device_up() {
    HMODULE d3d = LoadLibraryW(L"d3d12.dll");
    auto create = d3d ? (CreateDeviceFn)GetProcAddress(d3d, "D3D12CreateDevice") : nullptr;
    g_serialize = d3d ? (SerializeFn)GetProcAddress(d3d, "D3D12SerializeVersionedRootSignature") : nullptr;
    if (!create || !g_serialize) return false;
    if (FAILED(host::CreateDXGIFactory2(0, __uuidof(host::IDXGIFactory6), (void**)&g_host.factory))) return false;
    if (FAILED(g_host.factory->EnumAdapterByGpuPreference(0, host::DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                          __uuidof(host::IDXGIAdapter3), (void**)&g_host.adapter))) {
        return false;
    }
    return SUCCEEDED(create(g_host.adapter, host::D3D_FEATURE_LEVEL_12_0, __uuidof(host::ID3D12Device10),
                            (void**)&g_host.device));
}

struct TestPipe {
    host::ID3D12RootSignature* root = nullptr;
    pcache::Pso* pso = nullptr;
    uint8_t how = 0xFF;
};
static TestPipe g_pipes[64];
static UINT g_space = 98;   // the unused root constant's register space (the gate case makes it new per process)

// Root signature k: a root UAV (u0) and one root constant at b<k> space 98 that the program does not read.
static host::ID3D12RootSignature* root_for(unsigned k) {
    host::D3D12_ROOT_PARAMETER1 p[2]{};
    p[0].ParameterType = host::D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[0].Descriptor = {0, 0, host::D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
    p[1].ParameterType = host::D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {k, g_space, 1};
    host::D3D12_VERSIONED_ROOT_SIGNATURE_DESC d{host::D3D_ROOT_SIGNATURE_VERSION_1_1};
    d.Desc_1_1 = {2, p, 0, nullptr, host::D3D12_ROOT_SIGNATURE_FLAG_NONE};
    host::ID3DBlob* blob = nullptr;
    host::ID3DBlob* errors = nullptr;
    host::ID3D12RootSignature* root = nullptr;
    if (SUCCEEDED(g_serialize(&d, &blob, &errors))) {
        g_host.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                           __uuidof(host::ID3D12RootSignature), (void**)&root);
    }
    if (blob) blob->Release();
    if (errors) errors->Release();
    return root;
}

template <class T> struct alignas(void*) Sub {
    UINT kind;
    T value;
};
struct Stream {
    Sub<host::ID3D12RootSignature*> root;
    Sub<host::D3D12_SHADER_BYTECODE> cs;
};

static pcache::Name name_of(unsigned k) {
    pcache::Name n{0x7063746573740000ull, 0x31};   // "pctest", rule 1
    pcache::fold(n, k);
    return n;
}

static pcache::Pso* acquire(unsigned k, uint8_t* how, HRESULT* failure = nullptr) {
    if (!g_pipes[k].root) g_pipes[k].root = root_for(k);
    Stream s{{host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, g_pipes[k].root},
             {host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, {pcache_test_cs, sizeof pcache_test_cs}}};
    host::D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof s, &s};
    HRESULT hr = E_FAIL;
    auto* pso = pcache::pso_acquire(&desc, name_of(k), pcache::kCompute, &hr, how);
    if (failure) *failure = hr;
    return pso;
}

// ---- one start (a child process) ---------------------------------------------------------------------------------
struct Args {
    int use_from = 0, use_to = -1;
    int expect_compiled = -1, expect_loaded = -1, expect_entries = -1;
    bool save = false, reacquire = false;
    std::wstring hold;   // event name prefix: signal <hold>_ready after acquiring, wait for <hold>_go before saving
};

static int child_start(const Args& a) {
    int compiled = 0, loaded = 0;
    for (int k = a.use_from; k <= a.use_to; k++) {
        g_pipes[k].pso = acquire((unsigned)k, &g_pipes[k].how);
        CHECK(g_pipes[k].pso != nullptr);
        compiled += g_pipes[k].how == 0;
        loaded += g_pipes[k].how == 1;
    }
    printf("  start: %d compiled, %d from the file\n", compiled, loaded);
    if (a.expect_compiled >= 0) CHECK(compiled == a.expect_compiled);
    if (a.expect_loaded >= 0) CHECK(loaded == a.expect_loaded);
    if (!a.hold.empty()) {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, (a.hold + L"_ready").c_str());
        HANDLE go = CreateEventW(nullptr, TRUE, FALSE, (a.hold + L"_go").c_str());
        SetEvent(ready);
        CHECK(WaitForSingleObject(go, 60000) == WAIT_OBJECT_0);
        CloseHandle(ready);
        CloseHandle(go);
    }
    if (a.save) CHECK(pcache::save(true));
    if (a.reacquire) {
        for (int k = a.use_from; k <= a.use_to; k++) pcache::pso_release(g_pipes[k].pso);
        int again_compiled = 0, again_loaded = 0;
        for (int k = a.use_from; k <= a.use_to; k++) {
            uint8_t how = 0xFF;
            g_pipes[k].pso = acquire((unsigned)k, &how);
            again_compiled += how == 0;
            again_loaded += how == 1;
        }
        printf("  after the save, released and asked again: %d compiled, %d from the file\n", again_compiled, again_loaded);
        CHECK(again_compiled == 0 && again_loaded == a.use_to - a.use_from + 1);
    }
    pcache::TestCounters c{};
    pcache::test_counters(&c);
    printf("  file entries %llu, saves %llu (attempts %llu), merged %llu, dropped %llu\n", c.file_entries, c.saves,
           c.save_attempts, c.merged_from_disk, c.dropped);
    if (a.expect_entries >= 0) CHECK(c.file_entries == (uint64_t)a.expect_entries);
    for (int k = a.use_from; k <= a.use_to; k++) pcache::pso_release(g_pipes[k].pso);
    return g_failed ? 1 : 0;
}

// [6] the release race, with the window widened.
static int child_race() {
    uint8_t how = 0;
    pcache::Pso* p = acquire(0, &how);
    CHECK(p != nullptr);
    if (!p) return 1;
    host::ID3D12PipelineState* h = pcache::pso_host(p);
    h->AddRef();   // ours: the module must release its own exactly once
    std::thread a([p] { pcache::pso_release(p); });   // pauses inside (XL_PCACHE_TEST_RELEASE_PAUSE_MS)
    Sleep(5);
    pcache::Pso* q = acquire(0, &how);                // the same name while the release above is in its window
    CHECK(q != nullptr);
    if (q) pcache::pso_release(q);
    a.join();
    const ULONG now = h->AddRef();   // ours and this one: 2 when the module released its own exactly once
    h->Release();
    const ULONG left = h->Release();                  // 0: the module released it once; a double release crashes
    pcache::TestCounters c{};
    pcache::test_counters(&c);
    printf("  race: host pipeline references while we hold ours %lu (want 1), after our release %lu (want 0); interned "
           "made %llu, freed %llu\n",
           now - 1, left, c.created, c.destroyed);
    CHECK(now == 2 && left == 0);
    CHECK(c.created == c.destroyed);
    return g_failed ? 1 : 0;
}

// [13] back-off of a failing save.
static int child_backoff() {
    pcache::TestCounters c{};
    pcache::test_counters(&c);   // opens the cache (nothing to save yet)
    CHECK(c.path[0] != 0);
    CHECK(CreateDirectoryW(c.path, nullptr));   // the file's name is a folder: the rename over it fails
    uint8_t how = 0;
    pcache::Pso* p = acquire(0, &how);
    const ULONGLONG until = GetTickCount64() + 3000;
    while (GetTickCount64() < until) {
        pcache::save(false);
        Sleep(10);
    }
    pcache::test_counters(&c);
    printf("  backoff: %llu save attempts in 3 s with a base of 100 ms (%llu failed), next in %llu ms\n", c.save_attempts,
           c.save_failures, c.next_save_in_ms);
    CHECK(c.save_attempts >= 3 && c.save_attempts <= 6);
    CHECK(c.saves == 0);
    RemoveDirectoryW(c.path);
    pcache::pso_release(p);
    return g_failed ? 1 : 0;
}

// journal: first start adds three roots and a blob; the next ones see them, in order.
static int child_journal(int phase) {
    std::vector<std::string> order;
    static std::vector<std::string>* seen = &order;
    pcache::journal_prime_roots([](const void* blob, size_t size) { seen->emplace_back((const char*)blob, size); });
    const char* roots[] = {"root one", "root two", "root three", "root four"};
    const char blob[] = "a blob of the title's bytes";
    if (phase == 1) {
        CHECK(order.empty());
        for (int i = 0; i < 3; i++) {
            const void* parts[1] = {roots[i]};
            const size_t sizes[1] = {strlen(roots[i])};
            CHECK(pcache::journal_add(pcache::kRecordRoot, pcache::root_key(100 + i), parts, sizes, 1));
        }
        const void* parts[1] = {blob};
        const size_t sizes[1] = {sizeof blob};
        CHECK(pcache::journal_add(pcache::kRecordBlob, pcache::blob_key(blob, sizeof blob), parts, sizes, 1));
        CHECK(!pcache::journal_add(pcache::kRecordBlob, pcache::blob_key(blob, sizeof blob), parts, sizes, 1));
    } else {
        printf("  journal phase %d: %zu root signatures primed\n", phase, order.size());
        const size_t want = phase == 2 ? 3 : 4;
        CHECK(order.size() == want);
        for (size_t i = 0; i < order.size() && i < want; i++) CHECK(order[i] == roots[i]);
        size_t size = 0;
        const uint8_t* b = pcache::journal_find(pcache::blob_key(blob, sizeof blob), &size);
        CHECK(b && size == sizeof blob && !memcmp(b, blob, size));
        if (phase == 2) {
            const void* parts[1] = {roots[3]};
            const size_t sizes[1] = {strlen(roots[3])};
            CHECK(pcache::journal_add(pcache::kRecordRoot, pcache::root_key(103), parts, sizes, 1));
        }
        int records = 0;
        pcache::journal_walk([](uint16_t, const pcache::Name&, const uint8_t*, size_t, void* c) { ++*(int*)c; }, &records);
        printf("  journal phase %d: %d records walked\n", phase, records);
        CHECK(records == (phase == 2 ? 4 : 5));
    }
    pcache::journal_flush();
    return g_failed ? 1 : 0;
}

// meter: this program is metered as if it were the compiler.
static int child_meter() {
    CHECK(meter::watch(GetModuleHandleW(nullptr), "pcache_test.exe", true));
    CHECK(meter::compiler_metered());
    const int64_t base = meter::compiler_bytes();
    int64_t t_after_alloc = 0, t_after_realloc = 0, t_after_free = 0, peak = 0, all_alloc = 0, va_up = 0, va_down = 0,
            crt_delta = 0, other_thread = 0;
    std::thread t([&] {
        meter::thread_reset();
        void* p = HeapAlloc(GetProcessHeap(), 0, 64 << 20);
        t_after_alloc = meter::thread_bytes();
        all_alloc = meter::compiler_bytes() - base;
        p = HeapReAlloc(GetProcessHeap(), 0, p, 16 << 20);
        t_after_realloc = meter::thread_bytes();
        HeapFree(GetProcessHeap(), 0, p);
        t_after_free = meter::thread_bytes();
        peak = meter::thread_peak();
        void* v = VirtualAlloc(nullptr, 32 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        va_up = meter::thread_bytes();
        VirtualFree(v, 0, MEM_RELEASE);
        va_down = meter::thread_bytes();
        const int64_t before = meter::compiler_bytes();
        void* c = malloc(8 << 20);   // the CRT: counted for the module, not as compiler memory
        crt_delta = meter::compiler_bytes() - before;
        free(c);
    });
    t.join();
    std::thread u([&] { other_thread = meter::thread_bytes(); });
    u.join();
    printf("  meter: thread bytes after 64 MiB %lld MiB, after re-allocation to 16 MiB %lld MiB, after free %lld, peak "
           "%lld MiB; all threads %lld MiB; VirtualAlloc 32 MiB %lld MiB -> %lld after release; malloc 8 MiB moved "
           "compiler bytes by %lld; another thread %lld; now %lld over the start\n",
           t_after_alloc >> 20, t_after_realloc >> 20, t_after_free, peak >> 20, all_alloc >> 20, va_up >> 20, va_down,
           crt_delta, other_thread, meter::compiler_bytes() - base);
    CHECK(t_after_alloc == (64 << 20) && all_alloc == (64 << 20));
    CHECK(t_after_realloc == (16 << 20));
    CHECK(t_after_free == 0 && peak == (64 << 20));
    CHECK(va_up == (32 << 20) && va_down == 0);
    CHECK(crt_delta == 0 && other_thread == 0);
    CHECK(meter::compiler_bytes() == base);
    return g_failed ? 1 : 0;
}

// lane: two "compiles" on two threads, each takes 600 MiB of "compiler" memory (this program) over a 512 MiB light
// limit. mode 0: the lane holds the second until the first ends; 1: no lane (control); 2: the first stops allocating
// for 3 s (the watchdog lets the second go after 2 s).
static int child_lane(int mode) {
    CHECK(meter::watch(GetModuleHandleW(nullptr), "pcache_test.exe", true));
    meter::set_heavy_lane(mode == 1 ? 0 : 512ll << 20, nullptr);
    HANDLE heavy_now = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    LARGE_INTEGER f, a_end{}, b_got{}, b_start{};
    QueryPerformanceFrequency(&f);
    int64_t b_bytes_while_waiting = -1;
    std::thread a([&] {
        meter::compile_begin(1, 0);
        void* p = HeapAlloc(GetProcessHeap(), 0, 600 << 20);
        SetEvent(heavy_now);
        if (mode == 2) {
            Sleep(3000);   // no allocation: the watchdog's case
        } else {
            for (int i = 0; i < 10; i++) {   // the heavy one goes on allocating (progress)
                HeapFree(GetProcessHeap(), 0, HeapAlloc(GetProcessHeap(), 0, 4096));
                Sleep(100);
            }
        }
        HeapFree(GetProcessHeap(), 0, p);
        QueryPerformanceCounter(&a_end);
        meter::compile_end();
    });
    std::thread b([&] {
        WaitForSingleObject(heavy_now, INFINITE);
        meter::compile_begin(2, 0);
        QueryPerformanceCounter(&b_start);
        void* p = HeapAlloc(GetProcessHeap(), 0, 600 << 20);
        QueryPerformanceCounter(&b_got);
        HeapFree(GetProcessHeap(), 0, p);
        meter::compile_end();
    });
    std::thread watch([&] {   // what the waiting one holds while it waits: nothing of its 600 MiB yet
        WaitForSingleObject(heavy_now, INFINITE);
        Sleep(300);
        meter::ActiveCompile ac[4];
        const int n = meter::active(ac, 4);
        for (int i = 0; i < n; i++) {
            if (ac[i].key == 2) b_bytes_while_waiting = ac[i].waiting ? ac[i].bytes : -2;
        }
    });
    a.join();
    b.join();
    watch.join();
    CloseHandle(heavy_now);
    meter::LaneCounters c{};
    meter::lane_counters(&c);
    const double waited_ms = double(b_got.QuadPart - b_start.QuadPart) * 1e3 / f.QuadPart;
    const bool after_a = b_got.QuadPart >= a_end.QuadPart;
    printf("  lane mode %d: the second took its memory after %.0f ms, %s the first ended; waits %llu, heavy %llu, "
           "watchdog %llu; the second held %lld bytes while it waited\n",
           mode, waited_ms, after_a ? "after" : "before", c.waits, c.heavy_compiles, c.watchdog_owner,
           b_bytes_while_waiting);
    if (mode == 0) {
        CHECK(after_a && c.waits == 1 && c.heavy_compiles == 2 && c.watchdog_owner == 0);
        CHECK(b_bytes_while_waiting == 0);
    } else if (mode == 1) {
        CHECK(!after_a && c.waits == 0);
    } else {
        CHECK(!after_a && c.watchdog_owner == 1 && waited_ms >= 1900 && waited_ms < 2900);
    }
    return g_failed ? 1 : 0;
}

// lane mode 3: a "compile" passes the 1 GiB hard limit and is parked; the parked one does not hold up the next one.
static std::atomic<int64_t> g_parked_at{-1};
static int child_park() {
    CHECK(meter::watch(GetModuleHandleW(nullptr), "pcache_test.exe", true));
    meter::set_heavy_lane(512ll << 20, nullptr, 1ll << 30, [](int64_t bytes) { g_parked_at = bytes; });
    std::thread a([] {
        meter::compile_begin(1, 1);
        void* p = HeapAlloc(GetProcessHeap(), 0, 768 << 20);   // heavy, under the hard limit
        void* q = HeapAlloc(GetProcessHeap(), 0, 512 << 20);   // would pass it: parked here
        HeapFree(GetProcessHeap(), 0, q);
        HeapFree(GetProcessHeap(), 0, p);
        meter::compile_end();
    });
    while (meter::parked_now() == 0) Sleep(5);
    int64_t b_bytes = 0;
    std::thread b([&] {   // the next heavy compile goes on at once: the parked one gave its heavy slot up
        meter::compile_begin(2, 1);
        void* p = HeapAlloc(GetProcessHeap(), 0, 600 << 20);
        b_bytes = meter::thread_bytes();
        HeapFree(GetProcessHeap(), 0, p);
        meter::compile_end();
    });
    b.join();
    const int64_t parked = meter::parked_bytes(), working = meter::working_bytes();
    meter::LaneCounters c{};
    meter::lane_counters(&c);
    printf("  park: parked at %lld MiB taken (%lld MiB held while parked, working memory of the others %lld MiB); the next "
           "heavy one took %lld MiB without waiting (waits %llu); parked %llu\n",
           g_parked_at.load() >> 20, parked >> 20, working >> 20, b_bytes >> 20, c.waits, c.parked);
    CHECK(g_parked_at == (768ll << 20) && parked == (768ll << 20) && working == 0);
    CHECK(b_bytes == (600ll << 20) && c.waits == 0 && c.parked == 1);
    meter::unpark_all();
    a.join();
    CHECK(meter::parked_now() == 0);
    return g_failed ? 1 : 0;
}

// runaway: phase 1 puts pipeline 5 on the list; phase 2 (the next start) does not compile it, and compiles 6.
static int child_runaway(int phase) {
    CHECK(pcache::runaways_this_start() == 0);
    if (phase == 1) {
        CHECK(!pcache::runaway_known(name_of(5)));
        pcache::runaway_add(name_of(5), "test: pipeline 5");
        pcache::runaway_add(name_of(5), "test: duplicate pipeline 5");
        CHECK(pcache::runaways_this_start() == 1);
        CHECK(pcache::runaway_known(name_of(5)));
        return g_failed ? 1 : 0;
    }
    CHECK(pcache::runaway_known(name_of(5)));
    uint8_t how5 = 0xFF, how6 = 0xFF;
    HRESULT refused = S_OK;
    pcache::Pso* p5 = acquire(5, &how5, &refused);
    pcache::Pso* p6 = acquire(6, &how6);
    pcache::TestCounters c{};
    pcache::test_counters(&c);
    printf("  runaway: pipeline on the list %s; the other %s\n", p5 ? "BUILT" : "not built", p6 && how6 == 0 ? "compiled" : "NOT compiled");
    CHECK(!p5 && refused == pcache::kKnownCompilerOverBudget && p6 && how6 == 0);
    if (p6) pcache::pso_release(p6);
    return g_failed ? 1 : 0;
}

// gate: 4 threads compile pipelines 0..31 (a fresh cache folder: all compile) through the gate.
static int child_gate(int expect_serial) {
    // root signatures no earlier process made: the driver's own shader cache cannot answer, every compile is real
    g_space = 1000 + (GetTickCount() ^ GetCurrentProcessId()) % 100000;
    uint8_t how = 0;
    pcache::Pso* first = acquire(32, &how);   // the compiler's first use sets up what it keeps (not working memory)
    CHECK(first && how == 0);
    const int64_t base = meter::compiler_bytes();
    std::thread threads[4];
    for (int t = 0; t < 4; t++) {
        threads[t] = std::thread([t] {
            for (int k = t; k < 32; k += 4) g_pipes[k].pso = acquire((unsigned)k, &g_pipes[k].how);
        });
    }
    for (auto& t : threads) t.join();
    int compiled = 0;
    for (int k = 0; k < 32; k++) {
        CHECK(g_pipes[k].pso != nullptr);
        compiled += g_pipes[k].how == 0;
    }
    GateCounters c{};
    compile_gate_counters(&c);
    const int64_t left = meter::compiler_bytes() - base;
    printf("  gate: %d compiled, at most %u at once; waited for the compiler's memory %llu times (for the count %llu, "
           "the system's commit %llu, growth %llu); compiler metered %s, "
           "largest working memory of one compile %.2f MiB, held after the compiles %.2f MiB more than after the first\n",
           compiled, c.max_in, c.waits[kGateCompiler], c.waits[kGateCount], c.waits[kGateCommit], c.waits[kGateGrowth],
           c.metered ? "yes" : "NO", c.peak_seen[0] / 1048576.0,
           left / 1048576.0);
    CHECK(compiled == 32);
    CHECK(c.metered);
    CHECK(c.peak_seen[0] > 0);             // the driver's compiler took memory and the meter saw it
    // and gave the working memory back: what stays is the driver's own record of each compiled program (measured on
    // NVIDIA 621.14: 2.2-2.5 MiB per compile, also after the pipelines are released), far below the working memory
    CHECK(left < 32 * (4ll << 20));
    if (expect_serial) {
        CHECK(c.max_in == 1);
        CHECK(c.waits[kGateCompiler] > 0);
    } else {
        CHECK(c.max_in >= 2);              // the control: without the budget the compiles overlap
    }
    for (int k = 0; k < 32; k++) pcache::pso_release(g_pipes[k].pso);
    pcache::pso_release(first);
    printf("  gate: after the pipelines were released the compiler holds %.2f MiB more than after the first compile\n",
           (meter::compiler_bytes() - base) / 1048576.0);
    return g_failed ? 1 : 0;
}

// The rule, case by case (no device).
static void gate_rule_test() {
    printf("gate rule: compile_gate_decide\n");
    const uint64_t G = 1ull << 30;
    GateInputs g{};
    g.limit = 4;
    g.metered = true;
    g.compiler_budget = 4 * G;
    g.system_free = 20 * G;
    g.reserve = 8 * G;
    g.growth_limit = (int64_t)(4 * G);
    g.expected_new = 3 * G;
    CHECK(compile_gate_decide(g) == kGateAdmit);                 // none runs: always
    g.in = 1;
    g.expected_in_flight = 3 * G;
    CHECK(compile_gate_decide(g) == kGateCompiler);              // a second 3 GiB compile beside one: over 4 GiB
    g.expected_new = 64 << 20;
    CHECK(compile_gate_decide(g) == kGateAdmit);                 // a small one fits beside it
    g.compiler_now = 4 * G;                                      // the running one took more than expected
    CHECK(compile_gate_decide(g) == kGateCompiler);
    g.metered = false;
    CHECK(compile_gate_decide(g) == kGateAdmit);                 // not metered: the commit rules only
    g.metered = true;
    g.compiler_now = 0;
    g.system_free = 8 * G;
    CHECK(compile_gate_decide(g) == kGateCommit);                // the reserve after the new one's expectation
    g.system_free = 20 * G;
    g.growth = (int64_t)(5 * G);
    CHECK(compile_gate_decide(g) == kGateGrowth);
    g.growth = 0;
    g.pressure = 1;
    CHECK(compile_gate_decide(g) == kGatePressure);
    g.pressure = 0;
    g.in = 4;
    CHECK(compile_gate_decide(g) == kGateCount);
}

// [15] DXIL interning.
static int dxil_test() {
    printf("dxil: interning by digest or by bytes, bytes compared on a hit\n");
    uint8_t a[64], b[64], c[64];
    memset(a, 0, sizeof a);
    memcpy(a, "DXBC", 4);   // digest (bytes 4..19) zero: an unsigned module
    memcpy(b, a, sizeof a);
    b[40] = 1;              // same size, same first 20 bytes, other content
    const uint8_t* ia = xsb::intern_dxil(a, sizeof a);
    const uint8_t* ib = xsb::intern_dxil(b, sizeof b);
    const uint8_t* ia2 = xsb::intern_dxil(a, sizeof a);
    CHECK(ia != ib);
    CHECK(ia == ia2);
    CHECK(!memcmp(ib, b, sizeof b));
    memcpy(c, a, sizeof a);
    for (int i = 4; i < 20; i++) c[i] = (uint8_t)i;   // a digest
    uint8_t d[64];
    memcpy(d, c, sizeof c);
    d[50] = 7;              // the same digest over other bytes (a broken signer, or a forged one)
    const uint8_t* ic = xsb::intern_dxil(c, sizeof c);
    const uint8_t* id = xsb::intern_dxil(d, sizeof d);
    CHECK(ic != id);
    CHECK(!memcmp(id, d, sizeof d));
    pcache::Name first{1, 2}, same = first, other = first;
    pcache::fold_shader(first, c, sizeof c);
    pcache::fold_shader(same, ic, sizeof c);
    pcache::fold_shader(other, d, sizeof d);
    CHECK(first == same);
    CHECK(!(first == other));
    printf("  zero digest: %s; equal digest, other bytes: %s\n", ia != ib ? "kept apart" : "MERGED",
           ic != id ? "kept apart" : "MERGED");
    return g_failed ? 1 : 0;
}

// ---- the parent: runs the starts ---------------------------------------------------------------------------------
static std::wstring g_self, g_root;

static int run_child(const std::wstring& dir, const std::wstring& args, const std::wstring& env = L"",
                     HANDLE* async = nullptr, const std::wstring& exe = L"") {
    // the environment of the child: the test's cache folder, a short save interval, and what the case sets
    SetEnvironmentVariableW(L"XL_SHADER_CACHE", dir.c_str());
    SetEnvironmentVariableW(L"XL_PIPELINE_CACHE_SAVE_MS", L"100");
    std::vector<std::pair<std::wstring, std::wstring>> set;
    for (size_t at = 0; at < env.size();) {
        size_t end = env.find(L';', at);
        if (end == std::wstring::npos) end = env.size();
        std::wstring kv = env.substr(at, end - at);
        size_t eq = kv.find(L'=');
        if (eq != std::wstring::npos) set.push_back({kv.substr(0, eq), kv.substr(eq + 1)});
        at = end + 1;
    }
    for (auto& [k, v] : set) SetEnvironmentVariableW(k.c_str(), v.c_str());
    std::wstring cmd = L"\"" + (exe.empty() ? g_self : exe) + L"\" child " + args;
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    for (auto& [k, v] : set) SetEnvironmentVariableW(k.c_str(), nullptr);
    if (!ok) return -1;
    CloseHandle(pi.hThread);
    if (async) {
        *async = pi.hProcess;
        return 0;
    }
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 99;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return (int)code;
}
static std::wstring fresh_dir(const wchar_t* name) {
    std::wstring d = g_root + L"\\" + name;
    CreateDirectoryW(g_root.c_str(), nullptr);
    CreateDirectoryW(d.c_str(), nullptr);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((d + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((d + L"\\" + fd.cFileName).c_str());
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    return d;
}
static std::wstring find_file(const std::wstring& dir, const wchar_t* pattern) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return L"";
    FindClose(f);
    return dir + L"\\" + fd.cFileName;
}
static int count_files(const std::wstring& dir, const wchar_t* pattern) {
    WIN32_FIND_DATAW fd;
    int n = 0;
    HANDLE f = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return 0;
    do n++;
    while (FindNextFileW(f, &fd));
    FindClose(f);
    return n;
}
static bool read_all(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER s{};
    GetFileSizeEx(f, &s);
    out.resize((size_t)s.QuadPart);
    DWORD got = 0;
    BOOL ok = ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr);
    CloseHandle(f);
    return ok && got == out.size();
}
static bool write_all(const std::wstring& path, const std::vector<uint8_t>& in) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    BOOL ok = WriteFile(f, in.data(), (DWORD)in.size(), &put, nullptr);
    CloseHandle(f);
    return ok && put == in.size();
}

// The cache file's header fields the test changes (xs_pcache.cpp, FileHeader, format 2).
enum : size_t { kStarts = 56, kEntries = 60, kPayloadOffset = 72, kIndexHash = 96, kHeaderHash = 104, kHeaderBytes = 136 };

static int builder_order_test() {
    static struct {
        HANDLE entered, resume, done;
        unsigned count;
        unsigned seen[4];
    } test{};
    test.entered = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    test.resume = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    test.done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!test.entered || !test.resume || !test.done) return 2;
    SetEnvironmentVariableW(L"XL_PIPELINE_THREADS", L"1");
    xsb::submit([](void*) {
        SetEvent(test.entered);
        if (WaitForSingleObject(test.resume, 10000) != WAIT_OBJECT_0) ExitProcess(2);
    }, nullptr);
    if (WaitForSingleObject(test.entered, 10000) != WAIT_OBJECT_0) return 2;
    auto record = [](void* arg) {
        test.seen[test.count++] = (unsigned)(uintptr_t)arg;
        if (test.count == _countof(test.seen)) SetEvent(test.done);
    };
    xsb::submit(record, (void*)4);
    xsb::submit_urgent(record, (void*)1);
    xsb::submit_urgent(record, (void*)2);
    xsb::submit_urgent(record, (void*)3);
    SetEvent(test.resume);
    if (WaitForSingleObject(test.done, 10000) != WAIT_OBJECT_0) return 2;
    CloseHandle(test.entered);
    CloseHandle(test.resume);
    CloseHandle(test.done);
    printf("builder order: %u %u %u %u (expected 1 2 3 4)\n",
           test.seen[0], test.seen[1], test.seen[2], test.seen[3]);
    return test.seen[0] == 1 && test.seen[1] == 2 && test.seen[2] == 3 && test.seen[3] == 4 ? 0 : 1;
}

static int builder_reserve_test() {
    static struct {
        HANDLE first, second, resume, urgent, drained;
    } test{};
    test.first = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    test.second = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    test.resume = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    test.urgent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    test.drained = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!test.first || !test.second || !test.resume || !test.urgent || !test.drained) return 2;
    SetEnvironmentVariableW(L"XL_PIPELINE_THREADS", L"2");
    xsb::submit([](void*) {
        SetEvent(test.first);
        if (WaitForSingleObject(test.resume, 15000) != WAIT_OBJECT_0) ExitProcess(2);
    }, nullptr);
    if (WaitForSingleObject(test.first, 10000) != WAIT_OBJECT_0) return 2;
    xsb::submit([](void*) {
        SetEvent(test.second);
        if (WaitForSingleObject(test.resume, 15000) != WAIT_OBJECT_0) ExitProcess(2);
        SetEvent(test.drained);
    }, nullptr);
    const bool second_held = WaitForSingleObject(test.second, 1000) == WAIT_TIMEOUT;
    xsb::submit_urgent([](void*) { SetEvent(test.urgent); }, nullptr);
    const bool urgent_ran = WaitForSingleObject(test.urgent, 3000) == WAIT_OBJECT_0;
    SetEvent(test.resume);
    const bool drained = WaitForSingleObject(test.drained, 10000) == WAIT_OBJECT_0;
    if (drained && urgent_ran && second_held) {
        for (HANDLE h : {test.first, test.second, test.resume, test.urgent, test.drained}) CloseHandle(h);
    }
    printf("builder reserve: urgent ran before release %u, second background job held %u, drained %u\n",
           unsigned(urgent_ran), unsigned(second_held), unsigned(drained));
    return urgent_ran && second_held && drained ? 0 : 1;
}

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 2 && !wcscmp(argv[1], L"builder-order")) return builder_order_test();
    if (argc == 2 && !wcscmp(argv[1], L"builder-reserve")) return builder_reserve_test();
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    g_self = self;
    if (argc > 2 && !wcscmp(argv[1], L"child")) {
        SetEnvironmentVariableW(L"GULFSTREAM_LOG", (std::wstring(argv[0]) + L".child.log").c_str());
        if (!device_up()) {
            printf("  child: no host device\n");
            return 3;
        }
        std::wstring what = argv[2];
        if (what == L"race") return child_race();
        if (what == L"backoff") return child_backoff();
        if (what == L"journal") return child_journal(_wtoi(argv[3]));
        if (what == L"meter") return child_meter();
        if (what == L"gate") return child_gate(_wtoi(argv[3]));
        if (what == L"lane") return _wtoi(argv[3]) == 3 ? child_park() : child_lane(_wtoi(argv[3]));
        if (what == L"runaway") return child_runaway(_wtoi(argv[3]));
        Args a;
        for (int i = 2; i < argc; i++) {
            std::wstring o = argv[i];
            auto next = [&] { return i + 1 < argc ? std::wstring(argv[++i]) : std::wstring(); };
            if (o == L"--use") {
                std::wstring r = next();
                a.use_from = _wtoi(r.c_str());
                a.use_to = _wtoi(r.substr(r.find(L'-') + 1).c_str());
            } else if (o == L"--compiled") a.expect_compiled = _wtoi(next().c_str());
            else if (o == L"--loaded") a.expect_loaded = _wtoi(next().c_str());
            else if (o == L"--entries") a.expect_entries = _wtoi(next().c_str());
            else if (o == L"--save") a.save = true;
            else if (o == L"--reacquire") a.reacquire = true;
            else if (o == L"--hold") a.hold = next();
            else if (o == L"--title") CHECK(pcache::set_title(next().c_str()));
        }
        return child_start(a);
    }
    wchar_t temp[MAX_PATH];
    GetEnvironmentVariableW(L"XL_TEST_DIR", temp, MAX_PATH) || GetTempPathW(MAX_PATH, temp);
    g_root = std::wstring(temp) + L"\\xl_pcache_test";
    SetEnvironmentVariableW(L"GULFSTREAM_LOG", (g_root + L".log").c_str());
    const std::wstring only = argc > 1 ? argv[1] : L"";
    auto want = [&](const wchar_t* c) { return only.empty() || only == c; };

    if (want(L"dxil")) CHECK(dxil_test() == 0);
    if (want(L"race")) {
        printf("race: release 1 -> 0 against an acquire + release of the same name\n");
        CHECK(run_child(fresh_dir(L"race"), L"race", L"XL_PCACHE_TEST_RELEASE_PAUSE_MS=30") == 0);
    }
    if (want(L"identity")) {
        printf("identity: one file per title\n");
        std::wstring d = fresh_dir(L"identity");
        std::wstring t1 = d + L"\\title_one.exe", t2 = d + L"\\title_two.exe";
        CopyFileW(g_self.c_str(), t1.c_str(), FALSE);
        CopyFileW(g_self.c_str(), t2.c_str(), FALSE);
        CHECK(run_child(d, L"--use 0-1 --compiled 2 --save --title \"" + t1 + L"\"") == 0);
        CHECK(run_child(d, L"--use 0-1 --loaded 2 --title \"" + t1 + L"\"") == 0);
        CHECK(run_child(d, L"--use 0-1 --compiled 2 --save --title \"" + t2 + L"\"") == 0);
        const int files = count_files(d, L"xl_pipelines.*.pcache");
        printf("  %d cache files for two titles\n", files);
        CHECK(files == 2);
    }
    if (want(L"merge")) {
        printf("merge: two processes read the same file and save in turn\n");
        std::wstring d = fresh_dir(L"merge");
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, L"Local\\xl_pcache_test_merge_ready");
        HANDLE go = CreateEventW(nullptr, TRUE, FALSE, L"Local\\xl_pcache_test_merge_go");
        HANDLE first = nullptr;
        run_child(d, L"--use 0-4 --compiled 5 --save --hold Local\\xl_pcache_test_merge", L"XL_PIPELINE_CACHE_SAVE_MS=600000",
                  &first);   // no save of its own until told
        CHECK(WaitForSingleObject(ready, 60000) == WAIT_OBJECT_0);
        CHECK(run_child(d, L"--use 5-9 --compiled 5 --save --entries 5") == 0);   // read before the first saves
        SetEvent(go);
        WaitForSingleObject(first, 60000);
        DWORD code = 99;
        GetExitCodeProcess(first, &code);
        CloseHandle(first);
        CHECK(code == 0);
        CHECK(run_child(d, L"--use 0-9 --compiled 0 --loaded 10") == 0);
        CloseHandle(ready);
        CloseHandle(go);
    }
    if (want(L"backoff")) {
        printf("backoff: a save that fails is tried again later and later\n");
        CHECK(run_child(fresh_dir(L"backoff"), L"backoff") == 0);
    }
    if (want(L"compact")) {
        printf("compact: unused entries dropped without loading the kept ones (KEEP=2)\n");
        std::wstring d = fresh_dir(L"compact");
        const wchar_t* keep = L"XL_PIPELINE_CACHE_KEEP=2";
        CHECK(run_child(d, L"--use 0-9 --compiled 10 --save --entries 10", keep) == 0);
        CHECK(run_child(d, L"--use 0-2 --loaded 3 --save --entries 10", keep) == 0);
        CHECK(run_child(d, L"--use 3-5 --loaded 3 --save --entries 6", keep) == 0);   // 0-2 kept unloaded, 6-9 gone
        CHECK(run_child(d, L"--use 0-5 --compiled 0 --loaded 6", keep) == 0);
    }
    if (want(L"remap")) {
        printf("remap: the new file cannot be mapped after a save\n");
        CHECK(run_child(fresh_dir(L"remap"), L"--use 0-3 --compiled 4 --save --reacquire", L"XL_PCACHE_TEST_FAIL_REMAP=1") == 0);
    }
    if (want(L"header")) {
        printf("header: a changed header field, an entry out of bounds\n");
        std::wstring d = fresh_dir(L"header");
        CHECK(run_child(d, L"--use 0-3 --compiled 4 --save") == 0);
        std::wstring file = find_file(d, L"xl_pipelines.*.pcache");
        std::vector<uint8_t> good, bad;
        CHECK(read_all(file, good));
        if (good.size() > 4096) {
            bad = good;
            bad[kStarts] ^= 0x40;   // a field the old format did not hash
            CHECK(write_all(file, bad));
            CHECK(run_child(d, L"--use 0-3 --compiled 4") == 0);   // refused: everything compiled
            bad = good;
            uint64_t payload_offset = 0;
            memcpy(&payload_offset, &bad[kPayloadOffset], 8);
            uint64_t beyond = 1ull << 40;
            memcpy(&bad[kHeaderBytes + 24], &beyond, 8);   // entry 0's offset beyond the payload
            uint32_t entries = 0;
            memcpy(&entries, &bad[kEntries], 4);
            uint64_t h = pcache::hash64(&bad[kHeaderBytes], (size_t)entries * 40, 1);
            memcpy(&bad[kIndexHash], &h, 8);
            memset(&bad[kHeaderHash], 0, 8);
            h = pcache::hash64(bad.data(), kHeaderBytes, 3);
            memcpy(&bad[kHeaderHash], &h, 8);
            CHECK(write_all(file, bad));
            CHECK(run_child(d, L"--use 0-3 --compiled 1 --loaded 3") == 0);   // the one entry left out, the rest loads
        }
    }
    if (want(L"journal")) {
        printf("journal: records across processes, roots in order, a torn tail\n");
        std::wstring d = fresh_dir(L"journal");
        CHECK(run_child(d, L"journal 1") == 0);
        std::wstring file = find_file(d, L"xl_journal.*.bin");
        std::vector<uint8_t> bytes;
        CHECK(read_all(file, bytes));
        const size_t whole = bytes.size();
        for (int i = 0; i < 13; i++) bytes.push_back((uint8_t)(0xA5 ^ i));   // a record cut short
        CHECK(write_all(file, bytes));
        CHECK(run_child(d, L"journal 2") == 0);
        CHECK(read_all(file, bytes));
        printf("  journal file %zu bytes after the torn tail was cut and a record added (was %zu + 13)\n", bytes.size(), whole);
        CHECK(bytes.size() > whole && (bytes.size() - whole) % 8 == 0);
        CHECK(run_child(d, L"journal 3") == 0);
    }
    if (want(L"meter")) {
        printf("meter: bytes of a metered module by thread and in all\n");
        CHECK(run_child(fresh_dir(L"meter"), L"meter") == 0);
    }
    if (want(L"lane")) {
        printf("lane: one compile over the light limit at a time\n");
        CHECK(run_child(fresh_dir(L"lane"), L"lane 0") == 0);
        printf("lane control: without the lane the second does not wait\n");
        CHECK(run_child(fresh_dir(L"lane1"), L"lane 1") == 0);
        printf("lane watchdog: the heavy one stops allocating\n");
        CHECK(run_child(fresh_dir(L"lane2"), L"lane 2") == 0);
        printf("lane park: a compile over the hard limit\n");
        CHECK(run_child(fresh_dir(L"lane3"), L"lane 3") == 0);
    }
    if (want(L"runaway")) {
        printf("runaway: the list across starts\n");
        std::wstring d = fresh_dir(L"runaway");
        CHECK(run_child(d, L"runaway 1") == 0);
        CHECK(run_child(d, L"runaway 2") == 0);
    }
    if (want(L"gate")) {
        gate_rule_test();
        printf("gate: compiles of the real driver under a 1 MiB compiler budget\n");
        CHECK(run_child(fresh_dir(L"gate"), L"gate 1", L"XL_PIPELINE_COMPILER_MB=1;XL_PIPELINE_COMPILE_RESERVE_MB=0") == 0);
        printf("gate control: the same with a 100 GiB budget (the compiles must overlap)\n");
        CHECK(run_child(fresh_dir(L"gate_control"), L"gate 0", L"XL_PIPELINE_COMPILER_MB=102400;XL_PIPELINE_COMPILE_RESERVE_MB=0") == 0);
    }
    printf("pcache_test: %d checks, %d failed (log %ls.log)\n", g_checks, g_failed, g_root.c_str());
    return g_failed ? 1 : 0;
}
