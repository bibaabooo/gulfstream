// xstest --desc <case> and xstest --descriptor-cost: who writes a descriptor entry's host view and its publication word
// (src\d3d12_xs\README.md, "Buffer UAV publication": the write protocol of the night4fix re-audit, S1-S4 and its NITs).
// D is an entry of a shader-visible heap whose table the d16 kernel (xstest_d16.hlsl) binds: a UAV at D, a raw SRV at
// D + 1. B is a buffer UAV in a CPU-only heap; W is B's 16 native bytes as the title copies them into D itself (a guest
// copy, resolved when D's table is bound). Cases (each has a control that must FAIL, build.cmd):
//   stripes  per round this thread stores W (a stable R32_UINT view of X) into D, a title thread then writes a buffer UAV
//            into D itself (R32_FLOAT or R32_UINT of Y, alternately) while this thread binds D's table: the bind resolves
//            W while the title writes D. While the title thread runs, this thread samples D: whenever the module would
//            accept a d16 store through D (its publication unchanged across the sample), D's host view is a R32_UINT
//            view (X's or Y's). After the title's write, D holds the title's view (it came after the store of W).
//            XL_TEST_COPY_STALL_US widens the bind's copy, XL_TEST_UAV_END_STALL_US the title's write (between its host
//            view and its end). Controls: XL_DESCRIPTOR_RULE_OFF=begin_expect, =end_cas (xs_device.cpp, kRuleNames).
//   memo     1. W stored again is reused (no host copy), proven, D = X's view; 2. a title write into D voids the memo:
//            W stored after it is copied again (control XL_TEST_MEMO_IGNORE_OWN=1: a memo writes do not void);
//            3. after a title write into D, a stale W is refused, and stored again refused from the memo (no second
//            refusal, no host write; the entry keeps its host view);
//            4. S2: a title write begins (XL_TEST_UAV_BEGIN_STALL_US holds it there), W is stored and bound, the write
//            ends with a R32_UINT view of Y; W stored again must give D X's view (control
//            XL_DESCRIPTOR_RULE_OFF=writing_skip,begin_expect: the bind resolves W into the entry being written).
//            XL_DESCRIPTOR_MEMO=0 fails 1 and 3.
//   copies   1. CopyDescriptors with one source handle in two ranges of different sizes: every destination is checked
//            against its own source entry's publication (control XL_TEST_RANGE_LOOKUP_OLD=1: the snapshot found by the
//            handle, the first range's); 2. a title thread rewrites a source R32_FLOAT/R32_UINT while CopyDescriptors
//            and CopyDescriptorsSimple copy it: a destination the module proves for d16 holds a R32_UINT view (control
//            XL_DESCRIPTOR_CARRY_UNCHECKED=1).
//   bytes    the title's data right after a 16-byte view survives the layer's writes (see bytes_case); refused copies
//            and older publications of an entry itself keep its host view. Controls: XL_TEST_SELF32=1,
//            XL_TEST_REFUSAL_NULL=1.
//   self     an entry holding the 32-byte identity of an older generation of itself is tagged again at its first bind
//            (counted), and later binds find it current: no copy onto itself, no registry lock (S3). Control:
//            XL_TEST_SELF_RETAG=0 (the copy onto itself at every bind). Then older bytes of ANOTHER view of the entry
//            stored back (16 and 32 bytes) are refused by name (the fingerprint; control XL_DESCRIPTOR_RULE_OFF=fingerprint).
//   gap      (AUDIT-fable-3 F3) a bind's guest copy into D while a title thread writes a texture or buffer SRV into D: D
//            holds the title's view. Control: XL_DESCRIPTOR_RULE_OFF=plain_redo.
//   binds    (F2) two threads bind one guest copy at once: each bind returns with D resolved. Control: =bind_stripe.
//   store    (F1, the night4 world crash) a title thread plain-stores an inline CBV and its list node at byte 24 while a
//            bind writes D (guest copy, identity copy, re-tag): the node and the CBV survive, the CBV is made at the next
//            bind. Control: =words_cas.
//   moving   (F5) a stable buffer SRV is published, a forced source move keeps D's view, and racing copies leave
//            only the appropriate views. Control: =scratch.
//   outside  (S1 of AUDIT-fable-4) an identity whose source lies outside the host heap: one attempt per bind, counted as
//            identity_failed, nothing left to a writer (identity_busy), D keeps its view. Control: =identity_once.
// --descriptor-cost [N]: ns per table bind (D is itself; W stored again; a refused W stored again; an older identity of
// the entry itself), per CopyDescriptorsSimple of 1 and 16 entries, per buffer UAV and per SRV the title writes. Median
// of five runs of N (default 20,000). XL_DESCRIPTOR_MEMO=0 gives the memo's A/B.
#include <d3d12_xs.h>
#include <xmem.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <thread>
#include <vector>

#include "xs_test.h"
#include "xstest_d16_console.h"

namespace {

int g_failed, g_checks;
#define EXPECT(what)                                                     \
    do {                                                                 \
        g_checks++;                                                      \
        if (!(what)) {                                                   \
            printf("FAILED: %s (line %d)\n", #what, __LINE__);           \
            g_failed++;                                                  \
        }                                                                \
    } while (0)
#define HR(what)                                                         \
    do {                                                                 \
        HRESULT hr_ = (what);                                            \
        if (FAILED(hr_)) {                                               \
            printf("FAILED %#lx: %s (line %d)\n", hr_, #what, __LINE__); \
            return 1;                                                    \
        }                                                                \
    } while (0)

const size_t M = 1 << 20;
const UINT kElements = 64;
constexpr UINT kBufferBytes = D3D12XBOX_DESCRIPTOR_BUFFER_VIEW_SIZE_IN_BYTES;

uint64_t counter(const char* name) {
    static decltype(&XsTestCounter) fn =
        (decltype(fn))GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    return fn ? fn(name) : ~0ull;
}
bool env_is(const char* name, const char* value) {
    char v[16] = {};
    return GetEnvironmentVariableA(name, v, sizeof v) && !strcmp(v, value);
}

struct Env {
    ID3D12Device* device = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList8* list = nullptr;
    ID3DBlob* blob = nullptr;
    ID3D12RootSignature* rs = nullptr;
    ID3D12PipelineState* kernel = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;   // shader-visible
    ID3D12DescriptorHeap* cpu = nullptr;    // CPU-only: the sources B
    UINT stride = 0;
    unsigned char* out = nullptr;
    uint32_t (*host_bytes)(uintptr_t, void*, uint32_t) = nullptr;
    uint32_t (*snapshot)(uintptr_t, void*, uint32_t) = nullptr;
    uint32_t (*d16_bits)(uintptr_t) = nullptr;
    void (*write_stall)(uint32_t, uint32_t) = nullptr;
    uint32_t n = 0;   // host descriptor bytes compared

    D3D12_CPU_DESCRIPTOR_HANDLE entry(UINT k) const {
        return {heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)k * stride};
    }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_entry(UINT k) const {
        return {heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)k * stride};
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_entry(UINT k) const {
        return {cpu->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)k * stride};
    }
    // A placed buffer UAV of the title (CreatePlacedRawUnorderedAccessViewX), `elements` words at out + at.
    void uav(D3D12_CPU_DESCRIPTOR_HANDLE dst, size_t at, DXGI_FORMAT format, UINT elements = kElements) const {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = elements * 4;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = format;
        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = elements;
        uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + at);
        device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, dst);
    }
    // The kernel's raw SRV (its input) at entry k.
    void srv(UINT k) const {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kElements * 4;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Buffer.NumElements = kElements;
        v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + 0x10000);
        device->CreatePlacedRawShaderResourceViewX(&bd, &v, entry(k));
    }
    void store(UINT d, D3D12_CPU_DESCRIPTOR_HANDLE from, UINT bytes = kBufferBytes) const {
        memcpy(D3D12XboxGetWritePointer(entry(d)), D3D12XboxGetCachedReadPointer(from), bytes);
    }
    void begin() const {
        allocator->Reset();
        list->Reset(allocator, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {heap};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(rs);
    }
    // One recording that binds D's table and dispatches the kernel: true when its d16 store was proven.
    bool dispatch(UINT d) const {
        const uint64_t proven = counter("d16_proven");
        begin();
        list->SetPipelineState(kernel);
        list->SetComputeRootDescriptorTable(0, gpu_entry(d));
        list->Dispatch(1, 1, 1);
        list->Close();
        return counter("d16_proven") != proven;
    }
    // One recording that only binds table d (the table's entries are resolved at the bind).
    void bind(UINT d) const {
        begin();
        list->SetComputeRootDescriptorTable(0, gpu_entry(d));
        list->Close();
    }
    // The title's buffer UAV writes wait `begin_us` after their start and `end_us` between their host view and their end.
    void stall(uint32_t begin_us, uint32_t end_us) const { write_stall(begin_us, end_us); }
    bool same(UINT d, const unsigned char* ref) const {
        unsigned char got[64];
        return host_bytes(entry(d).ptr, got, n) == n && !memcmp(got, ref, n);
    }
};

int setup(Env& e) {
    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    D3D12ConfigureVirtualMemoryX(&memory);
    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    HR(D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&e.device)));
    HR(e.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&e.allocator)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HR(e.device->CreateCommandListX(&ld, e.allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&e.list)));
    e.list->Close();
    static D3D12_DESCRIPTOR_RANGE1 ranges[2] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 1}};
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p.DescriptorTable = {2, ranges};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1.NumParameters = 1;
    rd.Desc_1_1.pParameters = &p;
    ID3DBlob* errors = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rd, &e.blob, &errors));
    HR(e.device->CreateRootSignature(0, e.blob->GetBufferPointer(), e.blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&e.rs)));
    const uint64_t ready0 = counter("real_pipelines");
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = e.rs;
    cd.CS = {xstest_d16_console, sizeof xstest_d16_console};
    HR(e.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&e.kernel)));
    const ULONGLONG deadline = GetTickCount64() + 20000;
    while (counter("real_pipelines") < ready0 + 1 && GetTickCount64() < deadline) Sleep(1);
    EXPECT(counter("real_pipelines") == ready0 + 1);
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    HR(e.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&e.heap)));
    D3D12_DESCRIPTOR_HEAP_DESC cpu_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    HR(e.device->CreateDescriptorHeap(&cpu_desc, IID_GRAPHICS_PPV_ARGS(&e.cpu)));
    e.stride = e.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    e.out = (unsigned char*)XMemVirtualAlloc(nullptr, 2 * M, 0x20003000, 0x183, 0x22004);
    EXPECT(e.out != nullptr);
    if (!e.out) return 2;
    Sleep(300);   // the pool's heap is opened on the module's worker
    memset(e.out, 0, 2 * M);
    const HMODULE xs = GetModuleHandleW(L"d3d12_xs.dll");
    e.host_bytes = (decltype(e.host_bytes))GetProcAddress(xs, "XsTestHostDescriptor");
    e.snapshot = (decltype(e.snapshot))GetProcAddress(xs, "XsTestD16Snapshot");
    e.d16_bits = (decltype(e.d16_bits))GetProcAddress(xs, "XsTestDescriptorD16Bits");
    e.write_stall = (decltype(e.write_stall))GetProcAddress(xs, "XsTestWriteStall");
    EXPECT(e.host_bytes != nullptr);
    if (!e.host_bytes) return 2;
    return 0;
}
void teardown(Env& e) {
    typedef void (*LogFn)();
    if (LogFn log = (LogFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsLogCounters")) log();
    e.kernel->Release();
    e.rs->Release();
    e.cpu->Release();
    e.heap->Release();
    e.list->Release();
    e.allocator->Release();
    e.blob->Release();
    e.device->Release();
}

// Reference host descriptors at entries 200.. (R32_UINT of X = 0x1000, R32_FLOAT and R32_UINT of Y = 0x2000).
struct Refs {
    unsigned char x[64], fy[64], uy[64], fx[64];
};
bool references(Env& e, Refs& r) {
    e.uav(e.entry(200), 0x1000, DXGI_FORMAT_R32_UINT);
    e.uav(e.entry(201), 0x2000, DXGI_FORMAT_R32_FLOAT);
    e.uav(e.entry(202), 0x2000, DXGI_FORMAT_R32_UINT);
    e.uav(e.entry(203), 0x1000, DXGI_FORMAT_R32_FLOAT);
    e.n = e.host_bytes(e.entry(200).ptr, r.x, sizeof r.x);
    e.host_bytes(e.entry(201).ptr, r.fy, sizeof r.fy);
    e.host_bytes(e.entry(202).ptr, r.uy, sizeof r.uy);
    e.host_bytes(e.entry(203).ptr, r.fx, sizeof r.fx);
    const bool ok = e.n && memcmp(r.x, r.fy, e.n) && memcmp(r.x, r.uy, e.n) && memcmp(r.fy, r.uy, e.n) && memcmp(r.x, r.fx, e.n);
    printf("references: %u host bytes per view, all four views differ: %s\n", e.n, ok ? "yes" : "NO");
    EXPECT(ok);
    return ok;
}

void spin_ticks(uint64_t ticks) {
    const uint64_t until = __rdtsc() + ticks;
    while (__rdtsc() < until) YieldProcessor();
}

int stripes_case(Env& e, Refs& r) {
    const UINT D = 100;
    e.srv(D + 1);
    const auto B = e.cpu_entry(0);
    e.uav(B, 0x1000, DXGI_FORMAT_R32_UINT);
    char stall_env[16] = {};
    const uint32_t end_us = GetEnvironmentVariableA("XL_TEST_UAV_END_STALL_US", stall_env, sizeof stall_env) ? atoi(stall_env) : 0;
    e.stall(0, end_us);
    std::atomic<uint32_t> go{0}, done{0};
    std::atomic<bool> stop{false};
    std::thread title([&] {
        uint32_t seed = 777, seen = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            const uint32_t k = go.load(std::memory_order_acquire);
            if (k == seen) {
                YieldProcessor();
                continue;
            }
            seen = k;
            seed = seed * 1664525u + 1013904223u;
            spin_ticks((seed >> 24) * 40);   // 0 .. ~10,000 ticks: before, during or after the bind's copy
            e.uav(e.entry(D), 0x2000, (k & 1) ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R32_UINT);
            done.store(k, std::memory_order_release);
        }
    });
    uint64_t rounds = 0, samples = 0, claimed = 0, claimed_wrong = 0, proven = 0, final_wrong = 0, after_wrong = 0;
    const uint64_t busy0 = counter("buffer_sync_busy"), published0 = counter("buffer_sync_published");
    const ULONGLONG end = GetTickCount64() + 3000;
    unsigned char got[64];
    while (GetTickCount64() < end && rounds < 50000) {
        const uint32_t k = uint32_t(++rounds);
        e.store(D, B);
        go.store(k, std::memory_order_release);
        proven += e.dispatch(D);
        while (done.load(std::memory_order_acquire) != k) {
            const uint32_t bits = e.snapshot(e.entry(D).ptr, got, e.n);
            ++samples;
            if (bits != ~0u && bits >= 16) {
                ++claimed;
                if (memcmp(got, r.x, e.n) && memcmp(got, r.uy, e.n) && claimed_wrong++ < 4)
                    printf("   round %u: a d16 proof (%u bits) over a host view that is no R32_UINT view\n", k, bits);
            }
        }
        const bool want_float = k & 1;
        if (!e.same(D, want_float ? r.fy : r.uy) && final_wrong++ < 4)
            printf("   round %u: after the title's write D does not hold the title's view\n", k);
        const bool again = e.dispatch(D);   // D's words are the title's own now
        if ((again == want_float || !e.same(D, want_float ? r.fy : r.uy)) && after_wrong++ < 4)
            printf("   round %u: bound again, proof %d for a %s view\n", k, int(again), want_float ? "float" : "uint");
    }
    stop = true;
    title.join();
    e.stall(0, 0);
    printf("stripes: %llu rounds, %llu samples while the title wrote D, %llu of them proven (%llu over a view that is "
           "no R32_UINT view), %llu dispatches proven at the bind; D not the title's view after its write %llu, wrong "
           "when bound again %llu; guest copies published %llu, left to a title write %llu\n",
           rounds, samples, claimed, claimed_wrong, proven, final_wrong, after_wrong,
           counter("buffer_sync_published") - published0, counter("buffer_sync_busy") - busy0);
    EXPECT(rounds > 100);
    EXPECT(proven > 0);
    EXPECT(claimed_wrong == 0);
    EXPECT(final_wrong == 0);
    EXPECT(after_wrong == 0);
    return 0;
}

int memo_case(Env& e, Refs& r) {
    const UINT D = 110;
    e.srv(D + 1);
    const auto B = e.cpu_entry(1);
    e.uav(B, 0x1000, DXGI_FORMAT_R32_UINT);
    auto c = [](const char* n) { return counter(n); };
    // 1. Reused: the first bind copies, three more find the memo.
    {
        const uint64_t p0 = c("buffer_sync_published"), r0 = c("buffer_sync_reused");
        e.store(D, B);
        const bool first = e.dispatch(D);
        bool all = first && e.same(D, r.x);
        for (int i = 0; i < 3; ++i) {
            e.store(D, B);
            all &= e.dispatch(D) && e.same(D, r.x);
        }
        const uint64_t published = c("buffer_sync_published") - p0, reused = c("buffer_sync_reused") - r0;
        printf("memo 1. W stored four times: published %llu, reused %llu, every dispatch proven on X's view: %s\n",
               published, reused, all ? "yes" : "NO");
        EXPECT(published == 1);
        EXPECT(reused == 3);
        EXPECT(all);
    }
    // 2. The title writes D (R32_FLOAT of Y): W stored again is copied again, not reused.
    {
        e.uav(e.entry(D), 0x2000, DXGI_FORMAT_R32_FLOAT);
        const uint64_t p0 = c("buffer_sync_published"), r0 = c("buffer_sync_reused");
        e.store(D, B);
        const bool proven = e.dispatch(D);
        const bool x = e.same(D, r.x);
        printf("memo 2. a title write into D, then W: published %llu, reused %llu, proven %d, D holds X's view: %s\n",
               c("buffer_sync_published") - p0, c("buffer_sync_reused") - r0, int(proven), x ? "yes" : "NO");
        EXPECT(c("buffer_sync_published") - p0 == 1);
        EXPECT(c("buffer_sync_reused") - r0 == 0);
        EXPECT(proven);
        EXPECT(x);
    }
    // 3. A refused copy: B is written again after W was taken (W names B's older publication).
    {
        unsigned char w[kBufferBytes];
        memcpy(w, D3D12XboxGetCachedReadPointer(B), sizeof w);
        e.uav(B, 0x1000, DXGI_FORMAT_R32_UINT);   // B's publication moves: W is stale
        // (the title writes D first: D's memo of case 2 named these very words, and D still holds that resolution's view)
        e.uav(e.entry(D), 0x2000, DXGI_FORMAT_R32_FLOAT);
        const uint64_t u0 = c("buffer_sync_unavailable"), m0 = c("buffer_sync_refused_memo"), p0 = c("buffer_sync_published");
        memcpy(D3D12XboxGetWritePointer(e.entry(D)), w, sizeof w);
        const bool first = e.dispatch(D);
        memcpy(D3D12XboxGetWritePointer(e.entry(D)), w, sizeof w);
        const bool second = e.dispatch(D);
        const uint64_t refused = c("buffer_sync_unavailable") - u0, memo = c("buffer_sync_refused_memo") - m0;
        e.store(D, B);   // B's current words: published
        const bool fresh = e.dispatch(D) && e.same(D, r.x);
        printf("memo 3. a stale W stored twice: refused %llu, refused from the memo %llu, proven %d/%d; B's current "
               "words: published %llu, proven on X's view %s\n", refused, memo, int(first), int(second),
               c("buffer_sync_published") - p0, fresh ? "yes" : "NO");
        EXPECT(refused == 1);
        EXPECT(memo == 1);
        EXPECT(!first && !second);
        EXPECT(c("buffer_sync_published") - p0 == 1);
        EXPECT(fresh);
    }
    // 4. S2: a title write of D begins, the bind meets it, the write ends with R32_UINT of Y; W stored again.
    {
        // The title's write waits 300 ms after its begin; the bind must fall inside that wait. Under load (other GPU
        // jobs) a run where the bind came later than 250 ms after the thread's start proves nothing and is repeated.
        bool y = false, inside = false;
        for (int attempt = 0; attempt < 4 && !inside; ++attempt) {
            e.stall(300000, 0);
            std::atomic<bool> started{false};
            std::thread title([&] {
                started.store(true, std::memory_order_release);
                e.uav(e.entry(D), 0x2000, DXGI_FORMAT_R32_UINT);
            });
            while (!started.load(std::memory_order_acquire)) YieldProcessor();
            const ULONGLONG t0 = GetTickCount64();
            Sleep(20);   // the title's write has begun and waits
            e.store(D, B);
            e.dispatch(D);
            inside = GetTickCount64() - t0 < 250;
            title.join();
            e.stall(0, 0);
            y = e.same(D, r.uy);
            if (!inside) printf("memo 4. attempt %d: the bind came %llu ms after the write began: repeated\n", attempt,
                                GetTickCount64() - t0);
        }
        EXPECT(inside);
        e.store(D, B);
        const bool proven = e.dispatch(D);
        const bool x = e.same(D, r.x);
        printf("memo 4. a title write begun before a bind of W and ended after it: D held Y's view after it %s; W "
               "stored again: proven %d, D holds X's view: %s\n", y ? "yes" : "NO", int(proven), x ? "yes" : "NO");
        EXPECT(y);
        EXPECT(proven);
        EXPECT(x);
    }
    return 0;
}

int copies_case(Env& e, Refs& r) {
    // 1. Sources S0 = R32_UINT of X, S1 = R32_FLOAT of Y, S2 = R32_UINT of Y; ranges {S0 x1, S0 x3} into D0..D0+3.
    {
        const UINT D0 = 300;
        e.uav(e.cpu_entry(10), 0x1000, DXGI_FORMAT_R32_UINT);
        e.uav(e.cpu_entry(11), 0x2000, DXGI_FORMAT_R32_FLOAT);
        e.uav(e.cpu_entry(12), 0x2000, DXGI_FORMAT_R32_UINT);
        const D3D12_CPU_DESCRIPTOR_HANDLE dests[1] = {e.entry(D0)};
        const UINT dest_sizes[1] = {4};
        const D3D12_CPU_DESCRIPTOR_HANDLE sources[2] = {e.cpu_entry(10), e.cpu_entry(10)};
        const UINT source_sizes[2] = {1, 3};
        const uint64_t moved0 = counter("buffer_carry_moved");
        e.device->CopyDescriptors(1, dests, dest_sizes, 2, sources, source_sizes, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        uint32_t bits[4];
        for (UINT i = 0; i < 4; ++i) bits[i] = e.d16_bits(e.entry(D0 + i).ptr);
        const bool views = e.same(D0, r.x) && e.same(D0 + 1, r.x) && e.same(D0 + 2, r.fy) && e.same(D0 + 3, r.uy);
        printf("copies 1. one source handle in ranges of 1 and 3 entries: d16 bits %u %u %u %u (want 32 32 0 32), views "
               "right %s, destinations tagged moved %llu\n", bits[0], bits[1], bits[2], bits[3], views ? "yes" : "NO",
               counter("buffer_carry_moved") - moved0);
        EXPECT(bits[0] == 32 && bits[1] == 32 && bits[2] == 0 && bits[3] == 32);
        EXPECT(views);
        EXPECT(counter("buffer_carry_moved") == moved0);
    }
    // 2. A title thread rewrites S (R32_FLOAT / R32_UINT of X) while this thread copies it through the API.
    {
        const auto S = e.cpu_entry(20);
        e.uav(S, 0x1000, DXGI_FORMAT_R32_UINT);
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> writes{0};
        std::thread title([&] {
            uint32_t seed = 4242;
            while (!stop.load(std::memory_order_relaxed)) {
                e.uav(S, 0x1000, DXGI_FORMAT_R32_FLOAT);
                seed = seed * 1664525u + 1013904223u;
                spin_ticks((seed >> 24) * 100);
                e.uav(S, 0x1000, DXGI_FORMAT_R32_UINT);
                seed = seed * 1664525u + 1013904223u;
                spin_ticks((seed >> 24) * 100);
                writes.fetch_add(1, std::memory_order_relaxed);
            }
        });
        const UINT D1 = 310, D2 = 320;
        uint64_t rounds = 0, proven = 0, wrong = 0;
        const uint64_t moved0 = counter("buffer_carry_moved");
        const ULONGLONG end = GetTickCount64() + 2000;
        while (GetTickCount64() < end && rounds < 100000) {
            ++rounds;
            const D3D12_CPU_DESCRIPTOR_HANDLE dests[2] = {e.entry(D1), e.entry(D1 + 1)};
            const UINT sizes[2] = {1, 1};
            const D3D12_CPU_DESCRIPTOR_HANDLE sources[2] = {S, S};
            e.device->CopyDescriptors(2, dests, sizes, 2, sources, sizes, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            e.device->CopyDescriptorsSimple(1, e.entry(D2), S, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (UINT d : {D1, D1 + 1, D2}) {
                if (e.d16_bits(e.entry(d).ptr) < 32) continue;
                ++proven;
                if (!e.same(d, r.x) && wrong++ < 4) printf("   round %llu: entry %u proven over a view that is not X's R32_UINT\n", rounds, d);
            }
        }
        stop = true;
        title.join();
        printf("copies 2. %llu rounds of API copies against %llu source rewrites: %llu destinations proven, %llu of them "
               "over another view; destinations tagged moved %llu\n", rounds, writes.load(), proven, wrong,
               counter("buffer_carry_moved") - moved0);
        EXPECT(proven > 0);
        EXPECT(wrong == 0);
        EXPECT(counter("buffer_carry_moved") > moved0);
    }
    return 0;
}

int self_case(Env& e) {
    const UINT E = 400;   // the table at E - 1: a UAV range (E - 1) and the SRV range (E)
    // A texture view (32 console bytes: the 32-byte identity; a buffer SRV's is 16 bytes, xstest --desc bytes).
    auto texture_srv = [&] {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        e.device->CreateShaderResourceView(nullptr, &v, e.entry(E));
    };
    texture_srv();
    unsigned char older[32];
    memcpy(older, D3D12XboxGetCachedReadPointer(e.entry(E)), sizeof older);
    texture_srv();   // a newer generation of E
    memcpy(D3D12XboxGetWritePointer(e.entry(E)), older, sizeof older);
    const uint64_t retag0 = counter("sync_self_retag"), onto0 = counter("copies_onto_themselves");
    const uint64_t copied0 = counter("sync_copied");
    for (int i = 0; i < 10; ++i) e.bind(E - 1);
    const uint64_t retag = counter("sync_self_retag") - retag0, onto = counter("copies_onto_themselves") - onto0;
    const uint64_t copied = counter("sync_copied") - copied0;
    printf("self: an older identity of the entry itself, ten binds: tagged again %llu, copies onto itself %llu, host "
           "copies %llu\n", retag, onto, copied);
    EXPECT(retag == 1);
    EXPECT(onto == 0);
    EXPECT(copied == 0);
    // The fingerprint (AUDIT-fable-3 NIT): the title stores back the bytes of an older write of the entry that made ANOTHER
    // view. 16 bytes: D was a R32_UINT view of X, is one of Y now; 32 bytes: F was a R8G8B8A8 texture view, is a R32_FLOAT
    // one now. Both are refused by name (no proof, the view in place kept). Control: XL_DESCRIPTOR_RULE_OFF=fingerprint.
    const UINT D = 410, F = 420;
    e.srv(D + 1);
    e.uav(e.entry(D), 0x1000, DXGI_FORMAT_R32_UINT);
    unsigned char older16[16];
    memcpy(older16, D3D12XboxGetCachedReadPointer(e.entry(D)), sizeof older16);
    e.uav(e.entry(D), 0x2000, DXGI_FORMAT_R32_UINT);
    unsigned char y[64];
    e.host_bytes(e.entry(D).ptr, y, sizeof y);
    memcpy(D3D12XboxGetWritePointer(e.entry(D)), older16, sizeof older16);
    const uint64_t other0 = counter("buffer_sync_self_other"), self0 = counter("buffer_sync_self");
    const bool proven = e.dispatch(D);
    const bool kept = e.same(D, y);
    const uint64_t other16 = counter("buffer_sync_self_other") - other0, self16 = counter("buffer_sync_self") - self0;
    // (two small committed textures: null views of different formats may have the same host bytes)
    ID3D12Resource* tex[2] = {};
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = 16;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    for (auto*& t : tex)
        EXPECT(SUCCEEDED(e.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON,
                                                           nullptr, IID_GRAPHICS_PPV_ARGS(&t))));
    e.device->CreateShaderResourceView(tex[0], nullptr, e.entry(F));
    unsigned char older32[32], first_view[64];
    memcpy(older32, D3D12XboxGetCachedReadPointer(e.entry(F)), sizeof older32);
    e.host_bytes(e.entry(F).ptr, first_view, sizeof first_view);
    e.device->CreateShaderResourceView(tex[1], nullptr, e.entry(F));
    EXPECT(!e.same(F, first_view));
    memcpy(D3D12XboxGetWritePointer(e.entry(F)), older32, sizeof older32);
    const uint64_t other32_0 = counter("sync_self_other"), retag32_0 = counter("sync_self_retag");
    e.bind(F - 1);
    const uint64_t other32 = counter("sync_self_other") - other32_0, retag32 = counter("sync_self_retag") - retag32_0;
    printf("self: older bytes of another view stored back: 16 bytes refused by name %llu (tagged again %llu), proven %d, "
           "view kept %s; 32 bytes refused by name %llu (tagged again %llu)\n", other16, self16, int(proven),
           kept ? "yes" : "NO", other32, retag32);
    EXPECT(other16 == 1 && self16 == 0);
    EXPECT(!proven);
    EXPECT(kept);
    EXPECT(other32 == 1 && retag32 == 0);
    for (auto* t : tex)
        if (t) t->Release();
    return 0;
}

// bytes: the title's own data right after a 16-byte view (a list node at byte 24 after an inline CBV, README "Inline CBVs
// own 16 bytes, not 32"; the night4 world crash) survives every write of the layer's: a buffer SRV's creation, binds of
// an inline CBV, a guest copy resolved, reused, refused and stored back as an older publication of the entry itself, and
// API copies of a CBV and of a buffer SRV. A refused copy and an older publication of the entry itself keep the entry's
// host view (night3fix made it null). Controls: XL_TEST_SELF32=1 (32-byte identities for every view: the bytes after a
// buffer SRV are written), XL_TEST_REFUSAL_NULL=1 (refusals make the host view null).
int bytes_case(Env& e, Refs& r) {
    static const uint32_t pattern[4] = {0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u};
    auto put = [&](UINT k) { memcpy((char*)D3D12XboxGetWritePointer(e.entry(k)) + 16, pattern, 16); };
    UINT clobbered = 0;
    auto kept = [&](UINT k, const char* what) {
        const bool ok = !memcmp((const char*)D3D12XboxGetCachedReadPointer(e.entry(k)) + 16, pattern, 16);
        if (!ok && clobbered++ < 8) printf("   bytes 16..31 of entry %u written by the layer: %s\n", k, what);
        return ok;
    };
    // 1. An inline CBV (16 bytes) with the title's data behind it, bound (made on the host at the bind).
    const UINT C = 500;
    D3D12_CONSTANT_BUFFER_VIEW_DESC cv{};
    cv.BufferLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(e.out + 0x20000);
    cv.SizeInBytes = 256;
    e.device->CreateConstantBufferView(&cv, e.entry(C));
    put(C);
    e.bind(C);
    e.bind(C);
    kept(C, "an inline CBV bound");
    // 2. A buffer SRV made over the title's data (the console writes its 16 bytes).
    const UINT S = 510;
    put(S);
    e.srv(S);
    kept(S, "a buffer SRV made");
    e.bind(S - 1);
    kept(S, "a buffer SRV bound");
    // 3. A guest copy W of B into D with the title's data behind it: resolved, reused, refused (stale), then D's own
    // older bytes stored back after the title made the same view again.
    const UINT D = 520;
    e.srv(D + 1);
    const auto B = e.cpu_entry(50);
    e.uav(B, 0x1000, DXGI_FORMAT_R32_UINT);
    put(D);
    e.store(D, B);
    const bool resolved = e.dispatch(D) && e.same(D, r.x);
    kept(D, "a guest copy resolved");
    for (int i = 0; i < 3; ++i) {
        e.store(D, B);
        e.dispatch(D);
    }
    kept(D, "a guest copy reused");
    // (W2 of another source B2, taken before B2 was written again: never resolved into D, so no memo holds it)
    const auto B2 = e.cpu_entry(51);
    e.uav(B2, 0x2000, DXGI_FORMAT_R32_UINT);
    unsigned char stale[kBufferBytes];
    memcpy(stale, D3D12XboxGetCachedReadPointer(B2), sizeof stale);
    e.uav(B2, 0x2000, DXGI_FORMAT_R32_UINT);   // W2 is stale now
    memcpy(D3D12XboxGetWritePointer(e.entry(D)), stale, sizeof stale);
    const bool refused_proven = e.dispatch(D);
    const bool refused_view = e.same(D, r.x);   // the host view is kept
    kept(D, "a guest copy refused");
    e.uav(e.entry(D), 0x1000, DXGI_FORMAT_R32_UINT);
    put(D);
    unsigned char older[kBufferBytes];
    memcpy(older, D3D12XboxGetCachedReadPointer(e.entry(D)), sizeof older);
    e.uav(e.entry(D), 0x1000, DXGI_FORMAT_R32_UINT);   // the same view made again: a newer publication
    put(D);
    memcpy(D3D12XboxGetWritePointer(e.entry(D)), older, sizeof older);
    const uint64_t self0 = counter("buffer_sync_self");
    const bool self_proven = e.dispatch(D);
    const bool self_view = e.same(D, r.x);
    const bool again = e.dispatch(D);
    kept(D, "an older publication of the entry itself");
    // 4. API copies of an inline CBV and of a buffer SRV into entries with the title's data behind them.
    const UINT T = 530;
    put(T);
    put(T + 1);
    e.device->CopyDescriptorsSimple(1, e.entry(T), e.entry(C), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    e.device->CopyDescriptorsSimple(1, e.entry(T + 1), e.entry(S), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    kept(T, "an inline CBV copied");
    kept(T + 1, "a buffer SRV copied");
    e.bind(T);
    kept(T, "a copied CBV bound");
    kept(T + 1, "a copied buffer SRV bound");
    printf("bytes: the title's bytes 16..31 written by the layer %u times; a guest copy resolved on X's view %s; a stale "
           "copy: proven %d, host view kept %s; an older publication of the entry itself: proven %d (then %d), host view "
           "kept %s, counted %llu\n", clobbered, resolved ? "yes" : "NO", int(refused_proven), refused_view ? "yes" : "NO",
           int(self_proven), int(again), self_view ? "yes" : "NO", counter("buffer_sync_self") - self0);
    EXPECT(clobbered == 0);
    EXPECT(resolved);
    EXPECT(!refused_proven);
    EXPECT(refused_view);
    EXPECT(self_proven && again);
    EXPECT(self_view);
    EXPECT(counter("buffer_sync_self") - self0 == 1);
    return 0;
}

// The AUDIT-fable-3 fixtures (F1-F3, F5, the fingerprint NIT). Helpers: a raw buffer SRV of `at` (16 console bytes), a
// null texture SRV in `format` (32 console bytes), the console's 16 bytes of an inline CBV (as the header's inline
// CreateConstantBufferView writes them), a second recording thread.
void raw_srv_at(Env& e, D3D12_CPU_DESCRIPTOR_HANDLE dst, size_t at) {
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kElements * 4;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R32_TYPELESS;
    v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Buffer.NumElements = kElements;
    v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(e.out + at);
    e.device->CreatePlacedRawShaderResourceViewX(&bd, &v, dst);
}
void texture_srv(Env& e, D3D12_CPU_DESCRIPTOR_HANDLE dst, DXGI_FORMAT format) {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = format;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    e.device->CreateShaderResourceView(nullptr, &v, dst);
}
void cbv_at(Env& e, D3D12_CPU_DESCRIPTOR_HANDLE dst, size_t at) {
    D3D12_CONSTANT_BUFFER_VIEW_DESC cv{};
    cv.BufferLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(e.out + at);
    cv.SizeInBytes = 256;
    e.device->CreateConstantBufferView(&cv, dst);
}
void inline_cbv_words(Env& e, size_t at, uint64_t* out) {
    out[0] = (uint64_t)(uintptr_t)(e.out + at) + D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE;
    out[1] = ((256ull + 15) >> 4) + D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT;
}
struct Recorder {   // a second thread's allocator and list
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList8* list = nullptr;
    bool make(Env& e) {
        if (FAILED(e.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&allocator)))) return false;
        D3D12XBOX_COMMAND_LIST_DESC ld{};
        ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(e.device->CreateCommandListX(&ld, allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&list)))) return false;
        list->Close();
        return true;
    }
    void bind(Env& e, UINT d) {
        allocator->Reset();
        list->Reset(allocator, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {e.heap};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(e.rs);
        list->SetComputeRootDescriptorTable(0, e.gpu_entry(d));
        list->Close();
    }
    ~Recorder() {
        if (list) list->Release();
        if (allocator) allocator->Release();
    }
};
const uint8_t kNode[8] = {0x4E, 0x4F, 0x44, 0x45, 0xA1, 0xB2, 0xC3, 0xD4};   // the title's list node at byte 24

// gap (F3): this thread stores W (a guest copy of a R32_UINT view of X) into D and binds D's table; a title thread writes
// a view without proof into D meanwhile through the device (a null texture SRV, 32 bytes, and a raw buffer SRV, 16
// bytes, alternately; the title's CBVs are the header's inline stores, xstest --desc store).
// XL_TEST_BIND_BEGIN_STALL_US holds the bind's write between its begin and its host copy, XL_TEST_PLAIN_STALL_US the
// title's between its begin and its words, XL_TEST_BIND_READ_STALL_US the bind between its read under the stripe and
// its begin. After both, D holds the title's view, also after one more bind. Controls: XL_DESCRIPTOR_RULE_OFF=plain_redo
// (the known gap of night4fix: the bind's copy may land after the title's view), =begin_words (with the read stall: the
// title's whole write between the bind's read and its begin).
int gap_case(Env& e, Refs& r) {
    const UINT D = 600;
    e.srv(D + 1);
    const auto B = e.cpu_entry(2);
    e.uav(B, 0x1000, DXGI_FORMAT_R32_UINT);
    unsigned char tex[64], cbv[64];   // (cbv: the buffer SRV's view)
    texture_srv(e, e.entry(204), DXGI_FORMAT_R8G8B8A8_UNORM);
    raw_srv_at(e, e.entry(205), 0x6000);
    e.host_bytes(e.entry(204).ptr, tex, sizeof tex);
    e.host_bytes(e.entry(205).ptr, cbv, sizeof cbv);
    EXPECT(memcmp(tex, cbv, e.n) && memcmp(tex, r.x, e.n) && memcmp(cbv, r.x, e.n));
    std::atomic<uint32_t> go{0}, done{0};
    std::atomic<bool> stop{false};
    std::thread title([&] {
        uint32_t seed = 991, seen = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            const uint32_t k = go.load(std::memory_order_acquire);
            if (k == seen) {
                YieldProcessor();
                continue;
            }
            seen = k;
            seed = seed * 1664525u + 1013904223u;
            spin_ticks((seed >> 24) * 300);   // (0..~20 us: across the bind's write)
            if (k & 1) texture_srv(e, e.entry(D), DXGI_FORMAT_R8G8B8A8_UNORM);
            else raw_srv_at(e, e.entry(D), 0x6000);
            done.store(k, std::memory_order_release);
        }
    });
    const uint64_t redone0 = counter("plain_redone");
    uint64_t rounds = 0, wrong = 0, wrong_again = 0;
    const ULONGLONG end = GetTickCount64() + 3000;
    while (GetTickCount64() < end && rounds < 20000) {
        const uint32_t k = uint32_t(++rounds);
        e.store(D, B);
        go.store(k, std::memory_order_release);
        e.bind(D);
        while (done.load(std::memory_order_acquire) != k) YieldProcessor();
        const unsigned char* want = (k & 1) ? tex : cbv;
        if (!e.same(D, want) && wrong++ < 4) printf("   round %u: D does not hold the title's %s\n", k, (k & 1) ? "texture SRV" : "buffer SRV");
        e.bind(D);
        if (!e.same(D, want) && wrong_again++ < 4) printf("   round %u: bound again, D does not hold the title's %s\n", k, (k & 1) ? "texture SRV" : "buffer SRV");
    }
    stop = true;
    title.join();
    const uint64_t redone = counter("plain_redone") - redone0;
    printf("gap: %llu rounds of a bind's guest copy against a title write without proof: D not the title's view %llu, "
           "after one more bind %llu; title writes made again under the stripe %llu\n", rounds, wrong, wrong_again, redone);
    EXPECT(rounds > 100);
    EXPECT(wrong == 0);
    EXPECT(wrong_again == 0);
    return 0;
}

// binds (F2): two threads bind D's table at once after this thread stored W1 or W2 (guest copies of R32_UINT views of X
// and of Y, alternately: every round resolves). When either bind returns, D is resolved: its publication proves the
// R32_UINT view its words name and the host view is that view. XL_TEST_COPY_STALL_US widens the resolving bind's write.
// Control: XL_DESCRIPTOR_RULE_OFF=bind_stripe (a bind that meets kind 2 goes on at once: its ring copy reads the view
// before the other bind's copy is there).
int binds_case(Env& e, Refs& r) {
    const UINT D = 610;
    e.srv(D + 1);
    const auto B1 = e.cpu_entry(3), B2 = e.cpu_entry(4);
    e.uav(B1, 0x1000, DXGI_FORMAT_R32_UINT);
    e.uav(B2, 0x2000, DXGI_FORMAT_R32_UINT);
    Recorder second;
    EXPECT(second.make(e));
    std::atomic<uint32_t> go{0}, done{0};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> wrong2{0};
    auto check = [&](uint32_t k, const char* who) {
        unsigned char got[64];
        const uint32_t bits = e.snapshot(e.entry(D).ptr, got, e.n);
        const bool ok = bits == 32 && !memcmp(got, (k & 1) ? r.uy : r.x, e.n);
        if (!ok && who) printf("   round %u: %s's bind returned with D unresolved (d16 bits %d, view %s)\n", k, who, int(bits),
                        !memcmp(got, (k & 1) ? r.uy : r.x, e.n) ? "right" : "not the words'");
        return ok;
    };
    std::thread other([&] {
        uint32_t seen = 0, said = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            const uint32_t k = go.load(std::memory_order_acquire);
            if (k == seen) {
                YieldProcessor();
                continue;
            }
            seen = k;
            second.bind(e, D);
            unsigned char got[64];
            const uint32_t bits = e.snapshot(e.entry(D).ptr, got, e.n);
            if (bits != 32 || memcmp(got, (k & 1) ? r.uy : r.x, e.n)) {
                wrong2.fetch_add(1);
                if (said++ < 4) printf("   round %u: the second thread's bind returned with D unresolved (d16 bits %d)\n", k, int(bits));
            }
            done.store(k, std::memory_order_release);
        }
    });
    const uint64_t busy0 = counter("buffer_sync_busy"), published0 = counter("buffer_sync_published");
    uint64_t rounds = 0, wrong = 0;
    const ULONGLONG end = GetTickCount64() + 3000;
    while (GetTickCount64() < end && rounds < 20000) {
        const uint32_t k = uint32_t(++rounds);
        e.store(D, (k & 1) ? B2 : B1);
        go.store(k, std::memory_order_release);
        e.bind(D);
        if (!check(k, wrong < 4 ? "this thread" : nullptr)) ++wrong;
        while (done.load(std::memory_order_acquire) != k) YieldProcessor();
    }
    stop = true;
    other.join();
    const uint64_t published = counter("buffer_sync_published") - published0, busy = counter("buffer_sync_busy") - busy0;
    printf("binds: %llu rounds of two binds of one guest copy: a bind returned with D unresolved %llu (this thread) + %llu "
           "(the other); guest copies published %llu, left to a write in progress %llu\n", rounds, wrong, wrong2.load(),
           published, busy);
    EXPECT(rounds > 100);
    EXPECT(published >= rounds);
    EXPECT(wrong + wrong2.load() == 0);
    EXPECT(busy == 0);
    return 0;
}

// store (F1; the night4 world crash, title+0x4e9b4b2): this thread puts title words into D and binds a table whose span
// covers D; a title thread meanwhile does what the title does: a plain 16-byte store of an inline CBV into bytes 0..15 and
// of its list node {next, ptr, u32} into bytes 24..31 (in either order, at a random point of the bind). Rounds cycle
// through what D held before: (a) a guest copy of a buffer UAV (16-byte words; the bind's guest copy), (b) a copy of a
// texture SRV's 32-byte identity (the bind's identity copy), (c) an older 32-byte identity of D itself stored back (the
// bind's re-tag, S3). After both: bytes 16..31 are the title's (the node; no bind writes there at all), bytes 0..15 the
// CBV's, and the next bind makes the CBV's view. XL_TEST_COPY_STALL_US widens the bind's write before its words.
// Control: XL_DESCRIPTOR_RULE_OFF=words_cas (a bind's words are plain stores over the title's).
int store_case(Env& e, Refs& r) {
    (void)r;
    const UINT D = 640;
    e.srv(D + 1);   // (the bound table spans D and D + 1)
    const auto B = e.cpu_entry(6);
    e.uav(B, 0x1000, DXGI_FORMAT_R32_UINT);
    const UINT T = 646;   // a texture SRV whose 32-byte identity the title copies into D
    texture_srv(e, e.entry(T), DXGI_FORMAT_R8G8B8A8_UNORM);
    unsigned char cbv_ref[64];
    cbv_at(e, e.entry(206), 0x20000);
    e.host_bytes(e.entry(206).ptr, cbv_ref, sizeof cbv_ref);
    uint64_t words[2];
    inline_cbv_words(e, 0x20000, words);
    std::atomic<uint32_t> go{0}, done{0};
    std::atomic<bool> stop{false};
    std::thread title([&] {
        uint32_t seed = 31337, seen = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            const uint32_t k = go.load(std::memory_order_acquire);
            if (k == seen) {
                YieldProcessor();
                continue;
            }
            seen = k;
            seed = seed * 1664525u + 1013904223u;
            spin_ticks((seed >> 24) * 60);
            volatile uint64_t* at = (volatile uint64_t*)D3D12XboxGetWritePointer(e.entry(D));
            uint64_t node;
            memcpy(&node, kNode, 8);
            if (seed & 0x100) {
                at[0] = words[0];   // the header's inline CreateConstantBufferView: two 8-byte stores
                at[1] = words[1];
                at[3] = node;       // then its list node
            } else {
                at[3] = node;
                at[0] = words[0];
                at[1] = words[1];
            }
            done.store(k, std::memory_order_release);
        }
    });
    const uint64_t lost0 = counter("words_lost");
    const char* kNames[3] = {"guest copy", "identity copy", "older own identity"};
    uint64_t rounds = 0, node_gone = 0, cbv_gone = 0, view_wrong = 0;
    const ULONGLONG end = GetTickCount64() + 3000;
    while (GetTickCount64() < end && rounds < 20000) {
        const uint32_t k = uint32_t(++rounds), variant = k % 3;
        unsigned char* at = (unsigned char*)D3D12XboxGetWritePointer(e.entry(D));
        if (variant == 0) e.store(D, B);
        else if (variant == 1) e.store(D, e.entry(T), 32);
        else {
            texture_srv(e, e.entry(D), DXGI_FORMAT_R8G8B8A8_UNORM);
            unsigned char older[32];
            memcpy(older, at, 32);
            texture_srv(e, e.entry(D), DXGI_FORMAT_R8G8B8A8_UNORM);
            memcpy(at, older, 32);
        }
        unsigned char before16[16];
        memcpy(before16, at + 16, 16);
        go.store(k, std::memory_order_release);
        e.bind(D);
        while (done.load(std::memory_order_acquire) != k) YieldProcessor();
        if (memcmp(at + 24, kNode, 8) && node_gone++ < 4) printf("   round %u (%s): the title's node at byte 24 was overwritten\n", k, kNames[variant]);
        if (memcmp(at + 16, before16, 8) && node_gone++ < 4) printf("   round %u (%s): bytes 16..23 were changed by a bind\n", k, kNames[variant]);
        if (memcmp(at, words, 16) && cbv_gone++ < 4) printf("   round %u (%s): the title's CBV bytes were overwritten\n", k, kNames[variant]);
        e.bind(D);
        if (!e.same(D, cbv_ref) && view_wrong++ < 4) printf("   round %u (%s): bound again, D is not the CBV's view\n", k, kNames[variant]);
        memset(at + 16, 0, 16);   // (the node goes with the round)
    }
    stop = true;
    title.join();
    const uint64_t lost = counter("words_lost") - lost0;
    printf("store: %llu rounds of a bind's write against the title's own stores (CBV at 0..15, node at 24..31): bytes 16..31 "
           "changed by a bind %llu, the CBV's bytes overwritten %llu, the CBV not made at the next bind %llu; the binds' "
           "compare-exchanges lost %llu\n", rounds, node_gone, cbv_gone, view_wrong, lost);
    EXPECT(rounds > 100);
    EXPECT(node_gone == 0);
    EXPECT(cbv_gone == 0);
    EXPECT(view_wrong == 0);
    return 0;
}

// moving (F5): D starts with a raw SRV of C. The title stores S's 16 bytes into D and binds D's table.
// A stable copy publishes S's view. A rewrite of S after the host copy keeps C, even with no concurrent writers.
// XL_DESCRIPTOR_RULE_OFF=scratch copies directly into D and leaves A there when the source moves.
int moving_case(Env& e) {
    const auto after_copy = reinterpret_cast<decltype(&XsTestAfterGuestCopy)>(
        GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestAfterGuestCopy"));
    EXPECT(after_copy != nullptr);
    if (!after_copy) return 2;
    const UINT D = 650;
    e.srv(D + 1);
    unsigned char a[64], b[64], c[64];
    raw_srv_at(e, e.entry(207), 0x3000);
    raw_srv_at(e, e.entry(208), 0x4000);
    raw_srv_at(e, e.entry(209), 0x5000);
    e.host_bytes(e.entry(207).ptr, a, sizeof a);
    e.host_bytes(e.entry(208).ptr, b, sizeof b);
    e.host_bytes(e.entry(209).ptr, c, sizeof c);
    EXPECT(memcmp(a, b, e.n) && memcmp(a, c, e.n) && memcmp(b, c, e.n));
    const auto S = e.cpu_entry(7);
    raw_srv_at(e, S, 0x3000);
    raw_srv_at(e, e.entry(D), 0x5000);
    const uint64_t stable_m0 = counter("buffer_sync_moved"), stable_p0 = counter("buffer_sync_published");
    e.store(D, S);
    e.bind(D);
    const bool stable_published = counter("buffer_sync_published") - stable_p0 == 1;
    const bool stable_view = e.same(D, a);
    printf("moving stable: published %s, D holds A %s\n", stable_published ? "yes" : "NO", stable_view ? "yes" : "NO");
    EXPECT(stable_published);
    EXPECT(counter("buffer_sync_moved") == stable_m0);
    EXPECT(stable_view);

    raw_srv_at(e, e.entry(D), 0x5000);
    struct Rewrite {
        Env& env;
        D3D12_CPU_DESCRIPTOR_HANDLE source;
    } rewrite{e, S};
    after_copy([](void* context) {
        auto& write = *static_cast<Rewrite*>(context);
        raw_srv_at(write.env, write.source, 0x4000);
    }, &rewrite);
    const uint64_t forced_m0 = counter("buffer_sync_moved"), forced_p0 = counter("buffer_sync_published");
    e.store(D, S);
    e.bind(D);
    after_copy(nullptr, nullptr);
    const bool forced_moved = counter("buffer_sync_moved") - forced_m0 == 1;
    const bool moved_kept = e.same(D, c);
    printf("moving forced: source moved %s, D holds C %s\n", forced_moved ? "yes" : "NO", moved_kept ? "yes" : "NO");
    EXPECT(forced_moved);
    EXPECT(counter("buffer_sync_published") == forced_p0);
    EXPECT(moved_kept);

    // The race exercises real concurrent writes. Every outcome has a view invariant. Its frequency depends on scheduling.
    std::atomic<bool> stop{false};
    std::latch writer_started(1);
    uint64_t writes = 0;
    std::thread title([&] {
        uint32_t seed = 2718;
        raw_srv_at(e, S, 0x4000);
        ++writes;
        writer_started.count_down();
        while (!stop.load(std::memory_order_relaxed)) {
            raw_srv_at(e, S, (writes & 1) ? 0x3000 : 0x4000);
            ++writes;
            seed = seed * 1664525u + 1013904223u;
            spin_ticks((seed >> 24) * 20);
        }
    });
    writer_started.wait();
    const uint64_t rounds = 20000;
    uint64_t moved = 0, published = 0, wrong = 0;
    for (uint64_t round = 1; round <= rounds; ++round) {
        raw_srv_at(e, e.entry(D), 0x5000);   // D's own view
        const uint64_t m0 = counter("buffer_sync_moved"), p0 = counter("buffer_sync_published");
        e.store(D, S);
        e.bind(D);
        const bool was_moved = counter("buffer_sync_moved") != m0, was_published = counter("buffer_sync_published") != p0;
        moved += was_moved;
        published += was_published;
        const bool ok = was_published && !was_moved ? (e.same(D, a) || e.same(D, b)) : e.same(D, c);
        if (!ok && wrong++ < 4) printf("   round %llu: D holds %s after a guest copy that %s\n", round,
                                       e.same(D, a) ? "A's view" : e.same(D, b) ? "B's view" : e.same(D, c) ? "its own view" : "another view",
                                       was_moved ? "found its source moved" : was_published ? "stood" : "was refused");
    }
    stop = true;
    title.join();
    printf("moving race: %llu guest copies of a buffer SRV rewritten %llu times meanwhile: source moved during the copy %llu, "
           "published %llu; D not the view it must hold %llu\n", rounds, writes,
           moved, published, wrong);
    EXPECT(wrong == 0);
    return 0;
}

double qpc_ns() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * 1e9 / double(f.QuadPart);
}

}  // namespace

// outside (S1 of AUDIT-fable-4): D (a R32_UINT view of X) gets the 32-byte identity of a texture SRV at entry 100 of a
// CPU-only heap of 128 entries whose host heap has 64 (XL_TEST_CPU_HOST_ENTRIES=64, set by desc_tests for this case): the
// identity copy cannot be made and no writer is in its way. Each of five binds makes one attempt (identity_failed + 1)
// and leaves nothing to a writer (identity_busy + 0); D keeps its view. Control: XL_DESCRIPTOR_RULE_OFF=identity_once
// (the order before: kBindRounds attempts per bind, then counted as left to a writer).
int outside_case(Env& e, Refs& r) {
    const UINT D = 700, kBinds = 5;
    e.srv(D + 1);   // (the bound table spans D and D + 1)
    ID3D12DescriptorHeap* big = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    HR(e.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&big)));
    const D3D12_CPU_DESCRIPTOR_HANDLE S{big->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)100 * e.stride};
    texture_srv(e, S, DXGI_FORMAT_R8G8B8A8_UNORM);   // (its words name entry 100; its host view is never written)
    e.uav(e.entry(D), 0x1000, DXGI_FORMAT_R32_UINT);
    e.bind(D);
    EXPECT(e.same(D, r.x));
    e.store(D, S, 32);
    const uint64_t failed0 = counter("identity_failed"), busy0 = counter("identity_busy"), copied0 = counter("sync_copied");
    for (UINT k = 0; k < kBinds; ++k) e.bind(D);
    const uint64_t failed = counter("identity_failed") - failed0, busy = counter("identity_busy") - busy0;
    const uint64_t copied = counter("sync_copied") - copied0;
    const bool kept = e.same(D, r.x);
    printf("outside: an identity whose source is outside the host heap, %u binds: copies that could not be made %llu "
           "(one attempt each: %u), left to a writer %llu, host copies %llu, D's view kept %s\n", kBinds, failed, kBinds,
           busy, copied, kept ? "yes" : "NO");
    EXPECT(failed == kBinds);
    EXPECT(busy == 0);
    EXPECT(copied == 0);
    EXPECT(kept);
    big->Release();
    return 0;
}

int desc_tests(const char* which) {
    printf("xstest --desc %s\n", which ? which : "(none)");
    if (which && !strcmp(which, "outside")) SetEnvironmentVariableA("XL_TEST_CPU_HOST_ENTRIES", "64");   // (before any heap)
    if (which && !strcmp(which, "moving")) SetEnvironmentVariableA("XL_TEST_COPY_STALL_US", "20");
    Env e;
    if (int s = setup(e)) return s;
    EXPECT(e.snapshot && e.d16_bits && e.write_stall);
    if (!e.snapshot || !e.d16_bits || !e.write_stall) return 2;
    Refs r;
    if (!references(e, r)) return 2;
    if (!which) which = "";
    if (!strcmp(which, "stripes")) stripes_case(e, r);
    else if (!strcmp(which, "memo")) memo_case(e, r);
    else if (!strcmp(which, "copies")) copies_case(e, r);
    else if (!strcmp(which, "self")) self_case(e);
    else if (!strcmp(which, "bytes")) bytes_case(e, r);
    else if (!strcmp(which, "gap")) gap_case(e, r);
    else if (!strcmp(which, "binds")) binds_case(e, r);
    else if (!strcmp(which, "store")) store_case(e, r);
    else if (!strcmp(which, "moving")) moving_case(e);
    else if (!strcmp(which, "outside")) outside_case(e, r);
    else {
        printf("unknown case\n");
        return 2;
    }
    teardown(e);
    printf("desc %s: %d checks, %d failed\n", which, g_checks, g_failed);
    return g_failed ? 3 : 0;
}

int descriptor_cost_tests(const char* count) {
    const int n = count && atoi(count) > 0 ? atoi(count) : 20000;
    printf("xstest --descriptor-cost %d (XL_DESCRIPTOR_MEMO=%s)\n", n, env_is("XL_DESCRIPTOR_MEMO", "0") ? "0" : "default");
    Env e;
    if (int s = setup(e)) return s;
    Refs r;
    if (!references(e, r)) return 2;
    const UINT D = 120, E = 130;
    e.srv(D + 1);
    e.srv(E);
    const auto B = e.cpu_entry(30);
    e.uav(B, 0x1000, DXGI_FORMAT_R32_UINT);
    unsigned char stale[kBufferBytes];
    memcpy(stale, D3D12XboxGetCachedReadPointer(B), sizeof stale);
    e.uav(B, 0x1000, DXGI_FORMAT_R32_UINT);   // the stale words name B's older publication
    unsigned char older[32];
    memcpy(older, D3D12XboxGetCachedReadPointer(e.entry(E)), sizeof older);
    e.srv(E);
    const UINT batch = 1000;
    // Binds of one table, `n` in recordings of `batch`; `before` runs ahead of each bind.
    auto binds = [&](UINT table, auto&& before) {
        double best[5];
        for (int rep = 0; rep < 5; ++rep) {
            const double t0 = qpc_ns();
            for (int done = 0; done < n;) {
                e.begin();
                for (UINT i = 0; i < batch && done < n; ++i, ++done) {
                    before();
                    e.list->SetComputeRootDescriptorTable(0, e.gpu_entry(table));
                }
                e.list->Close();
            }
            best[rep] = (qpc_ns() - t0) / n;
        }
        std::sort(best, best + 5);
        return best[2];
    };
    auto writes = [&](auto&& what) {
        double best[5];
        for (int rep = 0; rep < 5; ++rep) {
            const double t0 = qpc_ns();
            for (int i = 0; i < n; ++i) what();
            best[rep] = (qpc_ns() - t0) / n;
        }
        std::sort(best, best + 5);
        return best[2];
    };
    e.uav(e.entry(D), 0x1000, DXGI_FORMAT_R32_UINT);
    const double self = binds(D, [] {});
    e.store(D, B);
    e.bind(D);   // resolved once
    const double reused = binds(D, [&] { e.store(D, B); });
    const double refused = binds(D, [&] { memcpy(D3D12XboxGetWritePointer(e.entry(D)), stale, sizeof stale); });
    memcpy(D3D12XboxGetWritePointer(e.entry(E)), older, sizeof older);
    const double older_self = binds(E - 1, [&] {});
    const double copy1 = writes([&] { e.device->CopyDescriptorsSimple(1, e.entry(140), B, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); });
    for (UINT i = 0; i < 16; ++i) e.uav(e.cpu_entry(40 + i), 0x1000, DXGI_FORMAT_R32_UINT);
    const double copy16 = writes([&] { e.device->CopyDescriptorsSimple(16, e.entry(150), e.cpu_entry(40), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); });
    const double uav = writes([&] { e.uav(e.entry(170), 0x1000, DXGI_FORMAT_R32_UINT); });
    const double srv = writes([&] { e.srv(171); });
    printf("cost (ns, median of 5 x %d): bind of a table whose UAV is itself %.1f; W stored again before each bind %.1f; "
           "a refused W stored again %.1f; an older identity of the entry itself %.1f\n", n, self, reused, refused, older_self);
    printf("cost (ns, median of 5 x %d): CopyDescriptorsSimple 1 entry %.1f, 16 entries %.1f (%.1f per entry); title "
           "buffer UAV write %.1f; title SRV write %.1f\n", n, copy1, copy16, copy16 / 16, uav, srv);
    // Inline constant buffer views (rule cbv_same, branch aliasfix; A/B with XL_DESCRIPTOR_RULE_OFF=cbv_same): other
    // words before each bind (a view made anew every time); the same words while a bind of an entry 2,048 further takes
    // the slot of the module's direct-mapped view cache before each bind (a pair of binds, each resolving its unchanged
    // words again); the same words on a cache hit.
    const UINT C = 300, C2 = C + 2048;
    e.uav(e.entry(C), 0x1000, DXGI_FORMAT_R32_UINT);
    e.uav(e.entry(C2), 0x1000, DXGI_FORMAT_R32_UINT);
    uint64_t cw[3][2];
    inline_cbv_words(e, 0x20000, cw[0]);
    inline_cbv_words(e, 0x21000, cw[1]);
    inline_cbv_words(e, 0x22000, cw[2]);
    UINT flip = 0;
    const double cbv_new = binds(C, [&] { memcpy(D3D12XboxGetWritePointer(e.entry(C + 1)), cw[flip++ & 1], 16); });
    memcpy(D3D12XboxGetWritePointer(e.entry(C + 1)), cw[0], 16);
    memcpy(D3D12XboxGetWritePointer(e.entry(C2 + 1)), cw[2], 16);
    const uint64_t in_place = counter("cbv_same");
    const double cbv_pair = binds(C, [&] { e.list->SetComputeRootDescriptorTable(0, e.gpu_entry(C2)); });
    const uint64_t in_place_n = counter("cbv_same") - in_place;
    const double cbv_hit = binds(C, [] {});
    printf("cost (ns, median of 5 x %d): inline constant buffer view, other words before each bind %.1f; a pair of binds "
           "whose views take each other's cache slot %.1f (views found in place %llu of %d); the same words, cache hit "
           "%.1f\n", n, cbv_new, cbv_pair, in_place_n, 10 * n, cbv_hit);
    teardown(e);
    printf("descriptor-cost: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 3 : 0;
}
