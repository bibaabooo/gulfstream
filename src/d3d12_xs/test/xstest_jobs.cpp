// xstest --jobs: a job of a middleware module runs whole or not at all (xs_pipeline.cpp, "Jobs of middleware modules";
// README "The hang while the world loads").
//
// What happened in the game: its ray tracing structure builder (a DLL of its package) makes 52 compute pipelines; 32 of
// them are stand-ins (the translator refuses raw global memory), 20 are real. The module left the dispatches of the 32
// out and ran the 20: passes then looped over counts and links that the passes before them never wrote, one did not end,
// and the GPU timed out while the world loaded. Here, bounded: a job of two passes made by xstest_mw.dll; the first (it
// would write "4 items") is a stand-in, the second writes one mark per item it finds at dword 0, where 200 stands.
//   1. the second pass does not run while the first is a stand-in: no mark (the control XL_JOB_GROUPS=0 writes 200);
//   2. the same two pipelines made by the title's executable are no job: the real one runs (200 marks);
//   3. the job is whole again when the stand-in is gone: the second pass runs.
//   4. root constants set past the end of their parameter (the title sets 4 values on a parameter of 3: the console's
//      root arguments are consecutive dwords) reach the next constants parameter, and the host is never given a count
//      beyond the parameter (its debug layer would say #709; unchecked, the driver writes over the next argument).
// The controls: XL_JOB_GROUPS=0 must FAIL check 1, XL_ROOT_CONSTANT_SPILL=0 (values past the end only left out) check 4
// (build.cmd runs both).
#include <d3d12_xs.h>
#include <xmem.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "xs_test.h"
#include "xstest_jobs_count.h"
#include "xstest_jobs_fill.h"
#include "xstest_jobs_spill.h"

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
bool finish(Gpu& g) {
    g.list->Close();
    ID3D12CommandList* lists[1] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.value);
    if (g.fence->GetCompletedValue() < g.value) {
        g.fence->SetEventOnCompletion(g.value, g.event);
        WaitForSingleObject(g.event, 10000);
    }
    return g.fence->GetCompletedValue() >= g.value;
}

// One dispatch of `pass` over the job's memory (dword 0 = 200 items, no marks before); the marks it wrote.
uint32_t run_pass(Gpu& g, ID3D12RootSignature* root, ID3D12PipelineState* pass, uint32_t* memory) {
    memset(memory, 0, 4096);
    memory[0] = 200;   // what stands there when the first pass never ran
    g.allocator->Reset();
    g.list->Reset(g.allocator, nullptr);
    g.list->SetComputeRootSignature(root);
    g.list->SetPipelineState(pass);
    g.list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)memory);
    g.list->Dispatch(1, 1, 1);
    if (!finish(g)) {
        return ~0u;
    }
    uint32_t marks = 0;
    for (uint32_t i = 0; i < 256; i++) {
        marks += memory[16 + i] == 0x600D0000u + i;
    }
    return marks;
}

}  // namespace

int jobs_tests() {
    char control[4] = {};
    const bool off = GetEnvironmentVariableA("XL_JOB_GROUPS", control, sizeof control) && control[0] == '0';
    printf("xstest --jobs%s\n", off ? " (control: XL_JOB_GROUPS=0, expected to FAIL)" : "");
    HMODULE middleware = LoadLibraryW(L"xstest_mw.dll");
    typedef ID3D12PipelineState* (*MwPipeline)(ID3D12Device*, ID3D12RootSignature*, const void*, size_t);
    MwPipeline mw_pipeline = middleware ? (MwPipeline)GetProcAddress(middleware, "XsMwPipeline") : nullptr;
    EXPECT(mw_pipeline != nullptr);
    if (!mw_pipeline) {
        return 2;
    }

    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory_config{};
    D3D12ConfigureVirtualMemoryX(&memory_config);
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

    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.NumParameters = 1;
    rs.Desc_1_1.pParameters = &p;
    ID3DBlob *blob = nullptr, *errors = nullptr;
    ID3D12RootSignature* root = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rs, &blob, &errors));
    HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&root)));

    // The job's memory: title memory the CPU reads back (a SHARED_CACHED pool).
    uint32_t* memory = (uint32_t*)XMemVirtualAlloc(nullptr, 1 << 20, 0x20003000, 0x183, 0x22004);
    EXPECT(memory != nullptr);
    if (!memory) {
        return 2;
    }
    Sleep(300);   // the pool's heap is opened on the module's worker

    // 1. The middleware's job: its first pass is a stand-in, its second is real.
    ID3D12PipelineState* mw_count = mw_pipeline(g.device, root, xstest_jobs_count, sizeof xstest_jobs_count);
    ID3D12PipelineState* mw_fill = mw_pipeline(g.device, root, xstest_jobs_fill, sizeof xstest_jobs_fill);
    EXPECT(mw_count && mw_fill);
    if (!mw_count || !mw_fill) {
        return 2;
    }
    // Pipelines are built on the module's pool: binds of one still being built leave its dispatches out. The bind is
    // counted as withheld only when the pipeline IS real and its job is not whole, so the wait below ends when the
    // second pass is real (or, in the control, when it has run).
    uint32_t marks = 0;
    uint64_t withheld = 0;
    const uint64_t withheld_before = counter("job_binds_withheld");
    for (const ULONGLONG until = GetTickCount64() + 10000; GetTickCount64() < until; Sleep(20)) {
        marks = run_pass(g, root, mw_fill, memory);
        withheld = counter("job_binds_withheld") - withheld_before;
        if (marks || withheld) {
            break;
        }
    }
    printf("1. a job of two passes, the first a stand-in: the second wrote %u marks (0: it did not run; 200: it ran on "
           "what its job never wrote); binds withheld %llu, job groups %llu\n", marks, (unsigned long long)withheld,
           (unsigned long long)counter("job_groups"));
    EXPECT(marks == 0);
    EXPECT(withheld >= 1);
    EXPECT(counter("job_groups") == 1);

    // 2. The same two programs made by the title's executable: no job, the real one runs.
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root;
    cd.CS = {xstest_jobs_count, sizeof xstest_jobs_count};
    ID3D12PipelineState *own_count = nullptr, *own_fill = nullptr;
    g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&own_count));
    cd.CS = {xstest_jobs_fill, sizeof xstest_jobs_fill};
    g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&own_fill));
    EXPECT(own_count && own_fill);
    marks = 0;
    for (const ULONGLONG until = GetTickCount64() + 10000; own_fill && GetTickCount64() < until && marks != 200; Sleep(20)) {
        marks = run_pass(g, root, own_fill, memory);
    }
    printf("2. the title's own pipelines (one a stand-in, one real) are no job: the real one wrote %u marks (200)\n", marks);
    EXPECT(marks == 200);
    // The stand-in really is one: its own dispatch writes nothing (it would store 4 at dword 0).
    if (own_count) {
        run_pass(g, root, own_count, memory);
        EXPECT(memory[0] == 200);
    }

    // 3. The stand-in goes: the job is whole, its real pass runs.
    mw_count->Release();
    marks = 0;
    for (const ULONGLONG until = GetTickCount64() + 10000; GetTickCount64() < until && marks != 200; Sleep(20)) {
        marks = run_pass(g, root, mw_fill, memory);
    }
    printf("3. after the stand-in pass was released the job is whole: its real pass wrote %u marks (200)\n", marks);
    EXPECT(marks == 200);

    // 4. Root constants past the end of their parameter.
    {
        D3D12_ROOT_PARAMETER1 sp[3]{};
        sp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        sp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        sp[1].Constants.Num32BitValues = 3;
        sp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        sp[2].Constants.Num32BitValues = 1;
        sp[2].Constants.ShaderRegister = 1;   // (the title's registers: b0 and b1; the derived signature has its own)
        rs.Desc_1_1.NumParameters = 3;
        rs.Desc_1_1.pParameters = sp;
        ID3DBlob* spill_blob = nullptr;
        ID3D12RootSignature* spill_root = nullptr;
        HR(D3D12SerializeVersionedRootSignature(&rs, &spill_blob, &errors));
        HR(g.device->CreateRootSignature(0, spill_blob->GetBufferPointer(), spill_blob->GetBufferSize(),
                                         IID_GRAPHICS_PPV_ARGS(&spill_root)));
        cd.pRootSignature = spill_root;
        cd.CS = {xstest_jobs_spill, sizeof xstest_jobs_spill};
        ID3D12PipelineState* spill = nullptr;
        g.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&spill));
        EXPECT(spill != nullptr);
        const uint64_t spills_before = counter("constant_spills");
        const uint32_t values[4] = {11, 22, 33, 44};
        for (const ULONGLONG until = GetTickCount64() + 10000; spill && GetTickCount64() < until && memory[0] != 11; Sleep(20)) {
            memset(memory, 0, 64);
            g.allocator->Reset();
            g.list->Reset(g.allocator, nullptr);
            g.list->SetComputeRootSignature(spill_root);
            g.list->SetPipelineState(spill);
            g.list->SetComputeRootUnorderedAccessView(0, (D3D12_GPU_VIRTUAL_ADDRESS)memory);
            g.list->SetComputeRoot32BitConstant(2, 99, 0);          // the next parameter, set before
            g.list->SetComputeRoot32BitConstants(1, 4, values, 0);  // 4 values on a parameter of 3
            g.list->Dispatch(1, 1, 1);
            EXPECT(finish(g));
        }
        printf("4. 4 root constants on a parameter of 3, then one of 1: the program read %u %u %u | %u (11 22 33 | 44); "
               "calls past the end %llu\n", memory[0], memory[1], memory[2],
               memory[3], (unsigned long long)(counter("constant_spills") - spills_before));
        EXPECT(memory[0] == 11 && memory[1] == 22 && memory[2] == 33);
        EXPECT(memory[3] == 44);
        EXPECT(counter("constant_spills") - spills_before >= 1);
    }

    printf("xstest --jobs: %d of %d checks failed\n", g_failed, g_checks);
    return g_failed ? 1 : 0;
}
