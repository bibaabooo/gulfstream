// xstest --ring: a shader-visible heap as large as the game's (1,245,184 entries; the host allows 1,000,000), bound
// the way the game's descriptor ring binds it while the world loads (src\d3d12_xs\README.md, "The bind ring").
// Every table holds raw UAVs over its own 256-byte slice of title memory; a dispatch stores a value unique to the table
// through it, so a table served by the wrong host entries writes the wrong slice (or none). The ring is made small for
// this test (XL_DESCRIPTOR_RING=16384 unless the caller sets it) so that it wraps. Checks:
//   1. 40 frames of 300 tables (frame 0 below the host part's end, the others beyond it, title entries reused every
//      10 frames as the game's ring does): every slice holds its table's value; the ring went round more than once.
//   2. one list binds a table, the title writes the same entry over and binds it again: each dispatch sees what the
//      entry held at its bind.
//   3. a table that starts in the host part and reads beyond it (two entries across host_count): both entries right.
//   4. no table was ever bound at entry 0 instead (entry 0 holds a UAV over a sentinel slice nothing should touch).
//   5. a table whose handle is in no heap binds null entries: the dispatch after it writes nothing (before, the table
//      was left unset and the previous table took the write).
//   6. one list binds more than the ring holds: the tables that found it full write nothing, and none writes another
//      table's slice (entries still read by this frame are never taken).
//   7. a list that bound through the ring is reset with another allocator while its previous allocator is reset on
//      another thread (the title, world16 of xl-scratch\codex\hang4): XL_TEST_RESET_RACE=1 (set here) makes the module
//      reset the previous allocator's records inside the list's Reset, where the other thread's call can land. The
//      new recording runs, its execution is not left out, and the list's next Reset succeeds. Control:
//      XL_LIST_RESET_RING_LATE=1 (the order before 2026-12-01) must FAIL it (build.cmd).
//   8. a constant buffer view of 0 bytes over a host buffer, made by a call and bound as the title's own copy: two null
//      views, the device lives. Control: XL_CBV_EMPTY_VIEW=1 (the view of no elements is made on the host: the device
//      is removed, 0x887a0001) must FAIL (build.cmd). Ported from heapmap 3c607a9's xstest --windows case 5c.
// Control: XL_DESCRIPTOR_RING=0 (no ring: tables beyond the host part bind null entries) must FAIL check 1 (build.cmd
// runs both). The module before this branch (63 cached windows, else entry 0) fails 1, 4 and 5.
// xstest --raw-outputs (raw_output_tests below): a translated program with four raw outputs (one in table 0, three in
// table 1) whose table 1 the title fills with a structured view of 32-byte elements, one of 16-byte elements and an
// R32_UINT view (the title's compute program d639cccd115c67e0, xl-scratch\codex\hang5), with the host's GPU-based
// validation on (XL_D3D_DEBUG=2): every word each thread reads and writes is right, every guard word around the four
// views and the structured views' counters keep their values, and the host reports no error (a raw UAV declaration
// served by a typed or structured view is a descriptor mismatch for it). Modes: placed views without counters through
// bind-ring tables (the game's case: the structured views are written raw at once, the R32_UINT one is aliased),
// structured views with counters (kept structured: three aliases in one table copy), and the first mode through direct
// tables of the host part. Then two dispatches through one aliased copy and a program of the same signature that
// stores into table 1 typed: the table is bound back as the title bound it. Control: XL_RAW_ALIAS_MULTI=0 (the order
// before 2026-12-02: no alias for a program with several raw outputs) must FAIL (build.cmd).
// Cases 5 and 6 (integ5: raw aliases and the heap windows, xs_windows.cpp): an aliased table across a change of window
// gets a new copy in the new window's ring; a volatile table bound directly in a window other than the identity one
// refuses the dispatch. Controls: XL_WINDOWS_TEST_KEEP_ALIASES=1 and XL_WINDOWS_TEST_ALIAS_WINDOW0=1 must FAIL case 5.
#include <d3d12_xs.h>
#include <xmem.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "xs_test.h"
#include "xstest_ring_cs.h"
#include "xstest_ring_console.h"
#include "xstest_ring_wide.h"
#include "xstest_atomic_console.h"
#include "xstest_volume_console.h"
#include "xstest_typed_atomic_cs.h"
#include "xstest_outputs_console.h"
#include "xstest_outputs_typed.h"
#include "xstest_outputs6_console.h"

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
const UINT kTitleEntries = 1245184;   // the game's shader-visible heap
const UINT kTables = 300;             // tables per ring frame (the game: ~1,300 table binds a frame while loading)
const UINT kFrames = 40;
const UINT kOverflow = 9000;          // check 6: tables of 2 entries in one list (18,000 entries > the ring's 16,384)

uint64_t counter(const char* name) {
    static decltype(&XsTestCounter) fn =
        (decltype(fn))GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsTestCounter");
    return fn ? fn(name) : ~0ull;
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
bool finish(Gpu& g, bool close = true) {
    if (close) g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    const bool done = g.fence->GetCompletedValue() >= g.value;
    g.allocator->Reset();
    return done;
}

}  // namespace

int ring_tests() {
    // The ring of one host heap (the layout before the heap windows: README "Heap windows"; xstest --windows tests those).
    if (!GetEnvironmentVariableA("XL_DESCRIPTOR_WINDOWS", nullptr, 0)) SetEnvironmentVariableA("XL_DESCRIPTOR_WINDOWS", "1");
    char ring_env[16] = {};
    if (!GetEnvironmentVariableA("XL_DESCRIPTOR_RING", ring_env, sizeof ring_env)) {
        SetEnvironmentVariableA("XL_DESCRIPTOR_RING", "16384");
        strcpy_s(ring_env, "16384");
    }
    const UINT ring = (UINT)atoi(ring_env);
    SetEnvironmentVariableA("XL_TEST_RESET_RACE", "1");   // check 7 (only a Reset with another allocator does anything)
    printf("xstest --ring (ring of %u entries)%s\n", ring, ring ? "" : " (control: no ring, expected to FAIL)");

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
    HR(g.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&g.queue)));
    HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&g.allocator)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HR(g.device->CreateCommandListX(&ld, g.allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&g.list)));
    g.list->Close();
    HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&g.fence)));
    g.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // Root signature: a table of two UAVs, two root constants; the kernel of xstest_ring.hlsl.
    D3D12_DESCRIPTOR_RANGE1 range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
    D3D12_ROOT_PARAMETER1 p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {1, &range};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 2};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1.NumParameters = 2;
    rd.Desc_1_1.pParameters = p;
    ID3DBlob *blob = nullptr, *errors = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rd, &blob, &errors));
    ID3D12RootSignature* rs = nullptr;
    HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = rs;
    cd.CS = {xstest_ring_cs, sizeof xstest_ring_cs};
    ID3D12PipelineState* kernel = nullptr;
    HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&kernel)));
    cd.CS = {xstest_ring_console, sizeof xstest_ring_console};
    ID3D12PipelineState* translated = nullptr;
    HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&translated)));
    // Check 9: the same translated kernel (it reads entries 0 and 1) under a signature whose table declares 8 entries.
    range.NumDescriptors = 8;
    ID3DBlob* blob8 = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rd, &blob8, nullptr));
    range.NumDescriptors = 2;
    ID3D12RootSignature* rs8 = nullptr;
    HR(g.device->CreateRootSignature(0, blob8->GetBufferPointer(), blob8->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs8)));
    cd.pRootSignature = rs8;
    ID3D12PipelineState* translated8 = nullptr;
    HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&translated8)));
    cd.pRootSignature = rs;

    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTitleEntries, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* heap = nullptr;
    HR(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&heap)));
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto entry = [&](UINT k) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)k * stride}; };
    auto gpu_entry = [&](UINT k) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)k * stride}; };
    // The host heap: 1,000,000 entries = the host part, the ring, 1,024 null entries and 4,099 raw-window entries (xs_resource.cpp).
    const UINT host_count = 1000000 - 1024 - 4099 - (ring & ~4095u);
    printf("heap of %u entries: host part 0..%u, beyond it copied at each bind\n", kTitleEntries, host_count - 1);

    // Title memory: 256-byte slices, one per table (SHARED_CACHED: the CPU reads it back).
    unsigned char* out = (unsigned char*)XMemVirtualAlloc(nullptr, 32 * M, 0x20003000, 0x183, 0x22004);
    EXPECT(out != nullptr);
    if (!out) {
        return 2;
    }
    Sleep(300);   // the pool's heap is opened on the module's worker
    memset(out, 0xEE, 32 * M);
    auto view = [&](UINT k, UINT slice, bool typed = false, UINT first = 0) {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 256;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = typed ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_TYPELESS;
        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.FirstElement = first;
        uv.Buffer.NumElements = 64 - first;
        uv.Buffer.Flags = typed ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW;
        uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + (size_t)slice * 256);
        g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, entry(k));
    };
    auto slice_is = [&](UINT slice, uint32_t value) {
        const uint32_t* w = (const uint32_t*)(out + (size_t)slice * 256);
        for (int i = 0; i < 64; i++) {
            if (w[i] != value) {
                return false;
            }
        }
        return true;
    };
    auto value_of = [](UINT slice) { return 0x10000000u + slice; };
    auto record = [&]() {
        g.list->Reset(g.allocator, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {heap};
        g.list->SetDescriptorHeaps(1, heaps);
        g.list->SetComputeRootSignature(rs);
        g.list->SetPipelineState(kernel);
    };
    auto dispatch = [&](UINT k, uint32_t value, uint32_t second) {
        g.list->SetComputeRootDescriptorTable(0, gpu_entry(k));
        const uint32_t c[2] = {value, second};
        g.list->SetComputeRoot32BitConstants(1, 2, c, 0);
        g.list->Dispatch(1, 1, 1);
    };
    auto present = [&](int n) {
        for (int i = 0; i < n; i++) {
            g.queue->PresentX(0, nullptr, nullptr);   // a frame point (retirement), nothing shown
        }
    };
    const UINT kSentinel = 0;   // slice 0: entry 0's UAV (check 4)
    view(0, kSentinel);
    view(1, kSentinel);

    // 1. 40 frames: frame 0 in the host part, the rest beyond it, the title's entries reused every 10 frames.
    const uint64_t binds0 = counter("ring_binds"), laps0 = counter("ring_laps"), full0 = counter("ring_full");
    auto ring_entry = [&](UINT frame, UINT j) { return (frame ? 1000000 + (frame % 10) * 1024 : 600000) + 2 * j; };
    auto ring_slice = [&](UINT frame, UINT j) { return 16 + frame * kTables + j; };
    for (UINT frame = 0; frame < kFrames; frame++) {
        for (UINT j = 0; j < kTables; j++) {
            view(ring_entry(frame, j), ring_slice(frame, j));
            view(ring_entry(frame, j) + 1, ring_slice(frame, j));
        }
        record();
        for (UINT j = 0; j < kTables; j++) {
            dispatch(ring_entry(frame, j), value_of(ring_slice(frame, j)), 0);
        }
        EXPECT(finish(g));
        // Deliberately no presents: queue completion and reset enable reuse.
    }
    UINT wrong_host = 0, wrong_beyond = 0;
    for (UINT frame = 0; frame < kFrames; frame++) {
        for (UINT j = 0; j < kTables; j++) {
            (frame ? wrong_beyond : wrong_host) += !slice_is(ring_slice(frame, j), value_of(ring_slice(frame, j)));
        }
    }
    const uint64_t laps = counter("ring_laps") - laps0;
    printf("1. %u frames of %u tables: slices wrong in the host part %u (of %u), beyond it %u (of %u); tables copied into "
           "the ring %llu, laps %llu, found it full %llu\n",
           kFrames, kTables, wrong_host, kTables, wrong_beyond, (kFrames - 1) * kTables, counter("ring_binds") - binds0, laps,
           counter("ring_full") - full0);
    EXPECT(wrong_host == 0);
    EXPECT(wrong_beyond == 0);
    EXPECT(laps >= 1);   // 23,400 copied entries exceed the 16,384-slot heap
    EXPECT(counter("ring_full") == full0);

    // 2. One entry written, bound, written over, bound again in one list.
    present(4);
    const UINT e2 = 1100000, slice_a = 13000, slice_b = 13001;
    view(e2, slice_a);
    view(e2 + 1, slice_a);
    record();
    const uint64_t hits_before = counter("ring_hits"), copies_before = counter("ring_binds");
    dispatch(e2, value_of(slice_a), 0);
    dispatch(e2, value_of(slice_a), 0);
    EXPECT(counter("ring_hits") == hits_before + 1);
    EXPECT(counter("ring_binds") == copies_before + 1);
    view(e2, slice_b);
    view(e2 + 1, slice_b);
    dispatch(e2, value_of(slice_b), 0);
    EXPECT(counter("ring_binds") == copies_before + 2);
    EXPECT(finish(g));
    present(1);
    const bool a_right = slice_is(slice_a, value_of(slice_a)), b_right = slice_is(slice_b, value_of(slice_b));
    printf("2. entry %u bound, written over and bound again in one list: first dispatch %s, second %s\n", e2,
           a_right ? "right" : "WRONG", b_right ? "right" : "WRONG");
    EXPECT(a_right);
    EXPECT(b_right);

    // 3. A table across the host part's end: entries host_count - 1 and host_count.
    const UINT slice_c = 13002, slice_d = 13003;
    view(host_count - 1, slice_c);
    view(host_count, slice_d);
    record();
    dispatch(host_count - 1, 0xC0C0, 1);
    EXPECT(finish(g));
    present(1);
    const bool c_right = slice_is(slice_c, 0xC0C0), d_right = slice_is(slice_d, 0xC0C0 + 0x8000);
    printf("3. table across the host part's end (%u, %u): first %s, second %s\n", host_count - 1, host_count,
           c_right ? "right" : "WRONG", d_right ? "right" : "WRONG");
    EXPECT(c_right);
    EXPECT(d_right);

    // 5. A handle in no heap: null entries, the dispatch writes nothing (and not into the table bound before it).
    const UINT slice_e = 13004, e_entry = 5000;
    view(e_entry, slice_e);
    view(e_entry + 1, slice_e);
    // A translated kernel carries the table requirement. Changing just the
    // handle must suppress the dispatch, including kernels with other outputs.
    std::swap(kernel, translated);
    const uint64_t missing5 = counter("compute_table_refusals");
    const uint64_t dispatch5 = counter("dispatches_recorded");
    record();
    dispatch(e_entry, value_of(slice_e), 0);
    g.list->SetComputeRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{0x10000});   // no heap of ours
    const uint32_t c5[2] = {0xF0F0, 0};
    g.list->SetComputeRoot32BitConstants(1, 2, c5, 0);
    g.list->Dispatch(1, 1, 1);
    EXPECT(finish(g));
    present(1);
    const bool e_right = slice_is(slice_e, value_of(slice_e));
    printf("5. a table in no heap after a table at %u: that table's slice %s\n", e_entry,
           e_right ? "kept its value (the null entries took the write)" : "WRONG (the previous table took the write)");
    EXPECT(e_right);
    EXPECT(counter("compute_table_refusals") == missing5 + 1);
    EXPECT(counter("dispatches_recorded") == dispatch5 + 1);   // direct table only

    // 6. More than the ring holds in one list.
    present(4);
    const uint64_t full6 = counter("ring_full");
    const UINT first6 = 14000;
    for (UINT j = 0; j < kOverflow; j++) {
        view(1000000 + 2 * j, first6 + j);
        view(1000000 + 2 * j + 1, first6 + j);
    }
    record();
    for (UINT j = 0; j < kOverflow; j++) {
        dispatch(1000000 + 2 * j, value_of(first6 + j), 0);
    }
    EXPECT(finish(g));
    present(1);
    UINT right6 = 0, untouched6 = 0, wrong6 = 0;
    for (UINT j = 0; j < kOverflow; j++) {
        if (slice_is(first6 + j, value_of(first6 + j))) {
            right6++;
        } else if (slice_is(first6 + j, 0xEEEEEEEEu)) {
            untouched6++;
        } else {
            wrong6++;
        }
    }
    const uint64_t full_n = counter("ring_full") - full6;
    printf("6. %u tables of 2 entries in one list (ring %u): right %u, found the ring full and wrote nothing %u (full "
           "counted %llu), wrote a wrong value %u\n",
           kOverflow, ring, right6, untouched6, full_n, wrong6);
    EXPECT(wrong6 == 0);
    EXPECT(right6 >= (ring & ~4095u) / 2 - 2048 && right6 < kOverflow);
    EXPECT(full_n == untouched6);
    EXPECT(counter("compute_table_refusals") == missing5 + 1 + full_n);
    EXPECT(counter("dispatches_recorded") == dispatch5 + 1 + right6);

    // One group, a nonzero view offset, and both the returned and stored words. Mode 2: a typed R32_UINT view 4 bytes
    // into its slice; its raw alias was refused before translator 118 (raw views start on 16 bytes), its dword alias
    // runs (xs_dword_view.h), so every mode now runs and adds.
    cd.CS = {xstest_atomic_console, sizeof xstest_atomic_console};
    ID3D12PipelineState* atomic_kernel = nullptr;
    const auto prior_ready = counter("real_pipelines");
    HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&atomic_kernel)));
    const auto deadline = GetTickCount64() + 10000;
    while (counter("real_pipelines") == prior_ready && GetTickCount64() < deadline) Sleep(1);
    EXPECT(counter("real_pipelines") == prior_ready + 1);
    cd.CS = {xstest_typed_atomic_cs, sizeof xstest_typed_atomic_cs};
    ID3D12PipelineState* typed_reference = nullptr;
    HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&typed_reference)));
    const auto typed_deadline = GetTickCount64() + 10000;
    while (counter("real_pipelines") != prior_ready + 2 && GetTickCount64() < typed_deadline) Sleep(1);
    EXPECT(counter("real_pipelines") == prior_ready + 2);
    for (int mode = 0; mode < 4; ++mode) {
        const UINT first = mode == 2 ? 1 : 4;
        const UINT slice = 24000 + mode;
        auto words = reinterpret_cast<uint32_t*>(out + size_t(slice) * 256);
        for (unsigned i = 0; i < 64; ++i) words[i] = 100 + i;
        view(e2 + 4, slice, mode != 0, first);
        g.device->CopyDescriptorsSimple(1, entry(e2), entry(e2 + 4), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        record();
        g.list->SetComputeRootDescriptorTable(0, gpu_entry(e2));
        g.list->SetPipelineState(mode == 3 ? typed_reference : atomic_kernel);
        const uint32_t constants[2] = {3, 19};
        g.list->SetComputeRoot32BitConstants(1, 2, constants, 0);
        const uint64_t before = counter("dispatches_recorded");
        g.list->Dispatch(1, 1, 1);
        if (mode == 1) {
            // No table rebind. Switching back to a typed program must restore
            // the original host table and keep the raw alias private.
            g.list->SetPipelineState(typed_reference);
            const uint32_t typed_constants[2] = {10, 23};
            g.list->SetComputeRoot32BitConstants(1, 2, typed_constants, 0);
            g.list->Dispatch(1, 1, 1);
        }
        EXPECT(finish(g));
        EXPECT(counter("dispatches_recorded") == before + 1 + (mode == 1));
        bool right = true;
        for (unsigned i = 0; i < 64; ++i) {
            uint32_t expect = 100 + i;
            if (i == first + 3) expect += 19;
            if (i == first + 4) --expect;
            if (mode == 1 && i == first + 10) expect += 23;
            if (mode == 1 && i == first + 11) --expect;
            right &= words[i] == expect;
        }
        EXPECT(right);
        printf("atomic mode %d: added word %u, previous %u, all 64 words %s\n",
               mode, words[first+3], words[first+4], right ? "right" : "WRONG");
    }
    atomic_kernel->Release();
    typed_reference->Release();

    // The same integer store and witness go through a direct table and a ring
    // copy. Changing only the output channel must leave the witness untouched.
    if (ring) {
        cd.CS = {xstest_volume_console, sizeof xstest_volume_console};
        ID3D12PipelineState* volume_kernel = nullptr;
        const auto ready = counter("real_pipelines");
        HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&volume_kernel)));
        const auto end = GetTickCount64() + 10000;
        while (counter("real_pipelines") == ready && GetTickCount64() < end) Sleep(1);
        EXPECT(counter("real_pipelines") == ready + 1);
        // The indirect lighting pass uses one dispatch record and normalized/float volume views.
        // Use a single group and an immutable CPU-authored argument record.
        D3D12_INDIRECT_ARGUMENT_DESC dispatch_arg{};
        dispatch_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC signature_desc{};
        signature_desc.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
        signature_desc.NumArgumentDescs = 1;
        signature_desc.pArgumentDescs = &dispatch_arg;
        ID3D12CommandSignature* signature = nullptr;
        HR(g.device->CreateCommandSignature(&signature_desc, nullptr, IID_GRAPHICS_PPV_ARGS(&signature)));
        D3D12_RESOURCE_DESC ad{};
        ad.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        ad.Width = 256;
        ad.Height = ad.DepthOrArraySize = ad.MipLevels = ad.SampleDesc.Count = 1;
        ad.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const D3D12_DISPATCH_ARGUMENTS one_group{1, 1, 1};
        memcpy(out + 27 * M, &one_group, sizeof one_group);
        ID3D12Resource* argument_buffer = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(out + 27 * M), &ad,
                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, nullptr, IID_GRAPHICS_PPV_ARGS(&argument_buffer)));
        for (UINT mode = 0; mode < 8; ++mode) {
            const bool mismatch = (mode & 1) != 0;
            const UINT table = (mode & 2) ? e2 : 80;
            const UINT slice = 24008 + mode;
            D3D12_RESOURCE_DESC vd{};
            vd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
            vd.Width = vd.Height = vd.DepthOrArraySize = vd.MipLevels = vd.SampleDesc.Count = 1;
            vd.Format = !mismatch ? DXGI_FORMAT_R32_UINT : mode < 4 ? DXGI_FORMAT_R32_FLOAT :
                        (mode & 2) ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
            vd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ID3D12Resource* volume = nullptr;
            HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(out + 28 * M), &vd,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_GRAPHICS_PPV_ARGS(&volume)));
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = vd.Format;
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            uv.Texture3D.WSize = 1;
            g.device->CreateUnorderedAccessView(volume, nullptr, &uv, entry(table));
            view(table + 1, slice);
            record();
            g.list->SetPipelineState(volume_kernel);
            g.list->SetComputeRootDescriptorTable(0, gpu_entry(table));
            uint32_t args[] = {0xf1234567u, 0};
            g.list->SetComputeRoot32BitConstants(1, 2, args, 0);
            const uint64_t before = counter("dispatches_recorded");
            if (mode & 4) g.list->ExecuteIndirect(signature, 1, argument_buffer, 0, nullptr, 0);
            else g.list->Dispatch(1, 1, 1);
            EXPECT(finish(g));
            EXPECT(counter("dispatches_recorded") == before + !mismatch);
            auto words = reinterpret_cast<const uint32_t*>(out + size_t(slice) * 256);
            EXPECT(words[0] == (mismatch ? 0xeeeeeeeeu : args[0]));
            for (unsigned i = 1; i < 64; ++i) EXPECT(words[i] == 0xeeeeeeeeu);
            printf("volume channel mode %u: witness %08x\n", mode, words[0]);
            volume->Release();
        }
        argument_buffer->Release();
        signature->Release();
        volume_kernel->Release();
    }

    // A completed submission on another queue cannot release a closed,
    // replayable recording. Releasing its allocator makes all its pages eligible.
    if (ring == 16384) {
        Gpu other{};
        other.device = g.device;
        HR(g.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&other.queue)));
        HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&other.allocator)));
        HR(g.device->CreateCommandListX(&ld, other.allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&other.list)));
        HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&other.fence)));
        other.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        other.list->Close();
        record();
        for (UINT j = 0; j < ring / 2; ++j)
            g.list->SetComputeRootDescriptorTable(0, gpu_entry(1000000 + 2*j));
        const uint64_t filled = counter("ring_binds");
        g.list->SetComputeRootDescriptorTable(0, gpu_entry(1000000));
        EXPECT(counter("ring_binds") == filled); // first of 8,192 keys, the ring is full
        const uint32_t value[2] = {123, 0};
        g.list->SetComputeRoot32BitConstants(1, 2, value, 0);
        g.list->Dispatch(1, 1, 1);
        HR(g.list->Close());
        ID3D12CommandList* held[] = {g.list};
        g.queue->ExecuteCommandLists(1, held);
        HR(g.queue->Signal(g.fence, ++g.value));
        HR(g.fence->SetEventOnCompletion(g.value, g.event));
        EXPECT(WaitForSingleObject(g.event, 10000) == WAIT_OBJECT_0);
        for (int pass = 0; pass < 2; ++pass) {
            auto before_full = counter("ring_full"), before_copy = counter("ring_binds");
            HR(other.list->Reset(other.allocator, nullptr));
            other.list->SetDescriptorHeaps(1, &heap);
            other.list->SetComputeRootSignature(rs);
            other.list->SetComputeRootDescriptorTable(0, gpu_entry(e2));
            EXPECT(finish(other));
            EXPECT(counter("ring_full") == before_full + (pass == 0));
            EXPECT(counter("ring_binds") == before_copy + (pass == 1));
            if (!pass) HR(g.allocator->Reset());
        }
        other.list->Release(); other.allocator->Release(); other.queue->Release();
        other.fence->Release(); CloseHandle(other.event);
    }

    // 7. A list moved to another allocator while its previous allocator is reset on another thread.
    if (ring) {
        ID3D12CommandAllocator* second = nullptr;
        HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&second)));
        const UINT e7a = 1100000, e7b = 1100004, s7a = 30000, s7b = 30001;
        view(e7a, s7a);
        view(e7a + 1, s7a);
        view(e7b, s7b);
        view(e7b + 1, s7b);
        ID3D12CommandList* one[1] = {g.list};
        auto run = [&]() {
            g.queue->ExecuteCommandLists(1, one);
            g.queue->Signal(g.fence, ++g.value);
            if (g.fence->GetCompletedValue() < g.value) {
                g.fence->SetEventOnCompletion(g.value, g.event);
                WaitForSingleObject(g.event, 10000);
            }
            return g.fence->GetCompletedValue() >= g.value;
        };
        record();   // on the first allocator; its table is beyond the host part: bound through the ring
        dispatch(e7a, value_of(s7a), 0);
        HR(g.list->Close());
        EXPECT(run());
        const uint64_t dropped7 = counter("lists_dropped_reset_under");
        const HRESULT reset7 = g.list->Reset(second, nullptr);   // the first allocator's records are reset inside
        ID3D12DescriptorHeap* heaps7[1] = {heap};
        g.list->SetDescriptorHeaps(1, heaps7);
        g.list->SetComputeRootSignature(rs);
        g.list->SetPipelineState(kernel);
        dispatch(e7b, value_of(s7b), 0);
        const HRESULT close7 = g.list->Close();
        EXPECT(run());
        const bool first7 = slice_is(s7a, value_of(s7a)), second7 = slice_is(s7b, value_of(s7b));
        const uint64_t left_out7 = counter("lists_dropped_reset_under") - dropped7;
        const HRESULT again7 = g.list->Reset(g.allocator, nullptr);
        g.list->Close();
        printf("7. a list reset with another allocator while its previous one is reset: reset %#lx, close %#lx, first "
               "recording %s, second recording %s, executions left out %llu, the next Reset %#lx\n",
               reset7, close7, first7 ? "ran" : "DID NOT RUN", second7 ? "ran" : "DID NOT RUN", left_out7, again7);
        EXPECT(SUCCEEDED(reset7) && SUCCEEDED(close7));
        EXPECT(first7);
        EXPECT(second7);
        EXPECT(left_out7 == 0);
        EXPECT(SUCCEEDED(again7));
        g.allocator->Reset();
        second->Release();
    }

    // 8. A constant buffer view of 0 bytes at a real address (a host buffer is there), made by a device call, and the
    // title's own copy of that entry (its bytes copied in the heap's memory, no call; the layer makes the host view of
    // the copy at the table's bind: the game's case, frames 1618 and 1741 of xl-scratch\fable-audit fix1/fix3). A host
    // raw buffer view of no elements removes the device at the call (DXGI_ERROR_INVALID_CALL): both must be null views
    // and the device must live. Only bound, never dispatched (the table's kernel declares UAVs there).
    {
        const UINT e8 = 700000, s8 = 30010;
        D3D12_CONSTANT_BUFFER_VIEW_DESC cb{};
        cb.BufferLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + (size_t)s8 * 256);
        cb.SizeInBytes = 0;
        const uint64_t empty8 = counter("cbv_empty");
        g.device->CreateConstantBufferView(&cb, entry(e8));
        memcpy((void*)entry(e8 + 1).ptr, (const void*)entry(e8).ptr, stride);   // the title's own copy
        view(e8 + 2, s8);
        record();
        g.list->SetComputeRootDescriptorTable(0, gpu_entry(e8 + 1));   // the copy and the view after it
        const bool alive8 = finish(g);
        const uint64_t made8 = counter("cbv_empty") - empty8;
        printf("8. a constant buffer view of 0 bytes, made by a call and bound as the title's own copy: device %s, null "
               "views made for it %llu (1 at the call, 1 at the bind)\n",
               alive8 ? "alive" : "LOST", made8);
        EXPECT(alive8);
        EXPECT(made8 == 2);
    }

    // 9. (eiroot) A table bound within its declared span of the heap's end: the title's ring puts one-entry tables
    // there (7ddd8310, the record reset of the ExecuteIndirect b7d3fdc27846c8ae; xl-scratch\claude-eiroot). The span is
    // cut at the heap's end: a program that reads only what exists runs (9a), one that reads past the end is left out
    // by name and writes nothing (9b). Before: the bind failed and both were left out. Control:
    // XL_TABLE_HEAP_END=refuse (the old bind) must FAIL 9a (build.cmd).
    {
        const UINT s9a = 30020, s9b = 30021, s9c = 30022;
        view(kTitleEntries - 2, s9a);
        view(kTitleEntries - 1, s9b);
        const uint64_t cut0 = counter("table_heap_end_cut"), short0 = counter("table_heap_end_short");
        g.list->Reset(g.allocator, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {heap};
        g.list->SetDescriptorHeaps(1, heaps);
        g.list->SetComputeRootSignature(rs8);
        g.list->SetPipelineState(translated8);
        const uint32_t c9[2] = {0x9A9A, 1};
        g.list->SetComputeRootDescriptorTable(0, gpu_entry(kTitleEntries - 2));
        g.list->SetComputeRoot32BitConstants(1, 2, c9, 0);
        g.list->Dispatch(1, 1, 1);
        EXPECT(finish(g));
        present(1);
        const bool a9 = slice_is(s9a, 0x9A9A), b9 = slice_is(s9b, 0x9A9A + 0x8000);
        view(kTitleEntries - 1, s9c);
        g.list->Reset(g.allocator, nullptr);
        g.list->SetDescriptorHeaps(1, heaps);
        g.list->SetComputeRootSignature(rs8);
        g.list->SetPipelineState(translated8);
        const uint32_t c9b[2] = {0x9B9B, 1};
        g.list->SetComputeRootDescriptorTable(0, gpu_entry(kTitleEntries - 1));
        g.list->SetComputeRoot32BitConstants(1, 2, c9b, 0);
        g.list->Dispatch(1, 1, 1);
        EXPECT(finish(g));
        present(1);
        const bool untouched9 = slice_is(s9c, 0xEEEEEEEEu);
        const uint64_t cut9 = counter("table_heap_end_cut") - cut0, short9 = counter("table_heap_end_short") - short0;
        printf("9. a table of 8 declared entries at %u (2 before the heap's end), the program reads 2: %s %s; at %u (1 "
               "before the end): slice %s; spans cut %llu, dispatches left out for reading past the end %llu\n",
               kTitleEntries - 2, a9 ? "right" : "WRONG", b9 ? "right" : "WRONG", kTitleEntries - 1,
               untouched9 ? "untouched" : "WRITTEN", cut9, short9);
        EXPECT(a9);
        EXPECT(b9);
        EXPECT(untouched9);
        EXPECT(cut9 == 2);
        EXPECT(short9 == 1);

        // 9c. (eitaint, audit S1 of eifix) The same table 2 before the end holding R32_UINT views where the program
        // reads raw (raw aliases, xs_list.cpp raw_uav_tables), after a second program of the signature that reads entry
        // 5 was built (the signature's read span 6 > the cut span 2). The aliased copy holds what THIS program reads:
        // it runs and writes both slices. Before: left out whole ("raw UAV alias table is shorter than the root
        // signature's read span"). Control: XL_RAW_ALIAS_SIGNATURE_SPAN=1 (that comparison) must FAIL 9c (build.cmd).
        cd.pRootSignature = rs8;
        cd.CS = {xstest_ring_wide, sizeof xstest_ring_wide};
        ID3D12PipelineState* wide8 = nullptr;
        const uint64_t ready9 = counter("real_pipelines");
        HR(g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&wide8)));
        cd.pRootSignature = rs;
        cd.CS = {xstest_ring_console, sizeof xstest_ring_console};
        for (const uint64_t end = GetTickCount64() + 20000; counter("real_pipelines") < ready9 + 1 && GetTickCount64() < end;) Sleep(1);
        EXPECT(counter("real_pipelines") >= ready9 + 1);
        const UINT s9d = 30023, s9e = 30024;
        view(kTitleEntries - 2, s9d, true);
        view(kTitleEntries - 1, s9e, true);
        const uint64_t alias0 = counter("raw_alias_binds"), refused0 = counter("raw_alias_refused");
        g.list->Reset(g.allocator, nullptr);
        g.list->SetDescriptorHeaps(1, heaps);
        g.list->SetComputeRootSignature(rs8);
        g.list->SetPipelineState(translated8);
        const uint32_t c9c[2] = {0x9C9C, 1};
        g.list->SetComputeRootDescriptorTable(0, gpu_entry(kTitleEntries - 2));
        g.list->SetComputeRoot32BitConstants(1, 2, c9c, 0);
        g.list->Dispatch(1, 1, 1);
        EXPECT(finish(g));
        present(1);
        const bool d9 = slice_is(s9d, 0x9C9C), e9 = slice_is(s9e, 0x9C9C + 0x8000);
        const uint64_t alias9 = counter("raw_alias_binds") - alias0, refused9 = counter("raw_alias_refused") - refused0;
        printf("9c. R32_UINT views in that table (raw aliases), the signature's read span widened to 6 by another program: "
               "%s %s; alias binds %llu, alias refusals %llu\n", d9 ? "right" : "WRONG", e9 ? "right" : "WRONG", alias9, refused9);
        EXPECT(d9);
        EXPECT(e9);
        EXPECT(alias9 >= 1);
        EXPECT(refused9 == 0);
        wide8->Release();
    }

    // 10. (eitaint) ExecuteIndirect records of left-out producers. The producer is case 9's translated program on its
    // table of 8 declared entries bound 1 before the heap's end: left out ("reads its table past the end"); its first
    // UAV is the 256-byte record an ExecuteIndirect then reads. The console's producer writes (0,0,0) there (nothing
    // dispatched); the bytes hold (1,1,1) instead (garbage: one group of a consumer that writes a marker slice). Exact:
    // the marker stays untouched.
    //   10a. producer and ExecuteIndirect in one list: the ExecuteIndirect is left out by name.
    //   10b. the same, but the producer runs again on a covering view (another table whose first entry is the same
    //        record) before the ExecuteIndirect: the taint is cleared, the ExecuteIndirect runs (reads (0,0,0)).
    //   10c. (R1b) producer left out in one list, the ExecuteIndirect in the next on the same queue: that list is left
    //        out whole at submission.
    //   10d. (R1b) a list in between runs the producer on the covering view: the queue's taint is cleared, the list with
    //        the ExecuteIndirect runs.
    //   10e. the producer's view is broad: counted, not left out (enforce).
    //   10f-10l (audit M1-M4, S1, S5): broad taints do not crowd out a narrow one (10f) and a narrow one that does not fit
    //        leaves the rest of the recording's ExecuteIndirects out (10f2); the 17th read of a list is kept (10g); a list
    //        left out whole keeps its taints (10h) and taints what its writers wrote (10i); a run of another program
    //        clears only its own taint, in a list (10j) and across lists (10k); a left-out copy taints its destination,
    //        a copy that runs over it clears that (10l). Each ends with a list that runs every producer on a covering view
    //        (the queue starts clean for the next).
    // XL_EI_TAINT=count: counted, nothing left out (10a/10c then write the marker: expected FAILED). Controls:
    // XL_EI_TAINT=0 must FAIL 10a, 10c and 10f2; XL_EI_TAINT_MUTATE=shared 10f, =reads 10g, =whole 10h and 10i, =key 10j and
    // 10k, =copy 10l (build.cmd).
    {
        char mode_env[16] = "";
        GetEnvironmentVariableA("XL_EI_TAINT", mode_env, sizeof mode_env);
        const bool off = !strcmp(mode_env, "0") || !strcmp(mode_env, "count");
        const UINT kRecord = UINT(29 * M / 256), kMarker = 30030, kScratch = 30031, kScratch2 = 30032;
        const UINT eCover = 600200, eMarker = 600210;
        view(kTitleEntries - 1, kRecord);        // the producer's first UAV, past-the-end table (cut to 1 entry)
        view(eCover, kRecord);                   // the covering table: the same record ...
        view(eCover + 1, kScratch);              // ... and a scratch slice
        view(eMarker, kMarker);                  // the consumer's table: the marker ...
        view(eMarker + 1, kScratch2);            // ... and another scratch slice
        D3D12_INDIRECT_ARGUMENT_DESC dispatch_arg{};
        dispatch_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC signature_desc{};
        signature_desc.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
        signature_desc.NumArgumentDescs = 1;
        signature_desc.pArgumentDescs = &dispatch_arg;
        ID3D12CommandSignature* signature10 = nullptr;
        HR(g.device->CreateCommandSignature(&signature_desc, nullptr, IID_GRAPHICS_PPV_ARGS(&signature10)));
        D3D12_RESOURCE_DESC ad{};
        ad.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        ad.Width = 256;
        ad.Height = ad.DepthOrArraySize = ad.MipLevels = ad.SampleDesc.Count = 1;
        ad.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* record10 = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(out + size_t(kRecord) * 256), &ad,
                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, nullptr, IID_GRAPHICS_PPV_ARGS(&record10)));
        ID3D12DescriptorHeap* heaps10[1] = {heap};
        auto garbage = [&]() {
            memset(out + size_t(kRecord) * 256, 0, 256);
            const D3D12_DISPATCH_ARGUMENTS one{1, 1, 1};
            memcpy(out + size_t(kRecord) * 256, &one, sizeof one);
            memset(out + size_t(kMarker) * 256, 0xEE, 256);
        };
        auto open10 = [&]() {
            g.list->Reset(g.allocator, nullptr);
            g.list->SetDescriptorHeaps(1, heaps10);
        };
        auto producer = [&](UINT table) {   // writes 0 into every word of its table's first UAV (the record)
            g.list->SetComputeRootSignature(rs8);
            g.list->SetPipelineState(translated8);
            const uint32_t c[2] = {0, 0};
            g.list->SetComputeRootDescriptorTable(0, gpu_entry(table));
            g.list->SetComputeRoot32BitConstants(1, 2, c, 0);
            g.list->Dispatch(1, 1, 1);
        };
        auto consumer = [&]() {   // one group (if the record says so) writes 0xABCD into the marker
            g.list->SetComputeRootSignature(rs);
            g.list->SetPipelineState(translated);
            const uint32_t c[2] = {0xABCD, 0};
            g.list->SetComputeRootDescriptorTable(0, gpu_entry(eMarker));
            g.list->SetComputeRoot32BitConstants(1, 2, c, 0);
            g.list->ExecuteIndirect(signature10, 1, record10, 0, nullptr, 0);
        };
        auto marker = [&]() { return slice_is(kMarker, 0xABCD) ? "WRITTEN" : slice_is(kMarker, 0xEEEEEEEEu) ? "untouched" : "OTHER"; };
        // 10a
        garbage();
        const uint64_t left0 = counter("ei_left_out"), hit0 = counter("ei_hit"), ranges0 = counter("taint_ranges");
        open10();
        producer(kTitleEntries - 1);
        consumer();
        EXPECT(finish(g));
        present(1);
        const bool a10 = slice_is(kMarker, 0xEEEEEEEEu);
        printf("10a. producer left out (past the heap's end), ExecuteIndirect on its garbage record in the same list: marker %s; "
               "ranges tainted %llu, ExecuteIndirects hit %llu, left out %llu\n", marker(), counter("taint_ranges") - ranges0,
               counter("ei_hit") - hit0, counter("ei_left_out") - left0);
        EXPECT(a10);
        EXPECT(counter("taint_ranges") - ranges0 >= 1);   // (the record; the left-out consumer's own UAVs too)
        EXPECT(counter("ei_hit") - hit0 == 1);
        // 10b
        garbage();
        const uint64_t cleared0 = counter("taint_cleared"), left1 = counter("ei_left_out"), runs0 = counter("dispatches_recorded");
        open10();
        producer(kTitleEntries - 1);
        producer(eCover);
        consumer();
        EXPECT(finish(g));
        present(1);
        const bool record_zero = reinterpret_cast<const uint32_t*>(out + size_t(kRecord) * 256)[0] == 0;
        printf("10b. the producer runs again on a covering view before the ExecuteIndirect: taints cleared %llu, ExecuteIndirects "
               "left out %llu, host dispatches %llu, record %s, marker %s\n", counter("taint_cleared") - cleared0,
               counter("ei_left_out") - left1, counter("dispatches_recorded") - runs0, record_zero ? "(0,0,0)" : "NOT WRITTEN",
               marker());
        EXPECT(counter("ei_left_out") == left1);
        EXPECT(counter("dispatches_recorded") - runs0 == 2);
        EXPECT(record_zero);   // (the marker depends on the host's ordering of the record write and the argument read)
        if (!off) EXPECT(counter("taint_cleared") - cleared0 == 1);
        // 10c
        garbage();
        const uint64_t lists0 = counter("queue_lists_left_out"), qhit0 = counter("queue_lists_hit");
        open10();
        producer(kTitleEntries - 1);
        EXPECT(finish(g));
        open10();
        consumer();
        EXPECT(finish(g));
        present(1);
        const bool c10 = slice_is(kMarker, 0xEEEEEEEEu);
        printf("10c. producer left out in one list, the ExecuteIndirect in the next on the same queue: marker %s; lists hit %llu, "
               "left out whole %llu\n", marker(), counter("queue_lists_hit") - qhit0, counter("queue_lists_left_out") - lists0);
        EXPECT(c10);
        EXPECT(counter("queue_lists_hit") - qhit0 == 1);
        // 10d
        garbage();
        const uint64_t qcleared0 = counter("queue_taint_cleared"), lists1 = counter("queue_lists_left_out"),
                       runs1 = counter("dispatches_recorded");
        open10();
        producer(eCover);
        EXPECT(finish(g));
        open10();
        consumer();
        EXPECT(finish(g));
        present(1);
        printf("10d. a list in between runs the producer on the covering view: queue taints cleared %llu, lists left out %llu, "
               "host dispatches %llu, marker %s\n", counter("queue_taint_cleared") - qcleared0,
               counter("queue_lists_left_out") - lists1, counter("dispatches_recorded") - runs1, marker());
        EXPECT(counter("queue_lists_left_out") == lists1);
        EXPECT(counter("dispatches_recorded") - runs1 == 2);
        EXPECT(slice_is(kMarker, 0xEEEEEEEEu));
        if (!off) EXPECT(counter("queue_taint_cleared") - qcleared0 >= 1);
        // 10e. the producer's view is broad (128 KiB from the record: a pool-wide view in the title): counted as broad, not
        // left out under enforce (the view does not tell which bytes the program writes; the title's pool views made every
        // ExecuteIndirect in them a hit, world run e4). XL_EI_TAINT=strict leaves it out.
        {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 128 * 1024;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = DXGI_FORMAT_R32_TYPELESS;
            uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uv.Buffer.NumElements = 32 * 1024;
            uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + size_t(kRecord) * 256);
            g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, entry(kTitleEntries - 1));
        }
        garbage();
        const bool strict = !strcmp(mode_env, "strict");
        const uint64_t broad0 = counter("ei_broad"), left2 = counter("ei_left_out"), hit2 = counter("ei_hit");
        open10();
        producer(kTitleEntries - 1);
        consumer();
        EXPECT(finish(g));
        present(1);
        printf("10e. the producer's view is 128 KiB (broad): narrow hits %llu, broad %llu, left out %llu, marker %s\n",
               counter("ei_hit") - hit2, counter("ei_broad") - broad0, counter("ei_left_out") - left2, marker());
        if (!off) {
            EXPECT(counter("ei_hit") == hit2);
            EXPECT(counter("ei_broad") - broad0 == 1);
            EXPECT(counter("ei_left_out") - left2 == (strict ? 1u : 0u));
        }
        view(kTitleEntries - 1, kRecord);

        // 10f-10l (audit M1-M4, S1, S5 of eitaint). More records after the first: a placed argument buffer of 48 records
        // (zeros: no groups) from slice kArgs0; slice kX (one of them) is a second record a producer taints.
        const UINT kArgs0 = kRecord + 1, kX = kArgs0 + 40, kScratch3 = 30033, eCoverX = 600220, eT0 = 600230, eT1 = 600231;
        memset(out + size_t(kArgs0) * 256, 0, 48 * 256);
        ad.Width = 48 * 256;
        ID3D12Resource* args10 = nullptr;
        HR(g.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(out + size_t(kArgs0) * 256), &ad,
                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, nullptr, IID_GRAPHICS_PPV_ARGS(&args10)));
        view(eCoverX, kX);                       // a covering table of kX (the producer clears its taint there) ...
        view(eCoverX + 1, kScratch);             // ... and the scratch slice
        view(eT0, kRecord);                      // the second producer's table 0: the record
        view(eT1, kScratch);                     // its table 1 (3 entries; it stores typed into the third)
        view(eT1 + 1, kScratch2);
        view(eT1 + 2, kScratch3, true);
        auto consumer_at = [&](UINT slice) {   // the consumer on another record of args10
            g.list->SetComputeRootSignature(rs);
            g.list->SetPipelineState(translated);
            const uint32_t c[2] = {0xABCD, 0};
            g.list->SetComputeRootDescriptorTable(0, gpu_entry(eMarker));
            g.list->SetComputeRoot32BitConstants(1, 2, c, 0);
            g.list->ExecuteIndirect(signature10, 1, args10, UINT64(slice - kArgs0) * 256, nullptr, 0);
        };
        auto broad_view = [&](UINT k, UINT slice) {   // 128 KiB from the slice (as 10e)
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 128 * 1024;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = DXGI_FORMAT_R32_TYPELESS;
            uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uv.Buffer.NumElements = 32 * 1024;
            uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + size_t(slice) * 256);
            g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, entry(k));
        };
        // A second producer of the record with another program (key): xstest_outputs_typed, table 0 (1 UAV: the
        // record), table 1 (3 UAVs, it stores typed into the third). Its table 1 bound 1 before the heap's end: left out
        // (reads past the end), the record tainted under its key. Bound to eT1: it runs (count 0: it writes nothing).
        D3D12_DESCRIPTOR_RANGE1 r10[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0},
                                          {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 1, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0}};
        D3D12_ROOT_PARAMETER1 p10[3]{};
        p10[0].ParameterType = p10[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p10[0].DescriptorTable = {1, &r10[0]};
        p10[1].DescriptorTable = {1, &r10[1]};
        p10[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p10[2].Constants = {0, 0, 2};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd10{};
        rd10.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd10.Desc_1_1.NumParameters = 3;
        rd10.Desc_1_1.pParameters = p10;
        ID3DBlob* blob10 = nullptr;
        HR(D3D12SerializeVersionedRootSignature(&rd10, &blob10, nullptr));
        ID3D12RootSignature* rs10 = nullptr;
        HR(g.device->CreateRootSignature(0, blob10->GetBufferPointer(), blob10->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs10)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd10{};
        cd10.pRootSignature = rs10;
        cd10.CS = {xstest_outputs_typed, sizeof xstest_outputs_typed};
        ID3D12PipelineState* typed10 = nullptr;
        const uint64_t ready10 = counter("real_pipelines");
        HR(g.device->CreateComputePipelineState(&cd10, IID_GRAPHICS_PPV_ARGS(&typed10)));
        for (const uint64_t end = GetTickCount64() + 20000; counter("real_pipelines") < ready10 + 1 && GetTickCount64() < end;) Sleep(1);
        EXPECT(counter("real_pipelines") >= ready10 + 1);
        auto second_producer = [&](UINT table1) {
            g.list->SetComputeRootSignature(rs10);
            g.list->SetPipelineState(typed10);
            const uint32_t c[2] = {0, 0};
            g.list->SetComputeRootDescriptorTable(0, gpu_entry(eT0));
            g.list->SetComputeRootDescriptorTable(1, gpu_entry(table1));
            g.list->SetComputeRoot32BitConstants(2, 2, c, 0);
            g.list->Dispatch(1, 1, 1);
        };
        // Every program that wrote a record runs on a covering view, then the consumer: the queue holds no taint of them
        // after it (the next case starts clean): the list is not left out.
        auto clean10 = [&]() {
            const uint64_t lists = counter("queue_lists_left_out");
            open10();
            producer(eCover);
            producer(eCoverX);
            second_producer(eT1);
            consumer();
            EXPECT(finish(g));
            present(1);
            return counter("queue_lists_left_out") == lists;
        };
        bool clean = clean10();
        EXPECT(clean);
        // 10f (M1). 17 producers left out on broad views (none meets the record), then one on the record's narrow view:
        // the ExecuteIndirect is a narrow hit (broad taints no longer take the 16 narrow slots).
        // Control: XL_EI_TAINT_MUTATE=shared must FAIL hit10f (build.cmd).
        garbage();
        const uint64_t hit3 = counter("ei_hit"), broad3 = counter("taint_broad");
        open10();
        for (UINT i = 0; i < 17; ++i) {
            broad_view(kTitleEntries - 1, kArgs0 + 48 + i);
            producer(kTitleEntries - 1);
        }
        view(kTitleEntries - 1, kRecord);
        producer(kTitleEntries - 1);
        consumer();
        EXPECT(finish(g));
        present(1);
        const bool f10 = slice_is(kMarker, 0xEEEEEEEEu), hit10f = counter("ei_hit") - hit3 == 1;
        printf("10f. 17 producers left out on broad views, then one on the record: marker %s; broad taints %llu, narrow hits %llu\n",
               marker(), counter("taint_broad") - broad3, counter("ei_hit") - hit3);
        EXPECT(f10);
        if (!off) EXPECT(hit10f);
        clean = clean10();
        EXPECT(clean);
        // 10f2 (M1). 16 producers left out on other narrow views, the 17th on the record: it does not fit; every later
        // ExecuteIndirect of the recording is left out (by name). Control: XL_EI_TAINT=0 must FAIL f2_10 (build.cmd).
        garbage();
        const uint64_t lost3 = counter("ei_lost"), nlost3 = counter("taint_narrow_lost");
        open10();
        for (UINT i = 0; i < 16; ++i) {
            view(kTitleEntries - 1, kArgs0 + 48 + i);
            producer(kTitleEntries - 1);
        }
        view(kTitleEntries - 1, kRecord);
        producer(kTitleEntries - 1);
        consumer();
        EXPECT(finish(g));
        present(1);
        const bool f2_10 = slice_is(kMarker, 0xEEEEEEEEu);
        printf("10f2. 16 producers left out on other narrow views, the 17th on the record: marker %s; narrow taints lost %llu, "
               "ExecuteIndirects left out after one %llu\n", marker(), counter("taint_narrow_lost") - nlost3, counter("ei_lost") - lost3);
        EXPECT(f2_10);
        if (!off) EXPECT(counter("ei_lost") - lost3 == 1);
        for (UINT i = 0; i < 16; ++i) {
            view(600240 + 2 * i, kArgs0 + 48 + i);
            view(600241 + 2 * i, kScratch);
        }
        open10();   // (the producer runs on each of those views: their taints leave the queue)
        for (UINT i = 0; i < 16; ++i) producer(600240 + 2 * i);
        EXPECT(finish(g));
        clean = clean10();
        EXPECT(clean);
        // 10g (M2). The producer left out in one list; in the next, 16 ExecuteIndirects read other records, the 17th
        // the tainted one: its read is kept (merged with a neighbour), the list is left out whole.
        // Control: XL_EI_TAINT_MUTATE=reads must FAIL g10 (build.cmd).
        garbage();
        const uint64_t lists3 = counter("queue_lists_left_out"), merged3 = counter("ei_reads_merged");
        open10();
        producer(kTitleEntries - 1);
        EXPECT(finish(g));
        open10();
        for (UINT i = 0; i < 16; ++i) consumer_at(kArgs0 + i);
        consumer();
        EXPECT(finish(g));
        present(1);
        const bool g10 = slice_is(kMarker, 0xEEEEEEEEu);
        printf("10g. 16 ExecuteIndirects on other records, the 17th on the record left tainted by an earlier list: marker %s; "
               "reads merged %llu, lists left out whole %llu\n", marker(), counter("ei_reads_merged") - merged3,
               counter("queue_lists_left_out") - lists3);
        EXPECT(g10);
        if (!off) EXPECT(counter("queue_lists_left_out") - lists3 == 1);
        clean = clean10();
        EXPECT(clean);
        // 10h (M3). A list left out whole (it reads kX, left tainted by a list before it) in which the producer is left out
        // on the record: its taint still joins the queue; the next list's ExecuteIndirect on the record is left out.
        // 10i (S1). The same, but the producer RUNS on the record in the list left out whole: what it wrote did not
        // happen either; the next list is left out. Control: XL_EI_TAINT_MUTATE=whole must FAIL h10 and i10 (build.cmd).
        for (int c = 0; c < 2; ++c) {
            garbage();
            const uint64_t lists = counter("queue_lists_left_out");
            view(kTitleEntries - 1, kX);
            open10();
            producer(kTitleEntries - 1);   // kX tainted
            EXPECT(finish(g));
            view(kTitleEntries - 1, kRecord);
            open10();
            consumer_at(kX);   // (left out whole for this one at submission)
            producer(c ? eCover : kTitleEntries - 1);
            EXPECT(finish(g));
            open10();
            consumer();
            EXPECT(finish(g));
            present(1);
            const bool untouched = slice_is(kMarker, 0xEEEEEEEEu);
            printf("10%c. a list left out whole in which the producer %s on the record, then an ExecuteIndirect on it in the "
                   "next list: marker %s; lists left out whole %llu\n", c ? 'i' : 'h', c ? "runs" : "is left out", marker(),
                   counter("queue_lists_left_out") - lists);
            if (c) {
                const bool i10 = untouched;
                EXPECT(i10);
            } else {
                const bool h10 = untouched;
                EXPECT(h10);
            }
            if (!off) EXPECT(counter("queue_lists_left_out") - lists == 2);
            clean = clean10();
            EXPECT(clean);
        }
        // 10j (M4). In one list: the producer left out on the record, the second producer left out on it too, the second
        // producer runs on a covering view: only its own taint is cleared, the ExecuteIndirect is left out (a hit).
        // 10k (M4, across lists): the second producer left out, then the producer, then the second producer runs, each in
        // a list of its own: the list with the ExecuteIndirect is left out whole.
        // Control: XL_EI_TAINT_MUTATE=key must FAIL j10 and k10 (build.cmd).
        garbage();
        const uint64_t hit4 = counter("ei_hit");
        open10();
        producer(kTitleEntries - 1);
        second_producer(kTitleEntries - 1);
        second_producer(eT1);
        consumer();
        EXPECT(finish(g));
        present(1);
        const bool j10 = slice_is(kMarker, 0xEEEEEEEEu);
        printf("10j. two producers left out on the record, the second runs again on a covering view: marker %s; narrow hits %llu\n",
               marker(), counter("ei_hit") - hit4);
        EXPECT(j10);
        if (!off) EXPECT(counter("ei_hit") - hit4 == 1);
        clean = clean10();
        EXPECT(clean);
        garbage();
        const uint64_t lists4 = counter("queue_lists_left_out");
        open10();
        second_producer(kTitleEntries - 1);
        EXPECT(finish(g));
        open10();
        producer(kTitleEntries - 1);
        EXPECT(finish(g));
        open10();
        second_producer(eT1);
        EXPECT(finish(g));
        open10();
        consumer();
        EXPECT(finish(g));
        present(1);
        const bool k10 = slice_is(kMarker, 0xEEEEEEEEu);
        printf("10k. the second producer, the producer left out, the second producer runs, each in a list of its own, then "
               "the ExecuteIndirect: marker %s; lists left out whole %llu\n", marker(), counter("queue_lists_left_out") - lists4);
        EXPECT(k10);
        if (!off) EXPECT(counter("queue_lists_left_out") - lists4 == 1);
        clean = clean10();
        EXPECT(clean);
        // 10l (S5). A CopyMemoryToMemoryX into the record left out (overlapping ends), then the ExecuteIndirect in the same
        // list: left out (a copy taint). 10l2: in the next list a copy of zeros over the record runs first: the queue's
        // copy taint is cleared, the ExecuteIndirect runs. Control: XL_EI_TAINT_MUTATE=copy must FAIL l10 (build.cmd).
        garbage();
        const uint64_t hit5 = counter("ei_hit"), copies5 = counter("taint_copies");
        const D3D12_GPU_VIRTUAL_ADDRESS record_at = (D3D12_GPU_VIRTUAL_ADDRESS)(out + size_t(kRecord) * 256);
        open10();
        g.list->CopyMemoryToMemoryX(record_at, record_at + 4, 12, D3D12XBOX_COPY_FLAG_NONE);   // (overlap: left out)
        consumer();
        EXPECT(finish(g));
        present(1);
        const bool l10 = slice_is(kMarker, 0xEEEEEEEEu);
        printf("10l. a copy into the record left out, then the ExecuteIndirect: marker %s; copy taints %llu, narrow hits %llu\n",
               marker(), counter("taint_copies") - copies5, counter("ei_hit") - hit5);
        EXPECT(l10);
        if (!off) EXPECT(counter("ei_hit") - hit5 == 1);
        const uint64_t lists5 = counter("queue_lists_left_out"), qcleared5 = counter("queue_taint_cleared");
        open10();
        g.list->CopyMemoryToMemoryX(record_at, (D3D12_GPU_VIRTUAL_ADDRESS)(out + size_t(kArgs0) * 256), 256, D3D12XBOX_COPY_FLAG_NONE);
        consumer();
        EXPECT(finish(g));
        present(1);
        printf("10l2. a copy of zeros over the record runs first in the next list: queue taints cleared %llu, lists left out "
               "whole %llu\n", counter("queue_taint_cleared") - qcleared5, counter("queue_lists_left_out") - lists5);
        EXPECT(counter("queue_lists_left_out") == lists5);
        if (!off) EXPECT(counter("queue_taint_cleared") - qcleared5 >= 1);
        clean = clean10();
        EXPECT(clean);
        typed10->Release();
        rs10->Release();
        blob10->Release();
        args10->Release();
        view(kTitleEntries - 1, kRecord);
        record10->Release();
        signature10->Release();
    }

    // Unbounded signature with no reflected read extent: no reservation.
    range.NumDescriptors = UINT_MAX;
    ID3DBlob* unbounded_blob = nullptr;
    ID3D12RootSignature* unbounded = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rd, &unbounded_blob, nullptr));
    HR(g.device->CreateRootSignature(0, unbounded_blob->GetBufferPointer(), unbounded_blob->GetBufferSize(),
                                     IID_GRAPHICS_PPV_ARGS(&unbounded)));
    record();
    g.list->SetComputeRootSignature(unbounded);
    auto before_unknown = counter("ring_unknown"), before_entries = counter("ring_entries");
    g.list->SetComputeRootDescriptorTable(0, gpu_entry(e2));
    EXPECT(counter("ring_unknown") == before_unknown + (ring != 0));
    EXPECT(counter("ring_entries") == before_entries);
    EXPECT(finish(g));
    unbounded->Release(); unbounded_blob->Release();

    // 4. Entry 0 was never bound instead of a table.
    const bool sentinel = slice_is(kSentinel, 0xEEEEEEEEu);
    printf("4. entry 0's slice %s\n", sentinel ? "untouched" : "WRITTEN (a table was bound at entry 0)");
    EXPECT(sentinel);

    typedef void (*LogFn)();
    if (LogFn log = (LogFn)GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "XsLogCounters")) {
        log();
    }
    kernel->Release();
    translated->Release();
    translated8->Release();
    rs8->Release();
    blob8->Release();
    rs->Release();
    heap->Release();
    g.list->Release();
    g.allocator->Release();
    g.fence->Release(); CloseHandle(g.event); g.queue->Release();
    blob->Release(); g.device->Release();
    printf("ring: %d checks, %d failed%s\n", g_checks, g_failed, ring ? "" : " (control)");
    return g_failed ? 3 : 0;
}

// xstest --raw-outputs (see the top of this file).
int raw_output_tests() {
    SetEnvironmentVariableA("XL_D3D_DEBUG", "2");   // the host's debug layer and GPU-based validation
    char ring_env[16] = {};
    if (!GetEnvironmentVariableA("XL_DESCRIPTOR_RING", ring_env, sizeof ring_env)) {
        SetEnvironmentVariableA("XL_DESCRIPTOR_RING", "16384");
    }
    char multi[8] = {};
    const bool control = GetEnvironmentVariableA("XL_RAW_ALIAS_MULTI", multi, sizeof multi) && multi[0] == '0';
    printf("xstest --raw-outputs%s\n", control ? " (control: one alias at most, expected to FAIL)" : "");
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
    HR(g.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&g.queue)));
    HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&g.allocator)));
    D3D12XBOX_COMMAND_LIST_DESC ld{};
    ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HR(g.device->CreateCommandListX(&ld, g.allocator, nullptr, IID_GRAPHICS_PPV_ARGS(&g.list)));
    g.list->Close();
    HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&g.fence)));
    g.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTitleEntries, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* heap = nullptr;
    HR(g.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&heap)));
    const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto entry = [&](UINT k) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)k * stride}; };
    auto gpu_entry = [&](UINT k) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)k * stride}; };
    unsigned char* out = (unsigned char*)XMemVirtualAlloc(nullptr, 32 * M, 0x20003000, 0x183, 0x22004);
    EXPECT(out != nullptr);
    if (!out) {
        return 2;
    }
    Sleep(300);   // the pool's heap is opened on the module's worker
    auto record = [&]() {
        g.list->Reset(g.allocator, nullptr);
        ID3D12DescriptorHeap* heaps[1] = {heap};
        g.list->SetDescriptorHeaps(1, heaps);
    };
    auto present = [&](int n) {
        for (int i = 0; i < n; i++) {
            g.queue->PresentX(0, nullptr, nullptr);
        }
    };
    auto uav_barrier = [&]() {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        g.list->ResourceBarrier(1, &b);
    };
    const HMODULE xs = GetModuleHandleW(L"d3d12_xs.dll");
    const auto message_count = (decltype(&XsTestMessageCount))GetProcAddress(xs, "XsTestMessageCount");
    const auto message = (decltype(&XsTestMessage))GetProcAddress(xs, "XsTestMessage");
    EXPECT(message_count && message);
    if (!message_count || !message) return 2;
    // The host's messages since the last call, but its note that CheckFeatureSupport has a successor (the module's
    // format queries; not about the dispatches).
    uint32_t seen = message_count();
    auto host_errors = [&]() {
        uint32_t n = 0;
        const uint32_t now = message_count();
        for (uint32_t i = seen; i < now; ++i) {
            char text[200];
            message(i, text, sizeof text);
            if (strstr(text, "CheckFeatureSupport is superseded")) continue;
            if (n++ < 4) printf("   host: %s\n", text);
        }
        seen = now;
        return n;
    };
    // 9. Four raw outputs, three of them typed or structured views (see the top of this file).
    {
        D3D12_DESCRIPTOR_RANGE1 r9[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0},
                                         {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 1, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0}};
        D3D12_ROOT_PARAMETER1 p9[3]{};
        p9[0].ParameterType = p9[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p9[0].DescriptorTable = {1, &r9[0]};
        p9[1].DescriptorTable = {1, &r9[1]};
        p9[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p9[2].Constants = {0, 0, 2};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd9{};
        rd9.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd9.Desc_1_1.NumParameters = 3;
        rd9.Desc_1_1.pParameters = p9;
        ID3DBlob* blob9 = nullptr;
        HR(D3D12SerializeVersionedRootSignature(&rd9, &blob9, nullptr));
        ID3D12RootSignature* rs9 = nullptr;
        HR(g.device->CreateRootSignature(0, blob9->GetBufferPointer(), blob9->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs9)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd9{};
        cd9.pRootSignature = rs9;
        ID3D12PipelineState* outputs = nullptr;
        ID3D12PipelineState* typed9 = nullptr;
        const auto ready9 = counter("real_pipelines");
        cd9.CS = {xstest_outputs_console, sizeof xstest_outputs_console};
        HR(g.device->CreateComputePipelineState(&cd9, IID_GRAPHICS_PPV_ARGS(&outputs)));
        cd9.CS = {xstest_outputs_typed, sizeof xstest_outputs_typed};
        HR(g.device->CreateComputePipelineState(&cd9, IID_GRAPHICS_PPV_ARGS(&typed9)));
        const auto end9 = GetTickCount64() + 20000;
        while (counter("real_pipelines") < ready9 + 2 && GetTickCount64() < end9) Sleep(1);
        EXPECT(counter("real_pipelines") == ready9 + 2);
        // One 4 KiB block per view and one per counter, 64 KiB per mode, at 20 MiB of the title memory.
        const UINT kThreads = 8;
        struct View9 { UINT first, stride, format; };   // stride 0: R32_UINT (format) or raw (format 0)
        const View9 views9[4] = {{4, 0, 0}, {1, 32, 0}, {2, 16, 0}, {4, 0, DXGI_FORMAT_R32_UINT}};
        auto block9 = [&](UINT mode, UINT b) { return out + 20 * M + size_t(mode) * 65536 + size_t(b) * 4096; };
        UINT shift9 = 0;   // case 6: the views (not their counters) this many bytes past their blocks
        auto place9 = [&](UINT mode, UINT k, UINT at, bool with_counter) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 4096;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            const View9& v = views9[k];
            D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uv.Buffer.FirstElement = v.first;
            uv.Buffer.NumElements = kThreads;
            uv.Buffer.StructureByteStride = v.stride;
            uv.Format = v.stride ? DXGI_FORMAT_UNKNOWN : v.format ? (DXGI_FORMAT)v.format : DXGI_FORMAT_R32_TYPELESS;
            uv.Buffer.Flags = v.stride || v.format ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW;
            uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)block9(mode, k) + shift9;
            if (with_counter && v.stride) uv.CounterResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)block9(mode, 4 + k);
            g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, entry(at));
        };
        auto initial9 = [](UINT mode, UINT b, UINT i) { return 0xA0000000u + mode * 0x100000u + b * 0x10000u + i; };
        auto fill9 = [&](UINT mode) {
            for (UINT b = 0; b < 8; ++b) {
                auto* w = reinterpret_cast<uint32_t*>(block9(mode, b));
                for (UINT i = 0; i < 1024; ++i) w[i] = initial9(mode, b, i);
            }
        };
        // The CPU's form of outputs_cs: which word of block b thread t writes, and what it holds after `n` dispatches.
        auto at9 = [](UINT b, UINT t) {
            return b == 0 ? 4 + t : b == 1 ? (32 + 32 * t) / 4 + ((t * 3) & 7) : b == 2 ? (32 + 16 * t) / 4 + 1 : 4 + t;
        };
        auto after9 = [](UINT b, UINT t, uint32_t before, uint32_t value) {
            return b == 0 ? value + 0x100 + t : b == 1 ? before + value + t : b == 2 ? before * 2 + value : before ^ (value + t);
        };
        auto check9 = [&](UINT mode, uint32_t value, UINT* wrong, UINT* guards) {
            *wrong = *guards = 0;
            for (UINT b = 0; b < 8; ++b) {
                const auto* w = reinterpret_cast<const uint32_t*>(block9(mode, b));
                for (UINT i = 0; i < 1024; ++i) {
                    uint32_t want = initial9(mode, b, i);
                    bool written = false;
                    for (UINT t = 0; t < kThreads && b < 4; ++t)
                        if (at9(b, t) + shift9 / 4 == i) want = after9(b, t, want, value), written = true;
                    if (w[i] != want) ++(written ? *wrong : *guards);
                }
            }
        };
        const UINT t0 = 1120000, t1 = 1120004;   // beyond the host part: bind-ring copies
        const UINT d0 = 600000, d1 = 600004;      // in the host part: direct tables
        const char* names9[3] = {"placed views without counters, ring tables", "structured views with counters, ring tables",
                                 "placed views without counters, direct tables"};
        auto bind9 = [&](UINT e0, UINT e1, uint32_t value) {
            g.list->SetComputeRootSignature(rs9);
            g.list->SetComputeRootDescriptorTable(0, gpu_entry(e0));
            g.list->SetComputeRootDescriptorTable(1, gpu_entry(e1));
            const uint32_t c9[2] = {value, kThreads};
            g.list->SetComputeRoot32BitConstants(2, 2, c9, 0);
        };
        auto copy_uav_words = [&](UINT to, UINT from) {
            memcpy(D3D12XboxGetWritePointer(entry(to)), D3D12XboxGetCachedReadPointer(entry(from)),
                   D3D12XBOX_DESCRIPTOR_BUFFER_VIEW_SIZE_IN_BYTES);
        };
        for (UINT mode = 0; mode < 3; ++mode) {
            fill9(mode);
            const UINT e0 = mode == 2 ? d0 : t0, e1 = mode == 2 ? d1 : t1;
            place9(mode, 0, e0, false);
            for (UINT k = 1; k < 4; ++k) place9(mode, k, e1 + k - 1, mode == 1);
            if (mode == 0) {
                // Take the typed alias through the same native-size copy as the title.
                place9(mode, 3, 21, false);
                place9(1, 3, e1 + 2, false);
                copy_uav_words(e1 + 2, 21);
            }
            const uint64_t binds = counter("raw_alias_binds"), refused = counter("raw_alias_refused");
            const uint64_t recorded = counter("dispatches_recorded");
            const uint32_t value = 0x51000 + mode;
            record();
            g.list->SetPipelineState(outputs);
            bind9(e0, e1, value);
            g.list->Dispatch(1, 1, 1);
            EXPECT(finish(g));
            present(1);
            UINT wrong = 0, guards = 0;
            check9(mode, value, &wrong, &guards);
            const uint64_t aliased = counter("raw_alias_binds") - binds, refused_n = counter("raw_alias_refused") - refused;
            const uint32_t errors = host_errors();
            printf("%u. four raw outputs, %s: words wrong %u (of %u), guard and counter words changed %u, tables bound "
                   "with aliases %llu, dispatches refused %llu, recorded %llu, host errors %u\n", mode + 1, names9[mode], wrong,
                   4 * kThreads, guards, aliased, refused_n, counter("dispatches_recorded") - recorded, errors);
            EXPECT(wrong == 0);
            EXPECT(guards == 0);
            EXPECT(refused_n == 0);
            EXPECT(errors == 0);
            EXPECT(aliased == 1);   // table 1; table 0's raw view needs none
            EXPECT(counter("dispatches_recorded") == recorded + 1);
        }
        // 6. Dword views (translator 118): the same four outputs with every view 4, 8 and 12 bytes past a 16-byte boundary
        // (counters on their 4 KiB blocks, attached): the raw and the two structured views are dword views at their first
        // byte, the R32_UINT view's alias a dword view too. Before 118 the raw and structured views there were null
        // (raw views need 16 bytes) and the dispatch refused. Then 2 bytes past (no dword form): null, the dispatch
        // refused with the reason "not on 4 bytes", and no word written.
        for (UINT s = 2; s < 16; s += s == 2 ? 2 : 4) {
            const UINT mode = 4 + (s == 2 ? 0 : s / 4);   // modes 4..7: 64 KiB each, inside the 32 MiB
            shift9 = s;
            fill9(mode);
            // the device's dword-view counters by origin (1 structured, 2 raw, 4 alias): written, or null "not on 4 bytes"
            const uint64_t raw_w = counter("dword_written_2"), st_w = counter("dword_written_1");
            const uint64_t raw_n = counter("dword_not4_2"), st_n = counter("dword_not4_1");
            place9(mode, 0, t0, false);
            for (UINT k = 1; k < 4; ++k) place9(mode, k, t1 + k - 1, true);
            const uint64_t raw_written = counter("dword_written_2") - raw_w, st_written = counter("dword_written_1") - st_w;
            const uint64_t raw_not4 = counter("dword_not4_2") - raw_n, st_not4 = counter("dword_not4_1") - st_n;
            printf("6. views %u bytes past 16: dword views written raw %llu structured %llu, null not on 4 bytes raw %llu "
                   "structured %llu\n", s, raw_written, st_written, raw_not4, st_not4);
            EXPECT(s % 4 ? raw_not4 == 1 && st_not4 == 2 && !raw_written && !st_written
                         : raw_written == 1 && st_written == 2 && !raw_not4 && !st_not4);
            const uint64_t binds = counter("raw_alias_binds"), refused = counter("raw_alias_refused");
            const uint64_t not4 = counter("raw_uav_reason_not on 4 bytes");
            const uint32_t value = 0x56000 + s;
            record();
            g.list->SetPipelineState(outputs);
            bind9(t0, t1, value);
            g.list->Dispatch(1, 1, 1);
            EXPECT(finish(g));
            present(1);
            UINT wrong = 0, guards = 0, changed = 0;
            check9(mode, value, &wrong, &guards);
            for (UINT b = 0; b < 8; ++b)
                for (UINT i = 0; i < 1024; ++i) changed += reinterpret_cast<const uint32_t*>(block9(mode, b))[i] != initial9(mode, b, i);
            const uint64_t aliased = counter("raw_alias_binds") - binds, refused_n = counter("raw_alias_refused") - refused;
            const uint64_t not4_n = counter("raw_uav_reason_not on 4 bytes") - not4;
            const uint32_t errors = host_errors();
            printf("6. four outputs, views %u bytes past 16: words wrong %u, guard and counter words changed %u, words changed "
                   "%u, tables bound with aliases %llu, dispatches refused %llu (not on 4 bytes %llu), host errors %u\n", s, wrong,
                   guards, changed, aliased, refused_n, not4_n, errors);
            EXPECT(errors == 0);
            if (s % 4) {
                EXPECT(changed == 0);
                EXPECT(refused_n == 1);
                EXPECT(not4_n == 1);
            } else {
                EXPECT(wrong == 0);
                EXPECT(guards == 0);
                EXPECT(refused_n == 0);
                EXPECT(aliased == 1);   // table 1's R32_UINT view
            }
        }
        shift9 = 0;
        // The same aliased table for a second dispatch of the program (the copy kept), then a program of the same
        // signature that stores into table 1's R32_UINT view typed (no alias wanted: table 1 is bound back).
        {
            fill9(0);
            place9(0, 0, t0, false);
            for (UINT k = 1; k < 4; ++k) place9(0, k, t1 + k - 1, false);
            const uint64_t binds = counter("raw_alias_binds"), restored = counter("raw_alias_restored");
            record();
            g.list->SetPipelineState(outputs);
            bind9(t0, t1, 0x52000);
            g.list->Dispatch(1, 1, 1);
            uav_barrier();
            g.list->Dispatch(1, 1, 1);
            const uint64_t aliased = counter("raw_alias_binds") - binds;
            uav_barrier();
            g.list->SetPipelineState(typed9);
            g.list->Dispatch(1, 1, 1);
            const uint64_t back = counter("raw_alias_restored") - restored;
            EXPECT(finish(g));
            present(1);
            UINT wrong = 0;
            for (UINT b = 0; b < 4; ++b)
                for (UINT t = 0; t < kThreads; ++t) {
                    uint32_t want = after9(b, t, after9(b, t, initial9(0, b, at9(b, t)), 0x52000), 0x52000);
                    if (b == 3) want += 0x700 + t;   // typed_cs: words[t] += 0x700 + t through the typed view
                    if (b == 0) want = 0x700 + t;    // typed_cs: plain.Store(t * 4, 0x700 + t)
                    const uint32_t got = reinterpret_cast<const uint32_t*>(block9(0, b))[at9(b, t)];
                    if (got != want && wrong++ < 4) printf("   view %u thread %u: %08x, want %08x\n", b, t, got, want);
                }
            const uint32_t errors = host_errors();
            printf("4. two dispatches through one aliased table copy, then a typed program on the same table: words wrong %u "
                   "(of %u), tables bound with aliases %llu, bound back %llu, host errors %u\n", wrong, 4 * kThreads, aliased,
                   back, errors);
            EXPECT(wrong == 0);
            EXPECT(aliased == 1);
            EXPECT(back == 1);
            EXPECT(errors == 0);
        }
        // 5. Raw aliases and the heap windows (integ5; src\d3d12_xs\README.md "Heap windows"). Tables 0 and 1 at t0 / t1
        // lie in third 2, which windows 0 and 1 show: the first dispatch runs in window 0 (the list starts in the
        // identity window 2) with table 1 bound as a copy with its three aliases in window 0's ring. Table 0 is then
        // bound at tz in third 0, which only windows 1 and 2 show: the second dispatch changes to window 1, where every
        // table is set again as the title bound it, so table 1 needs a new copy with its aliases, in window 1's ring.
        // Controls (build.cmd): XL_WINDOWS_TEST_KEEP_ALIASES=1 (the change keeps the aliases as bound: no new copy, the
        // program reads the structured and typed views raw) and XL_WINDOWS_TEST_ALIAS_WINDOW0=1 (the copy goes into
        // window 0's ring while window 1 is bound) must FAIL.
        {
            const UINT tz = 400000;   // third 0: 360,448 .. 655,359
            EXPECT(counter("win_count") == 3);
            fill9(3);
            place9(3, 0, t0, false);
            place9(3, 0, tz, false);   // the same raw view (block 0) at both entries
            for (UINT k = 1; k < 4; ++k) place9(3, k, t1 + k - 1, true);   // structured with counters, R32_UINT: 3 aliases
            const uint64_t binds = counter("raw_alias_binds"), switches = counter("win_switches");
            const uint64_t w0 = counter("ring_copies_window0"), w1 = counter("ring_copies_window1");
            const uint32_t value = 0x53000;
            record();
            g.list->SetPipelineState(outputs);
            bind9(t0, t1, value);
            g.list->Dispatch(1, 1, 1);
            const uint64_t first_aliased = counter("raw_alias_binds") - binds;
            const uint64_t first_w0 = counter("ring_copies_window0") - w0, first_w1 = counter("ring_copies_window1") - w1;
            uav_barrier();
            g.list->SetComputeRootDescriptorTable(0, gpu_entry(tz));
            g.list->Dispatch(1, 1, 1);
            const uint64_t second_aliased = counter("raw_alias_binds") - binds - first_aliased;
            const uint64_t second_w1 = counter("ring_copies_window1") - w1 - first_w1;
            const uint64_t changes = counter("win_switches") - switches;
            EXPECT(finish(g));
            present(1);
            UINT wrong = 0;
            for (UINT b = 0; b < 4; ++b)
                for (UINT t = 0; t < kThreads; ++t) {
                    const uint32_t want = after9(b, t, after9(b, t, initial9(3, b, at9(b, t)), value), value);
                    const uint32_t got = reinterpret_cast<const uint32_t*>(block9(3, b))[at9(b, t)];
                    if (got != want && wrong++ < 4) printf("   view %u thread %u: %08x, want %08x\n", b, t, got, want);
                }
            const uint32_t errors = host_errors();
            printf("5. raw aliases across a change of heap window: words wrong %u (of %u), window changes %llu; first "
                   "dispatch: tables bound with aliases %llu, copies into window 0 / 1 %llu / %llu; second (window 1): "
                   "tables bound with aliases %llu, copies into window 1 %llu; host errors %u\n", wrong, 4 * kThreads,
                   changes, first_aliased, first_w0, first_w1, second_aliased, second_w1, errors);
            EXPECT(wrong == 0);
            EXPECT(changes == 2);   // 2 -> 0 (third 2), 0 -> 1 (thirds 0 and 2)
            EXPECT(first_aliased == 1 && first_w0 == 1 && first_w1 == 0);
            EXPECT(second_aliased == 1);
            EXPECT(second_w1 == 1);
            EXPECT(errors == 0);
        }
        // 6. Table 1 is volatile and direct in window 0. Two alias descriptors read and write the same bytes as their
        // original views. Neither an API rewrite nor a native descriptor store may execute the old copy.
        {
            D3D12_DESCRIPTOR_RANGE1 rv[2] = {r9[0], r9[1]};
            rv[1].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
            D3D12_ROOT_PARAMETER1 pv[3] = {p9[0], p9[1], p9[2]};
            pv[0].DescriptorTable = {1, &rv[0]};
            pv[1].DescriptorTable = {1, &rv[1]};
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC rdv = rd9;
            rdv.Desc_1_1.pParameters = pv;
            ID3DBlob* blobv = nullptr;
            HR(D3D12SerializeVersionedRootSignature(&rdv, &blobv, nullptr));
            ID3D12RootSignature* rsv = nullptr;
            HR(g.device->CreateRootSignature(0, blobv->GetBufferPointer(), blobv->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rsv)));
            D3D12_COMPUTE_PIPELINE_STATE_DESC cdv{};
            cdv.pRootSignature = rsv;
            cdv.CS = {xstest_outputs_console, sizeof xstest_outputs_console};
            ID3D12PipelineState* outputsv = nullptr;
            const auto readyv = counter("real_pipelines");
            HR(g.device->CreateComputePipelineState(&cdv, IID_GRAPHICS_PPV_ARGS(&outputsv)));
            const auto endv = GetTickCount64() + 20000;
            while (counter("real_pipelines") < readyv + 1 && GetTickCount64() < endv) Sleep(1);
            EXPECT(counter("real_pipelines") == readyv + 1);
            place9(3, 0, t0, false);
            place9(3, 1, t1, true);
            place9(3, 2, t1 + 1, false);
            place9(3, 3, t1 + 2, false);
            place9(1, 3, 21, false);
            constexpr uint32_t value = 0x54000;
            auto bindv = [&]() {
                g.list->SetPipelineState(outputsv);
                g.list->SetComputeRootSignature(rsv);
                g.list->SetComputeRootDescriptorTable(0, gpu_entry(t0));
                g.list->SetComputeRootDescriptorTable(1, gpu_entry(t1));
                const uint32_t cv[2] = {value, kThreads};
                g.list->SetComputeRoot32BitConstants(2, 2, cv, 0);
            };
            fill9(3);
            const uint64_t binds = counter("raw_alias_binds"), refused = counter("raw_alias_refused");
            const uint64_t w0 = counter("ring_copies_window0");
            const uint64_t snapshots = counter("raw_alias_snapshots"), checks = counter("raw_alias_checks");
            record();
            bindv();
            g.list->Dispatch(1, 1, 1);
            EXPECT(finish(g));
            present(1);
            UINT wrong = 0, guards = 0;
            check9(3, value, &wrong, &guards);
            const uint64_t aliased = counter("raw_alias_binds") - binds, refused_n = counter("raw_alias_refused") - refused;
            const uint32_t errors = host_errors();
            printf("6. volatile direct table in window 0: dispatches refused %llu, tables bound with aliases %llu, copies "
                   "into window 0 %llu, words written %u (of %u), guard words changed %u, host errors %u\n", refused_n,
                   aliased, counter("ring_copies_window0") - w0, 4 * kThreads - wrong, 4 * kThreads, guards, errors);
            EXPECT(refused_n == 0);
            EXPECT(aliased == 1);
            EXPECT(counter("ring_copies_window0") == w0 + 1);
            EXPECT(counter("raw_alias_snapshots") == snapshots + 1);
            EXPECT(counter("raw_alias_checks") == checks + 1);
            EXPECT(wrong == 0);
            EXPECT(guards == 0);
            EXPECT(errors == 0);
            if (!control && aliased == 1 && errors == 0) {
                for (UINT mutation = 0; mutation < 3; ++mutation) {
                    fill9(3);
                    const uint64_t rejected = counter("raw_alias_submit_refused");
                    record();
                    bindv();
                    g.list->Dispatch(1, 1, 1);
                    HR(g.list->Close());
                    if (mutation == 1) {
                        copy_uav_words(t1 + 2, 21);
                    } else {
                        // Rewrite the non-alias slot. In the third case only its published mirror revision can
                        // distinguish the rewrite, because the title's bytes are put back before submission.
                        auto* words = D3D12XboxGetWritePointer(entry(t1 + 1));
                        uint8_t saved_words[D3D12XBOX_DESCRIPTOR_BUFFER_VIEW_SIZE_IN_BYTES];
                        memcpy(saved_words, words, sizeof saved_words);
                        place9(1, 2, t1 + 1, false);
                        if (mutation == 2) memcpy(words, saved_words, sizeof saved_words);
                    }
                    EXPECT(finish(g, false));
                    present(1);
                    check9(3, value, &wrong, &guards);
                    const char* writers[] = {"API", "native", "API with guest words restored"};
                    printf("6. %s rewrite after Close: path refused %llu list(s), words written %u, guards changed %u\n",
                           writers[mutation], counter("raw_alias_submit_refused") - rejected,
                           4 * kThreads - wrong, guards);
                    EXPECT(counter("raw_alias_submit_refused") == rejected + 1);
                    EXPECT(wrong == 4 * kThreads && guards == 0);
                    place9(3, 2, t1 + 1, false);
                    place9(3, 3, t1 + 2, false);
                }
                // Native buffer views occupy 16 bytes. A title-owned link in the high half can change freely,
                // as can an entry in the same revision group beyond the end of the table.
                fill9(3);
                const uint64_t neighbor = counter("raw_alias_neighbor_writes");
                record();
                bindv();
                g.list->Dispatch(1, 1, 1);
                HR(g.list->Close());
                auto* link = static_cast<uint32_t*>(D3D12XboxGetWritePointer(entry(t1 + 2))) + 6;
                const uint32_t prior_link = *link;
                *link = prior_link ^ 0xAA550011u;
                place9(1, 3, t1 + 3, false);
                EXPECT(finish(g, false));
                present(1);
                check9(3, value, &wrong, &guards);
                printf("6. neighboring entry and guest link rewritten: words written %u, guards changed %u\n",
                       4 * kThreads - wrong, guards);
                EXPECT(wrong == 0 && guards == 0);
                EXPECT(counter("raw_alias_neighbor_writes") == neighbor + 1);
                *link = prior_link;

                // Rebinding after a neighboring write can also reuse this recording's identical copy.
                const uint64_t copies_before = counter("raw_alias_snapshots");
                const uint64_t hits_before = counter("ring_hits");
                record();
                bindv();
                g.list->Dispatch(1, 1, 1);
                place9(2, 3, t1 + 3, false);
                bindv();
                g.list->Dispatch(1, 1, 1);
                EXPECT(counter("raw_alias_snapshots") == copies_before + 1);
                EXPECT(counter("ring_hits") == hits_before + 1);
                HR(g.list->Close());
                HR(g.allocator->Reset());

                // Wrong entry: the original raw slot is now a CBV, while both alias slots are still valid.
                g.device->CreateConstantBufferView(nullptr, entry(t1 + 1));
                const uint64_t rejected = counter("raw_alias_refused");
                record();
                bindv();
                g.list->Dispatch(1, 1, 1);
                EXPECT(counter("raw_alias_refused") == rejected + 1);
                EXPECT(finish(g));
                place9(3, 2, t1 + 1, false);

                // Time recording only, with the debug layer still active. No long dispatch batch reaches the GPU.
                constexpr UINT repeats = 16384;
                auto record_time = [&](auto&& bind) {
                    LARGE_INTEGER first{}, last{}, freq{};
                    record();
                    bind();
                    g.list->Dispatch(1, 1, 1);   // prime the copy and validation
                    QueryPerformanceFrequency(&freq);
                    QueryPerformanceCounter(&first);
                    for (UINT i = 0; i < repeats; ++i) g.list->Dispatch(1, 1, 1);
                    QueryPerformanceCounter(&last);
                    if (FAILED(g.list->Close()) || FAILED(g.allocator->Reset())) {
                        EXPECT(false);
                        return 0.0;
                    }
                    return double(last.QuadPart - first.QuadPart) * 1e9 / (double(freq.QuadPart) * repeats);
                };
                double volatile_ns[3], static_ns[3];
                for (UINT trial = 0; trial < _countof(volatile_ns); ++trial) {
                    static_ns[trial] = record_time([&]() { g.list->SetPipelineState(outputs); bind9(t0, t1, value); });
                    const uint64_t before_time = counter("raw_alias_snapshots");
                    volatile_ns[trial] = record_time(bindv);
                    EXPECT(counter("raw_alias_snapshots") == before_time + 1);
                }
                std::sort(volatile_ns, volatile_ns + _countof(volatile_ns));
                std::sort(static_ns, static_ns + _countof(static_ns));
                printf("6. CPU recording median of three trials, %u cached dispatches each: volatile %.1f ns/dispatch, "
                       "static %.1f ns/dispatch\n", repeats, volatile_ns[1], static_ns[1]);

                const uint64_t laps = counter("ring_laps");
                bool reused = false;
                // The three-window heap gives this fixture 44,544 entries per ring, independent of XL_DESCRIPTOR_RING.
                // One 128-entry page per recording is enough to advance the hint. Read back a page after the hint wraps.
                for (UINT i = 0; i < 512; ++i) {
                    const bool after_wrap = counter("ring_laps") > laps;
                    fill9(3);
                    record();
                    bindv();
                    g.list->Dispatch(1, 1, 1);
                    if (!finish(g)) { EXPECT(false); break; }
                    present(1);
                    check9(3, value, &wrong, &guards);
                    if (wrong || guards) { EXPECT(wrong == 0 && guards == 0); break; }
                    if (after_wrap) { reused = true; break; }
                }
                printf("6. volatile alias ring wrap: %llu lap(s), reused page readback %s\n", counter("ring_laps") - laps,
                       reused ? "passed" : "missing");
                EXPECT(reused);
                EXPECT(counter("raw_alias_proof_bytes") == 0);
                EXPECT(host_errors() == 0);
            }
            // 6c (branch aliasfix, rule cbv_same). The table's span holds an inline constant buffer view at slot 3 (the
            // title's 16 native bytes; made on the host at a bind). After Close, another recording binds an entry whose
            // inline view shares the slot of the module's direct-mapped view cache (2,048 entries apart) and then the
            // table again: the bind resolves the same words to the same host view. Positive: nothing is written, no
            // ring revision moves, the closed list runs. Negative controls: the title stores another inline view and a
            // bind makes it (a real rewrite), and the title makes another view through the API and stores the old words
            // back (the same guest words over a DIFFERENT host view): each leaves the list out.
            // Control of the fixture: XL_DESCRIPTOR_RULE_OFF=cbv_same (the same view written again: the list is left out
            // by the constant buffer view a bind made, with equal guest words).
            if (!control && aliased == 1) {
                D3D12_DESCRIPTOR_RANGE1 rc[3] = {r9[0], r9[1],
                                                 {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 3}};
                rc[1].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
                D3D12_ROOT_PARAMETER1 pc[3] = {p9[0], p9[1], p9[2]};
                pc[0].DescriptorTable = {1, &rc[0]};
                pc[1].DescriptorTable = {2, &rc[1]};
                D3D12_VERSIONED_ROOT_SIGNATURE_DESC rdc = rd9;
                rdc.Desc_1_1.pParameters = pc;
                ID3DBlob* blobc = nullptr;
                HR(D3D12SerializeVersionedRootSignature(&rdc, &blobc, nullptr));
                ID3D12RootSignature* rsc = nullptr;
                HR(g.device->CreateRootSignature(0, blobc->GetBufferPointer(), blobc->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rsc)));
                D3D12_COMPUTE_PIPELINE_STATE_DESC cdc{};
                cdc.pRootSignature = rsc;
                cdc.CS = {xstest_outputs_console, sizeof xstest_outputs_console};
                ID3D12PipelineState* outputsc = nullptr;
                const auto readyc = counter("real_pipelines");
                HR(g.device->CreateComputePipelineState(&cdc, IID_GRAPHICS_PPV_ARGS(&outputsc)));
                const auto endc = GetTickCount64() + 20000;
                while (counter("real_pipelines") < readyc + 1 && GetTickCount64() < endc) Sleep(1);
                EXPECT(counter("real_pipelines") == readyc + 1);
                ID3D12CommandAllocator* allocator2 = nullptr;
                ID3D12GraphicsCommandList8* list2 = nullptr;
                HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&allocator2)));
                HR(g.device->CreateCommandListX(&ld, allocator2, nullptr, IID_GRAPHICS_PPV_ARGS(&list2)));
                list2->Close();
                const UINT cbv = t1 + 3, twin = cbv + 2048;   // the same slot of the view cache
                auto inline_cbv = [&](UINT at, size_t offset) {
                    const uint64_t words[2] = {
                        (uint64_t)(uintptr_t)(out + 24 * M + offset) + D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE,
                        ((256ull + 15) >> 4) + D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT};
                    memcpy(D3D12XboxGetWritePointer(entry(at)), words, sizeof words);
                };
                auto bindc = [&]() {
                    g.list->SetPipelineState(outputsc);
                    g.list->SetComputeRootSignature(rsc);
                    g.list->SetComputeRootDescriptorTable(0, gpu_entry(t0));
                    g.list->SetComputeRootDescriptorTable(1, gpu_entry(t1));
                    const uint32_t cv[2] = {value, kThreads};
                    g.list->SetComputeRoot32BitConstants(2, 2, cv, 0);
                };
                // Another recording's binds: the twin's table first when `evict`, then the table of the closed list.
                auto rebind = [&](bool evict) {
                    list2->Reset(allocator2, nullptr);
                    ID3D12DescriptorHeap* heaps[1] = {heap};
                    list2->SetDescriptorHeaps(1, heaps);
                    list2->SetComputeRootSignature(rsc);
                    if (evict) list2->SetComputeRootDescriptorTable(1, gpu_entry(twin - 3));
                    list2->SetComputeRootDescriptorTable(1, gpu_entry(t1));
                    list2->Close();
                    allocator2->Reset();
                };
                place9(3, 1, t1, true);
                place9(3, 2, t1 + 1, false);
                place9(3, 3, t1 + 2, false);
                inline_cbv(cbv, 0);
                inline_cbv(twin, 4096);
                const char* cases[4] = {"the same view resolved again after its cache slot was taken",
                                        "the same view resolved again (cache hit)",
                                        "another inline view stored and made by a bind",
                                        "another view made through the API, the old words stored back"};
                for (UINT mutation = 0; mutation < 4; ++mutation) {
                    fill9(3);
                    const uint64_t rejected = counter("raw_alias_submit_refused"), same_words = counter("raw_alias_same_words");
                    const uint64_t by_cbv = counter("raw_alias_refused_by1"), by_title = counter("raw_alias_refused_by0");
                    const uint64_t in_place = counter("cbv_same"), made = counter("sync_cbv_inline");
                    record();
                    bindc();
                    g.list->Dispatch(1, 1, 1);
                    HR(g.list->Close());
                    const uint64_t made_recording = counter("sync_cbv_inline") - made;
                    if (mutation == 0) {
                        rebind(true);
                    } else if (mutation == 1) {
                        rebind(false);
                    } else if (mutation == 2) {
                        inline_cbv(cbv, 8192);
                        rebind(false);
                    } else {
                        uint8_t saved_words[D3D12XBOX_DESCRIPTOR_BUFFER_VIEW_SIZE_IN_BYTES];
                        auto* words = D3D12XboxGetWritePointer(entry(cbv));
                        memcpy(saved_words, words, sizeof saved_words);
                        D3D12_RESOURCE_DESC bd{};
                        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                        bd.Width = 256;
                        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
                        bd.SampleDesc.Count = 1;
                        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                        D3D12XBOX_SHADER_RESOURCE_VIEW_DESC sv{};
                        sv.Format = DXGI_FORMAT_R32_TYPELESS;
                        sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        sv.Buffer.NumElements = 64;
                        sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                        sv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(out + 24 * M + 12288);
                        g.device->CreatePlacedRawShaderResourceViewX(&bd, &sv, entry(cbv));
                        memcpy(words, saved_words, sizeof saved_words);
                    }
                    const uint64_t in_place_n = counter("cbv_same") - in_place;
                    const uint64_t made_after = counter("sync_cbv_inline") - made - made_recording;
                    EXPECT(finish(g, false));
                    present(1);
                    check9(3, value, &wrong, &guards);
                    const uint64_t refused_lists = counter("raw_alias_submit_refused") - rejected;
                    const uint64_t refused_same = counter("raw_alias_same_words") - same_words;
                    const uint64_t refused_cbv = counter("raw_alias_refused_by1") - by_cbv;
                    const uint64_t refused_title = counter("raw_alias_refused_by0") - by_title;
                    printf("6c. %s: lists left out %llu (equal guest words %llu; last writer a bind's constant buffer view "
                           "%llu, a title call %llu), views resolved by binds after Close %llu, of them found in place "
                           "%llu, words written %u, guards changed %u\n", cases[mutation], refused_lists, refused_same,
                           refused_cbv, refused_title, made_after, in_place_n, 4 * kThreads - wrong, guards);
                    if (mutation == 0) {
                        EXPECT(made_after == 2);    // the twin's view and the table's own, resolved again
                        EXPECT(in_place_n == 1);    // the table's own: the same view, nothing written
                        EXPECT(refused_lists == 0);
                        EXPECT(wrong == 0 && guards == 0);
                    } else if (mutation == 1) {
                        EXPECT(made_after == 0 && in_place_n == 0);
                        EXPECT(refused_lists == 0);
                        EXPECT(wrong == 0 && guards == 0);
                    } else if (mutation == 2) {
                        EXPECT(made_after == 1 && in_place_n == 0);
                        EXPECT(refused_lists == 1);
                        EXPECT(wrong == 4 * kThreads && guards == 0);
                        inline_cbv(cbv, 0);
                    } else {
                        EXPECT(refused_lists == 1 && refused_same == 1 && refused_title == 1);
                        EXPECT(wrong == 4 * kThreads && guards == 0);
                    }
                }
                EXPECT(host_errors() == 0);
                list2->Release();
                allocator2->Release();
                outputsc->Release();
                rsc->Release();
                blobc->Release();
            }
            outputsv->Release();
            rsv->Release();
            blobv->Release();
        }
        // 7. Table 1 straddles thirds 0 and 1, so it needs window 2. Table 0, in third 2, is copied into that
        // window's ring. Rewrite its live raw view to another raw view: kind 0 is insufficient for the old copy.
        {
            const UINT cut = 655359;
            place9(0, 0, t0, false);
            for (UINT k = 1; k < 4; ++k) place9(0, k, cut + k - 1, false);
            const uint64_t copies = counter("win_residue_tables"), refused = counter("raw_alias_refused");
            record();
            g.list->SetPipelineState(outputs);
            bind9(t0, cut, 0x55000);
            g.list->Dispatch(1, 1, 1);
            EXPECT(counter("win_residue_tables") == copies + 1);
            EXPECT(counter("raw_alias_refused") == refused);
            place9(1, 0, t0, false);
            g.list->Dispatch(1, 1, 1);
            EXPECT(counter("raw_alias_refused") == refused + 1);
            HR(g.list->Close());   // the checks only need recording
        }
        // 8. A direct table's alias key survives a typed rewrite. Reject the old copy and restore the direct table
        // once, even when another dispatch tests the same stale revision.
        {
            place9(0, 0, t0, false);
            for (UINT k = 1; k < 4; ++k) place9(0, k, t1 + k - 1, false);
            const uint64_t binds = counter("raw_alias_binds"), refused = counter("raw_alias_refused");
            const uint64_t restored = counter("raw_alias_restored");
            record();
            g.list->SetPipelineState(outputs);
            bind9(t0, t1, 0x56000);
            g.list->Dispatch(1, 1, 1);
            EXPECT(counter("raw_alias_binds") == binds + 1);
            EXPECT(counter("raw_alias_refused") == refused);
            place9(1, 3, t1 + 2, false);
            g.list->Dispatch(1, 1, 1);
            g.list->Dispatch(1, 1, 1);
            EXPECT(counter("raw_alias_refused") == refused + 2);
            EXPECT(counter("raw_alias_restored") == restored + 1);
            HR(g.list->Close());
        }
        // 10. U2 of the 2026-12-03 audit, byte-compared: R32_SINT and R32_FLOAT views of table 1's third output get the
        // alias an R32_UINT view of the same bytes gets (the same host descriptor bytes) and the program's raw stores
        // land; structured views whose counters cannot be placed (not on 4 KiB) are written raw over the same bytes
        // (their host descriptors equal raw views placed there) and need no alias; a null raw view in table 0 is not
        // refused (its stores go nowhere, the other outputs land). Control: XL_RAW_ALIAS_U2=0 (the refusals before U2).
        {
            char u2[8] = {};
            const bool u2_control = GetEnvironmentVariableA("XL_RAW_ALIAS_U2", u2, sizeof u2) && u2[0] == '0';
            const auto alias_bytes = (decltype(&XsTestAliasDescriptor))GetProcAddress(xs, "XsTestAliasDescriptor");
            const auto host_bytes = (decltype(&XsTestHostDescriptor))GetProcAddress(xs, "XsTestHostDescriptor");
            EXPECT(alias_bytes && host_bytes);
            const UINT mode = 5;   // blocks at 20 MiB + 5 * 64 KiB
            auto place10 = [&](UINT k, UINT at, UINT format, UINT counter_offset, bool raw_of_structured = false) {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = 4096;
                bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                const View9& v = views9[k];
                D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
                uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uv.Buffer.FirstElement = v.first;
                uv.Buffer.NumElements = kThreads;
                uv.Buffer.StructureByteStride = v.stride;
                uv.Format = v.stride ? DXGI_FORMAT_UNKNOWN : format ? (DXGI_FORMAT)format : DXGI_FORMAT_R32_TYPELESS;
                uv.Buffer.Flags = v.stride || format ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW;
                if (raw_of_structured) {   // the raw view of a structured view's bytes
                    uv.Buffer.FirstElement = v.first * v.stride / 4;
                    uv.Buffer.NumElements = kThreads * v.stride / 4;
                    uv.Buffer.StructureByteStride = 0;
                    uv.Format = DXGI_FORMAT_R32_TYPELESS;
                    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                }
                uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)block9(mode, k);
                if (counter_offset) uv.CounterResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)(block9(mode, 4 + k) + counter_offset);
                g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, entry(at));
            };
            auto run10 = [&](const char* what, UINT e0, bool null_raw, uint32_t value) {
                fill9(mode);
                const uint64_t binds = counter("raw_alias_binds"), refused = counter("raw_alias_refused");
                record();
                g.list->SetPipelineState(outputs);
                bind9(e0, t1, value);
                g.list->Dispatch(1, 1, 1);
                EXPECT(finish(g));
                present(1);
                UINT wrong = 0, guards = 0;
                check9(mode, value, &wrong, &guards);
                UINT block0_changed = 0;
                if (null_raw) {   // block 0 is behind the null view: it keeps every word
                    const auto* w = reinterpret_cast<const uint32_t*>(block9(mode, 0));
                    for (UINT i = 0; i < 1024; ++i) block0_changed += w[i] != initial9(mode, 0, i);
                    wrong -= (std::min)(wrong, kThreads);   // (the 8 words outputs_cs stores into block 0 stay initial)
                }
                const uint64_t refused_n = counter("raw_alias_refused") - refused, aliased = counter("raw_alias_binds") - binds;
                const uint32_t errors = host_errors();
                printf("10. %s: words wrong %u, guards changed %u, block 0 behind a null view changed %u, tables bound with "
                       "aliases %llu, dispatches refused %llu, host errors %u\n", what, wrong, guards, block0_changed, aliased,
                       refused_n, errors);
                EXPECT(wrong == 0);
                EXPECT(guards == 0);
                EXPECT(block0_changed == 0);
                EXPECT(refused_n == 0);
                EXPECT(errors == 0);
            };
            const UINT e10 = t1 + 16;   // a scratch entry for reference views
            // R32_UINT's alias bytes, the reference
            unsigned char ref[64] = {}, got[64] = {};
            place10(3, t1 + 2, DXGI_FORMAT_R32_UINT, 0);
            const int ref_kind = alias_bytes ? alias_bytes(entry(t1 + 2).ptr, ref, sizeof ref) : -1;
            EXPECT(ref_kind == 1);   // RawUav::Alias
            const UINT formats[2] = {DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32_FLOAT};
            const char* names10[2] = {"an R32_SINT view written raw", "an R32_FLOAT view written raw"};
            for (UINT f = 0; f < 2; ++f) {
                place10(0, t0, 0, 0);
                for (UINT k = 1; k < 3; ++k) place10(k, t1 + k - 1, 0, 0);
                place10(3, t1 + 2, formats[f], 0);
                memset(got, 0, sizeof got);
                const int kind = alias_bytes ? alias_bytes(entry(t1 + 2).ptr, got, sizeof got) : -1;
                const bool same = kind == 1 && !memcmp(got, ref, sizeof ref);
                printf("10. %s: alias kind %d, alias bytes %s the R32_UINT view's\n", names10[f], kind, same ? "equal" : "DIFFER from");
                EXPECT(same);
                run10(names10[f], t0, false, 0x58000 + f);
            }
            // Structured views whose counters cannot be placed (4 bytes past 4 KiB): the same dword host views as raw views of
            // their bytes (translator 118: both are stride-4 views of the same dwords, without a counter).
            place10(0, t0, 0, 0);
            for (UINT k = 1; k < 3; ++k) place10(k, t1 + k - 1, 0, 4);
            place10(3, t1 + 2, DXGI_FORMAT_R32_UINT, 0);
            UINT structured_same = 0;
            for (UINT k = 1; k < 3; ++k) {
                unsigned char a[64] = {}, b[64] = {};
                const uint32_t na = host_bytes ? host_bytes(entry(t1 + k - 1).ptr, a, sizeof a) : 0;
                place10(k, e10, 0, 0, true);
                const uint32_t nb = host_bytes ? host_bytes(entry(e10).ptr, b, sizeof b) : 0;
                structured_same += na && na == nb && !memcmp(a, b, na);
            }
            printf("10. structured views with dropped counters: host descriptors equal to dword views of their bytes %u of 2\n",
                   structured_same);
            EXPECT(structured_same == 2);
            run10("structured views with dropped counters", t0, false, 0x58010);
            // A null raw view in table 0.
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC nd{};
                nd.Format = DXGI_FORMAT_R32_TYPELESS;
                nd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                nd.Buffer.NumElements = kThreads;
                nd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                g.device->CreateUnorderedAccessView(nullptr, nullptr, &nd, entry(t0 + 8));
                for (UINT k = 1; k < 3; ++k) place10(k, t1 + k - 1, 0, 0);
                place10(3, t1 + 2, DXGI_FORMAT_R32_UINT, 0);
                run10("a null raw view in table 0", t0 + 8, true, 0x58020);
            }
            // The title's own null R32_UINT views in table 0 (world run w1 of 2026-12-05: the lighting chain's raw UAV
            // slots hold them, with 0 and with some elements): a null dword alias, not refused; stores go nowhere.
            // Control: XL_TITLE_NULL_ALIAS=0 (refused as unbacked, the order before).
            for (UINT n = 0; n < 2; ++n) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC nd{};
                nd.Format = DXGI_FORMAT_R32_UINT;
                nd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                nd.Buffer.NumElements = n ? kThreads : 0;
                g.device->CreateUnorderedAccessView(nullptr, nullptr, &nd, entry(t0 + 8));
                for (UINT k = 1; k < 3; ++k) place10(k, t1 + k - 1, 0, 0);
                place10(3, t1 + 2, DXGI_FORMAT_R32_UINT, 0);
                run10(n ? "a null R32_UINT view in table 0 (elements 8)" : "a null R32_UINT view in table 0 (elements 0)",
                      t0 + 8, true, 0x58030 + n);
            }
            // Placed views of no element in table 0 (world run r1 of 2026-12-05: the geometry-pool writers 5f05e50f1a65d821,
            // ebad65b1c9448167, d198d70b65873618 hold a placed structured view of stride 16, NumElements 0, over a resource
            // of width 0, at a title address): the console's descriptor has no records, so the stores go nowhere, also not
            // into the bytes at the view's address (block 0 here, which keeps every word). Not refused: a null dword view
            // (structured, raw) or the null dword alias (typed). Control: XL_EMPTY_UAV_NULL=0 (refused as unbacked).
            for (UINT n = 0; n < 3; ++n) {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = 0;
                bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
                uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uv.Format = n == 0 ? DXGI_FORMAT_UNKNOWN : n == 1 ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32_UINT;
                uv.Buffer.StructureByteStride = n == 0 ? 16 : 0;
                uv.Buffer.Flags = n == 1 ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
                uv.Buffer.NumElements = 0;
                uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)block9(mode, 0);
                g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, entry(t0 + 8));
                for (UINT k = 1; k < 3; ++k) place10(k, t1 + k - 1, 0, 0);
                place10(3, t1 + 2, DXGI_FORMAT_R32_UINT, 0);
                const char* names[3] = {"an empty placed structured view in table 0", "an empty placed raw view in table 0",
                                        "an empty placed R32_UINT view in table 0"};
                run10(names[n], t0 + 8, true, 0x58040 + n);
            }
            if (u2_control) printf("10. (control XL_RAW_ALIAS_U2=0: the refusals before U2, expected to FAIL)\n");
        }
        if (!control) {
            // (test 1: an R32_UINT view 2 bytes past a dword; translator 118 aliases any 4-byte start, so FirstElement 1,
            // the case before, is an alias now: xstest --dword-views. Test 0: a view of title memory no host buffer
            // covers; a view of no element, the case before 2026-12-05, is the title's null view now: case 10)
            const char* reasons[] = {"unbacked or empty", "not on 4 bytes", "counter cannot be preserved",
                                     "extent outside the view or raw limits", "stale or unresolved buffer UAV identity"};
            for (UINT test = 0; test < _countof(reasons); ++test) {
                place9(0, 0, t0, false);
                for (UINT k = 1; k < 4; ++k) place9(0, k, t1 + k - 1, false);
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = 4096;
                bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
                uv.Format = DXGI_FORMAT_R32_UINT;
                uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uv.Buffer.FirstElement = test == 3 ? UINT64_MAX : 4;
                uv.Buffer.NumElements = kThreads;
                uv.ResourceLocation = test ? (D3D12_GPU_VIRTUAL_ADDRESS)block9(0, 3) + (test == 1 ? 2 : 0)
                                           : (D3D12_GPU_VIRTUAL_ADDRESS)0x7ff000000000ull;   // (no title memory there)
                if (test == 2) uv.CounterResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)block9(0, 7);
                if (test == 4) {
                    place9(0, 3, 21, false);
                    copy_uav_words(t1 + 2, 21);
                    place9(1, 3, 21, false);
                } else {
                    g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, entry(t1 + 2));
                }
                char reason[128];
                sprintf_s(reason, "raw_uav_reason_%s", reasons[test]);
                const uint64_t before = counter(reason);
                record();
                g.list->SetPipelineState(outputs);
                bind9(t0, t1, 0x57000);
                g.list->Dispatch(1, 1, 1);
                EXPECT(counter(reason) == before + 1);
                HR(g.list->Close());
            }
        }
        typed9->Release();
        outputs->Release();
        rs9->Release();
        blob9->Release();
    }

    // 11. (finalpic) Five raw UAV aliases in one table: one raw output in table 0 and six in table 1, the shape of the
    // title's compute 3974114b949091ad (L164: five typed R32_UINT views of tile lists on raw outputs of one table).
    //  a. table 1 holds five R32_UINT views (each needs its raw alias) and one raw view: the dispatch runs with one
    //     table copy carrying five aliases, every word each thread reads and writes is right, no guard word changes,
    //     the host's GPU-based validation reports nothing (a typed view read raw would be a descriptor mismatch);
    //  b. six R32_UINT views: more aliases than a table copy holds; the dispatch is refused by name ("alias or ring
    //     capacity") and no word changes.
    // Control (build.cmd): XL_RAW_ALIAS_LIMIT=4 (the capacity before 2026-12-06) must FAIL 11a: refused, nothing written.
    {
        D3D12_DESCRIPTOR_RANGE1 r11[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0},
                                          {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 6, 1, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0}};
        D3D12_ROOT_PARAMETER1 p11[3]{};
        p11[0].ParameterType = p11[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p11[0].DescriptorTable = {1, &r11[0]};
        p11[1].DescriptorTable = {1, &r11[1]};
        p11[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p11[2].Constants = {0, 0, 2};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd11{};
        rd11.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd11.Desc_1_1.NumParameters = 3;
        rd11.Desc_1_1.pParameters = p11;
        ID3DBlob* blob11 = nullptr;
        HR(D3D12SerializeVersionedRootSignature(&rd11, &blob11, nullptr));
        ID3D12RootSignature* rs11 = nullptr;
        HR(g.device->CreateRootSignature(0, blob11->GetBufferPointer(), blob11->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs11)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd11{};
        cd11.pRootSignature = rs11;
        cd11.CS = {xstest_outputs6_console, sizeof xstest_outputs6_console};
        ID3D12PipelineState* outputs6 = nullptr;
        const auto ready11 = counter("real_pipelines");
        HR(g.device->CreateComputePipelineState(&cd11, IID_GRAPHICS_PPV_ARGS(&outputs6)));
        const auto end11 = GetTickCount64() + 20000;
        while (counter("real_pipelines") < ready11 + 1 && GetTickCount64() < end11) Sleep(1);
        EXPECT(counter("real_pipelines") == ready11 + 1);
        const UINT kThreads11 = 8;
        // one 4 KiB block per output (block 0: table 0's raw view, blocks 1..6: table 1), 64 KiB per sub-case, at 24 MiB
        auto block11 = [&](UINT sub, UINT b) { return out + 24 * M + size_t(sub) * 65536 + size_t(b) * 4096; };
        auto initial11 = [](UINT sub, UINT b, UINT i) { return 0xB0000000u + sub * 0x100000u + b * 0x10000u + i * 0x0101u; };
        // outputs6_cs on the CPU: what word i of block b holds after one dispatch (b 0 the plain store)
        auto after11 = [](UINT b, UINT i, uint32_t before, uint32_t value) -> uint32_t {
            switch (b) {
                case 0: return value + 0x200 + i;
                case 1: return before ^ (value + i);
                case 2: return before + value + 2 * i;
                case 3: return before * 3 + value;
                case 4: return (before << 1) ^ value ^ i;
                case 5: return before - value - i;
                default: return ~before + i;
            }
        };
        auto place11 = [&](UINT sub, UINT b, UINT at, bool typed) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 4096;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uv.Buffer.FirstElement = 0;
            uv.Buffer.NumElements = kThreads11;
            uv.Format = typed ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_TYPELESS;
            uv.Buffer.Flags = typed ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW;
            uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)block11(sub, b);
            g.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, entry(at));
        };
        const UINT u0 = 1120100, u1 = 1120104;   // beyond the host part: bind-ring copies (case 9 uses 1120000..1120006)
        for (UINT sub = 0; sub < 2; ++sub) {
            const UINT typed_count = sub == 0 ? 5 : 6;
            for (UINT b = 0; b < 7; ++b) {
                auto* w = reinterpret_cast<uint32_t*>(block11(sub, b));
                for (UINT i = 0; i < 1024; ++i) w[i] = initial11(sub, b, i);
            }
            place11(sub, 0, u0, false);
            for (UINT k = 0; k < 6; ++k) place11(sub, 1 + k, u1 + k, k < typed_count);
            const uint64_t binds = counter("raw_alias_binds"), refused = counter("raw_alias_refused");
            const uint64_t capacity = counter("raw_uav_reason_alias or ring capacity");
            const uint64_t recorded = counter("dispatches_recorded");
            const uint32_t value = 0x5B000 + sub;
            record();
            g.list->SetPipelineState(outputs6);
            g.list->SetComputeRootSignature(rs11);
            g.list->SetComputeRootDescriptorTable(0, gpu_entry(u0));
            g.list->SetComputeRootDescriptorTable(1, gpu_entry(u1));
            const uint32_t c11[2] = {value, kThreads11};
            g.list->SetComputeRoot32BitConstants(2, 2, c11, 0);
            g.list->Dispatch(1, 1, 1);
            EXPECT(finish(g));
            present(1);
            UINT wrong = 0, guards = 0, changed = 0;
            for (UINT b = 0; b < 7; ++b) {
                const auto* w = reinterpret_cast<const uint32_t*>(block11(sub, b));
                for (UINT i = 0; i < 1024; ++i) {
                    const uint32_t before = initial11(sub, b, i);
                    changed += w[i] != before;
                    const bool written = i < kThreads11;
                    const uint32_t want = written ? after11(b, i, before, value) : before;
                    if (w[i] != want) {
                        ++(written ? wrong : guards);
                        if (wrong + guards <= 4)
                            printf("   11%c block %u word %u: %08x, want %08x\n", 'a' + sub, b, i, w[i], want);
                    }
                }
            }
            const uint64_t aliased = counter("raw_alias_binds") - binds, refused_n = counter("raw_alias_refused") - refused;
            const uint64_t capacity_n = counter("raw_uav_reason_alias or ring capacity") - capacity;
            const uint32_t errors = host_errors();
            printf("11%c. %u typed R32_UINT views and %u raw view in one table of six raw outputs: words wrong %u (of %u), "
                   "guard words changed %u, words changed %u, tables bound with aliases %llu, dispatches refused %llu "
                   "(alias or ring capacity %llu), recorded %llu, host errors %u\n", 'a' + sub, typed_count, 6 - typed_count,
                   wrong, 7 * kThreads11, guards, changed, aliased, refused_n, capacity_n,
                   counter("dispatches_recorded") - recorded, errors);
            EXPECT(errors == 0);
            if (sub == 0) {
                EXPECT(wrong == 0);
                EXPECT(guards == 0);
                EXPECT(refused_n == 0);
                EXPECT(aliased == 1);   // table 1 with its five aliases; table 0's raw view needs none
            } else {
                EXPECT(changed == 0);
                EXPECT(refused_n == 1);
                EXPECT(capacity_n == 1);
                EXPECT(aliased == 0);
            }
        }
        outputs6->Release();
        rs11->Release();
        blob11->Release();
    }

    heap->Release();
    g.list->Release();
    g.allocator->Release();
    g.fence->Release(); CloseHandle(g.event); g.queue->Release();
    g.device->Release();
    EXPECT(counter("raw_alias_revision_bytes") == 0);
    printf("raw outputs: %d checks, %d failed%s\n", g_checks, g_failed, control ? " (control)" : "");
    return g_failed ? 3 : 0;
}
