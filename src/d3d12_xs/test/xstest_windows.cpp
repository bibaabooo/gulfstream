// xstest --windows [bench]: the title's 1,245,184-entry view heap on three host heaps ("heap windows", src\d3d12_xs\README.md
// section "Heap windows"; xs_windows.cpp). The host's limit is forced to 1,000,000 entries (XL_DESCRIPTOR_HOST_LIMIT,
// the RTX 5080's number) so that WARP runs the same layout. Every table holds raw UAVs over 256-byte slices of title
// memory; a dispatch stores a value unique to the table through each, so a table served by the wrong host entries writes
// the wrong slice (or none). Prefix P0 = 360,448, third M = 294,912: thirds T0 = 360,448.., T1 = 655,360.., T2 = 950,272..;
// window w lacks third w; window 2 is the identity for 0..950,271. Cases (the design's proof plan):
//   1. one table in the prefix and at the first entry of each third: exact, in the expected window;
//   2. the three pairs of thirds, each with a prefix table, in ONE list: no copy, exact, the window changes and table
//      binds per window as computed;
//   3. a dispatch with tables in all three thirds: exactly one ring copy, exact;
//   4. a table across each cut: both entries exact, the expected window;
//   5. heap indexing (SM 6.6, CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) into the prefix in each window and into T1 in window 2,
//      the root constants set once (the signature is set again after each change, its constants from the list's shadow);
//  5b. root constants set before the recording's SetDescriptorHeaps survive the signature being set again;
//  5c. a constant buffer view of 0 bytes (the title's own words) bound in a table: a null view, the device lives;
//   6. a view written by a device call after the bind and before execution is the one read (direct); a ring-copied
//      table reads the view of its bind (the snapshot);
//   8. 20,000 dispatches alternating the three windows (and the same with prefix tables): exact; recording cost per
//      dispatch and submit-to-done time printed;
//   9. one block of entries reused behind a fence, twice, on two queues (I1: the host executes a submission before
//      its fence passes): every round exact;
//  10. capacity: all 216 transient blocks bound in ONE recording (3,456 tables of 256 entries = 884,736): no ring entry,
//      no refusal, exact (with XL_DESCRIPTOR_WINDOWS=1, today's ring, this case must fail);
//  11. the title's FIFO of 216 blocks behind fences, blocks returned in order and shuffled: exact; ring copies and peak
//      printed;
//  12. typed views (translator 88; viewtype audit B1/B2): a TRANSLATED graphics pair (console compiler,
//      xstest_windows.hlsl XL_WINDOWS_TYPED) reads an R32_UINT typed buffer through table 0 (a fixed-table typed view: its
//      class is checked at every draw) and writes it into a target. Two draws in one recording, each table in T0 (the
//      bound window shows it: no copy, not deferred); the second table is bound after the first draw. Then the same pair
//      reading the view from the heap by index (a typed view outside a fixed table): issued and counted by default,
//      refused by name with XL_TYPED_INDEXED=refuse. Every pixel exact, no typed refusal. `xstest --windows typed` runs
//      this case alone.
//  13. graphics channel-class twins (translator 106): a TRANSLATED pair (xstest_windows.hlsl XL_WINDOWS_GTWINS) whose
//      pixel stage reads two typed buffers and two Texture2D (one passed through, one meeting float / integer arithmetic)
//      and whose vertex stage passes a typed buffer through; four draws in one recording bind views of every class mix
//      (R32G32B32A32_FLOAT/UINT, R16G16B16A16_FLOAT, R8G8B8A8_UNORM/UINT, R32_FLOAT/UINT): every output word equals an
//      independent model of the console's registers. A pixel stage that samples (no twin) on an R32_UINT view is left
//      out by name ("float typed SRV bound to an unsigned integer view"), on R32_FLOAT exact, on the title's own null
//      R32_UINT view (no resource: 0s in either class) drawn with 0 (srvfix; control XL_TITLE_NULL_ANY=0 leaves it out). A twin draw whose view is
//      rewritten to the other class after recording leaves its list out by name (submission check). `xstest --windows
//      gtwins` runs this case alone. This GPU returns a view's bits through either declaration, so build.cmd runs it
//      with each arm marked (XS_TEST_MUTATE=twin-float / twin-uint, modelled here) and, as the control, marked with
//      XL_TEST_CLASS_FLIP=1 (every draw selects the wrong twins), which must fail 13.
//  14. compute channel-class twins (translator 104, F1): a TRANSLATED compute program (xstest_windows.hlsl
//      XL_WINDOWS_CTWINS) with a 2D-array read passed through, a Texture3D read with float arithmetic, a typed buffer read
//      with integer arithmetic, a Texture2D read both as integers and as floats (refused before 104), a Texture2D store
//      with float evidence, a 2D-array store with integer evidence, a Texture2D read and written, a typed buffer store,
//      a d16 store (RGBA16 FLOAT / UINT views), and a typed view from the heap by index; three dispatches bind views of the float class, the integer class and a
//      mix (RGBA8 UNORM/UINT, RGBA16F, R32F/UINT, RGBA32F/UINT): every loaded word and every stored texel equals an
//      independent model of the console's registers and store conversion. A dispatch whose mixed texture is rewritten to
//      the other class after recording leaves its list out by name. `xstest --windows ctwins` runs this case alone;
//      build.cmd runs it with each arm marked (XS_TEST_MUTATE=twin-float / twin-uint: loads and stores) and, as the
//      control, with XL_TEST_CLASS_FLIP=1 (every dispatch selects the wrong twins), which must fail 14.
// (Case 7 of the plan, a texture published by the upload worker after the bind, is the same write path as 6:
// heap_fan_out under the mirror lock; not a separate case here.)
// Negative controls (build.cmd), measured on the RTX 5080: XL_DESCRIPTOR_WINDOWS=1 (today's ring: fails 10 with the ring
// full 978 times, and 6: the ring misses the write after the bind), XL_WINDOWS_TEST_NO_REEMIT=1 (tables not set again
// after a change: fails 2, 3 and 5 on the counts; NVIDIA's results stay exact, its table handles are absolute
// addresses, but the API leaves them undefined), XL_WINDOWS_TEST_WRITE_ONE=1 (writes reach one window: fails 1-5),
// XL_WINDOWS_TEST_SHIFT=4096 (writes one block off the binds' gaps: fails 3 and 5), XL_WINDOWS_TEST_CONSTANTS_ALL=1
// (every root constant from the list's shadow when a heap-indexing signature is set again: fails 5b),
// XL_CBV_EMPTY_VIEW=1 (the 0-byte view is made on the host: the device is removed in 5c, the process ends 0x887a0001),
// XL_WINDOWS_TEST_TABLE_FIRST=1 (set_graphics_table stores the table's handle before windows_table fills it, the order
// before the B2 fix: the typed draws find no class at handle 0 and are refused; fails 12).
#include <d3d12_xs.h>
#include <xmem.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <random>
#include <vector>

#include "xs_test.h"
#include "xstest_ring_cs.h"
#include "xstest_ring_console.h"
#include "xstest_ring_wide.h"
#include "xstest_windows_cs.h"
#include "xstest_windows_cs_ctwins.h"
#include "xstest_windows_heap.h"
#include "xstest_windows_ps_gtwins.h"
#include "xstest_windows_ps_sampled.h"
#include "xstest_windows_typed_heap_ps.h"
#include "xstest_windows_typed_heap_vs.h"
#include "xstest_windows_vs_gtwins.h"
#include "xstest_windows_typed_ps.h"
#include "xstest_windows_typed_vs.h"
#include "xstest_windows_wide.h"

namespace {

int g_failed, g_checks;
const char* g_case = "";
#define EXPECT(what)                                                                  \
    do {                                                                              \
        g_checks++;                                                                   \
        if (!(what)) {                                                                \
            printf("FAILED (case %s): %s (line %d)\n", g_case, #what, __LINE__);      \
            g_failed++;                                                               \
        }                                                                             \
    } while (0)
#define HR(what)                                                         \
    do {                                                                 \
        HRESULT hr_ = (what);                                            \
        if (FAILED(hr_)) {                                               \
            printf("FAILED %#lx: %s (line %d)\n", hr_, #what, __LINE__); \
            return 1;                                                    \
        }                                                                \
    } while (0)

const size_t M1 = 1 << 20;
const UINT kTitleEntries = 1245184;
const UINT P0 = 360448, M = 294912, T0 = P0, T1 = P0 + M, T2 = P0 + 2 * M;
const UINT kSlices = (64 * M1) / 256;

uint64_t counter(const char* name) {
    static decltype(&XsTestCounter) fn =
        (decltype(fn))GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    return fn ? fn(name) : ~0ull;
}
double now_us() {
    static LARGE_INTEGER f{};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * 1e6 / double(f.QuadPart);
}

struct Gpu {
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    ID3D12CommandAllocator* allocator;
    ID3D12GraphicsCommandList8* list;
    ID3D12Fence* fence;
    UINT64 value;
    HANDLE event;
};
bool wait_for(Gpu& g, UINT64 v) {
    if (g.fence->GetCompletedValue() < v) {
        g.fence->SetEventOnCompletion(v, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    return g.fence->GetCompletedValue() >= v;
}
UINT64 submit(Gpu& g) {
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    return g.value;
}
bool finish(Gpu& g, double* gpu_us = nullptr) {
    const double t0 = now_us();
    const bool done = wait_for(g, submit(g));
    if (gpu_us) *gpu_us = now_us() - t0;
    g.allocator->Reset();
    return done;
}
struct Snap {
    uint64_t direct[3], switches, residue_tables, residue_draws, residue_failed, reemitted, root_again, cuts, ring_binds,
        ring_full;
};
Snap snap() {
    Snap s{};
    for (int w = 0; w < 3; ++w) {
        char name[16] = "win_direct0";
        name[10] = char('0' + w);
        s.direct[w] = counter(name);
    }
    s.switches = counter("win_switches");
    s.residue_tables = counter("win_residue_tables");
    s.residue_draws = counter("win_residue_draws");
    s.residue_failed = counter("win_residue_failed");
    s.reemitted = counter("win_reemitted");
    s.root_again = counter("win_root_again");
    s.cuts = counter("win_cut_crossings");
    s.ring_binds = counter("ring_binds");
    s.ring_full = counter("ring_full");
    return s;
}

}  // namespace

int windows_tests(const char* mode) {
    const bool bench = mode && !strcmp(mode, "bench");
    const bool typed_only = mode && !strcmp(mode, "typed");   // case 12 alone
    const bool gtwins_only = mode && !strcmp(mode, "gtwins");   // case 13 alone
    const bool ctwins_only = mode && !strcmp(mode, "ctwins");   // case 14 alone
    const bool heapend_only = mode && !strcmp(mode, "heapend");   // case 15 alone
    const bool alone = typed_only || gtwins_only || ctwins_only || heapend_only;
    if (!GetEnvironmentVariableA("XL_DESCRIPTOR_HOST_LIMIT", nullptr, 0)) SetEnvironmentVariableA("XL_DESCRIPTOR_HOST_LIMIT", "1000000");
    char windows_env[8] = "3";
    GetEnvironmentVariableA("XL_DESCRIPTOR_WINDOWS", windows_env, sizeof windows_env);
    printf("xstest --windows%s (XL_DESCRIPTOR_WINDOWS=%s)\n", bench ? " bench" : typed_only ? " typed" : gtwins_only ? " gtwins" : ctwins_only ? " ctwins" : heapend_only ? " heapend" : "", windows_env);

    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    D3D12ConfigureVirtualMemoryX(&memory);
    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    Gpu g{};
    HR(D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&g.device)));
    D3D12XBOX_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    auto make = [&](Gpu& x) -> HRESULT {
        x.device = g.device;
        HRESULT hr = g.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&x.queue));
        if (SUCCEEDED(hr)) hr = g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&x.allocator));
        if (SUCCEEDED(hr)) hr = g.device->CreateCommandListX(&ld, x.allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&x.list));
        if (SUCCEEDED(hr)) hr = g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&x.fence));
        if (SUCCEEDED(hr)) x.list->Close();
        x.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return hr;
    };
    HR(make(g));
    Gpu other{}, third{};
    HR(make(other));
    HR(make(third));

    // Root signatures (the title's) and their kernels (host DXIL by the binding rule).
    auto signature = [&](std::initializer_list<UINT> table_sizes, UINT constants, D3D12_ROOT_SIGNATURE_FLAGS flags,
                         ID3D12RootSignature** out) -> HRESULT {
        static D3D12_DESCRIPTOR_RANGE1 ranges[8];
        D3D12_ROOT_PARAMETER1 p[8]{};
        UINT n = 0;
        for (UINT size : table_sizes) {
            ranges[n] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, size, 0, n, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};   // (space n: no overlap)
            p[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p[n].DescriptorTable = {1, &ranges[n]};
            ++n;
        }
        p[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[n].Constants = {0, 0, constants};
        ++n;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
        rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd.Desc_1_1.NumParameters = n;
        rd.Desc_1_1.pParameters = p;
        rd.Desc_1_1.Flags = flags;
        ID3DBlob *blob = nullptr, *errors = nullptr;
        HRESULT hr = D3D12SerializeVersionedRootSignature(&rd, &blob, &errors);
        if (SUCCEEDED(hr)) hr = g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(out));
        if (blob) blob->Release();
        if (errors) errors->Release();
        return hr;
    };
    ID3D12RootSignature *rs3 = nullptr, *rs2 = nullptr, *rsh = nullptr, *rsw = nullptr;
    HR(signature({1, 1, 1}, 2, D3D12_ROOT_SIGNATURE_FLAG_NONE, &rs3));
    HR(signature({2}, 2, D3D12_ROOT_SIGNATURE_FLAG_NONE, &rs2));
    HR(signature({1, 1}, 3, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED, &rsh));
    HR(signature({256}, 2, D3D12_ROOT_SIGNATURE_FLAG_NONE, &rsw));
    const uint64_t ready0 = counter("real_pipelines");
    auto pipeline = [&](ID3D12RootSignature* rs, const void* code, size_t size, ID3D12PipelineState** out) -> HRESULT {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = rs;
        cd.CS = {code, size};
        return g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(out));
    };
    ID3D12PipelineState *k3 = nullptr, *k2 = nullptr, *kh = nullptr, *kw = nullptr;
    HR(pipeline(rs3, xstest_windows_cs, sizeof xstest_windows_cs, &k3));
    HR(pipeline(rs2, xstest_ring_cs, sizeof xstest_ring_cs, &k2));
    HR(pipeline(rsh, xstest_windows_heap, sizeof xstest_windows_heap, &kh));
    HR(pipeline(rsw, xstest_windows_wide, sizeof xstest_windows_wide, &kw));
    for (const uint64_t deadline = GetTickCount64() + 20000; counter("real_pipelines") < ready0 + 4 && GetTickCount64() < deadline;) Sleep(1);
    EXPECT(counter("real_pipelines") >= ready0 + 4);

    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTitleEntries, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* heap = nullptr;
    HR(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&heap)));
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const SIZE_T cpu0 = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const UINT64 gpu0 = heap->GetGPUDescriptorHandleForHeapStart().ptr;
    const uint64_t windows = counter("win_count");
    printf("heap of %u entries: %llu host windows\n", kTitleEntries, windows);

    unsigned char* out = (unsigned char*)XMemVirtualAlloc(nullptr, 64 * M1, 0x20003000, 0x183, 0x22004);
    EXPECT(out != nullptr);
    if (!out) return 2;
    Sleep(300);   // the pool's heap is opened on the module's worker
    memset(out, 0xEE, 64 * M1);
    UINT next_slice = 16;
    auto slice = [&]() { return next_slice < kSlices ? next_slice++ : kSlices - 1; };
    auto view = [&](UINT k, UINT s) {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 256;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32_TYPELESS;
        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = 64;
        uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + (size_t)s * 256);
        g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0 + (SIZE_T)k * stride});
    };
    auto slice_is = [&](UINT s, uint32_t value) {
        const uint32_t* w = (const uint32_t*)(out + (size_t)s * 256);
        for (int i = 0; i < 64; i++)
            if (w[i] != value) return false;
        return true;
    };
    auto record = [&](Gpu& x, ID3D12RootSignature* rs, ID3D12PipelineState* k) {
        x.list->Reset(x.allocator, nullptr);
        x.list->SetDescriptorHeaps(1, &heap);
        x.list->SetComputeRootSignature(rs);
        x.list->SetPipelineState(k);
    };
    auto bind = [&](Gpu& x, UINT param, UINT entry) { x.list->SetComputeRootDescriptorTable(param, D3D12_GPU_DESCRIPTOR_HANDLE{gpu0 + (UINT64)entry * stride}); };
    auto consts = [&](Gpu& x, UINT param, std::initializer_list<uint32_t> v) {
        x.list->SetComputeRoot32BitConstants(param, (UINT)v.size(), v.begin(), 0);
    };
    view(0, 0);   // entry 0: a sentinel slice nothing may touch
    uint32_t value = 0x10000000;

    if (!bench && !alone) {
        // 1. one table each: the prefix's last entry and each third's first.
        g_case = "1";
        const UINT e1[4] = {P0 - 1, T0, T1, T2};
        const int w1[4] = {2, 2, 2, 0};
        bool right1 = true;
        for (int i = 0; i < 4; ++i) {
            const UINT s = slice();
            view(e1[i], s);
            const Snap a = snap();
            record(g, rs3, k3);
            bind(g, 0, e1[i]);
            consts(g, 3, {++value, 1});
            g.list->Dispatch(1, 1, 1);
            EXPECT(finish(g));
            const Snap b = snap();
            const bool exact = slice_is(s, value);
            right1 &= exact;
            EXPECT(exact);
            EXPECT(b.direct[w1[i]] - a.direct[w1[i]] == 1);
            printf("1. table at %u: %s, given in window %d (direct binds %llu / %llu / %llu)\n", e1[i], exact ? "exact" : "WRONG",
                   w1[i], b.direct[0] - a.direct[0], b.direct[1] - a.direct[1], b.direct[2] - a.direct[2]);
        }

        // 2. the pairs of thirds with a prefix table each, in one list: windows 0, 1, 2 in turn, no copy.
        g_case = "2";
        {
            const UINT e2[3][3] = {{100, T2 - 1, T2}, {101, T1 - 1, kTitleEntries - 1}, {102, T0, T1}};
            UINT s2[3][3];
            for (int d = 0; d < 3; ++d)
                for (int k = 0; k < 3; ++k) view(e2[d][k], s2[d][k] = slice());
            const Snap a = snap();
            record(g, rs3, k3);
            const uint32_t v2 = value + 16;
            for (int d = 0; d < 3; ++d) {
                for (int k = 0; k < 3; ++k) bind(g, k, e2[d][k]);
                consts(g, 3, {v2 + 4u * d, 7});
                g.list->Dispatch(1, 1, 1);
            }
            EXPECT(finish(g));
            value += 32;
            const Snap b = snap();
            int wrong = 0;
            for (int d = 0; d < 3; ++d)
                for (int k = 0; k < 3; ++k) wrong += !slice_is(s2[d][k], v2 + 4u * d + k);
            printf("2. pairs of thirds in one list: %d of 9 slices wrong; window changes %llu, direct binds %llu / %llu / %llu, "
                   "ring copies %llu, tables set again %llu\n", wrong, b.switches - a.switches, b.direct[0] - a.direct[0],
                   b.direct[1] - a.direct[1], b.direct[2] - a.direct[2], b.residue_tables - a.residue_tables,
                   b.reemitted - a.reemitted);
            EXPECT(wrong == 0);
            EXPECT(b.switches - a.switches == 3);
            EXPECT(b.direct[0] - a.direct[0] == 5 && b.direct[1] - a.direct[1] == 5 && b.direct[2] - a.direct[2] == 5);
            EXPECT(b.residue_tables == a.residue_tables && b.ring_binds == a.ring_binds);
            EXPECT(b.reemitted - a.reemitted == 9);
        }

        // 3. all three thirds in one dispatch: one table into the ring.
        g_case = "3";
        {
            const UINT e3[3] = {T0 + 100, T1 + 100, T2 + 100};
            UINT s3[3];
            for (int k = 0; k < 3; ++k) view(e3[k], s3[k] = slice());
            const Snap a = snap();
            record(g, rs3, k3);
            for (int k = 0; k < 3; ++k) bind(g, k, e3[k]);
            consts(g, 3, {value += 4, 7});
            g.list->Dispatch(1, 1, 1);
            EXPECT(finish(g));
            const Snap b = snap();
            int wrong = 0;
            for (int k = 0; k < 3; ++k) wrong += !slice_is(s3[k], value + k);
            printf("3. three thirds in one dispatch: %d of 3 slices wrong, ring copies %llu, draws over three thirds %llu\n",
                   wrong, b.residue_tables - a.residue_tables, b.residue_draws - a.residue_draws);
            EXPECT(wrong == 0);
            EXPECT(b.residue_tables - a.residue_tables == 1);
            EXPECT(b.residue_draws - a.residue_draws == 1);
        }

        // 4. a table of two entries across each cut.
        g_case = "4";
        {
            const UINT cuts[3] = {T0, T1, T2};
            const int w4[3] = {2, 2, 0};
            for (int c = 0; c < 3; ++c) {
                const UINT sa = slice(), sb = slice();
                view(cuts[c] - 1, sa);
                view(cuts[c], sb);
                const Snap a = snap();
                record(g, rs2, k2);
                bind(g, 0, cuts[c] - 1);
                consts(g, 1, {++value, 1});
                g.list->Dispatch(1, 1, 1);
                EXPECT(finish(g));
                const Snap b = snap();
                const bool exact = slice_is(sa, value) && slice_is(sb, value + 0x8000);
                printf("4. table across the cut at %u: %s, window %d (direct binds %llu / %llu / %llu), across a cut %llu\n",
                       cuts[c], exact ? "exact" : "WRONG", w4[c], b.direct[0] - a.direct[0], b.direct[1] - a.direct[1],
                       b.direct[2] - a.direct[2], b.cuts - a.cuts);
                EXPECT(exact);
                EXPECT(b.direct[w4[c]] - a.direct[w4[c]] == 1);
                EXPECT(b.cuts - a.cuts == (c == 2 ? 1u : 0u));   // counted where a draw needed the table's mask
                EXPECT(b.residue_tables == a.residue_tables);
            }
        }

        // 5. heap indexing in each window, the constants set once.
        g_case = "5";
        {
            const UINT tables5[4][2] = {{T1 + 2000, T2 + 2000}, {T0 + 2000, T2 + 2001}, {T0 + 2001, T1 + 2001}, {T0 + 2001, T1 + 2001}};
            const UINT index5[4] = {200000, 200001, 200002, T1 + 3000};   // the prefix in windows 0, 1, 2; T1 in window 2
            UINT st[4][2], sh[4];
            for (int d = 0; d < 4; ++d) {
                if (d < 3)
                    for (int k = 0; k < 2; ++k) view(tables5[d][k], st[d][k] = slice());
                view(index5[d], sh[d] = slice());
            }
            const Snap a = snap();
            record(g, rsh, kh);
            const uint32_t v5 = (value += 16);
            for (int d = 0; d < 4; ++d) {
                if (d < 3)
                    for (int k = 0; k < 2; ++k) bind(g, k, tables5[d][k]);
                if (!d) consts(g, 2, {v5, d < 3 ? 3u : 0u, index5[0]});
                else g.list->SetComputeRoot32BitConstant(2, index5[d], 2);   // only the heap index: the rest stays
                g.list->Dispatch(1, 1, 1);
            }
            EXPECT(finish(g));
            const Snap b = snap();
            int wrong = 0;
            for (int d = 0; d < 3; ++d)
                for (int k = 0; k < 2; ++k) wrong += !slice_is(st[d][k], v5 + k);
            for (int d = 0; d < 4; ++d) wrong += !slice_is(sh[d], v5 + 3);
            printf("5. heap indexing: %d of 10 slices wrong; window changes %llu, root signatures set again %llu\n", wrong,
                   b.switches - a.switches, b.root_again - a.root_again);
            EXPECT(wrong == 0);
            EXPECT(b.switches - a.switches == 3);
            EXPECT(b.root_again - a.root_again == 3);
        }

        // 5b. root constants set BEFORE the recording's SetDescriptorHeaps (the console has no order between the two):
        // the heap-indexing signature is set again at the first dispatch (the heaps came after it), and the constants
        // must stay what the title set. The list's shadow begins at SetDescriptorHeaps and does not hold them: given
        // from the shadow all the same they became zeros (mask 0: no table store; heap index 0: the sentinel's slice).
        g_case = "5b";
        {
            const UINT ta = T0 + 2100, tb = T1 + 2100, hi = 200010;
            const UINT sa = slice(), sb = slice(), sh = slice();
            view(ta, sa);
            view(tb, sb);
            view(hi, sh);
            const Snap a = snap();
            const uint32_t v = (value += 16);
            g.list->Reset(g.allocator, nullptr);
            g.list->SetComputeRootSignature(rsh);
            g.list->SetPipelineState(kh);
            consts(g, 2, {v, 3u, hi});
            g.list->SetDescriptorHeaps(1, &heap);
            bind(g, 0, ta);
            bind(g, 1, tb);
            g.list->Dispatch(1, 1, 1);
            EXPECT(finish(g));
            const Snap b = snap();
            const bool exact = slice_is(sa, v) && slice_is(sb, v + 1) && slice_is(sh, v + 3);
            printf("5b. root constants set before SetDescriptorHeaps: %s; root signatures set again %llu\n",
                   exact ? "kept" : "LOST", b.root_again - a.root_again);
            EXPECT(exact);
            EXPECT(b.root_again - a.root_again == 1);
        }

        // 5c. a constant buffer view of 0 bytes at a real address: made by a device call, and as the title's own copy of
        // the entry (its bytes copied in the heap's memory, no call; the layer makes that host view at the table's bind:
        // the game's case). A host buffer view of no elements removes the device (DXGI_ERROR_INVALID_CALL): both must be
        // null views and the device must live.
        g_case = "5c";
        {
            const UINT e = T0 + 2200, se = slice();
            D3D12_CONSTANT_BUFFER_VIEW_DESC cb{};
            cb.BufferLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + (size_t)se * 256);
            cb.SizeInBytes = 0;
            const uint64_t empty = counter("cbv_empty");
            g.device->CreateConstantBufferView(&cb, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0 + (SIZE_T)e * stride});
            // the title's own copy of the entry (its 16 bytes, no call): the host view of the copy is made at the bind
            memcpy((void*)(cpu0 + (SIZE_T)(e + 1) * stride), (const void*)(cpu0 + (SIZE_T)e * stride), stride);
            record(g, rs3, k3);
            bind(g, 0, e + 1);
            const bool alive = finish(g);
            printf("5c. a constant buffer view of 0 bytes, made by a call and bound as the title's own copy: device %s, null views "
                   "made for it %llu (1 at the call, 1 at the bind)\n",
                   alive ? "alive" : "LOST", counter("cbv_empty") - empty);
            EXPECT(alive);
            EXPECT(counter("cbv_empty") - empty == 2);
        }

        // 6. written after the bind, before execution.
        g_case = "6";
        {
            const UINT direct_entry = T2 + 5000, sx = slice(), sy = slice();
            const UINT ring_entries[3] = {T0 + 5000, T1 + 5000, T2 + 5001};
            UINT sr[3], s_new = slice();
            view(direct_entry, sx);
            for (int k = 0; k < 3; ++k) view(ring_entries[k], sr[k] = slice());
            const Snap a = snap();
            record(g, rs3, k3);
            bind(g, 0, direct_entry);
            consts(g, 3, {value += 4, 1});
            g.list->Dispatch(1, 1, 1);
            view(direct_entry, sy);   // after the bind: the dispatch must see this one
            const uint32_t v6 = (value += 4);
            for (int k = 0; k < 3; ++k) bind(g, k, ring_entries[k]);
            consts(g, 3, {v6, 7});
            g.list->Dispatch(1, 1, 1);   // T0's table is copied into window 0's ring here
            view(ring_entries[0], s_new);   // after the copy: the ring keeps the view of the bind
            EXPECT(finish(g));
            const Snap b = snap();
            const bool direct_new = slice_is(sy, value - 4) && slice_is(sx, 0xEEEEEEEEu);
            const bool ring_old = slice_is(sr[0], v6) && slice_is(s_new, 0xEEEEEEEEu);
            printf("6. a view written after the bind: direct table reads the new view: %s; ring-copied table reads the view "
                   "of its bind: %s (ring copies %llu)\n", direct_new ? "yes" : "NO", ring_old ? "yes" : "NO",
                   b.residue_tables - a.residue_tables);
            EXPECT(direct_new);
            EXPECT(ring_old);
            EXPECT(slice_is(sr[1], v6 + 1) && slice_is(sr[2], v6 + 2));
        }

        // 9. one block reused behind a fence, twice, on two queues.
        g_case = "9";
        {
            const UINT block = T1 + 8 * 4096;
            UINT s9[3][8];
            bool right = true;
            for (int round = 0; round < 3; ++round) {
                Gpu& x = round == 1 ? other : g;
                for (int k = 0; k < 8; ++k) view(block + 8 * k, s9[round][k] = slice());
                record(x, rs3, k3);
                for (int k = 0; k < 8; ++k) {
                    bind(x, 0, block + 8 * k);
                    consts(x, 3, {0x20000000u + round * 16u + k, 1});
                    x.list->Dispatch(1, 1, 1);
                }
                EXPECT(finish(x));   // the title rewrites the block only after this submission's fence
            }
            for (int round = 0; round < 3; ++round)
                for (int k = 0; k < 8; ++k) right &= slice_is(s9[round][k], 0x20000000u + round * 16u + k);
            printf("9. a block rewritten behind the fence of its last use, three rounds on two queues: %s\n", right ? "exact" : "WRONG");
            EXPECT(right);
        }

        // 10. capacity: every transient block bound in one recording.
        g_case = "10";
        {
            const UINT tables = (kTitleEntries - P0) / 256;   // 3,456
            std::vector<UINT> s10(tables * 2);
            for (UINT j = 0; j < tables; ++j) {
                view(P0 + 256 * j, s10[2 * j] = slice());
                view(P0 + 256 * j + 255, s10[2 * j + 1] = slice());
            }
            const Snap a = snap();
            const uint64_t refused0 = counter("compute_table_refusals");
            record(g, rsw, kw);
            const uint32_t v10 = 0x30000000;
            for (UINT j = 0; j < tables; ++j) {
                bind(g, 0, P0 + 256 * j);
                consts(g, 1, {v10 + j, 0});
                g.list->Dispatch(1, 1, 1);
            }
            EXPECT(finish(g));
            const Snap b = snap();
            UINT wrong = 0;
            for (UINT j = 0; j < tables; ++j)
                wrong += !slice_is(s10[2 * j], v10 + j) + !slice_is(s10[2 * j + 1], v10 + j + 0x8000);
            const uint64_t refused = counter("compute_table_refusals") - refused0;
            printf("10. %u tables of 256 entries (all 216 blocks) in one recording: %u of %u slices wrong, ring copies %llu, "
                   "ring found full %llu, refused %llu, window changes %llu\n", tables, wrong, tables * 2,
                   b.ring_binds - a.ring_binds, b.ring_full - a.ring_full, refused, b.switches - a.switches);
            EXPECT(wrong == 0);
            EXPECT(b.ring_binds == a.ring_binds);
            EXPECT(b.ring_full == a.ring_full);
            EXPECT(refused == 0);
        }

        // 11. the title's FIFO of 216 blocks behind fences: in order and shuffled.
        for (int shuffled = 0; shuffled < 2; ++shuffled) {
            g_case = shuffled ? "11 shuffled" : "11 in order";
            std::mt19937 rng(7);
            std::deque<UINT> free_blocks;
            for (UINT b = 0; b < 216; ++b) free_blocks.push_back(b);
            std::deque<std::pair<UINT64, std::vector<UINT>>> in_flight;
            std::vector<std::pair<UINT, uint32_t>> expect;   // (slice, value)
            const Snap a = snap();
            Gpu* pair[3] = {&g, &other, &third};
            uint32_t v11 = 0x40000000u + shuffled * 0x100000u;
            UINT64 frame_fence[64]{};
            for (int frame = 0; frame < 12; ++frame) {
                // blocks of frame - 2 come back once its fence passed (the title's FIFO; shuffled: in any order)
                while (!in_flight.empty() && in_flight.front().first + 2 <= (UINT64)frame) {
                    Gpu& x = *pair[in_flight.front().first % 3];
                    EXPECT(wait_for(x, frame_fence[in_flight.front().first]));
                    auto back = in_flight.front().second;
                    if (shuffled) std::shuffle(back.begin(), back.end(), rng);
                    for (UINT b : back) free_blocks.push_back(b);
                    in_flight.pop_front();
                }
                Gpu& x = *pair[frame % 3];
                if (frame >= 3) EXPECT(wait_for(x, frame_fence[frame - 3]));
                x.allocator->Reset();
                record(x, rs3, k3);
                std::vector<UINT> used;
                const UINT sizes[4] = {20, 1, 2, 3};
                for (UINT want : sizes) {   // one recording of the title per size, all in this frame's list
                    UINT pass_entry = 0, material_entry = 0, draws = 0;
                    for (UINT n = 0; n < want && !free_blocks.empty(); ++n) {
                        const UINT block = free_blocks.front();
                        free_blocks.pop_front();
                        used.push_back(block);
                        const UINT base = P0 + block * 4096;
                        for (UINT d = 0; d < 16; ++d, ++draws) {
                            const UINT fresh = base + 256 * d + 8;
                            if (!pass_entry) {
                                pass_entry = base + 256 * d;
                                view(pass_entry, slice());
                                bind(x, 0, pass_entry);
                            }
                            if (draws % 6 == 0) {   // (a material table may outlive its block)
                                material_entry = base + 256 * d + 4;
                                view(material_entry, slice());
                                bind(x, 1, material_entry);
                            }
                            const UINT s = slice();
                            view(fresh, s);
                            bind(x, 2, fresh);
                            consts(x, 3, {++v11 - 2, 4});   // only the fresh table's UAV is written (value + 2)
                            x.list->Dispatch(1, 1, 1);
                            expect.push_back({s, v11});
                        }
                    }
                }
                frame_fence[frame] = submit(x);
                in_flight.push_back({(UINT64)frame, used});
            }
            for (Gpu* x : {&g, &other, &third}) {
                EXPECT(wait_for(*x, x->value));
                x->allocator->Reset();
            }
            const Snap b = snap();
            UINT wrong = 0;
            for (auto& [s, v] : expect) wrong += !slice_is(s, v);
            printf("11. FIFO %s: %zu dispatches, %u slices wrong, window changes %llu, draws over three thirds %llu, ring "
                   "copies %llu (refused %llu), ring peak so far %llu (windows %llu / %llu / %llu)\n",
                   shuffled ? "shuffled" : "in order", expect.size(), wrong, b.switches - a.switches,
                   b.residue_draws - a.residue_draws, b.residue_tables - a.residue_tables, b.residue_failed - a.residue_failed,
                   counter("ring_peak"), counter("ring_peak_window0"), counter("ring_peak_window1"), counter("ring_peak_window2"));
            EXPECT(wrong == 0);
            EXPECT(b.residue_failed == a.residue_failed);
        }
    }

    if (!bench && (!alone || heapend_only)) {
        // 15. (eitaint, audit S4 of eifix) Compute tables at the heap's end on the heap windows (table_how 3: no copy, the
        // window that shows third 2). A TRANSLATED program (xstest_ring.hlsl ring_cs, console compiler) reads entries 0
        // and 1 of a table declared with 8 (the signature's span reaches past the end; host_table cuts it there):
        //   15a. the table 2 before the end (its cut span ends exactly at the heap's end): exact, a direct window bind;
        //   15b. 1 before the end: left out by name ("reads its table past the end"), its slice untouched;
        //   15c. R32_UINT views at both entries (raw aliases, xs_list.cpp raw_uav_tables) after a second program of the
        //        signature that reads entry 5 was built (read span 6 > the cut span 2): exact, aliased, no refusal.
        // `xstest --windows heapend` runs this case alone; build.cmd runs it once with the host's debug layer and
        // GPU-based validation (XL_D3D_DEBUG=2): no host error may be reported.
        g_case = "15";
        const auto xs_module = GetModuleHandleW(L"d3d12_xs.dll");
        const auto message_count = (decltype(&XsTestMessageCount))GetProcAddress(xs_module, "XsTestMessageCount");
        const auto message = (decltype(&XsTestMessage))GetProcAddress(xs_module, "XsTestMessage");
        EXPECT(message_count && message);
        uint32_t seen = message_count ? message_count() : 0;
        auto host_errors = [&]() {
            uint32_t n = 0;
            const uint32_t now = message_count ? message_count() : 0;
            for (uint32_t i = seen; i < now; ++i) {
                char text[200];
                message(i, text, sizeof text);
                if (strstr(text, "CheckFeatureSupport is superseded")) continue;
                if (n++ < 4) printf("   host: %s\n", text);
            }
            seen = now;
            return n;
        };
        ID3D12RootSignature* rs15 = nullptr;
        HR(signature({8}, 2, D3D12_ROOT_SIGNATURE_FLAG_NONE, &rs15));
        ID3D12PipelineState *k15 = nullptr, *wide15 = nullptr;
        const uint64_t ready15 = counter("real_pipelines");
        HR(pipeline(rs15, xstest_ring_console, sizeof xstest_ring_console, &k15));
        for (const uint64_t end = GetTickCount64() + 20000; counter("real_pipelines") < ready15 + 1 && GetTickCount64() < end;) Sleep(1);
        auto typed_view = [&](UINT k, UINT s) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 256;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = DXGI_FORMAT_R32_UINT;
            uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uv.Buffer.NumElements = 64;
            uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + (size_t)s * 256);
            g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0 + (SIZE_T)k * stride});
        };
        const UINT end2 = kTitleEntries - 2, end1 = kTitleEntries - 1;
        // 15a
        const UINT sa = slice(), sb = slice();
        view(end2, sa);
        view(end1, sb);
        const uint64_t cut0 = counter("table_heap_end_cut"), short0 = counter("table_heap_end_short");
        Snap a = snap();
        record(g, rs15, k15);
        bind(g, 0, end2);
        consts(g, 1, {++value, 1});
        g.list->Dispatch(1, 1, 1);
        EXPECT(finish(g));
        Snap b = snap();
        const bool exact_a = slice_is(sa, value) && slice_is(sb, value + 0x8000);
        const uint64_t direct_a = b.direct[0] - a.direct[0] + b.direct[1] - a.direct[1];
        printf("15a. a table of 8 declared entries at %u (its cut span ends at the heap's end), windowed: %s, direct binds in "
               "windows 0/1 %llu, ring copies %llu, spans cut %llu\n", end2, exact_a ? "exact" : "WRONG", direct_a,
               b.ring_binds - a.ring_binds, counter("table_heap_end_cut") - cut0);
        EXPECT(exact_a);
        EXPECT(direct_a == 1);
        EXPECT(b.ring_binds == a.ring_binds);
        EXPECT(counter("table_heap_end_cut") == cut0 + 1);
        // 15b
        const UINT sc = slice();
        view(end1, sc);
        record(g, rs15, k15);
        bind(g, 0, end1);
        consts(g, 1, {++value, 1});
        g.list->Dispatch(1, 1, 1);
        EXPECT(finish(g));
        const bool untouched_b = slice_is(sc, 0xEEEEEEEEu);
        printf("15b. the same 1 before the end: slice %s, left out for reading past the end %llu\n",
               untouched_b ? "untouched" : "WRITTEN", counter("table_heap_end_short") - short0);
        EXPECT(untouched_b);
        EXPECT(counter("table_heap_end_short") == short0 + 1);
        // 15c
        const uint64_t ready15c = counter("real_pipelines");
        HR(pipeline(rs15, xstest_ring_wide, sizeof xstest_ring_wide, &wide15));
        for (const uint64_t end = GetTickCount64() + 20000; counter("real_pipelines") < ready15c + 1 && GetTickCount64() < end;) Sleep(1);
        EXPECT(counter("real_pipelines") >= ready15c + 1);
        const UINT sd = slice(), se = slice();
        typed_view(end2, sd);
        typed_view(end1, se);
        const uint64_t alias0 = counter("raw_alias_binds"), refused0 = counter("raw_alias_refused");
        record(g, rs15, k15);
        bind(g, 0, end2);
        consts(g, 1, {++value, 1});
        g.list->Dispatch(1, 1, 1);
        EXPECT(finish(g));
        const bool exact_c = slice_is(sd, value) && slice_is(se, value + 0x8000);
        const uint64_t aliased = counter("raw_alias_binds") - alias0, refused = counter("raw_alias_refused") - refused0;
        printf("15c. R32_UINT views there (raw aliases), the signature's read span widened to 6: %s, tables bound with "
               "aliases %llu, alias refusals %llu\n", exact_c ? "exact" : "WRONG", aliased, refused);
        EXPECT(exact_c);
        EXPECT(aliased >= 1);
        EXPECT(refused == 0);
        const uint32_t errors = host_errors();
        printf("15. host errors %u\n", errors);
        EXPECT(errors == 0);
        k15->Release();
        wide15->Release();
        rs15->Release();
    }

    if (!bench && !gtwins_only && !ctwins_only && !heapend_only) {
        // 12. Typed views through a translated graphics pair (see the top of this file).
        g_case = "12";
        char indexed_env[16] = "";
        GetEnvironmentVariableA("XL_TYPED_INDEXED", indexed_env, sizeof indexed_env);
        const bool indexed_refused = !_stricmp(indexed_env, "refuse");
        auto gfx_signature = [&](bool heap_indexed, ID3D12RootSignature** rs) -> HRESULT {
            // the pair's attribute: table 0 one SRV (volatile, as the title's ranges), two root constants (b0)
            const D3D12_DESCRIPTOR_RANGE1 range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0,
                                                D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
            D3D12_ROOT_PARAMETER1 p[2]{};
            p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p[0].DescriptorTable = {1, &range};
            p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            p[1].Constants = {0, 0, 2};
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
            rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
            rd.Desc_1_1.NumParameters = 2;
            rd.Desc_1_1.pParameters = p;
            rd.Desc_1_1.Flags = heap_indexed ? D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
                                             : D3D12_ROOT_SIGNATURE_FLAG_NONE;
            ID3DBlob *blob = nullptr, *errors = nullptr;
            HRESULT hr = D3D12SerializeVersionedRootSignature(&rd, &blob, &errors);
            if (SUCCEEDED(hr)) hr = g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(rs));
            if (blob) blob->Release();
            if (errors) errors->Release();
            return hr;
        };
        auto gfx_pipeline = [&](ID3D12RootSignature* rs, const void* vs, size_t vs_size, const void* ps, size_t ps_size,
                                ID3D12PipelineState** pipeline) -> HRESULT {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = rs;
            pd.VS = {vs, vs_size};
            pd.PS = {ps, ps_size};
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pd.SampleMask = ~0u;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1;
            pd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_UINT;
            pd.SampleDesc.Count = 1;
            return g.device->CreateGraphicsPipelineState(&pd, IID_GRAPHICS_PPV_ARGS(pipeline));
        };
        ID3D12RootSignature *rs_table = nullptr, *rs_heap = nullptr;
        HR(gfx_signature(false, &rs_table));
        HR(gfx_signature(true, &rs_heap));
        const uint64_t ready12 = counter("real_pipelines");
        ID3D12PipelineState *p_table = nullptr, *p_heap = nullptr;
        HR(gfx_pipeline(rs_table, xstest_windows_typed_vs, sizeof xstest_windows_typed_vs, xstest_windows_typed_ps,
                        sizeof xstest_windows_typed_ps, &p_table));
        HR(gfx_pipeline(rs_heap, xstest_windows_typed_heap_vs, sizeof xstest_windows_typed_heap_vs,
                        xstest_windows_typed_heap_ps, sizeof xstest_windows_typed_heap_ps, &p_heap));
        for (const uint64_t deadline = GetTickCount64() + 30000; counter("real_pipelines") < ready12 + 2 && GetTickCount64() < deadline;) Sleep(1);
        const bool real12 = counter("real_pipelines") >= ready12 + 2;
        EXPECT(real12);

        // a 4 x 1 R32G32B32A32_UINT target (one pixel per draw) and a buffer to read it back
        D3D12_HEAP_PROPERTIES gpu_heap{}, readback_heap{};
        gpu_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = 4;
        td.Height = td.DepthOrArraySize = td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_UINT;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = td.Format;
        ID3D12Resource *target = nullptr, *readback = nullptr;
        HR(g.device->CreateCommittedResource(&gpu_heap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                             IID_GRAPHICS_PPV_ARGS(&target)));
        D3D12_RESOURCE_DESC rb{};
        rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rb.Width = 256;
        rb.Height = rb.DepthOrArraySize = rb.MipLevels = 1;
        rb.SampleDesc.Count = 1;
        rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HR(g.device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &rb, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_GRAPHICS_PPV_ARGS(&readback)));
        D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ID3D12DescriptorHeap* rtv_heap = nullptr;
        HR(g.device->CreateDescriptorHeap(&rh, IID_GRAPHICS_PPV_ARGS(&rtv_heap)));
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        g.device->CreateRenderTargetView(target, nullptr, rtv);

        // the typed views: R32_UINT buffers over 256-byte slices of title memory, word 0 the value the pixel reads
        auto typed_srv = [&](UINT k, UINT s, uint32_t word) {
            *(uint32_t*)(out + (size_t)s * 256) = word;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 256;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = DXGI_FORMAT_R32_UINT;
            v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.Buffer.NumElements = 64;
            v.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + (size_t)s * 256);
            g.device->CreatePlacedRawShaderResourceViewX(&bd, &v, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0 + (SIZE_T)k * stride});
        };
        const UINT e12[3] = {T0 + 7000, T0 + 7001, P0 - 100};   // two tables in T0, the heap-indexed view in the prefix
        const uint32_t words12[3] = {0xA5A50001u, 0x5A5A0002u, 0x3C3C0003u}, salts12[3] = {0x1100u, 0x2200u, 0x3300u};
        for (int i = 0; i < 3; ++i) typed_srv(e12[i], slice(), words12[i]);
        const uint64_t draws0 = counter("draws_recorded"), unproven0 = counter("typed_unproven"),
                       served0 = counter("typed_outside_served"), refused0 = counter("typed_outside_refused");
        auto pixel = [&](LONG x) {
            const D3D12_VIEWPORT viewport{(float)x, 0, 1, 1, 0, 1};
            const D3D12_RECT scissor{x, 0, x + 1, 1};
            g.list->RSSetViewports(1, &viewport);
            g.list->RSSetScissorRects(1, &scissor);
        };
        auto table12 = [&](UINT entry) { g.list->SetGraphicsRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{gpu0 + (UINT64)entry * stride}); };
        auto consts12 = [&](uint32_t salt, uint32_t index) {
            const uint32_t c[2] = {salt, index};
            g.list->SetGraphicsRoot32BitConstants(1, 2, c, 0);
        };
        g.list->Reset(g.allocator, nullptr);
        g.list->SetDescriptorHeaps(1, &heap);
        const float zero[4] = {};
        g.list->ClearRenderTargetView(rtv, zero, 0, nullptr);
        g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.list->SetGraphicsRootSignature(rs_table);
        g.list->SetPipelineState(p_table);
        table12(e12[0]);
        consts12(salts12[0], 0);
        pixel(0);
        g.list->DrawInstanced(3, 1, 0, 0);
        table12(e12[1]);   // bound after the first draw, in the window the list now has bound (audit B2)
        consts12(salts12[1], 0);
        pixel(1);
        g.list->DrawInstanced(3, 1, 0, 0);
        g.list->SetGraphicsRootSignature(rs_heap);
        g.list->SetPipelineState(p_heap);
        table12(e12[0]);   // (the signature's table; the heap form reads the heap)
        consts12(salts12[2], e12[2]);
        pixel(2);
        g.list->DrawInstanced(3, 1, 0, 0);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = target;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g.list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION to{}, from{};
        to.pResource = readback;
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_UINT, 4, 1, 1, 256};
        from.pResource = target;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        g.list->ResourceBarrier(1, &b);
        EXPECT(finish(g));
        uint32_t texels[4][4] = {};
        void* mapped = nullptr;
        const D3D12_RANGE all{0, sizeof texels};
        if (SUCCEEDED(readback->Map(0, &all, &mapped))) {
            memcpy(texels, mapped, sizeof texels);
            readback->Unmap(0, nullptr);
        }
        auto drawn = [&](int i) {
            return texels[i][0] == (words12[i] ^ salts12[i]) && texels[i][1] == salts12[i] && texels[i][2] == 0x1234567u &&
                   texels[i][3] == 0xC0DEu;
        };
        auto untouched = [&](int i) { return !texels[i][0] && !texels[i][1] && !texels[i][2] && !texels[i][3]; };
        const bool first = drawn(0), second = drawn(1), indexed = indexed_refused ? untouched(2) : drawn(2);
        const uint64_t unproven = counter("typed_unproven") - unproven0, served = counter("typed_outside_served") - served0,
                       refused = counter("typed_outside_refused") - refused0;
        printf("12. typed views, translated graphics pair %s: fixed-table draw 1 %s, draw 2 (table bound after draw 1) %s; "
               "heap-indexed draw %s (XL_TYPED_INDEXED=%s); draws recorded %llu, typed refusals unproven %llu, outside "
               "table served %llu refused %llu; pixels %08x %08x %08x\n",
               real12 ? "real" : "NOT REAL", first ? "exact" : "WRONG", second ? "exact" : "WRONG",
               indexed ? (indexed_refused ? "left out by name" : "issued, exact") : "WRONG",
               indexed_refused ? "refuse" : "unset", counter("draws_recorded") - draws0, unproven, served, refused,
               texels[0][0], texels[1][0], texels[2][0]);
        EXPECT(first);
        EXPECT(second);
        EXPECT(indexed);
        EXPECT(unproven == 0);
        EXPECT(served == (indexed_refused ? 0u : 1u));
        EXPECT(refused == (indexed_refused ? 1u : 0u));
        p_table->Release();
        p_heap->Release();
        rs_table->Release();
        rs_heap->Release();
        target->Release();
        readback->Release();
        rtv_heap->Release();
    }

    if (!bench && !typed_only && !ctwins_only && !heapend_only) {
        // 13. Graphics channel-class twins (translator 106; see the top of this file). Typed buffers are placed views
        // over title memory slices (CPU-written bytes), textures 1 x 1 committed render targets cleared to known values.
        // The independent model below says what the console's texture unit puts into the registers for each view
        // (the format's conversion, defaults 0, 0, 1 / 1.0 for missing channels) and what the pair then writes.
        g_case = "13";
        const D3D12_DESCRIPTOR_RANGE1 range13{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
        D3D12_ROOT_PARAMETER1 p13[2]{};
        p13[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p13[0].DescriptorTable = {1, &range13};
        p13[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p13[1].Constants = {0, 0, 1};
        D3D12_STATIC_SAMPLER_DESC point{};
        point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        point.AddressU = point.AddressV = point.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        point.MaxLOD = D3D12_FLOAT32_MAX;
        point.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd13{};
        rd13.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd13.Desc_1_1.NumParameters = 2;
        rd13.Desc_1_1.pParameters = p13;
        rd13.Desc_1_1.NumStaticSamplers = 1;
        rd13.Desc_1_1.pStaticSamplers = &point;
        ID3D12RootSignature* rs13 = nullptr;
        {
            ID3DBlob *blob = nullptr, *errors = nullptr;
            HR(D3D12SerializeVersionedRootSignature(&rd13, &blob, &errors));
            HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs13)));
            if (blob) blob->Release();
            if (errors) errors->Release();
        }
        auto pipeline13 = [&](const void* ps, size_t ps_size, ID3D12PipelineState** pipeline) -> HRESULT {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = rs13;
            pd.VS = {xstest_windows_vs_gtwins, sizeof xstest_windows_vs_gtwins};
            pd.PS = {ps, ps_size};
            for (int t = 0; t < 2; ++t) pd.BlendState.RenderTarget[t].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pd.SampleMask = ~0u;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 2;
            pd.RTVFormats[0] = pd.RTVFormats[1] = DXGI_FORMAT_R32G32B32A32_UINT;
            pd.SampleDesc.Count = 1;
            return g.device->CreateGraphicsPipelineState(&pd, IID_GRAPHICS_PPV_ARGS(pipeline));
        };
        const uint64_t ready13 = counter("real_pipelines");
        ID3D12PipelineState *p_twins = nullptr, *p_sampled = nullptr;
        HR(pipeline13(xstest_windows_ps_gtwins, sizeof xstest_windows_ps_gtwins, &p_twins));
        HR(pipeline13(xstest_windows_ps_sampled, sizeof xstest_windows_ps_sampled, &p_sampled));
        for (const uint64_t deadline = GetTickCount64() + 30000; counter("real_pipelines") < ready13 + 2 && GetTickCount64() < deadline;) Sleep(1);
        const bool real13 = counter("real_pipelines") >= ready13 + 2;
        EXPECT(real13);

        // The views. A view is a format and four channels of element / texel 0 as the CPU writes or the clear sets them.
        struct View13 {
            bool texture;
            DXGI_FORMAT format;
            float clear[4];        // textures: the clear colour (UINT formats: the integers as floats, exact)
            uint32_t words[4];     // buffers: the first 16 bytes of the element
        };
        auto f2u = [](float f) { uint32_t u; memcpy(&u, &f, 4); return u; };
        auto u2f = [](uint32_t u) { float f; memcpy(&f, &u, 4); return f; };
        const View13 buf_rgba32f{false, DXGI_FORMAT_R32G32B32A32_FLOAT, {}, {f2u(1.5f), f2u(0.25f), f2u(7.0f), f2u(-2.0f)}};
        const View13 buf_rgba16f{false, DXGI_FORMAT_R16G16B16A16_FLOAT, {}, {0xC0003C00u, 0x44003800u, 0, 0}};   // 1, -2, 0.5, 4
        const View13 buf_rgba32u{false, DXGI_FORMAT_R32G32B32A32_UINT, {}, {0x3FC00000u, 0x40000000u, 5u, 6u}};
        const View13 buf_r32u{false, DXGI_FORMAT_R32_UINT, {}, {0x40490FDBu, 0x11111111u, 0x22222222u, 0x33333333u}};
        const View13 buf_rgba8{false, DXGI_FORMAT_R8G8B8A8_UNORM, {}, {0x80FF3300u, 0, 0, 0}};   // 0, 51, 255, 128
        const View13 tex_rgba8{true, DXGI_FORMAT_R8G8B8A8_UNORM, {0.2f, 1.0f, 0.0f, 0.6f}, {}};
        const View13 tex_r32f{true, DXGI_FORMAT_R32_FLOAT, {3.5f, 0, 0, 0}, {}};
        const View13 tex_r32u{true, DXGI_FORMAT_R32_UINT, {1069547520.0f, 0, 0, 0}, {}};   // 0x3FC00000
        const View13 tex_rgba8u{true, DXGI_FORMAT_R8G8B8A8_UINT, {7.0f, 200.0f, 3.0f, 9.0f}, {}};
        const View13 tex_srgb{true, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {0.5f, 0.25f, 0.75f, 1.0f}, {}};   // draw 9 (audit F4)
        // What the texture unit returns (the registers): the model, from the format's definition.
        auto half_to_float = [&](uint32_t h) {   // the four test halves are normal numbers or zero
            if (!(h & 0x7FFFu)) return f2u(h & 0x8000u ? -0.0f : 0.0f);
            return ((h & 0x8000u) << 16) | ((((h >> 10) & 0x1Fu) + 112u) << 23) | ((h & 0x3FFu) << 13);
        };
        auto registers = [&](const View13& v, uint32_t r[4]) {
            const uint32_t one_f = f2u(1.0f);
            switch (v.format) {
                case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT:
                    for (int c = 0; c < 4; ++c) r[c] = v.words[c];
                    break;
                case DXGI_FORMAT_R16G16B16A16_FLOAT:
                    for (int c = 0; c < 4; ++c) r[c] = half_to_float((v.words[c / 2] >> (16 * (c & 1))) & 0xFFFFu);
                    break;
                case DXGI_FORMAT_R32_UINT:
                    r[0] = v.texture ? (uint32_t)v.clear[0] : v.words[0], r[1] = r[2] = 0, r[3] = 1;
                    break;
                case DXGI_FORMAT_R32_FLOAT:
                    r[0] = f2u(v.clear[0]), r[1] = r[2] = 0, r[3] = one_f;
                    break;
                case DXGI_FORMAT_R8G8B8A8_UNORM:
                    for (int c = 0; c < 4; ++c) {
                        // a clear stores round(x * 255); a load gives byte / 255 (correctly rounded)
                        const uint32_t byte = v.texture ? (uint32_t)(v.clear[c] * 255.0f + 0.5f) : (v.words[0] >> (8 * c)) & 0xFFu;
                        r[c] = f2u((float)byte / 255.0f);
                    }
                    break;
                case DXGI_FORMAT_R8G8B8A8_UINT:
                    for (int c = 0; c < 4; ++c) r[c] = (uint32_t)v.clear[c];
                    break;
                default:
                    r[0] = r[1] = r[2] = r[3] = 0xDEADDEADu;
            }
        };
        // The pair (xstest_windows.hlsl XL_WINDOWS_GTWINS): a = (X.x, X.w, F.x * 2 + F.y, T.x), b = (N.x + salt, V.x, V.w, T.w).
        struct Draw13 { const View13 *x, *f, *t, *n, *v; uint32_t salt; };
        const Draw13 draws13[4] = {
            {&buf_rgba32f, &buf_rgba32f, &tex_rgba8, &tex_r32f, &buf_rgba16f, 0x100u},     // every view float
            {&buf_rgba32u, &buf_rgba32u, &tex_r32u, &tex_rgba8u, &buf_r32u, 0x200u},       // every view uint
            {&buf_r32u, &buf_rgba16f, &tex_rgba8u, &tex_rgba8, &buf_rgba32f, 0x300u},      // mixed
            {&buf_rgba8, &buf_r32u, &tex_r32f, &tex_r32u, &buf_rgba32u, 0x400u},           // mixed the other way
        };
        // XS_TEST_MUTATE=twin-float / twin-uint (xshader_api.cpp env_mutation; build.cmd's controls): the translation
        // XORs 1 into every load through the float arm / the uint twin, so the model marks the views of that class: the
        // pixels then show which arm each slot's draw selected (this GPU returns a view's bits through either one).
        const char* mutate13 = getenv("XS_TEST_MUTATE");
        const int mark13 = !mutate13 ? 0 : !strcmp(mutate13, "twin-float") ? 1 : !strcmp(mutate13, "twin-uint") ? 2 : 0;
        auto loaded = [&](const View13& v, uint32_t r[4]) {
            registers(v, r);
            const bool float_view = v.format != DXGI_FORMAT_R32_UINT && v.format != DXGI_FORMAT_R32G32B32A32_UINT &&
                                    v.format != DXGI_FORMAT_R8G8B8A8_UINT;
            if (mark13 == (float_view ? 1 : 2))
                for (int c = 0; c < 4; ++c) r[c] ^= 1u;
        };
        auto expected13 = [&](const Draw13& d, uint32_t a[4], uint32_t b[4]) {
            uint32_t X[4], F[4], T[4], N[4], V[4];
            loaded(*d.x, X), loaded(*d.f, F), loaded(*d.t, T), loaded(*d.n, N), loaded(*d.v, V);
            a[0] = X[0], a[1] = X[3], a[2] = f2u(u2f(F[0]) * 2.0f + u2f(F[1])), a[3] = T[0];
            b[0] = N[0] + d.salt, b[1] = V[0], b[2] = V[3], b[3] = T[3];
        };

        // make the views: buffers over fresh slices, textures cleared below
        std::vector<ID3D12Resource*> textures13;
        D3D12_DESCRIPTOR_HEAP_DESC rh13{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ID3D12DescriptorHeap* rtv13 = nullptr;
        HR(g.device->CreateDescriptorHeap(&rh13, IID_GRAPHICS_PPV_ARGS(&rtv13)));
        const UINT rtv_stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        const SIZE_T rtv0 = rtv13->GetCPUDescriptorHandleForHeapStart().ptr;
        std::vector<std::pair<const View13*, ID3D12Resource*>> made13;
        D3D12_HEAP_PROPERTIES gpu13{}, readback13{};
        gpu13.Type = D3D12_HEAP_TYPE_DEFAULT;
        readback13.Type = D3D12_HEAP_TYPE_READBACK;
        auto texture_of = [&](const View13& v) -> ID3D12Resource* {
            for (auto& [view, res] : made13)
                if (view == &v) return res;
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = td.Height = 1;
            td.DepthOrArraySize = td.MipLevels = 1;
            td.Format = v.format;
            td.SampleDesc.Count = 1;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            ID3D12Resource* res = nullptr;
            EXPECT(SUCCEEDED(g.device->CreateCommittedResource(&gpu13, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                               nullptr, IID_GRAPHICS_PPV_ARGS(&res))));
            made13.push_back({&v, res});
            return res;
        };
        auto put13 = [&](UINT k, const View13& v) {
            D3D12_CPU_DESCRIPTOR_HANDLE at{cpu0 + (SIZE_T)k * stride};
            if (v.texture) {
                D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                sv.Format = v.format;
                sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Texture2D.MipLevels = 1;
                g.device->CreateShaderResourceView(texture_of(v), &sv, at);
                return;
            }
            const UINT s = slice();
            memcpy(out + (size_t)s * 256, v.words, sizeof v.words);
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 256;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12XBOX_SHADER_RESOURCE_VIEW_DESC xv{};
            xv.Format = v.format;
            xv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            xv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            xv.Buffer.NumElements = 4;
            xv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + (size_t)s * 256);
            g.device->CreatePlacedRawShaderResourceViewX(&bd, &xv, at);
        };
        // tables: draw d at T0 + 9000 + 8 d (t0..t4 of the pair; t5 the sampled texture); 4 the sampled pipeline on an
        // integer view (refused by name), 5 on a float view (exact), 6 a twin draw whose t0 is rewritten after recording
        const UINT base13 = T0 + 9000;
        for (int d = 0; d < 4; ++d) {
            const Draw13& x = draws13[d];
            put13(base13 + 8 * d + 0, *x.x), put13(base13 + 8 * d + 1, *x.f), put13(base13 + 8 * d + 2, *x.t);
            put13(base13 + 8 * d + 3, *x.n), put13(base13 + 8 * d + 4, *x.v), put13(base13 + 8 * d + 5, tex_r32f);
        }
        put13(base13 + 32 + 4, buf_rgba32f), put13(base13 + 32 + 5, tex_r32u);    // draw 4: sampled, integer view
        put13(base13 + 40 + 4, buf_r32u), put13(base13 + 40 + 5, tex_r32f);       // draw 5: sampled, float view
        for (int k = 0; k < 6; ++k) {                                              // draw 9: draw 0's, t3 sRGB
            const View13* v9[6] = {draws13[0].x, draws13[0].f, draws13[0].t, &tex_srgb, draws13[0].v, &tex_r32f};
            put13(base13 + 56 + k, *v9[k]);
        }
        // draws 10-13 (srvfix, srvfix2 S4): the sampled pipeline on the title's own null views (no resource). With a
        // description and no channel forced to 1 they read 0s in every channel in either class on the console and the
        // host, so the float-declared sample is drawn and gives 0, 0, 0, 0: draw 10 a one-channel format (R32_UINT), draw
        // 11 a four-channel one (R8G8B8A8_UINT; alpha 0 too, not a format default of 1). Not proven 0 in every channel,
        // so the null keeps its R32_UINT class and the float sample is left out by name: draw 12 the same R32_UINT null
        // with alpha forced to 1 (D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1), draw 13 a null without a description.
        auto null13 = [&](UINT table, DXGI_FORMAT format, UINT mapping, bool described) {
            put13(table + 4, buf_r32u);
            D3D12_SHADER_RESOURCE_VIEW_DESC nv{};
            nv.Format = format;
            nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            nv.Shader4ComponentMapping = mapping;
            nv.Texture2D.MipLevels = 1;
            g.device->CreateShaderResourceView(nullptr, described ? &nv : nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0 + (SIZE_T)(table + 5) * stride});
        };
        const UINT forced_alpha13 = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
        null13(base13 + 64, DXGI_FORMAT_R32_UINT, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, true);
        null13(base13 + 72, DXGI_FORMAT_R8G8B8A8_UINT, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, true);
        null13(base13 + 80, DXGI_FORMAT_R32_UINT, forced_alpha13, true);
        null13(base13 + 88, DXGI_FORMAT_R32_UINT, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, false);
        for (int k = 0; k < 6; ++k) {                                              // draw 6: draw 0's views
            const View13* v6[6] = {draws13[0].x, draws13[0].f, draws13[0].t, draws13[0].n, draws13[0].v, &tex_r32f};
            put13(base13 + 48 + k, *v6[k]);
        }
        // two 8 x 1 targets and a readback buffer (target 0 at 0, target 1 at 512)
        D3D12_RESOURCE_DESC td13{};
        td13.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td13.Width = 16;
        td13.Height = td13.DepthOrArraySize = td13.MipLevels = 1;
        td13.Format = DXGI_FORMAT_R32G32B32A32_UINT;
        td13.SampleDesc.Count = 1;
        td13.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ID3D12Resource *targets13[2] = {}, *readback = nullptr;
        for (auto*& t : targets13)
            HR(g.device->CreateCommittedResource(&gpu13, D3D12_HEAP_FLAG_NONE, &td13, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                 IID_GRAPHICS_PPV_ARGS(&t)));
        D3D12_RESOURCE_DESC rb{};
        rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rb.Width = 1024;
        rb.Height = rb.DepthOrArraySize = rb.MipLevels = 1;
        rb.SampleDesc.Count = 1;
        rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HR(g.device->CreateCommittedResource(&readback13, D3D12_HEAP_FLAG_NONE, &rb, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_GRAPHICS_PPV_ARGS(&readback)));
        D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = {{rtv0}, {rtv0 + rtv_stride}};
        for (int t = 0; t < 2; ++t) g.device->CreateRenderTargetView(targets13[t], nullptr, rtvs[t]);
        auto barrier13 = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = r;
            b.Transition.StateBefore = from;
            b.Transition.StateAfter = to;
            g.list->ResourceBarrier(1, &b);
        };
        auto pixel13 = [&](LONG x) {
            const D3D12_VIEWPORT viewport{(float)x, 0, 1, 1, 0, 1};
            const D3D12_RECT scissor{x, 0, x + 1, 1};
            g.list->RSSetViewports(1, &viewport);
            g.list->RSSetScissorRects(1, &scissor);
        };
        auto begin13 = [&]() {
            g.list->Reset(g.allocator, nullptr);
            g.list->SetDescriptorHeaps(1, &heap);
            g.list->OMSetRenderTargets(2, rtvs, FALSE, nullptr);
            g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g.list->SetGraphicsRootSignature(rs13);
        };
        auto draw13 = [&](ID3D12PipelineState* pipeline, UINT table, uint32_t salt, LONG x) {
            g.list->SetPipelineState(pipeline);
            g.list->SetGraphicsRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{gpu0 + (UINT64)table * stride});
            g.list->SetGraphicsRoot32BitConstants(1, 1, &salt, 0);
            pixel13(x);
            g.list->DrawInstanced(3, 1, 0, 0);
        };
        const uint64_t c_draws0 = counter("channel_class_draws"), c_float0 = counter("channel_class_draws_float"),
                       srv_float0 = counter("typed_srv_float_refused"), srv_uint0 = counter("typed_srv_uint_refused"),
                       unproven13 = counter("typed_unproven"), rewrites0 = counter("typed_rewrites");
        // list 1: clears (targets and textures), the textures into a shader-read state, draws 0..5
        g.list->Reset(g.allocator, nullptr);
        const float zero[4] = {};
        for (auto& rt : rtvs) g.list->ClearRenderTargetView(rt, zero, 0, nullptr);
        for (const View13* v : {&tex_rgba8, &tex_r32f, &tex_r32u, &tex_rgba8u, &tex_srgb}) texture_of(*v);
        for (size_t i = 0; i < made13.size(); ++i) {
            const D3D12_CPU_DESCRIPTOR_HANDLE at{rtv0 + (2 + i) * rtv_stride};
            g.device->CreateRenderTargetView(made13[i].second, nullptr, at);
            g.list->ClearRenderTargetView(at, made13[i].first->clear, 0, nullptr);
            barrier13(made13[i].second, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        g.list->Close();
        {
            ID3D12CommandList* lists[1] = {g.list};
            g.queue->ExecuteCommandLists(1, lists);
            g.queue->Signal(g.fence, ++g.value);
            EXPECT(wait_for(g, g.value));
            g.allocator->Reset();
        }
        begin13();
        for (int d = 0; d < 4; ++d) draw13(p_twins, base13 + 8 * d, draws13[d].salt, d);
        draw13(p_sampled, base13 + 32, 0x500u, 4);
        draw13(p_sampled, base13 + 40, 0x600u, 5);
        const uint64_t title_null0 = counter("title_null_served");
        draw13(p_sampled, base13 + 64, 0xA00u, 10);   // srvfix: the title's null views (draws 10-13 above)
        draw13(p_sampled, base13 + 72, 0xB00u, 11);
        draw13(p_sampled, base13 + 80, 0xC00u, 12);
        draw13(p_sampled, base13 + 88, 0xD00u, 13);
        const uint64_t title_null13 = counter("title_null_served") - title_null0;
        // draw 9 (audit F4): a twin's float arm on an sRGB view is served and counted as a named conversion
        const uint64_t decoded0 = counter("conversion_decoded");
        draw13(p_twins, base13 + 56, 0x900u, 9);
        EXPECT(finish(g));
        const uint64_t decoded13 = counter("conversion_decoded") - decoded0;
        // list 2: draw 6 recorded with draw 0's float views; then t0 becomes an R32_UINT view before the list executes:
        // its class bits are stale, so the submission check leaves the list out by name (pixel 6 stays 0)
        begin13();
        draw13(p_twins, base13 + 48, 0x700u, 6);
        put13(base13 + 48, buf_r32u);
        EXPECT(finish(g));
        // list 2b (audit F1): draw 0 again, a write after work, a wait the CPU has already satisfied, then draw 2: the list
        // is cut at the wait (xs_cut.cpp) and draw 2 runs on the next host list, which gets its class dword only through
        // the cut shadow (control XL_TEST_CLASS_DIRECT=1: set past the shadow, lost at the cut; pixel 8 is then wrong
        // with a marked arm)
        static volatile UINT64 gate13 = 1;
        const UINT cut_slice13 = slice();
        const uint64_t cuts13 = counter("list_cuts");
        begin13();
        draw13(p_twins, base13 + 0, draws13[0].salt, 7);
        g.list->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)(out + (size_t)cut_slice13 * 256), 1,
                                             D3D12XBOX_FLUSH_NONE, D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        g.list->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&gate13, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1,
                                D3D12XBOX_WAIT_FLAG_NONE);
        draw13(p_twins, base13 + 16, draws13[2].salt, 8);
        EXPECT(finish(g));
        const uint64_t cut13 = counter("list_cuts") - cuts13;
        // list 3: read back
        g.list->Reset(g.allocator, nullptr);
        for (int t = 0; t < 2; ++t) {
            barrier13(targets13[t], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION to{}, from{};
            to.pResource = readback;
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Offset = 512u * t;
            to.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_UINT, 16, 1, 1, 256};
            from.pResource = targets13[t];
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier13(targets13[t], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        EXPECT(finish(g));
        uint32_t px[2][16][4] = {};
        void* mapped = nullptr;
        const D3D12_RANGE all{0, 1024};
        if (SUCCEEDED(readback->Map(0, &all, &mapped))) {
            memcpy(px[0], mapped, 256);
            memcpy(px[1], (const uint8_t*)mapped + 512, 256);
            readback->Unmap(0, nullptr);
        }
        int wrong13 = 0;
        for (int d = 0; d < 4; ++d) {
            uint32_t a[4], b[4];
            expected13(draws13[d], a, b);
            const bool same = !memcmp(a, px[0][d], 16) && !memcmp(b, px[1][d], 16);
            wrong13 += !same;
            printf("13. draw %d: %s; a %08x %08x %08x %08x (model %08x %08x %08x %08x), b %08x %08x %08x %08x (model %08x %08x "
                   "%08x %08x)\n", d, same ? "exact" : "WRONG", px[0][d][0], px[0][d][1], px[0][d][2], px[0][d][3], a[0], a[1],
                   a[2], a[3], px[1][d][0], px[1][d][1], px[1][d][2], px[1][d][3], b[0], b[1], b[2], b[3]);
        }
        auto untouched13 = [&](int x) {
            for (int t = 0; t < 2; ++t)
                for (int c = 0; c < 4; ++c)
                    if (px[t][x][c]) return false;
            return true;
        };
        uint32_t v5[4];
        loaded(buf_r32u, v5);   // draw 5's vertex view: a twin of the vertex stage
        const bool sampled_refused = untouched13(4);
        // the sampled pipeline writes a = the sample's four channels, b = (vertex view x, vertex view w, salt, 0)
        auto sampled13 = [&](int x, const uint32_t a[4], uint32_t salt) {
            const uint32_t b[4] = {v5[0], v5[3], salt, 0};
            return !memcmp(px[0][x], a, 16) && !memcmp(px[1][x], b, 16);
        };
        uint32_t r5[4];
        registers(tex_r32f, r5);   // (3.5, 0, 0, 1.0): the sampled stage has no twin, so no mark
        const uint32_t zeros13[4] = {};
        const bool sampled_exact = sampled13(5, r5, 0x600u);
        const bool rewrite_refused = untouched13(6);
        const bool null_exact = sampled13(10, zeros13, 0xA00u), null4_exact = sampled13(11, zeros13, 0xB00u);
        const bool forced_refused = untouched13(12), undescribed_refused = untouched13(13);
        for (int x = 10; x < 14; ++x)
            printf("13. sampled on the title's own null view, draw %d (%s): %s (a %08x %08x %08x %08x, b %08x %08x %08x %08x)\n", x,
                   x == 10 ? "R32_UINT" : x == 11 ? "R8G8B8A8_UINT" : x == 12 ? "R32_UINT, alpha forced to 1" : "no description",
                   x < 12 ? ((x == 10 ? null_exact : null4_exact) ? "drawn, 0 in every channel" : untouched13(x) ? "WRONG (left out)" : "WRONG")
                          : untouched13(x) ? "left out by name" : "WRONG (drawn)",
                   px[0][x][0], px[0][x][1], px[0][x][2], px[0][x][3], px[1][x][0], px[1][x][1], px[1][x][2], px[1][x][3]);
        printf("13. title null SRVs: draws served as the title's null %llu\n", (unsigned long long)title_null13);
        int cut_wrong13 = 0;
        for (int k = 0; k < 2; ++k) {
            uint32_t a[4], b[4];
            expected13(draws13[2 * k], a, b);
            const bool same = !memcmp(a, px[0][7 + k], 16) && !memcmp(b, px[1][7 + k], 16);
            cut_wrong13 += !same;
            printf("13. cut list, draw %d %s the cut: %s\n", 2 * k, k ? "after" : "before", same ? "exact" : "WRONG");
        }
        printf("13. cut list: %llu cut, %d of 2 twin draws wrong\n", (unsigned long long)cut13, cut_wrong13);
        // draw 9: drawn (alpha of the sRGB view is 1.0 exactly: t.w is T[3] of draw 0's view, n.x the decoded red + salt)
        const bool srgb_drawn = !untouched13(9);
        printf("13. sRGB view through a twin: %s, counted %llu (conversion \"sRGB or BC1-5 decode\")\n",
               srgb_drawn ? "served" : "left out", (unsigned long long)decoded13);
        const uint64_t c_draws = counter("channel_class_draws") - c_draws0, c_float = counter("channel_class_draws_float") - c_float0,
                       srv_float = counter("typed_srv_float_refused") - srv_float0,
                       srv_uint = counter("typed_srv_uint_refused") - srv_uint0,
                       unproven = counter("typed_unproven") - unproven13, rewrites = counter("typed_rewrites") - rewrites0;
        if (mark13) printf("13. XS_TEST_MUTATE=%s: the model marks the %s views\n", mutate13, mark13 == 1 ? "float" : "uint");
        printf("13. graphics twins, translated pair %s: %d of 4 twin draws wrong; sampled on an integer view %s, on a float view "
               "%s; draw rewritten to the other class after recording %s; twin draws %llu (%llu with a float bit), refused SRV "
               "float/uint %llu/%llu, unproven %llu, rewrites refused %llu\n",
               real13 ? "real" : "NOT REAL", wrong13, sampled_refused ? "left out by name" : "WRONG (drawn)",
               sampled_exact ? "exact" : "WRONG", rewrite_refused ? "left out by name" : "WRONG (drawn)", c_draws, c_float,
               srv_float, srv_uint, unproven, rewrites);
        EXPECT(wrong13 == 0);
        EXPECT(sampled_refused);
        EXPECT(sampled_exact);
        EXPECT(rewrite_refused);
        EXPECT(null_exact);
        EXPECT(null4_exact);
        EXPECT(forced_refused);
        EXPECT(undescribed_refused);
        EXPECT(title_null13 == 2);     // draws 10 and 11
        EXPECT(c_draws == 11);         // draws 0..3, 5, 10 and 11 (the sampled pipeline: its vertex stage has a twin), 6 (recorded), 7, 8, 9
        EXPECT(c_float == 7);          // all but draw 1 (every view uint: the dword is 0), 5, 10, 11 (sampled: a uint vertex view)
        EXPECT(cut13 == 1);
        EXPECT(srgb_drawn && decoded13 == 1);
        EXPECT(cut_wrong13 == 0);
        EXPECT(srv_float == 3 && srv_uint == 0);   // draws 4, 12 and 13
        EXPECT(unproven == 0);
        EXPECT(rewrites == 1);
        for (auto& [view, res] : made13) res->Release();
        for (auto* t : targets13) t->Release();
        readback->Release();
        rtv13->Release();
        p_twins->Release();
        p_sampled->Release();
        rs13->Release();
    }

    if (!bench && !typed_only && !gtwins_only && !heapend_only) {
        // 14. Compute channel-class twins (translator 104, F1; see the top of this file). One translated program
        // (xstest_windows.hlsl XL_WINDOWS_CTWINS) whose every typed view is of a kind the rules before 104 kept out of the
        // twins. Textures are committed and cleared to known values; typed buffers are placed views over title memory
        // slices. The independent model below says what the console's texture unit puts into the registers for each
        // view (the format's conversion) and what the store conversion puts into memory for each register word.
        g_case = "14";
        const D3D12_DESCRIPTOR_RANGE1 ranges14[2] = {
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 6, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 4}};
        D3D12_ROOT_PARAMETER1 p14[2]{};
        p14[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p14[0].DescriptorTable = {2, ranges14};
        p14[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p14[1].Constants = {0, 0, 3};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd14{};
        rd14.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd14.Desc_1_1.NumParameters = 2;
        rd14.Desc_1_1.pParameters = p14;
        rd14.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
        ID3D12RootSignature* rs14 = nullptr;
        {
            ID3DBlob *blob = nullptr, *errors = nullptr;
            HR(D3D12SerializeVersionedRootSignature(&rd14, &blob, &errors));
            HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs14)));
            if (blob) blob->Release();
            if (errors) errors->Release();
        }
        const uint64_t ready14 = counter("real_pipelines");
        ID3D12PipelineState* k14 = nullptr;
        HR(pipeline(rs14, xstest_windows_cs_ctwins, sizeof xstest_windows_cs_ctwins, &k14));
        for (const uint64_t deadline = GetTickCount64() + 30000; counter("real_pipelines") < ready14 + 1 && GetTickCount64() < deadline;) Sleep(1);
        const bool real14 = counter("real_pipelines") >= ready14 + 1;
        EXPECT(real14);

        auto f2u = [](float f) { uint32_t u; memcpy(&u, &f, 4); return u; };
        auto u2f = [](uint32_t u) { float f; memcpy(&f, &u, 4); return f; };
        auto integer = [](DXGI_FORMAT f) {
            return f == DXGI_FORMAT_R8G8B8A8_UINT || f == DXGI_FORMAT_R32_UINT || f == DXGI_FORMAT_R32G32B32A32_UINT ||
                   f == DXGI_FORMAT_R16G16B16A16_UINT;
        };
        // What the texture unit returns for texel / element 0 (the registers), from the format's definition: textures
        // hold their clear colour (UINT formats: the integers given as floats, exact), buffers their words.
        auto registers = [&](DXGI_FORMAT f, const float clear[4], const uint32_t words[4], uint32_t r[4]) {
            switch (f) {
                case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT:
                    for (int c = 0; c < 4; ++c) r[c] = words ? words[c] : integer(f) ? (uint32_t)clear[c] : f2u(clear[c]);
                    break;
                case DXGI_FORMAT_R16G16B16A16_FLOAT:   // the clear values are exact halves: widened exactly
                    for (int c = 0; c < 4; ++c) r[c] = f2u(clear[c]);
                    break;
                case DXGI_FORMAT_R8G8B8A8_UNORM:   // a clear stores round(x * 255); a load gives byte / 255 (correctly rounded)
                    for (int c = 0; c < 4; ++c) r[c] = f2u((float)(uint32_t)(clear[c] * 255.0f + 0.5f) / 255.0f);
                    break;
                case DXGI_FORMAT_R8G8B8A8_UINT:
                    for (int c = 0; c < 4; ++c) r[c] = (uint32_t)clear[c];
                    break;
                case DXGI_FORMAT_R32_FLOAT:
                    r[0] = f2u(clear[0]), r[1] = r[2] = 0, r[3] = f2u(1.0f);
                    break;
                case DXGI_FORMAT_R32_UINT:
                    r[0] = (uint32_t)clear[0], r[1] = r[2] = 0, r[3] = 1;
                    break;
                default:
                    r[0] = r[1] = r[2] = r[3] = 0xDEADDEADu;
            }
        };
        // XS_TEST_MUTATE=twin-float / twin-uint (build.cmd's controls): every load through the float arm / the uint twin
        // has its bits XOR 1, every store through it its words XOR 1; the model marks the views of that class.
        const char* mutate14 = getenv("XS_TEST_MUTATE");
        const int mark14 = !mutate14 ? 0 : !strcmp(mutate14, "twin-float") ? 1 : !strcmp(mutate14, "twin-uint") ? 2 : 0;
        auto marked = [&](DXGI_FORMAT f) { return mark14 == (integer(f) ? 2 : 1) ? 1u : 0u; };

        struct Set14 {
            DXGI_FORMAT arr, vol, buf, mixed, st_float, st_int, rmw, st_buf, st_half;
            float arr_clear[4], vol_clear, mixed_clear[4], rmw_clear[4];
            uint32_t buf_words[4];
            uint32_t salt;
        };
        const Set14 sets14[4] = {
            // 0: every view of the float class
            {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT,
             DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
             DXGI_FORMAT_R16G16B16A16_FLOAT,
             {0.2f, 1.0f, 0.0f, 0.6f}, 3.5f, {1.0f, -2.0f, 0.5f, 4.0f}, {3.5f, 0, 0, 0},
             {f2u(1.5f), f2u(0.25f), f2u(7.0f), f2u(-2.0f)}, 0x10u},
            // 1: every view of the integer class
            {DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32_UINT,
             DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32_UINT,
             DXGI_FORMAT_R16G16B16A16_UINT,
             {7.0f, 200.0f, 3.0f, 9.0f}, 1069547520.0f /* 0x3FC00000 */, {1077936128.0f /* 0x40400000 */, 0, 0, 0},
             {5.0f, 6.0f, 7.0f, 8.0f}, {0x3FC00000u, 0x40000000u, 5u, 6u}, 0x20u},
            // 2: mixed
            {DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R8G8B8A8_UNORM,
             DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_FLOAT,
             DXGI_FORMAT_R16G16B16A16_UINT,
             {1.0f, 2.0f, 3.0f, 4.0f}, 3.5f, {0.2f, 1.0f, 0.0f, 0.6f}, {100.0f, 200.0f, 300.0f, 400.0f}, {9u, 10u, 11u, 12u}, 0x30u},
            // 3: set 0 again, recorded, then its mixed texture rewritten to an integer view before execution
            {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT,
             DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
             DXGI_FORMAT_R16G16B16A16_FLOAT,
             {0.2f, 1.0f, 0.0f, 0.6f}, 3.5f, {1.0f, -2.0f, 0.5f, 4.0f}, {3.5f, 0, 0, 0},
             {f2u(1.5f), f2u(0.25f), f2u(7.0f), f2u(-2.0f)}, 0x40u},
        };
        const float indexed_clear[4] = {4096.0f, 0, 0, 0};   // the heap-indexed view: R32_UINT, declared uint4 (no evidence)

        // the model of one dispatch: out_raw (16 words) and the words each store hands to its view's conversion
        struct Expect14 { uint32_t raw[16], st_float[4], st_int[4], rmw[4], st_buf[4], st_half[4]; };
        auto expected14 = [&](const Set14& s, Expect14& e) {
            uint32_t A[4], V[4], B[4], M[4], H[4], R[4];
            registers(s.arr, s.arr_clear, nullptr, A);
            const float vol4[4] = {s.vol_clear, 0, 0, 0};
            registers(s.vol, vol4, nullptr, V);
            registers(s.buf, nullptr, s.buf_words, B);
            registers(s.mixed, s.mixed_clear, nullptr, M);
            registers(DXGI_FORMAT_R32_UINT, indexed_clear, nullptr, H);
            registers(s.rmw, s.rmw_clear, nullptr, R);
            for (int c = 0; c < 4; ++c)
                A[c] ^= marked(s.arr), V[c] ^= marked(s.vol), B[c] ^= marked(s.buf), M[c] ^= marked(s.mixed), R[c] ^= marked(s.rmw);
            const float vx = u2f(V[0]);
            const uint32_t raw[16] = {A[0], A[1], A[2], A[3],
                                      f2u(vx * 2.0f), f2u(vx + 1.0f), H[0], s.salt,
                                      B[0] + s.salt, B[1] + s.salt, B[3] + s.salt, 0x5A5A5A5Au,
                                      M[0] + s.salt, f2u(u2f(M[0]) * 2.0f), M[3], 0xA5A5A5A5u};
            memcpy(e.raw, raw, sizeof raw);
            const uint32_t sf[4] = {f2u(vx * 0.5f), f2u(vx + 1.0f), f2u(2.0f), f2u(vx * 4.0f)};
            const uint32_t si[4] = {B[0] + 3u, B[1] ^ 5u, B[2], B[3] ^ s.salt};
            const uint32_t rm[4] = {R[0] + 1u, R[1] + 1u, R[2], R[3] + 2u};
            const uint32_t sb[4] = {f2u(vx + 0.5f), f2u(3.0f), f2u(vx * 8.0f), f2u(0.25f)};
            // the d16 store's halves (normal halves for the float views: f16 -> f32 -> f16 keeps them)
            const uint32_t sh[4] = {B[0] >> 16, B[1] >> 16, ((B[3] >> 16) ^ s.salt) & 0xffffu, A[0] & 0xffffu};
            for (int c = 0; c < 4; ++c) {
                e.st_float[c] = sf[c] ^ marked(s.st_float), e.st_int[c] = si[c] ^ marked(s.st_int);
                e.rmw[c] = rm[c] ^ marked(s.rmw), e.st_buf[c] = sb[c] ^ marked(s.st_buf);
                e.st_half[c] = (sh[c] ^ marked(s.st_half)) & 0xffffu;
            }
        };
        // what a view of format f holds after a store of words w (the formats here keep every word: 32-bit channels, and
        // R8G8B8A8_UINT only gets values below 256), as the bytes a readback shows
        auto stored = [&](DXGI_FORMAT f, const uint32_t w[4], uint8_t bytes[16]) -> size_t {
            if (f == DXGI_FORMAT_R32_FLOAT || f == DXGI_FORMAT_R32_UINT) { memcpy(bytes, w, 4); return 4; }
            if (f == DXGI_FORMAT_R8G8B8A8_UINT) { for (int c = 0; c < 4; ++c) bytes[c] = uint8_t(w[c]); return 4; }
            if (f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_UINT) {   // the halves themselves
                for (int c = 0; c < 4; ++c) bytes[2 * c] = uint8_t(w[c]), bytes[2 * c + 1] = uint8_t(w[c] >> 8);
                return 8;
            }
            memcpy(bytes, w, 16);
            return 16;
        };

        // resources
        D3D12_HEAP_PROPERTIES gpu14{}, readback14{};
        gpu14.Type = D3D12_HEAP_TYPE_DEFAULT;
        readback14.Type = D3D12_HEAP_TYPE_READBACK;
        std::vector<ID3D12Resource*> made14;
        D3D12_DESCRIPTOR_HEAP_DESC rh14{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ID3D12DescriptorHeap* rtv14 = nullptr;
        HR(g.device->CreateDescriptorHeap(&rh14, IID_GRAPHICS_PPV_ARGS(&rtv14)));
        const UINT rtv_stride14 = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        const SIZE_T rtv0_14 = rtv14->GetCPUDescriptorHandleForHeapStart().ptr;
        struct Clear14 { ID3D12Resource* res; float colour[4]; bool uav; };
        std::vector<Clear14> clears14;
        auto texture14 = [&](D3D12_RESOURCE_DIMENSION dim, UINT width, UINT16 depth, DXGI_FORMAT f, const float* clear,
                             bool uav) -> ID3D12Resource* {
            D3D12_RESOURCE_DESC td{};
            td.Dimension = dim;
            td.Width = width;
            td.Height = 1;
            td.DepthOrArraySize = depth;
            td.MipLevels = 1;
            td.Format = f;
            td.SampleDesc.Count = 1;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | (uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
            ID3D12Resource* res = nullptr;
            EXPECT(SUCCEEDED(g.device->CreateCommittedResource(&gpu14, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                               nullptr, IID_GRAPHICS_PPV_ARGS(&res))));
            if (!res) return nullptr;
            made14.push_back(res);
            Clear14 c{res, {}, uav};
            if (clear) memcpy(c.colour, clear, sizeof c.colour);
            clears14.push_back(c);
            return res;
        };
        auto srv14 = [&](UINT k, ID3D12Resource* res, DXGI_FORMAT f, D3D12_SRV_DIMENSION dim) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = f;
            sv.ViewDimension = dim;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (dim == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) sv.Texture2DArray.MipLevels = 1, sv.Texture2DArray.ArraySize = 2;
            else if (dim == D3D12_SRV_DIMENSION_TEXTURE3D) sv.Texture3D.MipLevels = 1;
            else sv.Texture2D.MipLevels = 1;
            g.device->CreateShaderResourceView(res, &sv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0 + (SIZE_T)k * stride});
        };
        auto uav14 = [&](UINT k, ID3D12Resource* res, DXGI_FORMAT f, bool array) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = f;
            uv.ViewDimension = array ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY : D3D12_UAV_DIMENSION_TEXTURE2D;
            if (array) uv.Texture2DArray.ArraySize = 2;
            g.device->CreateUnorderedAccessView(res, nullptr, &uv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0 + (SIZE_T)k * stride});
        };
        auto buffer14 = [&](UINT k, DXGI_FORMAT f, const uint32_t* words, bool uav) -> UINT {
            const UINT s = slice();
            memset(out + (size_t)s * 256, 0, 256);
            if (words) memcpy(out + (size_t)s * 256, words, 16);
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 256;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (uav) {
                D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
                uv.Format = f;
                uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uv.Buffer.NumElements = 4;
                uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + (size_t)s * 256);
                g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0 + (SIZE_T)k * stride});
            } else {
                D3D12XBOX_SHADER_RESOURCE_VIEW_DESC xv{};
                xv.Format = f;
                xv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                xv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                xv.Buffer.NumElements = 4;
                xv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + (size_t)s * 256);
                g.device->CreatePlacedRawShaderResourceViewX(&bd, &xv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0 + (SIZE_T)k * stride});
            }
            return s;
        };
        // dispatch d: table at T0 + 9200 + 16 d (t0..t3, u0..u4 = entries 0..8), its heap-indexed view at entry 12
        const UINT base14 = T0 + 9200;
        struct Made14 { UINT raw_slice, buf_slice; ID3D12Resource *st_float, *st_int, *rmw, *st_half; };
        Made14 m14[4]{};
        ID3D12Resource* rewrite14 = nullptr;   // dispatch 3's mixed texture, after recording: an R32_UINT view
        for (int d = 0; d < 4; ++d) {
            const Set14& s = sets14[d];
            const UINT t = base14 + 16 * d;
            const float vol4[4] = {s.vol_clear, 0, 0, 0};
            srv14(t + 0, texture14(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2, 2, s.arr, s.arr_clear, false), s.arr, D3D12_SRV_DIMENSION_TEXTURE2DARRAY);
            srv14(t + 1, texture14(D3D12_RESOURCE_DIMENSION_TEXTURE3D, 1, 1, s.vol, vol4, false), s.vol, D3D12_SRV_DIMENSION_TEXTURE3D);
            buffer14(t + 2, s.buf, s.buf_words, false);
            srv14(t + 3, texture14(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2, 1, s.mixed, s.mixed_clear, false), s.mixed, D3D12_SRV_DIMENSION_TEXTURE2D);
            m14[d].raw_slice = slice();
            memset(out + (size_t)m14[d].raw_slice * 256, 0xEE, 256);
            view(t + 4, m14[d].raw_slice);
            const float zero[4] = {};
            m14[d].st_float = texture14(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, s.st_float, zero, true);
            uav14(t + 5, m14[d].st_float, s.st_float, false);
            m14[d].st_int = texture14(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 2, s.st_int, zero, true);
            uav14(t + 6, m14[d].st_int, s.st_int, true);
            m14[d].rmw = texture14(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, s.rmw, s.rmw_clear, true);
            uav14(t + 7, m14[d].rmw, s.rmw, false);
            m14[d].buf_slice = buffer14(t + 8, s.st_buf, nullptr, true);
            m14[d].st_half = texture14(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, s.st_half, zero, true);
            uav14(t + 9, m14[d].st_half, s.st_half, false);
            srv14(t + 12, texture14(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, DXGI_FORMAT_R32_UINT, indexed_clear, false),
                  DXGI_FORMAT_R32_UINT, D3D12_SRV_DIMENSION_TEXTURE2D);
        }
        const float rewrite_clear[4] = {1077936128.0f, 0, 0, 0};
        rewrite14 = texture14(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2, 1, DXGI_FORMAT_R32_UINT, rewrite_clear, false);
        auto barrier14 = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = r;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = from;
            b.Transition.StateAfter = to;
            g.list->ResourceBarrier(1, &b);
        };
        // list 1: every texture cleared, then into its shader state
        g.list->Reset(g.allocator, nullptr);
        for (size_t i = 0; i < clears14.size(); ++i) {
            const D3D12_CPU_DESCRIPTOR_HANDLE at{rtv0_14 + i * rtv_stride14};
            g.device->CreateRenderTargetView(clears14[i].res, nullptr, at);
            g.list->ClearRenderTargetView(at, clears14[i].colour, 0, nullptr);
            barrier14(clears14[i].res, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      clears14[i].uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        EXPECT(finish(g));
        const uint64_t c_dispatches0 = counter("channel_class_dispatches"), srv_float0 = counter("typed_srv_float_refused"),
                       srv_uint0 = counter("typed_srv_uint_refused"), uav_float0 = counter("typed_uav_float_refused"),
                       uav_uint0 = counter("typed_uav_uint_refused"), unproven0 = counter("typed_unproven"),
                       rewrites0 = counter("typed_rewrites"), outside0 = counter("typed_outside_served");
        auto dispatch14 = [&](int d) {
            g.list->SetComputeRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{gpu0 + (UINT64)(base14 + 16 * d) * stride});
            const uint32_t constants[3] = {sets14[d].salt, base14 + 16 * d + 12, 0};
            g.list->SetComputeRoot32BitConstants(1, 3, constants, 0);
            g.list->Dispatch(1, 1, 1);
        };
        auto begin14 = [&]() {
            g.list->Reset(g.allocator, nullptr);
            g.list->SetDescriptorHeaps(1, &heap);
            g.list->SetComputeRootSignature(rs14);
            g.list->SetPipelineState(k14);
        };
        // list 2: dispatches 0..2 (each on its own views)
        begin14();
        for (int d = 0; d < 3; ++d) dispatch14(d);
        EXPECT(finish(g));
        // list 3: dispatch 3 recorded with set 0's classes; then its mixed texture becomes an R32_UINT view before the list
        // executes: the class bits are stale, so the submission check leaves the list out by name (nothing written)
        begin14();
        dispatch14(3);
        srv14(base14 + 48 + 3, rewrite14, DXGI_FORMAT_R32_UINT, D3D12_SRV_DIMENSION_TEXTURE2D);
        EXPECT(finish(g));
        // list 4: read the store textures back (st_float, st_int slice 1, rmw, st_half: 512 bytes apart, the placement
        // alignment)
        D3D12_RESOURCE_DESC rb{};
        rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rb.Width = 4 * 2048;
        rb.Height = rb.DepthOrArraySize = rb.MipLevels = 1;
        rb.SampleDesc.Count = 1;
        rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* readback = nullptr;
        HR(g.device->CreateCommittedResource(&readback14, D3D12_HEAP_FLAG_NONE, &rb, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_GRAPHICS_PPV_ARGS(&readback)));
        g.list->Reset(g.allocator, nullptr);
        for (int d = 0; d < 4; ++d) {
            ID3D12Resource* src[4] = {m14[d].st_float, m14[d].st_int, m14[d].rmw, m14[d].st_half};
            const DXGI_FORMAT fmt[4] = {sets14[d].st_float, sets14[d].st_int, sets14[d].rmw, sets14[d].st_half};
            for (int k = 0; k < 4; ++k) {
                barrier14(src[k], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION to{}, from{};
                to.pResource = readback;
                to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                to.PlacedFootprint.Offset = 2048u * d + 512u * k;
                to.PlacedFootprint.Footprint = {fmt[k], 1, 1, 1, 256};
                from.pResource = src[k];
                from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                from.SubresourceIndex = k == 1 ? 1 : 0;   // st_int: slice 1
                g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                barrier14(src[k], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
        }
        EXPECT(finish(g));
        static uint8_t back[4 * 2048];
        memset(back, 0, sizeof back);
        void* mapped = nullptr;
        const D3D12_RANGE all{0, sizeof back};
        if (SUCCEEDED(readback->Map(0, &all, &mapped))) {
            memcpy(back, mapped, sizeof back);
            readback->Unmap(0, nullptr);
        }
        int wrong14 = 0;
        for (int d = 0; d < 3; ++d) {
            const Set14& s = sets14[d];
            Expect14 e{};
            expected14(s, e);
            const uint32_t* raw = (const uint32_t*)(out + (size_t)m14[d].raw_slice * 256);
            const bool raw_ok = !memcmp(raw, e.raw, sizeof e.raw);
            auto check = [&](const char* what, DXGI_FORMAT f, const uint32_t* words, const uint8_t* got, bool element1) {
                uint8_t want[16];
                const size_t n = stored(f, words, want);
                if (element1) got += n;
                const bool same = !memcmp(got, want, n);
                if (!same)
                    for (size_t i = 0; i < n; i += 4)
                        printf("14.   %s word %zu: %08x (model %08x)\n", what, i / 4, *(const uint32_t*)(got + i), *(const uint32_t*)(want + i));
                return same;
            };
            const bool float_ok = check("store float evidence", s.st_float, e.st_float, back + 2048 * d, false);
            const bool int_ok = check("store integer evidence", s.st_int, e.st_int, back + 2048 * d + 512, false);
            const bool rmw_ok = check("read-write", s.rmw, e.rmw, back + 2048 * d + 1024, false);
            const bool half_ok = check("d16 store", s.st_half, e.st_half, back + 2048 * d + 1536, false);
            const bool buf_ok = check("buffer store", s.st_buf, e.st_buf, out + (size_t)m14[d].buf_slice * 256, true);
            const bool all_ok = raw_ok && float_ok && int_ok && rmw_ok && buf_ok && half_ok;
            wrong14 += !all_ok;
            printf("14. dispatch %d: %s (loads %s, store float evidence %s, store integer evidence %s, read-write %s, buffer "
                   "store %s, d16 store %s)\n", d, all_ok ? "exact" : "WRONG", raw_ok ? "exact" : "WRONG",
                   float_ok ? "exact" : "WRONG", int_ok ? "exact" : "WRONG", rmw_ok ? "exact" : "WRONG",
                   buf_ok ? "exact" : "WRONG", half_ok ? "exact" : "WRONG");
            if (!raw_ok)
                for (int i = 0; i < 16; ++i)
                    if (raw[i] != e.raw[i]) printf("14.   raw word %d: %08x (model %08x)\n", i, raw[i], e.raw[i]);
        }
        const uint32_t* raw3 = (const uint32_t*)(out + (size_t)m14[3].raw_slice * 256);
        bool untouched3 = true;
        for (int i = 0; i < 64; ++i) untouched3 &= raw3[i] == 0xEEEEEEEEu;
        const uint64_t c_dispatches = counter("channel_class_dispatches") - c_dispatches0,
                       srv_refused = counter("typed_srv_float_refused") - srv_float0 + counter("typed_srv_uint_refused") - srv_uint0,
                       uav_refused = counter("typed_uav_float_refused") - uav_float0 + counter("typed_uav_uint_refused") - uav_uint0,
                       unproven = counter("typed_unproven") - unproven0, rewrites = counter("typed_rewrites") - rewrites0,
                       outside = counter("typed_outside_served") - outside0;
        if (mark14) printf("14. XS_TEST_MUTATE=%s: the model marks the %s views\n", mutate14, mark14 == 1 ? "float" : "uint");
        printf("14. compute twins, translated program %s: %d of 3 dispatches wrong; dispatch rewritten to the other class after "
               "recording %s; twin dispatches %llu, refused SRV %llu, UAV %llu, unproven %llu, rewrites refused %llu, heap-indexed "
               "typed views served %llu\n", real14 ? "real" : "NOT REAL", wrong14, untouched3 ? "left out by name" : "WRONG (ran)",
               c_dispatches, srv_refused, uav_refused, unproven, rewrites, outside);
        EXPECT(wrong14 == 0);
        EXPECT(untouched3);
        EXPECT(c_dispatches == 4);     // dispatches 0..2 and 3 (recorded)
        EXPECT(srv_refused == 0 && uav_refused == 0);
        EXPECT(unproven == 0);
        EXPECT(rewrites == 1);
        EXPECT(outside == 4);          // the heap-indexed view of every dispatch: served unchecked (XL_TYPED_INDEXED unset)
        for (auto* r : made14) r->Release();
        readback->Release();
        rtv14->Release();
        k14->Release();
        rs14->Release();
    }

    // 8. 20,000 dispatches alternating the windows, against the same with prefix tables (the cost of the windows).
    g_case = "8";
    for (int prefix = 0; prefix < 2 && !alone; ++prefix) {
        const UINT n = 20000;
        std::vector<UINT> ea(n), eb(n), sa(n), sb(n);
        const UINT thirds[3][2] = {{T1, T2}, {T0, T2}, {T0, T1}};
        for (UINT i = 0; i < n; ++i) {
            if (prefix) ea[i] = 20000 + 2 * i, eb[i] = 20001 + 2 * i;
            else ea[i] = thirds[i % 3][0] + 16 + i, eb[i] = thirds[i % 3][1] + 16 + i;
            view(ea[i], sa[i] = slice());
            view(eb[i], sb[i] = slice());
        }
        const Snap a = snap();
        record(g, rs3, k3);
        const uint32_t v8 = 0x50000000u + prefix * 0x1000000u;
        const double t0 = now_us();
        for (UINT i = 0; i < n; ++i) {
            bind(g, 0, ea[i]);
            bind(g, 1, eb[i]);
            consts(g, 3, {v8 + 2 * i, 3});
            g.list->Dispatch(1, 1, 1);
        }
        const double recording = now_us() - t0;
        double gpu = 0;
        EXPECT(finish(g, &gpu));
        const Snap b = snap();
        UINT wrong = 0;
        for (UINT i = 0; i < n; ++i) wrong += !slice_is(sa[i], v8 + 2 * i) + !slice_is(sb[i], v8 + 2 * i + 1);
        printf("8. %u dispatches, two tables each, %s: %u slices wrong; recording %.1f ns per dispatch (2 binds, constants, "
               "dispatch), submit to done %.2f ms; window changes %llu, ring copies %llu\n", n,
               prefix ? "prefix tables (no change of window)" : "alternating windows 0 / 1 / 2", wrong, recording * 1000.0 / n,
               gpu / 1000.0, b.switches - a.switches, b.ring_binds - a.ring_binds);
        EXPECT(wrong == 0);
    }
    if (bench) {
        // The cost of one table bind through the layer (no dispatch): prefix tables, and tables of T0 (window 2 shows
        // them; with one heap they lie in its host part too).
        for (int where = 0; where < 2; ++where) {
            const UINT base = where ? T0 + 100 : 1000, n = 200000;
            record(g, rs3, k3);
            const double t0 = now_us();
            for (UINT i = 0; i < n; ++i) bind(g, i % 3, base + (i & 4095));
            const double t = now_us() - t0;
            consts(g, 3, {0, 0});
            g.list->Dispatch(1, 1, 1);
            EXPECT(finish(g));
            printf("bench: %u table binds of %s: %.1f ns per bind\n", n, where ? "T0 (shown by the bound window)" : "the prefix",
                   t * 1000.0 / n);
        }
    }

    const bool sentinel = slice_is(0, 0xEEEEEEEEu);
    printf("entry 0's slice %s\n", sentinel ? "untouched" : "WRITTEN (a table was bound at entry 0)");
    EXPECT(sentinel);
    typedef void (*LogFn)();
    if (LogFn log = (LogFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsLogCounters")) log();
    for (ID3D12PipelineState* k : {k3, k2, kh, kw}) k->Release();
    for (ID3D12RootSignature* r : {rs3, rs2, rsh, rsw}) r->Release();
    heap->Release();
    for (Gpu* x : {&third, &other, &g}) {
        x->list->Release();
        x->allocator->Release();
        x->fence->Release();
        CloseHandle(x->event);
        x->queue->Release();
    }
    g.device->Release();
    printf("windows: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 3 : 0;
}
