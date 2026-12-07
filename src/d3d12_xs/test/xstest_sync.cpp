// xstest --barriers / --sync: the module's barrier translation and its synchronisation, through the console header
// as a title calls them, with the host's debug layer on (XL_D3D_DEBUG=1, set here before the device is made).
//
// --barriers: every barrier shape the module translates (legacy transitions of pool ranges, buffers, textures and
//   depth textures; enhanced texture, buffer and global barriers; SyncTop/BottomOfPipeX) on direct, compute and copy
//   lists. Per group: the host list closes (S_OK), it executes, the GPU finishes, and the debug layer says nothing.
//   Then the decisions the batch makes (cancelled pairs, merged pool barriers, SyncX after a flush) are checked on
//   the host barriers themselves (XsTestBarriers).
// --sync: waits of ours that time out (the present ring), frame points and retirement (a queue slot used again, a
//   queue held for more frames than the ring of points), events of fences with an address, the title's blocking wait,
//   a presenting queue that goes away, and two queues that hand work to each other with memory values (a write before
//   a wait of the same list is done before that wait; control XL_SYNC_IN_ORDER=0 must fail).
// Exit code 0: everything passed. The module's test exports are in xs_test.h.
#include <d3d12_xs.h>
#include <xmem.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

#include "xs_test.h"
#include "xstest_sync_cut.h"
#include "xstest_sync_slow.h"
#include "xstest_sync_draw_ps.h"
#include "xstest_sync_draw_vs.h"

namespace {

int g_checks, g_failed;
void expect(bool ok, const char* what) {
    g_checks++;
    if (!ok) {
        g_failed++;
        printf("  FAIL: %s\n", what);
    }
}
#define HR(what)                                                          \
    do {                                                                  \
        HRESULT hr_ = (what);                                             \
        if (FAILED(hr_)) {                                                \
            printf("  FAILED %#lx: %s (line %d)\n", hr_, #what, __LINE__); \
            return 1;                                                     \
        }                                                                 \
    } while (0)

// The module's test exports (not in the console SDK's import library).
struct Hooks {
    decltype(&XsTestCounter) counter;
    decltype(&XsTestMessageCount) message_count;
    decltype(&XsTestMessage) message;
    decltype(&XsTestBarrierLog) barrier_log;
    decltype(&XsTestBarriers) barriers;
    decltype(&XsTestHostResource) host_resource;
    bool load() {
        HMODULE m = GetModuleHandleW(L"d3d12_xs.dll");
        if (!m) {
            return false;
        }
        counter = (decltype(counter))GetProcAddress(m, "XsTestCounter");
        message_count = (decltype(message_count))GetProcAddress(m, "XsTestMessageCount");
        message = (decltype(message))GetProcAddress(m, "XsTestMessage");
        barrier_log = (decltype(barrier_log))GetProcAddress(m, "XsTestBarrierLog");
        barriers = (decltype(barriers))GetProcAddress(m, "XsTestBarriers");
        host_resource = (decltype(host_resource))GetProcAddress(m, "XsTestHostResource");
        return counter && message_count && message && barrier_log && barriers && host_resource;
    }
} X;

// Messages of the host's debug layer since `from`, printed; their number.
uint32_t messages_since(uint32_t from, const char* what) {
    const uint32_t now = X.message_count();
    for (uint32_t i = from; i < now && i < from + 6; i++) {
        char text[200];
        const int id = X.message(i, text, sizeof text);
        printf("    host #%d (%s): %.180s\n", id, what, text);
    }
    return now - from;
}

const D3D12_COMMAND_LIST_TYPE kTypes[3] = {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                           D3D12_COMMAND_LIST_TYPE_COPY};
const char* const kTypeNames[3] = {"direct", "compute", "copy"};

struct Ctx {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue[3]{};
    ID3D12CommandAllocator* allocator[3]{};
    ID3D12GraphicsCommandList* list[3]{};
    ID3D12Fence* fence = nullptr;
    UINT64 value = 0;
    HANDLE event = nullptr;
    ID3D12Resource* scratch_from = nullptr;   // two buffers for a copy: host work between barriers
    ID3D12Resource* scratch_to = nullptr;
};

int make_device(Ctx& c) {
    SetEnvironmentVariableW(L"XL_D3D_DEBUG", L"1");
    D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION memory{};
    D3D12ConfigureVirtualMemoryX(&memory);
    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    HR(D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&c.device)));
    if (!X.load()) {
        printf("  FAILED: d3d12_xs.dll has no test exports (XsTest*)\n");
        return 1;
    }
    for (int t = 0; t < 3; t++) {
        D3D12XBOX_COMMAND_QUEUE_DESC qd{};
        qd.Type = kTypes[t];
        HR(c.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&c.queue[t])));
        HR(c.device->CreateCommandAllocator(kTypes[t], IID_GRAPHICS_PPV_ARGS(&c.allocator[t])));
        D3D12XBOX_COMMAND_LIST_DESC ld{};
        ld.Type = kTypes[t];
        HR(c.device->CreateCommandListX(&ld, c.allocator[t], nullptr, IID_GRAPHICS_PPV_ARGS(&c.list[t])));
        HR(c.list[t]->Close());
    }
    HR(c.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&c.fence)));
    c.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return 0;
}

D3D12_RESOURCE_DESC buffer_desc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

// Waits (bounded) until the GPU has done everything submitted to `queue` so far.
// Bounded generously: on a busy PC (an Idle-priority build, another process on the GPU) this process may get no
// processor or GPU time for seconds; the checks wait for states, they never assume how fast they come.
bool finish(Ctx& c, ID3D12CommandQueue* queue, DWORD ms = 30000) {
    queue->Signal(c.fence, ++c.value);
    const ULONGLONG until = GetTickCount64() + ms;
    while (c.fence->GetCompletedValue() < c.value && GetTickCount64() < until) {
        c.fence->SetEventOnCompletion(c.value, c.event);
        WaitForSingleObject(c.event, 50);
    }
    return c.fence->GetCompletedValue() >= c.value;
}

// One group of barriers on a list of type t: recorded, closed, executed, finished; the debug layer silent.
void group(Ctx& c, int t, const char* what, const std::function<void(ID3D12GraphicsCommandList7*)>& record) {
    const uint32_t from = X.message_count();
    c.allocator[t]->Reset();
    c.list[t]->Reset(c.allocator[t], nullptr);
    ID3D12GraphicsCommandList7* l7 = nullptr;
    c.list[t]->QueryInterface(IID_GRAPHICS_PPV_ARGS(&l7));
    record(l7);
    l7->Release();
    const HRESULT closed = c.list[t]->Close();
    bool done = false;
    if (SUCCEEDED(closed)) {
        ID3D12CommandList* lists[1] = {c.list[t]};
        c.queue[t]->ExecuteCommandLists(1, lists);
        done = finish(c, c.queue[t]);
    }
    if (FAILED(closed)) {
        // A host list whose Close failed is not used again (nor its allocator): fresh ones for the next group.
        c.list[t]->Release();
        c.allocator[t]->Release();
        c.device->CreateCommandAllocator(kTypes[t], IID_GRAPHICS_PPV_ARGS(&c.allocator[t]));
        D3D12XBOX_COMMAND_LIST_DESC ld{};
        ld.Type = kTypes[t];
        c.device->CreateCommandListX(&ld, c.allocator[t], nullptr, IID_GRAPHICS_PPV_ARGS(&c.list[t]));
        c.list[t]->Close();
    }
    const uint32_t said = messages_since(from, what);
    char line[300];
    sprintf_s(line, "%s on a %s list: Close %#lx, executed and finished %s, %u host messages", what, kTypeNames[t],
              (unsigned long)closed, done ? "yes" : "NO", said);
    expect(SUCCEEDED(closed) && done && said == 0, line);
    if (SUCCEEDED(closed) && done && said == 0) {
        printf("  ok: %s on a %s list\n", what, kTypeNames[t]);
    }
}

void transition(ID3D12GraphicsCommandList7* l, ID3D12Resource* r, UINT before, UINT after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = (D3D12_RESOURCE_STATES)before;
    b.Transition.StateAfter = (D3D12_RESOURCE_STATES)after;
    l->ResourceBarrier(1, &b);
}
void uav(ID3D12GraphicsCommandList7* l, ID3D12Resource* r) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    l->ResourceBarrier(1, &b);
}
void texture(ID3D12GraphicsCommandList7* l, ID3D12Resource* r, UINT sb, UINT sa, UINT ab, UINT aa, UINT lb, UINT la,
             UINT flags = 0) {
    D3D12_TEXTURE_BARRIER b{};
    b.SyncBefore = (D3D12_BARRIER_SYNC)sb;
    b.SyncAfter = (D3D12_BARRIER_SYNC)sa;
    b.AccessBefore = (D3D12_BARRIER_ACCESS)ab;
    b.AccessAfter = (D3D12_BARRIER_ACCESS)aa;
    b.LayoutBefore = (D3D12_BARRIER_LAYOUT)lb;
    b.LayoutAfter = (D3D12_BARRIER_LAYOUT)la;
    b.pResource = r;
    b.Subresources.IndexOrFirstMipLevel = 0xFFFFFFFF;
    b.Flags = (D3D12_TEXTURE_BARRIER_FLAGS)flags;
    D3D12_BARRIER_GROUP g{};
    g.Type = D3D12_BARRIER_TYPE_TEXTURE;
    g.NumBarriers = 1;
    g.pTextureBarriers = &b;
    l->Barrier(1, &g);
}
void buffer(ID3D12GraphicsCommandList7* l, ID3D12Resource* r, UINT sb, UINT sa, UINT ab, UINT aa) {
    D3D12_BUFFER_BARRIER b{(D3D12_BARRIER_SYNC)sb, (D3D12_BARRIER_SYNC)sa, (D3D12_BARRIER_ACCESS)ab,
                           (D3D12_BARRIER_ACCESS)aa, r, 0, UINT64_MAX};
    D3D12_BARRIER_GROUP g{};
    g.Type = D3D12_BARRIER_TYPE_BUFFER;
    g.NumBarriers = 1;
    g.pBufferBarriers = &b;
    l->Barrier(1, &g);
}
void global(ID3D12GraphicsCommandList7* l, UINT sb, UINT sa, UINT ab, UINT aa) {
    D3D12_GLOBAL_BARRIER b{(D3D12_BARRIER_SYNC)sb, (D3D12_BARRIER_SYNC)sa, (D3D12_BARRIER_ACCESS)ab, (D3D12_BARRIER_ACCESS)aa};
    D3D12_BARRIER_GROUP g{};
    g.Type = D3D12_BARRIER_TYPE_GLOBAL;
    g.NumBarriers = 1;
    g.pGlobalBarriers = &b;
    l->Barrier(1, &g);
}
void sync_x(ID3D12GraphicsCommandList7* l, bool bottom, UINT flags) {
    ID3D12GraphicsCommandList6* l6 = nullptr;
    l->QueryInterface(IID_GRAPHICS_PPV_ARGS(&l6));
    if (bottom) {
        l6->SyncBottomOfPipeX((D3D12XBOX_SYNC_FLAGS)flags, D3D12XBOX_SYNC_CONTROL_FLAG_NONE, 0, 0);
    } else {
        l6->SyncTopOfPipeX((D3D12XBOX_SYNC_FLAGS)flags, D3D12XBOX_SYNC_CONTROL_FLAG_NONE, 0, 0);
    }
    l6->Release();
}

// Barrier shorthands (the PC's values; the console header has the same).
const UINT S_ALL = D3D12_BARRIER_SYNC_ALL, S_DRAW = D3D12_BARRIER_SYNC_DRAW, S_CS = D3D12_BARRIER_SYNC_COMPUTE_SHADING,
           S_PS = D3D12_BARRIER_SYNC_PIXEL_SHADING, S_NPS = D3D12_BARRIER_SYNC_NON_PIXEL_SHADING,
           S_DS = D3D12_BARRIER_SYNC_DEPTH_STENCIL, S_RT = D3D12_BARRIER_SYNC_RENDER_TARGET, S_COPY = D3D12_BARRIER_SYNC_COPY,
           S_ALLSH = D3D12_BARRIER_SYNC_ALL_SHADING, S_VS = D3D12_BARRIER_SYNC_VERTEX_SHADING, S_NONE = D3D12_BARRIER_SYNC_NONE;
const UINT A_COMMON = D3D12_BARRIER_ACCESS_COMMON, A_UAV = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
           A_SRV = D3D12_BARRIER_ACCESS_SHADER_RESOURCE, A_RT = D3D12_BARRIER_ACCESS_RENDER_TARGET,
           A_DSW = D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, A_DSR = D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ,
           A_CD = D3D12_BARRIER_ACCESS_COPY_DEST, A_CS = D3D12_BARRIER_ACCESS_COPY_SOURCE,
           A_VB = D3D12_BARRIER_ACCESS_VERTEX_BUFFER, A_CB = D3D12_BARRIER_ACCESS_CONSTANT_BUFFER,
           A_NONE = D3D12_BARRIER_ACCESS_NO_ACCESS;
const UINT L_COMMON = D3D12_BARRIER_LAYOUT_COMMON, L_RT = D3D12_BARRIER_LAYOUT_RENDER_TARGET,
           L_UAV = D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, L_DSW = D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE,
           L_DSR = D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ, L_SR = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE,
           L_CS = D3D12_BARRIER_LAYOUT_COPY_SOURCE, L_DQ_UAV = D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS,
           L_CQ_UAV = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS,
           L_CQ_SR = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE, L_CQ_COMMON = D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON;
// The console's own layouts (d3d12_xs.h): 30 VIDEO_QUEUE_COMMON, 31 PRESENT, 32 DIRECT_QUEUE_GENERIC_READ_COMPUTE_...
const UINT L_X_VIDEO_COMMON = 30, L_X_PRESENT = 31, L_X_GENERIC_READ_CQ = 32;

}  // namespace

int barrier_tests() {
    printf("xstest --barriers: every translated barrier shape on direct, compute and copy lists, debug layer on\n");
    Ctx c;
    if (make_device(c)) {
        return 1;
    }
    ID3D12Device10* device10 = nullptr;
    HR(c.device->QueryInterface(IID_GRAPHICS_PPV_ARGS(&device10)));

    // A pool of the title's (xmem section, pinned by the module): its ranges are one host buffer.
    const size_t kPool = 32u << 20;
    char* pool = (char*)XMemVirtualAlloc(nullptr, kPool, 0x20003000, 0x183, 0x22004);
    expect(pool != nullptr, "a pool from XMemVirtualAlloc");
    if (!pool) {
        return 1;
    }
    ID3D12Resource* range[2]{};
    D3D12_RESOURCE_DESC rd = buffer_desc(1 << 20, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    for (int i = 0; i < 2; i++) {
        HR(c.device->CreatePlacedResourceX((D3D12_GPU_VIRTUAL_ADDRESS)(pool + (i << 20)), &rd, D3D12_RESOURCE_STATE_COMMON,
                                           nullptr, IID_GRAPHICS_PPV_ARGS(&range[i])));
    }
    expect(X.host_resource(range[0]) && X.host_resource(range[0]) == X.host_resource(range[1]),
           "two ranges of the pool are the pool's one host buffer");

    D3D12_HEAP_PROPERTIES gpu{};
    gpu.Type = D3D12_HEAP_TYPE_DEFAULT;
    // Committed buffers (host buffers of ours): one to transition, two for copies between barrier groups.
    ID3D12Resource* plain = nullptr;
    HR(c.device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                         IID_GRAPHICS_PPV_ARGS(&plain)));
    D3D12_RESOURCE_DESC sd = buffer_desc(65536, D3D12_RESOURCE_FLAG_NONE);
    HR(c.device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                         IID_GRAPHICS_PPV_ARGS(&c.scratch_from)));
    HR(c.device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                         IID_GRAPHICS_PPV_ARGS(&c.scratch_to)));
    auto work = [&](ID3D12GraphicsCommandList7* l) { l->CopyBufferRegion(c.scratch_to, 0, c.scratch_from, 0, 256); };

    // Textures: a render target in legacy states and one with layouts; depth (with unordered access, as the title asks
    // for it) in legacy states and with layouts.
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = 256;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource *target = nullptr, *target_l = nullptr, *depth = nullptr, *depth_l = nullptr;
    HR(c.device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                         IID_GRAPHICS_PPV_ARGS(&target)));
    D3D12_RESOURCE_DESC1 td1{};
    memcpy(&td1, &td, sizeof td);
    HR(device10->CreateCommittedResource3(&gpu, D3D12_HEAP_FLAG_NONE, &td1, D3D12_BARRIER_LAYOUT_RENDER_TARGET, nullptr,
                                          nullptr, 0, nullptr, IID_GRAPHICS_PPV_ARGS(&target_l)));
    td.Format = DXGI_FORMAT_D32_FLOAT;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_CLEAR_VALUE dclear{};
    dclear.Format = DXGI_FORMAT_D32_FLOAT;
    dclear.DepthStencil.Depth = 1.0f;
    HR(c.device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dclear,
                                         IID_GRAPHICS_PPV_ARGS(&depth)));
    memcpy(&td1, &td, sizeof td);
    HR(device10->CreateCommittedResource3(&gpu, D3D12_HEAP_FLAG_NONE, &td1, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, &dclear,
                                          nullptr, 0, nullptr, IID_GRAPHICS_PPV_ARGS(&depth_l)));
    {
        // The module initialises placed targets on a queue of its own; let that land before the groups.
        const uint32_t from = X.message_count();
        finish(c, c.queue[0]);
        messages_since(from, "set-up");
    }

    // --- Pool ranges: legacy transitions (they become buffer barriers on the pool's buffer) -----------------------
    struct State { UINT state; const char* name; };
    const State states[] = {{0x1, "VERTEX_AND_CONSTANT_BUFFER"}, {0x2, "INDEX_BUFFER"}, {0x8, "UNORDERED_ACCESS"},
                            {0x40, "NON_PIXEL_SHADER_RESOURCE"}, {0x80, "PIXEL_SHADER_RESOURCE"},
                            {0xC0, "ALL_SHADER_RESOURCE"}, {0x200, "INDIRECT_ARGUMENT"}, {0x400, "COPY_DEST"},
                            {0x800, "COPY_SOURCE"}, {0xAC3, "GENERIC_READ"}, {0x100, "STREAM_OUT"}};
    for (int t = 0; t < 3; t++) {
        for (const State& s : states) {
            char what[120];
            sprintf_s(what, "pool range COMMON -> %s -> UNORDERED_ACCESS -> COMMON", s.name);
            group(c, t, what, [&](ID3D12GraphicsCommandList7* l) {
                transition(l, range[0], 0, s.state);
                work(l);
                transition(l, range[0], s.state, 0x8);
                work(l);
                transition(l, range[0], 0x8, 0);
                work(l);
            });
        }
        group(c, t, "two pool ranges merged into one buffer barrier (UAV -> COMMON, UAV -> GENERIC_READ)",
              [&](ID3D12GraphicsCommandList7* l) {
                  transition(l, range[0], 0, 0x8);
                  transition(l, range[1], 0, 0x8);
                  work(l);
                  transition(l, range[0], 0x8, 0);
                  transition(l, range[1], 0x8, 0xAC3);
                  work(l);
                  transition(l, range[1], 0xAC3, 0);
              });
        // The title's own enhanced buffer barriers on pool ranges, shapes valid on this list type.
        group(c, t, "pool range enhanced buffer barriers", [&](ID3D12GraphicsCommandList7* l) {
            if (t == 2) {
                buffer(l, range[0], S_COPY, S_COPY, A_CD, A_CS);
                buffer(l, range[1], S_ALL, S_COPY, A_COMMON, A_CD);
                work(l);
            } else {
                buffer(l, range[0], S_CS, S_CS, A_UAV, A_SRV);
                buffer(l, range[1], S_ALL, S_CS, A_COMMON, A_UAV);
                work(l);
                buffer(l, range[0], S_CS | (t == 0 ? S_VS : 0), S_COPY, A_SRV | (t == 0 ? A_VB : 0), A_CD);
            }
        });
    }

    // --- A buffer of ours (a host buffer of its own): legacy transitions as they are ----------------------------------
    for (int t = 0; t < 3; t++) {
        for (const State& s : states) {
            if (t == 2 && s.state != 0x400 && s.state != 0x800) {
                continue;   // copy lists know COMMON and the copy states only (the module drops the others there)
            }
            char what[120];
            sprintf_s(what, "buffer of ours COMMON -> %s -> COMMON", s.name);
            group(c, t, what, [&](ID3D12GraphicsCommandList7* l) {
                transition(l, plain, 0, s.state);
                work(l);
                transition(l, plain, s.state, 0);
            });
        }
        group(c, t, "UAV barrier on a buffer of ours, on a pool range, and a null one", [&](ID3D12GraphicsCommandList7* l) {
            if (t == 2) {
                return;
            }
            uav(l, plain);
            uav(l, range[0]);
            uav(l, nullptr);
        });
    }

    // --- Textures in legacy states --------------------------------------------------------------------------------
    group(c, 0, "render target COMMON -> RT -> PS|NPS -> UAV -> COPY_SOURCE -> PRESENT -> COMMON",
          [&](ID3D12GraphicsCommandList7* l) {
              transition(l, target, 0, 0x4);
              work(l);
              transition(l, target, 0x4, 0xC0);
              work(l);
              transition(l, target, 0xC0, 0x8);
              uav(l, target);
              work(l);
              transition(l, target, 0x8, 0x800);
              work(l);
              transition(l, target, 0x800, 0x100000);   // the console's PRESENT
              work(l);
              transition(l, target, 0x100000, 0);
          });
    group(c, 0, "render target RT -> SRV -> RT with nothing between (an inverse pair)", [&](ID3D12GraphicsCommandList7* l) {
        transition(l, target, 0, 0x4);
        work(l);
        transition(l, target, 0x4, 0xC0);
        transition(l, target, 0xC0, 0x4);
        work(l);
        transition(l, target, 0x4, 0);
    });
    group(c, 1, "texture COMMON -> UAV -> NPS -> COMMON", [&](ID3D12GraphicsCommandList7* l) {
        transition(l, target, 0, 0x8);
        uav(l, target);
        work(l);
        transition(l, target, 0x8, 0x40);
        work(l);
        transition(l, target, 0x40, 0);
    });
    group(c, 2, "texture COMMON -> COPY_SOURCE -> COMMON", [&](ID3D12GraphicsCommandList7* l) {
        transition(l, target, 0, 0x800);
        work(l);
        transition(l, target, 0x800, 0);
    });
    // Depth in legacy states, with the title's unordered access (the host's depth has none).
    group(c, 0, "depth DEPTH_WRITE -> UNORDERED_ACCESS -> DEPTH_WRITE (+ UAV barrier)", [&](ID3D12GraphicsCommandList7* l) {
        transition(l, depth, 0x10, 0x8);
        work(l);
        uav(l, depth);
        work(l);
        transition(l, depth, 0x8, 0x10);
        work(l);
    });
    group(c, 0, "depth DEPTH_WRITE -> DEPTH_READ|PS -> DEPTH_WRITE", [&](ID3D12GraphicsCommandList7* l) {
        transition(l, depth, 0x10, 0xA0);
        work(l);
        transition(l, depth, 0xA0, 0x10);
        work(l);
    });
    group(c, 0, "depth DEPTH_WRITE -> UNORDERED_ACCESS (left there for a compute list)", [&](ID3D12GraphicsCommandList7* l) {
        transition(l, depth, 0x10, 0x8);
        work(l);
    });
    group(c, 1, "depth in UNORDERED_ACCESS: UAV barrier, UAV -> NPS -> UAV", [&](ID3D12GraphicsCommandList7* l) {
        uav(l, depth);
        work(l);
        transition(l, depth, 0x8, 0x40);
        work(l);
        transition(l, depth, 0x40, 0x8);
        work(l);
    });
    group(c, 0, "depth UNORDERED_ACCESS -> DEPTH_WRITE", [&](ID3D12GraphicsCommandList7* l) {
        transition(l, depth, 0x8, 0x10);
        work(l);
    });

    // --- Enhanced texture barriers ----------------------------------------------------------------------------------
    group(c, 0, "render target (layouts) RT -> SR -> RT pair, RT -> PRESENT(31) -> RT, RT -> 32 -> RT",
          [&](ID3D12GraphicsCommandList7* l) {
              texture(l, target_l, S_RT, S_PS, A_RT, A_SRV, L_RT, L_SR);
              texture(l, target_l, S_PS, S_RT, A_SRV, A_RT, L_SR, L_RT);
              work(l);
              texture(l, target_l, S_RT, S_ALL, A_RT, A_COMMON, L_RT, L_X_PRESENT);
              work(l);
              texture(l, target_l, S_ALL, S_RT, A_COMMON, A_RT, L_X_PRESENT, L_RT);
              work(l);
              texture(l, target_l, S_RT, S_PS | S_CS, A_RT, A_SRV, L_RT, L_X_GENERIC_READ_CQ);
              work(l);
              texture(l, target_l, S_PS | S_CS, S_RT, A_SRV, A_RT, L_X_GENERIC_READ_CQ, L_RT);
              work(l);
              texture(l, target_l, S_RT, S_ALL, A_RT, A_COMMON, L_RT, L_X_VIDEO_COMMON);
              work(l);
              texture(l, target_l, S_ALL, S_RT, A_COMMON, A_RT, L_X_VIDEO_COMMON, L_RT);
              work(l);
              texture(l, target_l, S_RT, S_ALL, A_RT, A_COMMON, L_RT, L_COMMON);
          });
    group(c, 1, "texture (layouts) COMMON -> COMPUTE_QUEUE_UAV -> COMPUTE_QUEUE_SR -> COMMON", [&](ID3D12GraphicsCommandList7* l) {
        texture(l, target_l, S_NONE, S_CS, A_NONE, A_UAV, L_COMMON, L_CQ_UAV);
        work(l);
        texture(l, target_l, S_CS, S_CS, A_UAV, A_SRV, L_CQ_UAV, L_CQ_SR);
        work(l);
        texture(l, target_l, S_CS, S_ALL, A_SRV, A_COMMON, L_CQ_SR, L_COMMON);
    });
    group(c, 2, "texture (layouts) in COMMON: copy access barriers", [&](ID3D12GraphicsCommandList7* l) {
        texture(l, target_l, S_ALL, S_COPY, A_COMMON, A_CS, L_COMMON, L_COMMON);
        work(l);
        texture(l, target_l, S_COPY, S_ALL, A_CS, A_COMMON, L_COMMON, L_COMMON);
        work(l);
    });
    group(c, 0, "texture (layouts) COMMON -> RT", [&](ID3D12GraphicsCommandList7* l) {
        texture(l, target_l, S_ALL, S_RT, A_COMMON, A_RT, L_COMMON, L_RT);
        work(l);
    });
    // Depth with layouts: the title's DS_WRITE <-> UAV around compute writes to depth, from a direct list, and its
    // sync barrier on a compute list while the depth is in the UAV layout.
    group(c, 0, "depth (layouts) DSW -> UAV (sync COMPUTE_SHADING) -> DSW", [&](ID3D12GraphicsCommandList7* l) {
        texture(l, depth_l, S_DS, S_CS, A_DSW, A_UAV, L_DSW, L_UAV);
        work(l);
        texture(l, depth_l, S_CS, S_CS, A_UAV, A_UAV, L_UAV, L_UAV);
        work(l);
        texture(l, depth_l, S_CS, S_DS, A_UAV, A_DSW, L_UAV, L_DSW);
        work(l);
    });
    group(c, 0, "depth (layouts) DSW -> DIRECT_QUEUE_UAV (sync NON_PIXEL_SHADING) -> DSW", [&](ID3D12GraphicsCommandList7* l) {
        texture(l, depth_l, S_DS, S_NPS, A_DSW, A_UAV, L_DSW, L_DQ_UAV);
        work(l);
        texture(l, depth_l, S_NPS, S_DS, A_UAV, A_DSW, L_DQ_UAV, L_DSW);
        work(l);
    });
    group(c, 0, "depth (layouts) DSW -> DEPTH_READ -> DSW", [&](ID3D12GraphicsCommandList7* l) {
        texture(l, depth_l, S_DS, S_DS, A_DSW, A_DSR, L_DSW, L_DSR);
        work(l);
        texture(l, depth_l, S_DS, S_DS, A_DSR, A_DSW, L_DSR, L_DSW);
        work(l);
    });
    group(c, 0, "depth (layouts) DSW -> UAV (left there for a compute list)", [&](ID3D12GraphicsCommandList7* l) {
        texture(l, depth_l, S_DS, S_CS, A_DSW, A_UAV, L_DSW, L_UAV);
        work(l);
    });
    group(c, 1, "depth (layouts) in UAV: a sync barrier UAV -> UAV on a compute list", [&](ID3D12GraphicsCommandList7* l) {
        texture(l, depth_l, S_CS, S_CS, A_UAV, A_UAV, L_UAV, L_UAV);
        work(l);
    });
    group(c, 0, "depth (layouts) UAV -> DSW", [&](ID3D12GraphicsCommandList7* l) {
        texture(l, depth_l, S_CS, S_DS, A_UAV, A_DSW, L_UAV, L_DSW);
        work(l);
    });

    // --- Global barriers and SyncTop/BottomOfPipeX ------------------------------------------------------------------
    for (int t = 0; t < 3; t++) {
        group(c, t, "global barriers (merged) and SyncX partial flushes after work", [&](ID3D12GraphicsCommandList7* l) {
            if (t == 2) {
                global(l, S_COPY, S_COPY, A_CD, A_CS);
                global(l, S_ALL, S_COPY, A_COMMON, A_CD);
            } else {
                global(l, S_CS, S_CS, A_UAV, A_UAV);
                global(l, S_ALL, S_CS, A_COMMON, A_SRV);
            }
            work(l);
            sync_x(l, true, D3D12XBOX_SYNC_FLAG_CS_PARTIAL_FLUSH);
            work(l);
            sync_x(l, false, D3D12XBOX_SYNC_FLAG_PS_PARTIAL_FLUSH | D3D12XBOX_SYNC_FLAG_VS_PARTIAL_FLUSH);
            work(l);
            sync_x(l, true, D3D12XBOX_SYNC_FLAG_IDLE);
        });
    }

    // --- The batch's decisions, on the host barriers themselves -----------------------------------------------------
    XsBarrierRecord rec[64];
    auto host_barriers = [&](int t, const std::function<void(ID3D12GraphicsCommandList7*)>& record) {
        c.allocator[t]->Reset();
        c.list[t]->Reset(c.allocator[t], nullptr);
        ID3D12GraphicsCommandList7* l7 = nullptr;
        c.list[t]->QueryInterface(IID_GRAPHICS_PPV_ARGS(&l7));
        X.barrier_log(1);
        record(l7);
        c.list[t]->Close();
        const uint32_t n = X.barriers(rec, 64);
        X.barrier_log(0);
        l7->Release();
        ID3D12CommandList* lists[1] = {c.list[t]};
        c.queue[t]->ExecuteCommandLists(1, lists);
        finish(c, c.queue[t]);
        return n;
    };
    // Finding 8: a SyncX partial flush first in a list (earlier lists of the batch may have written) and one after a
    // flush of resource barriers are global barriers on the host.
    {
        const uint64_t before = X.counter("sync_pipe_barriers");
        uint32_t n = host_barriers(0, [&](ID3D12GraphicsCommandList7* l) { sync_x(l, true, D3D12XBOX_SYNC_FLAG_CS_PARTIAL_FLUSH); });
        bool global_out = false;
        for (uint32_t i = 0; i < n; i++) global_out |= rec[i].kind == 4;
        printf("  SyncBottomOfPipeX(CS partial flush) first in a list: %u host barriers, global %s\n", n, global_out ? "yes" : "no");
        expect(global_out && X.counter("sync_pipe_barriers") == before + 1,
               "a SyncX partial flush first in a list is a host global barrier (finding 8)");
        n = host_barriers(0, [&](ID3D12GraphicsCommandList7* l) {
            work(l);                                   // work that the SyncX below must order
            transition(l, target, 0, 0x800);           // a legacy texture transition, pending
            texture(l, target_l, S_ALL, S_RT, A_COMMON, A_RT, L_COMMON, L_RT);   // flushes the legacy one first
            sync_x(l, true, D3D12XBOX_SYNC_FLAG_CS_PARTIAL_FLUSH);
            work(l);
            transition(l, target, 0x800, 0);
            texture(l, target_l, S_RT, S_ALL, A_RT, A_COMMON, L_RT, L_COMMON);
        });
        global_out = false;
        for (uint32_t i = 0; i < n; i++) global_out |= rec[i].kind == 4;
        printf("  SyncX after work and a flush of resource barriers: %u host barriers, global %s\n", n, global_out ? "yes" : "no");
        expect(global_out, "a SyncX partial flush after a flush of resource barriers still orders the work before it (finding 8)");
    }
    // Finding 9a: an inverse pair whose first side has NO_ACCESS is not cancelled: one barrier from its before to the
    // second's after.
    {
        const uint32_t n = host_barriers(0, [&](ID3D12GraphicsCommandList7* l) {
            texture(l, target_l, S_NONE, S_PS, A_NONE, A_SRV, L_COMMON, L_SR);
            texture(l, target_l, S_PS, S_ALL, A_SRV, A_COMMON, L_SR, L_COMMON);
            work(l);
        });
        int found = -1;
        for (uint32_t i = 0; i < n; i++) {
            if (rec[i].kind == 6) found = (int)i;
        }
        printf("  pair NO_ACCESS/COMMON -> SR -> COMMON/COMMON: %u host barriers%s\n", n, found >= 0 ? "" : " (cancelled)");
        expect(found >= 0 && rec[found].layout_before == (int)L_COMMON && rec[found].layout_after == (int)L_COMMON &&
                   rec[found].access_after == A_COMMON && rec[found].sync_after == S_ALL,
               "an inverse pair with NO_ACCESS on its first side becomes one barrier to the second's after (finding 9)");
    }
    // Finding 9b: the union of pool barriers keeps ACCESS_COMMON (all accesses) when one side has it.
    {
        const uint32_t n = host_barriers(1, [&](ID3D12GraphicsCommandList7* l) {
            transition(l, range[0], 0, 0x8);
            transition(l, range[1], 0, 0x8);
            work(l);
            transition(l, range[0], 0x8, 0);        // UAV -> COMMON: everything after
            transition(l, range[1], 0x8, 0x40);     // UAV -> NPS
            work(l);
            transition(l, range[1], 0x40, 0);
        });
        int merged = -1;
        for (uint32_t i = 0; i < n; i++) {
            if (rec[i].kind == 5 && rec[i].access_before == A_UAV) merged = (int)i;
        }
        printf("  two pool ranges UAV -> COMMON and UAV -> NPS: access after %#x\n", merged >= 0 ? rec[merged].access_after : 0xdead);
        expect(merged >= 0 && rec[merged].access_after == A_COMMON,
               "merged pool barrier: COMMON on one side stays COMMON (finding 9)");
    }
    // Finding 1: what the module makes of the shapes it adapts (no graphics access on compute lists, depth sync).
    {
        const uint32_t n = host_barriers(1, [&](ID3D12GraphicsCommandList7* l) {
            transition(l, range[0], 0, 0xAC3);
            work(l);
            transition(l, range[0], 0xAC3, 0);
        });
        bool graphics = false;
        for (uint32_t i = 0; i < n; i++) {
            graphics |= rec[i].kind == 5 && ((rec[i].access_before | rec[i].access_after) & (A_VB | D3D12_BARRIER_ACCESS_INDEX_BUFFER));
        }
        expect(n > 0 && !graphics, "pool barriers on compute lists name no vertex or index buffer access (finding 1b)");
    }

    // Everything back.
    finish(c, c.queue[0]);
    for (ID3D12Resource* r : {range[0], range[1], plain, c.scratch_from, c.scratch_to, target, target_l, depth, depth_l}) {
        r->Release();
    }
    VirtualFree(pool, 0, MEM_RELEASE);   // the module lets go of the pool's heap first (after a drain)
    for (int t = 0; t < 3; t++) {
        c.list[t]->Release();
        c.allocator[t]->Release();
        c.queue[t]->Release();
    }
    c.fence->Release();
    device10->Release();
    c.device->Release();
    CloseHandle(c.event);
    printf("xstest --barriers: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 4 : 0;
}

namespace {
// An empty direct list executed on `queue`: work for that queue's next frame point.
void execute_empty(Ctx& c, ID3D12CommandQueue* queue) {
    c.allocator[0]->Reset();
    c.list[0]->Reset(c.allocator[0], nullptr);
    c.list[0]->Close();
    ID3D12CommandList* lists[1] = {c.list[0]};
    queue->ExecuteCommandLists(1, lists);
}
ID3D12CommandQueue* direct_queue(Ctx& c) {
    D3D12XBOX_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* q = nullptr;
    c.device->CreateCommandQueueX(&qd, IID_GRAPHICS_PPV_ARGS(&q));
    return q;
}
struct Signaller {   // a CPU signal of `fence` to `value` after `ms`, from another thread (the title's other thread)
    ID3D12Fence* fence;
    UINT64 value;
    DWORD ms;
    HANDLE thread = nullptr;
    static DWORD WINAPI run(void* p) {
        Signaller* s = (Signaller*)p;
        Sleep(s->ms);
        s->fence->Signal(s->value);
        return 0;
    }
    void start() { thread = CreateThread(nullptr, 0, run, this, 0, nullptr); }
    void join() {
        if (thread) {
            WaitForSingleObject(thread, 10000);
            CloseHandle(thread);
            thread = nullptr;
        }
    }
};
double ms_since(ULONGLONG from) { return (double)(GetTickCount64() - from); }
// XSTEST_SYNC_CASES=ring,gone,slot,held,event,handoff,handoff_work,handoff_mid,targets_cut,slow_producer,ahead,
// cpu_written,title_fence: only those
// cases (comma separated; default: all; matched as substrings, so "handoff_mid" also runs "handoff").
bool want(const char* name) {
    char list[128];
    if (!GetEnvironmentVariableA("XSTEST_SYNC_CASES", list, sizeof list)) {
        return true;
    }
    return strstr(list, name) != nullptr;
}
// --- Gates that do not open (branch gatefix, README "Gates that do not open"): a slow producer, and a consumer three
// frames ahead of a producer. A gate is signalled only when its comparison holds: the consumer reads the producer's final
// words, exactly, however long the producer runs (no gate opened late). Control XL_GATE_LEGACY_OPEN=1 (the old open
// 500 ms after the gate's SUBMISSION) must fail both: the consumer reads the producer's words while they are still
// being computed. The producer: one-thread LCG dispatches of about 50 ms each (calibrated here), one per submission
// (CONTRIBUTING.md: each submission well under 250 ms).
// The LCG of slow_cs, n steps at once (an affine map mod 2^32, by squaring): x -> a x + c.
uint32_t lcg_steps(uint32_t x, uint32_t n) {
    uint32_t a = 1664525u, c = 1013904223u, ra = 1, rc = 0;   // (ra, rc): the steps taken so far
    for (; n; n >>= 1) {
        if (n & 1) {
            rc = a * rc + c;
            ra = a * ra;
        }
        c = a * c + c;
        a = a * a;
    }
    return ra * x + rc;
}
struct Stalls {
    uint64_t slow, starved, cycle, ends;
    Stalls operator-(const Stalls& o) const { return {slow - o.slow, starved - o.starved, cycle - o.cycle, ends - o.ends}; }
};
Stalls stalls_now() {
    return {X.counter("gate_stalls_slow"), X.counter("gate_stalls_starved"), X.counter("gate_stalls_cycle"),
            X.counter("gate_ends")};
}
struct MemoryWriter {   // the title's CPU writes `value` to `at` after `ms`, from another thread
    volatile UINT64* at;
    UINT64 value;
    DWORD ms;
    HANDLE thread = nullptr;
    static DWORD WINAPI run(void* p) {
        MemoryWriter* w = (MemoryWriter*)p;
        Sleep(w->ms);
        *w->at = w->value;
        return 0;
    }
    void start() { thread = CreateThread(nullptr, 0, run, this, 0, nullptr); }
    void join() {
        if (thread) {
            WaitForSingleObject(thread, 10000);
            CloseHandle(thread);
            thread = nullptr;
        }
    }
};
// Gates whose writer the layer cannot see (audit M1, S4): cpu_written (the title's CPU writes the value 1.5 s later)
// and title_fence (the producer queue first waits for a title fence the CPU signals 1.5 s later). With a short
// XL_GATE_STALL_MS (build.cmd: 100) both are classified STARVED, said, and NOT ended (XL_GATE_STARVED_MS unset): each
// gate opens when its value is there, exactly, never late. Armed (XL_GATE_STARVED_MS=500, build.cmd's control with
// cpu_written) the process must end by name before the write: "ENDING THE PROCESS: gate STARVED".
int gate_stall_cases(Ctx& c) {
    if (!want("cpu_written") && !want("title_fence")) {
        return 0;
    }
    char sv[16];
    const bool short_stall = GetEnvironmentVariableA("XL_GATE_STALL_MS", sv, sizeof sv) && strtoul(sv, nullptr, 10) < 1000;
    ID3D12CommandAllocator* a[2]{};
    HR(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&a[0])));
    HR(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_GRAPHICS_PPV_ARGS(&a[1])));
    auto list = [&](int t) -> ID3D12GraphicsCommandList* {
        D3D12XBOX_COMMAND_LIST_DESC ld{};
        ld.Type = t ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12GraphicsCommandList* l = nullptr;
        c.device->CreateCommandListX(&ld, a[t], nullptr, IID_GRAPHICS_PPV_ARGS(&l));
        return l;
    };
    auto check_case = [&](const char* name, double opened_ms, bool exact, const Stalls& d, uint64_t late_n) {
        printf("  %s: the consumer went on after %.0f ms; STARVED %llu, SLOW %llu, CYCLE %llu, ends %llu, late %llu\n",
               name, opened_ms, (unsigned long long)d.starved, (unsigned long long)d.slow, (unsigned long long)d.cycle,
               (unsigned long long)d.ends, (unsigned long long)late_n);
        expect(exact, "the consumer went on only after the value was there (exact)");
        expect(opened_ms >= 1300, "the consumer waited for the late writer (not opened early)");
        expect(late_n == 0, "no gate opened unsatisfied");
        expect(!d.cycle && !d.ends, "a writer we cannot see is never a CYCLE and ends nothing (XL_GATE_STARVED_MS unset)");
        if (short_stall) {
            expect(d.starved >= 1, "a short stall bound: the gate was classified STARVED (and said)");
        }
    };
    if (want("cpu_written")) {
        static volatile UINT64 value, done;
        value = done = 0;
        ID3D12GraphicsCommandList* l = list(0);
        l->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&value, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 5, D3D12XBOX_WAIT_FLAG_NONE);
        l->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&done, 7, D3D12XBOX_FLUSH_NONE,
                                        D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        HR(l->Close());
        const Stalls before = stalls_now();
        const uint64_t late = X.counter("late_gates");
        MemoryWriter w{&value, 5, 1500};
        const ULONGLONG t0 = GetTickCount64();
        ID3D12CommandList* one[1] = {l};
        c.queue[0]->ExecuteCommandLists(1, one);
        w.start();
        while (done != 7 && GetTickCount64() < t0 + 30000) Sleep(1);
        const double ms = ms_since(t0);
        w.join();
        const bool fin = finish(c, c.queue[0]);
        check_case("CPU-written gate", ms, fin && done == 7 && value == 5, stalls_now() - before,
                   X.counter("late_gates") - late);
        l->Release();
    }
    if (want("title_fence")) {
        static volatile UINT64 flag, done;
        flag = done = 0;
        ID3D12Fence* tf = nullptr;
        HR(c.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&tf)));
        ID3D12GraphicsCommandList* p = list(1);   // the producer: after the title fence, writes the flag
        p->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&flag, 1, D3D12XBOX_FLUSH_NONE,
                                        D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        HR(p->Close());
        ID3D12GraphicsCommandList* q = list(0);   // the consumer
        q->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&flag, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1, D3D12XBOX_WAIT_FLAG_NONE);
        q->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&done, 7, D3D12XBOX_FLUSH_NONE,
                                        D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        HR(q->Close());
        const Stalls before = stalls_now();
        const uint64_t late = X.counter("late_gates");
        Signaller sig{tf, 1, 1500};
        const ULONGLONG t0 = GetTickCount64();
        c.queue[1]->Wait(tf, 1);   // the title's own Wait: the producer stands at a fence we cannot follow
        ID3D12CommandList* one[1] = {p};
        c.queue[1]->ExecuteCommandLists(1, one);
        one[0] = q;
        c.queue[0]->ExecuteCommandLists(1, one);
        sig.start();
        while (done != 7 && GetTickCount64() < t0 + 30000) Sleep(1);
        const double ms = ms_since(t0);
        sig.join();
        const bool fin = finish(c, c.queue[1]) && finish(c, c.queue[0]);
        check_case("producer at a title fence", ms, fin && done == 7 && flag == 1 && tf->GetCompletedValue() == 1,
                   stalls_now() - before, X.counter("late_gates") - late);
        p->Release();
        q->Release();
        tf->Release();
    }
    a[0]->Release();
    a[1]->Release();
    return 0;
}

int gate_slow_cases(Ctx& c) {
    if (!want("slow_producer") && !want("ahead")) {
        return 0;
    }
    char sv[16];
    const DWORD stall_ms = GetEnvironmentVariableA("XL_GATE_STALL_MS", sv, sizeof sv) ? strtoul(sv, nullptr, 10) : 0;
    const bool short_stall = stall_ms && stall_ms < 1000;
    // Two allocations (two host buffers): the producer's queue writes only the first, the consumer's only the second
    // (it reads the first through a root SRV), so that the host's debug layer sees no write of one queue on a
    // resource the other has in flight.
    uint32_t* mem = (uint32_t*)XMemVirtualAlloc(nullptr, 1 << 20, 0x20003000, 0x183, 0x22004);
    uint32_t* mem2 = (uint32_t*)XMemVirtualAlloc(nullptr, 1 << 20, 0x20003000, 0x183, 0x22004);
    expect(mem && mem2, "title memory for the slow producer");
    if (!mem || !mem2) {
        return 1;
    }
    Sleep(300);   // the pool's heap is opened on the module's worker
    volatile uint32_t* chain = mem;      // the producer's words (byte offsets 0, 4, 8, 12; 252: calibration)
    volatile uint32_t* copies = mem2;    // the consumer's copies
    D3D12_ROOT_PARAMETER1 p[4]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 3};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[1].Descriptor = {0, 1, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 2, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    p[3].Descriptor = {0, 3, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1.NumParameters = 4;
    rd.Desc_1_1.pParameters = p;
    ID3DBlob* blob = nullptr;
    HR(D3D12SerializeVersionedRootSignature(&rd, &blob, nullptr));
    ID3D12RootSignature* rs = nullptr;
    HR(c.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs)));
    blob->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = rs;
    cd.CS = {xstest_sync_slow, sizeof xstest_sync_slow};
    ID3D12PipelineState* kernel = nullptr;
    HR(c.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&kernel)));
    auto record = [&](ID3D12GraphicsCommandList* l, uint32_t mode, uint32_t count, uint32_t at) {
        l->SetComputeRootSignature(rs);
        l->SetPipelineState(kernel);
        const uint32_t k[3] = {mode, count, at};
        l->SetComputeRoot32BitConstants(0, 3, k, 0);
        // The producer (mode 0) binds only its words, the consumer (mode 1) writes only its copies.
        volatile uint32_t* own = mode == 0 ? chain : copies;
        l->SetComputeRootUnorderedAccessView(1, (D3D12_GPU_VIRTUAL_ADDRESS)own);
        l->SetComputeRootUnorderedAccessView(2, (D3D12_GPU_VIRTUAL_ADDRESS)own);
        l->SetComputeRootShaderResourceView(3, (D3D12_GPU_VIRTUAL_ADDRESS)chain);
        l->Dispatch(1, 1, 1);
    };
    // One producer step on the compute queue, waited for: its time in ms.
    auto run_one = [&](uint32_t count, uint32_t at) -> double {
        finish(c, c.queue[1]);
        c.allocator[1]->Reset();
        c.list[1]->Reset(c.allocator[1], nullptr);
        record(c.list[1], 0, count, at);
        c.list[1]->Close();
        LARGE_INTEGER f, t0, t1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        ID3D12CommandList* one[1] = {c.list[1]};
        c.queue[1]->ExecuteCommandLists(1, one);
        finish(c, c.queue[1]);
        QueryPerformanceCounter(&t1);
        return (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
    };
    // The pipeline is built on the module's pool (its dispatches are left out until then): run it until it ran.
    bool ready = false;
    for (const ULONGLONG until = GetTickCount64() + 20000; !ready && GetTickCount64() < until; Sleep(20)) {
        chain[63] = 0;
        run_one(1, 252);
        ready = chain[63] == lcg_steps(0, 1) + 253;
    }
    expect(ready, "the slow producer's pipeline runs (and computes the LCG as the CPU does)");
    // Calibrate: about 50 ms per dispatch (the best of three, so that a busy GPU does not make the steps too short).
    double best = 1e9;
    for (int i = 0; i < 3; i++) {
        const double ms = run_one(1u << 20, 252);
        best = ms < best ? ms : best;
    }
    uint64_t steps = (uint64_t)((double)(1u << 20) * 50.0 / (best > 0.05 ? best : 0.05));
    steps = steps < (1u << 16) ? (1u << 16) : steps > (1u << 28) ? (1u << 28) : steps;
    const uint32_t k = (uint32_t)steps;
    printf("  gates: one producer step of %u LCG iterations (%.2f ms per 2^20)\n", k, best);
    ID3D12CommandAllocator *pa = nullptr, *da = nullptr;
    HR(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_GRAPHICS_PPV_ARGS(&pa)));
    HR(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&da)));
    D3D12XBOX_COMMAND_LIST_DESC pld{}, dld{};
    pld.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    dld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const int kMaxLists = 40;
    ID3D12GraphicsCommandList* pl[kMaxLists]{};
    ID3D12GraphicsCommandList* dl[3]{};
    auto release_lists = [&] {
        for (auto*& l : pl) {
            if (l) l->Release();
            l = nullptr;
        }
        for (auto*& l : dl) {
            if (l) l->Release();
            l = nullptr;
        }
        pa->Reset();
        da->Reset();
    };
    auto write64 = [](ID3D12GraphicsCommandList* l, volatile UINT64* at, UINT64 v) {
        l->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)at, v, D3D12XBOX_FLUSH_NONE,
                                        D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
    };
    auto wait64 = [](ID3D12GraphicsCommandList* l, volatile UINT64* at, UINT64 v) {
        l->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)at, D3D12_COMPARISON_FUNC_GREATER_EQUAL, v, D3D12XBOX_WAIT_FLAG_NONE);
    };

    // slow_producer: 40 producer steps (about 2 s) before the write; the consumer waits for it and copies the word.
    // With a short XL_GATE_STALL_MS (build.cmd: 100, audit S4) 10 steps of about 150 ms (each submission well under
    // 250 ms): the producer's fence stands still longer than the stall bound between steps, so the consumer's gate is
    // classified SLOW (a running producer), never STARVED or CYCLE, and opens exactly when written.
    if (want("slow_producer")) {
        static volatile UINT64 flag;
        flag = 0;
        chain[0] = 0;
        copies[0] = 0xDEADu;
        const int N = short_stall ? 10 : kMaxLists;
        const uint32_t ks = short_stall ? (k > (1u << 28) / 3 ? (1u << 28) : k * 3) : k;
        for (int i = 0; i < N; i++) {
            HR(c.device->CreateCommandListX(&pld, pa, nullptr, IID_GRAPHICS_PPV_ARGS(&pl[i])));
            record(pl[i], 0, ks, 0);
            if (i == N - 1) write64(pl[i], &flag, 1);
            HR(pl[i]->Close());
        }
        HR(c.device->CreateCommandListX(&dld, da, nullptr, IID_GRAPHICS_PPV_ARGS(&dl[0])));
        wait64(dl[0], &flag, 1);
        record(dl[0], 1, 0, 0);
        HR(dl[0]->Close());
        uint32_t want_word = 0;
        for (int i = 0; i < N; i++) want_word = lcg_steps(want_word, ks) + 0 + 1;
        const Stalls before = stalls_now();
        const uint64_t late = X.counter("late_gates"), parked = X.counter("gates_parked"),
                       stalls = X.counter("gate_stalls_slow") + X.counter("gate_stalls_starved") + X.counter("gate_stalls_cycle");
        const uint32_t from_msg = X.message_count();
        const ULONGLONG t0 = GetTickCount64();
        for (int i = 0; i < N; i++) {
            ID3D12CommandList* one[1] = {pl[i]};
            c.queue[1]->ExecuteCommandLists(1, one);
        }
        ID3D12CommandList* consumer[1] = {dl[0]};
        c.queue[0]->ExecuteCommandLists(1, consumer);
        for (const ULONGLONG until = t0 + 30000; flag != 1 && GetTickCount64() < until;) Sleep(1);
        const double producer_ms = ms_since(t0);
        const bool done = finish(c, c.queue[1]) && finish(c, c.queue[0]);
        const uint64_t late_n = X.counter("late_gates") - late, parked_n = X.counter("gates_parked") - parked,
                       stalls_n = X.counter("gate_stalls_slow") + X.counter("gate_stalls_starved") +
                                  X.counter("gate_stalls_cycle") - stalls;
        printf("  slow producer: %d steps took %.0f ms; word %#x, the consumer's copy %#x (expected %#x); gates opened "
               "late %llu, parked %llu, stalls classified %llu\n",
               N, producer_ms, chain[0], copies[0], want_word, (unsigned long long)late_n, (unsigned long long)parked_n,
               (unsigned long long)stalls_n);
        expect(done && flag == 1, "the slow producer and its consumer are done");
        expect(producer_ms >= 600, "the producer runs longer than the old gate timeout (500 ms): the case can fail");
        expect(chain[0] == want_word, "the producer's word is the CPU's LCG result");
        expect(copies[0] == want_word, "the consumer read the producer's FINAL word (its gate opened only when written)");
        expect(late_n == 0, "no gate of the slow producer was opened unsatisfied");
        expect(parked_n >= 1, "the consumer's gate was seen parked (its queue reached it)");
        const Stalls d = stalls_now() - before;
        if (short_stall) {
            printf("  slow producer, stall bound %lu ms: SLOW %llu, STARVED %llu, CYCLE %llu, ends %llu\n", stall_ms,
                   (unsigned long long)d.slow, (unsigned long long)d.starved, (unsigned long long)d.cycle,
                   (unsigned long long)d.ends);
            expect(d.slow >= 1, "a short stall bound: the slow producer's consumer was classified SLOW");
            expect(!d.starved && !d.cycle && !d.ends, "a running producer is never STARVED or CYCLE, nothing ends");
        }
        expect(messages_since(from_msg, "slow producer") == 0, "no host messages for the slow producer");
        release_lists();
    }

    // ahead: the consumer submits three frames, each waiting for the producer's frame f (6 steps, about 300 ms).
    if (want("ahead")) {
        static volatile UINT64 frame;
        frame = 0;
        const int F = 3, per = 6;
        uint32_t want_word[F + 1]{};
        for (int f = 1; f <= F; f++) {
            chain[f] = 0;
            copies[f] = 0xDEADu;
            for (int i = 0; i < per; i++) want_word[f] = lcg_steps(want_word[f], k) + 4u * f + 1;
            HR(c.device->CreateCommandListX(&dld, da, nullptr, IID_GRAPHICS_PPV_ARGS(&dl[f - 1])));
            wait64(dl[f - 1], &frame, (UINT64)f);
            record(dl[f - 1], 1, 4u * f, 4u * f);
            HR(dl[f - 1]->Close());
            for (int i = 0; i < per; i++) {
                ID3D12GraphicsCommandList*& l = pl[(f - 1) * per + i];
                HR(c.device->CreateCommandListX(&pld, pa, nullptr, IID_GRAPHICS_PPV_ARGS(&l)));
                record(l, 0, k, 4u * f);
                if (i == per - 1) write64(l, &frame, (UINT64)f);
                HR(l->Close());
            }
        }
        const uint64_t late = X.counter("late_gates"), parked = X.counter("gates_parked"),
                       stalls = X.counter("gate_stalls_slow") + X.counter("gate_stalls_starved") + X.counter("gate_stalls_cycle");
        const uint32_t from_msg = X.message_count();
        const ULONGLONG t0 = GetTickCount64();
        for (int f = 0; f < F; f++) {   // three frames ahead
            ID3D12CommandList* one[1] = {dl[f]};
            c.queue[0]->ExecuteCommandLists(1, one);
        }
        for (int i = 0; i < F * per; i++) {
            ID3D12CommandList* one[1] = {pl[i]};
            c.queue[1]->ExecuteCommandLists(1, one);
        }
        for (const ULONGLONG until = t0 + 30000; frame != (UINT64)F && GetTickCount64() < until;) Sleep(1);
        const double producer_ms = ms_since(t0);
        const bool done = finish(c, c.queue[1]) && finish(c, c.queue[0]);
        const uint64_t late_n = X.counter("late_gates") - late, parked_n = X.counter("gates_parked") - parked,
                       stalls_n = X.counter("gate_stalls_slow") + X.counter("gate_stalls_starved") +
                                  X.counter("gate_stalls_cycle") - stalls;
        bool exact = true;
        for (int f = 1; f <= F; f++) exact &= chain[f] == want_word[f] && copies[f] == want_word[f];
        printf("  consumer three frames ahead: the producer's three frames took %.0f ms; copies %#x %#x %#x (expected "
               "%#x %#x %#x); gates opened late %llu, parked %llu, stalls classified %llu\n",
               producer_ms, copies[1], copies[2], copies[3], want_word[1], want_word[2], want_word[3],
               (unsigned long long)late_n, (unsigned long long)parked_n, (unsigned long long)stalls_n);
        expect(done && frame == (UINT64)F, "the producer's frames and the consumer's are done");
        expect(producer_ms >= 600, "the producer's second frame comes after the old gate timeout: the case can fail");
        expect(exact, "each consumer frame read its producer frame's FINAL word");
        expect(late_n == 0, "no gate of the frames ahead was opened unsatisfied");
        expect(parked_n >= (uint64_t)F, "each of the three gates was seen parked once its queue reached it");
        if (!short_stall) {
            expect(stalls_n == 0, "no stall was classified: a gate behind another of its queue inherits no age");
        }
        expect(messages_since(from_msg, "frames ahead") == 0, "no host messages for the frames ahead");
        release_lists();
    }
    pa->Release();
    da->Release();
    kernel->Release();
    rs->Release();
    return 0;
}
}  // namespace

int sync_tests() {
    printf("xstest --sync: waits that time out, frame points and retirement, fence events, the title's blocking wait, a "
           "presenting queue that goes away (debug layer on)\n");
    // Bounds of the title's blocking wait, and a pause of the completion thread after it sets a title's event (so that
    // an event set before its fence's memory is visible shows every time).
    SetEnvironmentVariableW(L"XL_TITLE_WAIT_MS", L"400");   // the waits below that must run out of time
    SetEnvironmentVariableW(L"XL_TEST_EVENT_DELAY_MS", L"200");
    Ctx c;
    if (make_device(c)) {
        return 1;
    }
    ID3D12Fence* gate = nullptr;
    HR(c.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&gate)));
    D3D12_HEAP_PROPERTIES gpu{};
    gpu.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = 256;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource* picture = nullptr;
    HR(c.device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_ALLOW_DISPLAY, &td, D3D12_RESOURCE_STATE_PRESENT, nullptr,
                                         IID_GRAPHICS_PPV_ARGS(&picture)));
    D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
    plane.ResourceCount = 1;
    plane.ppResources = &picture;
    plane.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

    // --- Finding 2: the present copy's ring when the queue does not get through (a wait that times out) ---------------
    // q2 waits for a fence the title signals late: its present copies queue up behind the wait, the ring (4 lists)
    // fills, the fifth present waits 1 s and times out. Its list must not be reset while still on the GPU, and a later
    // wait of the same thread must not end at once on the timed-out wait's late signal.
    ID3D12CommandQueue* q2 = direct_queue(c);
    if (want("ring")) {
        uint32_t from = X.message_count();
        const uint64_t timeouts = X.counter("cpu_wait_timeouts");
        q2->Wait(gate, 1);
        ULONGLONG t0 = GetTickCount64();
        for (int i = 0; i < 5; i++) {
            q2->PresentX(1, &plane, nullptr);
        }
        const double first_ms = ms_since(t0);
        gate->Signal(1);
        finish(c, q2);
        // The same again: the first timed-out wait's registration fires now (the GPU got there after all).
        q2->Wait(gate, 2);
        t0 = GetTickCount64();
        for (int i = 0; i < 5; i++) {
            q2->PresentX(1, &plane, nullptr);
        }
        const double second_ms = ms_since(t0);
        gate->Signal(2);
        finish(c, q2);
        const uint32_t said = messages_since(from, "present ring");
        printf("  present ring full behind a waiting queue: five presents took %.0f ms, then %.0f ms; waits timed out %llu; "
               "own lists parked %llu; %u host messages\n",
               first_ms, second_ms, (unsigned long long)(X.counter("cpu_wait_timeouts") - timeouts),
               (unsigned long long)X.counter("own_parked"), said);
        expect(said == 0, "no list or allocator of ours is reset while the GPU may still run it (finding 2)");
        expect(second_ms >= 900, "a wait after a timed-out one waits (the late signal of the first does not end it, finding 2)");
        expect(X.counter("cpu_wait_timeouts") - timeouts == 2, "both waits are counted as timed out (finding 2)");
    }

    // --- Finding 12: a presenting queue that goes away --------------------------------------------------------------
    if (!want("gone")) {
        q2->Release();
    } else {
        uint32_t from = X.message_count();
        q2->Wait(gate, 3);
        q2->PresentX(1, &plane, nullptr);          // its copy waits behind the fence
        Signaller late{gate, 3, 300};
        late.start();
        const ULONGLONG t0 = GetTickCount64();
        q2->Release();                              // the title lets the queue go while its last present is pending
        const double gone_ms = ms_since(t0);
        late.join();
        const uint64_t buffers_after = X.counter("window_buffers");
        const uint32_t said = messages_since(from, "queue gone");
        printf("  presenting queue released with a present pending: %.0f ms, swap chain buffers left %llu, %u host messages\n",
               gone_ms, (unsigned long long)buffers_after, said);
        expect(said == 0, "the queue's own lists are not released while its last present is on the GPU (finding 12)");
        expect(buffers_after == 0, "the swap chain made on the queue goes with it (finding 12)");
        // A new queue presents: the screen is made again on it, and its copy runs.
        from = X.message_count();
        ID3D12CommandQueue* q3 = direct_queue(c);
        const uint64_t made = X.counter("own_lists_made");
        q3->PresentX(1, &plane, nullptr);
        finish(c, q3);
        printf("  the next queue presents: swap chain buffers %llu, own lists made +%llu\n",
               (unsigned long long)X.counter("window_buffers"), (unsigned long long)(X.counter("own_lists_made") - made));
        expect(X.counter("window_buffers") == 3 && X.counter("own_lists_made") == made + 1,
               "a queue made after the presenting one went presents (finding 12)");
        expect(messages_since(from, "next queue") == 0, "no host messages for the next queue's present");
        q3->Release();
    }

    // --- Finding 10a: a queue slot used again ------------------------------------------------------------------------
    if (want("slot")) {
        ID3D12CommandQueue* qa = direct_queue(c);
        for (int i = 0; i < 300; i++) {
            execute_empty(c, qa);
            c.queue[0]->PresentX(0, nullptr, nullptr);
        }
        qa->Release();                              // its last frames' points are not retired yet
        ID3D12CommandQueue* qb = direct_queue(c);   // the slot qa had
        for (int i = 0; i < 5; i++) {
            execute_empty(c, qb);
            finish(c, qb);
            c.queue[0]->PresentX(0, nullptr, nullptr);
        }
        // Everything has completed; a few presents may still be needed for the points to say so (bounded: 50, where
        // the ring of points would need 256 before the fix).
        for (int i = 0; i < 50 && X.counter("retired_frame") + 4 < X.counter("frames"); i++) {
            finish(c, c.queue[0]);
            c.queue[0]->PresentX(0, nullptr, nullptr);
        }
        const uint64_t frames = X.counter("frames"), retired = X.counter("retired_frame");
        printf("  queue slot used again: frame %llu, frames retired below %llu\n", (unsigned long long)frames,
               (unsigned long long)retired);
        expect(retired + 4 >= frames, "retirement goes on when a queue's slot is used again (finding 10)");
        qb->Release();
    }

    // --- Finding 10b: a queue held for more frames than the ring of points ---------------------------------------------
    if (want("held")) {
        ID3D12CommandQueue* qc = direct_queue(c);
        qc->Wait(gate, 10);
        const uint64_t held = X.counter("frames");   // the frame whose work cannot complete yet
        execute_empty(c, qc);
        for (int i = 0; i < 300; i++) {
            c.queue[0]->PresentX(0, nullptr, nullptr);
        }
        const uint64_t retired = X.counter("retired_frame");
        printf("  a queue held for 300 frames: work of frame %llu pending, frames retired below %llu\n",
               (unsigned long long)held, (unsigned long long)retired);
        expect(retired <= held, "frames whose work has not completed are not retired, however many presents follow (finding 10)");
        gate->Signal(10);
        finish(c, qc);
        for (int i = 0; i < 50 && (i < 3 || X.counter("retired_frame") + 4 < X.counter("frames")); i++) {
            finish(c, c.queue[0]);
            c.queue[0]->PresentX(0, nullptr, nullptr);
        }
        const uint64_t frames = X.counter("frames");
        printf("  ... after the fence: frame %llu, retired below %llu\n", (unsigned long long)frames,
               (unsigned long long)X.counter("retired_frame"));
        expect(X.counter("retired_frame") + 4 >= frames, "the held frames retire once the queue got through (finding 10)");
        qc->Release();
    }

    // --- Finding 11a: an event of a fence with an address, asked for before the signal ------------------------------------
    if (want("event")) {
        ID3D12Fence1* f = nullptr;
        HR(c.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&f)));
        volatile UINT64* memory = (volatile UINT64*)f->GetGpuAddressX();
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        f->SetEventOnCompletion(5, e);              // before the signal is submitted: through the completion thread
        c.queue[0]->Signal(f, 5);
        const bool woke = WaitForSingleObject(e, 30000) == WAIT_OBJECT_0;
        const UINT64 seen = memory ? *memory : 0;
        printf("  event of a fence with an address: woke %s, the fence's memory says %llu\n", woke ? "yes" : "no", seen);
        expect(woke && seen >= 5, "a title woken by a fence's event sees the value in the fence's memory (finding 11)");
        // --- Finding 11b: the title's blocking wait for a value nobody signals: an error, not S_OK ---
        ULONGLONG t0 = GetTickCount64();
        HRESULT routed = f->SetEventOnCompletion(77, nullptr);
        const double routed_ms = ms_since(t0);
        ID3D12Fence* plain = nullptr;
        HR(c.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(&plain)));
        t0 = GetTickCount64();
        HRESULT direct = plain->SetEventOnCompletion(77, nullptr);
        const double direct_ms = ms_since(t0);
        SetEnvironmentVariableW(L"XL_TITLE_WAIT_MS", L"30000");   // a signal that comes, however late on a loaded PC
        Signaller soon{plain, 1, 50};
        soon.start();
        HRESULT reached = plain->SetEventOnCompletion(1, nullptr);
        soon.join();
        printf("  blocking waits for a value never signalled: %#lx after %.0f ms (fence with an address), %#lx after %.0f ms; "
               "for a value signalled 50 ms later: %#lx\n",
               (unsigned long)routed, routed_ms, (unsigned long)direct, direct_ms, (unsigned long)reached);
        expect(FAILED(routed) && FAILED(direct), "a blocking wait that ran out of time is not S_OK (finding 11)");
        expect(SUCCEEDED(reached), "a blocking wait for a value that comes is S_OK");
        plain->Release();
        CloseHandle(e);
        f->Release();
    }

    // --- Two queues hand work to each other (branch gates): the game's compute/direct pattern after the legal screens --
    // compute: Wait(v0 >= 1); Write(v1 = 1); Wait(v2 >= 1); Write(v3 = 1)      direct: list A Wait(v1 >= 1); list B Write(v2 = 1)
    // On the console the compute queue writes v1 before it waits for v2, so both queues get through at once. Doing all of
    // the compute list's writes after it (the order before) deadlocks both queues until the gates' timeout (500 ms).
    // Control: XL_SYNC_IN_ORDER=0 must fail (late gates, slow).
    if (want("handoff")) {
        static volatile UINT64 v[4];
        v[0] = 1;   // the first wait is satisfied at submission, the second not
        ID3D12CommandAllocator* da = nullptr;
        ID3D12GraphicsCommandList* dl[2]{};
        HR(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&da)));
        D3D12XBOX_COMMAND_LIST_DESC ld{};
        ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        HR(c.device->CreateCommandListX(&ld, da, nullptr, IID_GRAPHICS_PPV_ARGS(&dl[0])));
        dl[0]->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&v[1], D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1,
                               D3D12XBOX_WAIT_FLAG_NONE);
        HR(dl[0]->Close());
        HR(c.device->CreateCommandListX(&ld, da, nullptr, IID_GRAPHICS_PPV_ARGS(&dl[1])));
        dl[1]->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&v[2], 1, D3D12XBOX_FLUSH_NONE,
                                            D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        HR(dl[1]->Close());
        c.allocator[1]->Reset();
        c.list[1]->Reset(c.allocator[1], nullptr);
        c.list[1]->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&v[0], D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1,
                                   D3D12XBOX_WAIT_FLAG_NONE);
        c.list[1]->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&v[1], 1, D3D12XBOX_FLUSH_NONE,
                                                D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        c.list[1]->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&v[2], D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1,
                                   D3D12XBOX_WAIT_FLAG_NONE);
        c.list[1]->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&v[3], 1, D3D12XBOX_FLUSH_NONE,
                                                D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        HR(c.list[1]->Close());
        const uint64_t late = X.counter("late_gates"), early = X.counter("writes_early");
        const uint32_t from = X.message_count();
        const ULONGLONG t0 = GetTickCount64();
        ID3D12CommandList* compute[1] = {c.list[1]};
        c.queue[1]->ExecuteCommandLists(1, compute);
        ID3D12CommandList* direct[2] = {dl[0], dl[1]};
        c.queue[0]->ExecuteCommandLists(2, direct);
        const bool done = finish(c, c.queue[1]) && finish(c, c.queue[0]);
        // The last write is done by the completion thread after the compute queue's fence: wait for it (bounded).
        for (const ULONGLONG until = GetTickCount64() + 5000; v[3] != 1 && GetTickCount64() < until;) {
            Sleep(1);
        }
        const double ms = ms_since(t0);
        const uint64_t late_n = X.counter("late_gates") - late, early_n = X.counter("writes_early") - early;
        printf("  two queues hand work to each other: both done %s in %.0f ms; values %llu %llu %llu %llu; gates opened late "
               "%llu, writes done before a later wait of their list %llu\n",
               done ? "yes" : "NO", ms, v[0], v[1], v[2], v[3], late_n, early_n);
        expect(done && v[1] == 1 && v[2] == 1 && v[3] == 1, "every value of the hand-off is written");
        // The gate counter measures its own deadline. Wall time also includes
        // scheduling delays after the queues and gates have finished.
        expect(late_n == 0, "no gate of the hand-off runs out of time (a write before a wait is done before it)");
        expect(early_n == 1, "exactly the write between the compute list's two waits is done early");
        expect(messages_since(from, "hand-off") == 0, "no host messages for the hand-off");
        dl[0]->Release();
        dl[1]->Release();
        da->Release();
    }

    // --- The same hand-off with work before the compute list's write (the game as the world loads, branch removed) ---
    // compute: Wait(v0 >= 1); [a copy]; Write(v1 = 1); Wait(v2 >= 1); Write(v3 = 1)    direct: Wait(v1 >= 1) | Write(v2 = 1)
    // The second wait comes after the list's last work: it is done after the list, so v1 is written before it. Placed
    // before the list (the old rule) it held the copy and v1 back behind v2: both queues stood until the gates' timeout.
    // Control: XL_SYNC_TAIL=0 must fail its gate and tail-order checks.
    if (want("handoff_work")) {
        static volatile UINT64 w[4];
        w[0] = 1;
        ID3D12Resource *from = nullptr, *to = nullptr;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd = buffer_desc(65536, D3D12_RESOURCE_FLAG_NONE);
        HR(c.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             IID_GRAPHICS_PPV_ARGS(&from)));
        HR(c.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             IID_GRAPHICS_PPV_ARGS(&to)));
        ID3D12CommandAllocator* da = nullptr;
        ID3D12GraphicsCommandList* dl[2]{};
        HR(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&da)));
        D3D12XBOX_COMMAND_LIST_DESC ld{};
        ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        HR(c.device->CreateCommandListX(&ld, da, nullptr, IID_GRAPHICS_PPV_ARGS(&dl[0])));
        dl[0]->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&w[1], D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1,
                               D3D12XBOX_WAIT_FLAG_NONE);
        HR(dl[0]->Close());
        HR(c.device->CreateCommandListX(&ld, da, nullptr, IID_GRAPHICS_PPV_ARGS(&dl[1])));
        dl[1]->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&w[2], 1, D3D12XBOX_FLUSH_NONE,
                                            D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        HR(dl[1]->Close());
        finish(c, c.queue[1]);
        c.allocator[1]->Reset();
        c.list[1]->Reset(c.allocator[1], nullptr);
        c.list[1]->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&w[0], D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1,
                                   D3D12XBOX_WAIT_FLAG_NONE);
        c.list[1]->CopyBufferRegion(to, 0, from, 0, 256);
        c.list[1]->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&w[1], 1, D3D12XBOX_FLUSH_NONE,
                                                D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        c.list[1]->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&w[2], D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1,
                                   D3D12XBOX_WAIT_FLAG_NONE);
        c.list[1]->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&w[3], 1, D3D12XBOX_FLUSH_NONE,
                                                D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        HR(c.list[1]->Close());
        const uint64_t late = X.counter("late_gates"), after = X.counter("waits_after_list");
        const uint32_t from_msg = X.message_count();
        const ULONGLONG t0 = GetTickCount64();
        ID3D12CommandList* compute[1] = {c.list[1]};
        c.queue[1]->ExecuteCommandLists(1, compute);
        ID3D12CommandList* direct[2] = {dl[0], dl[1]};
        c.queue[0]->ExecuteCommandLists(2, direct);
        const bool done = finish(c, c.queue[1]) && finish(c, c.queue[0]);
        for (const ULONGLONG until = GetTickCount64() + 5000; w[3] != 1 && GetTickCount64() < until;) {
            Sleep(1);
        }
        const double ms = ms_since(t0);
        const uint64_t late_n = X.counter("late_gates") - late, after_n = X.counter("waits_after_list") - after;
        printf("  the hand-off with work before the write: both done %s in %.0f ms; values %llu %llu %llu %llu; gates "
               "opened late %llu, waits done after their list %llu\n",
               done ? "yes" : "NO", ms, w[0], w[1], w[2], w[3], late_n, after_n);
        expect(done && w[1] == 1 && w[2] == 1 && w[3] == 1, "every value of the hand-off with work is written");
        expect(late_n == 0, "no gate of the hand-off with work runs out of time (the tail wait is after the list)");
        expect(after_n == 1, "exactly the compute list's tail wait is done after it");
        expect(messages_since(from_msg, "hand-off with work") == 0, "no host messages for the hand-off with work");
        dl[0]->Release();
        dl[1]->Release();
        da->Release();
        from->Release();
        to->Release();
    }

    // --- The hand-off with the write between work and a wait in the MIDDLE of the list (the game in every frame of play,
    // branch syncsplit, 2026-12-03) ------------------------------------------------------------------------------------
    // compute: Wait(m0 >= 1); [dispatch A]; Write(m1 = 1); Wait(m2 >= 1); [dispatch B]; Write(m3 = 1)
    // direct:  Wait(m1 >= 1) | [dispatch: reads A's output, writes aux]; Write(m2 = 1)
    // The console writes m1 after A and before it waits for m2. The host list is cut at the wait (xs_cut.cpp): A, then m1,
    // then the wait, then B in a second host list that gets the state set before the cut (heaps, root signature, the
    // table, two root UAVs, the root constants, the pipeline). Checked on the GPU's results: B ran after the direct
    // queue's dispatch (it read aux word 0 = 0x5EED0000), A before it (the direct queue read A's output, and A read aux
    // still 0), B with the state of before the cut (token 0xA1 set before it, `at` set after it). Control
    // XL_SYNC_SPLIT=0 (the write at the list's end) must fail: both queues stand until the gates' timeout.
    if (want("handoff_mid")) {
        static volatile UINT64 m[4];
        m[0] = 1;
        // The kernel's memory: title memory the CPU reads back (SHARED_CACHED), words: table [0, 256), root [256, 512),
        // aux [512, 768) (bytes).
        uint32_t* mem = (uint32_t*)XMemVirtualAlloc(nullptr, 1 << 20, 0x20003000, 0x183, 0x22004);
        expect(mem != nullptr, "title memory for the mid-list hand-off");
        if (!mem) {
            return 1;
        }
        Sleep(300);   // the pool's heap is opened on the module's worker
        uint32_t* table_out = mem;
        uint32_t* root_out = mem + 64;
        uint32_t* aux = mem + 128;
        D3D12_DESCRIPTOR_RANGE1 range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
        D3D12_ROOT_PARAMETER1 p[4]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[0].DescriptorTable = {1, &range};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[1].Constants = {0, 0, 3};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[2].Descriptor = {0, 1, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[3].Descriptor = {0, 2, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
        rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rd.Desc_1_1.NumParameters = 4;
        rd.Desc_1_1.pParameters = p;
        ID3DBlob *blob = nullptr, *errors = nullptr;
        HR(D3D12SerializeVersionedRootSignature(&rd, &blob, &errors));
        ID3D12RootSignature* rs = nullptr;
        HR(c.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs)));
        blob->Release();
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = rs;
        cd.CS = {xstest_sync_cut, sizeof xstest_sync_cut};
        ID3D12PipelineState* kernel = nullptr;
        HR(c.device->CreateComputePipelineState(&cd, IID_GRAPHICS_PPV_ARGS(&kernel)));
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        ID3D12DescriptorHeap* heap = nullptr;
        HR(c.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&heap)));
        {
            D3D12_RESOURCE_DESC bd = buffer_desc(256, D3D12_RESOURCE_FLAG_NONE);
            D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = DXGI_FORMAT_R32_TYPELESS;
            uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uv.Buffer.NumElements = 64;
            uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            uv.ResourceLocation = (D3D12_GPU_VIRTUAL_ADDRESS)table_out;
            c.device->CreatePlacedRawUnorderedAccessViewX(&bd, &uv, heap->GetCPUDescriptorHandleForHeapStart());
        }
        // Everything a part of the compute list needs, set once (before the cut).
        auto bind = [&](ID3D12GraphicsCommandList* l, uint32_t mode, uint32_t token, uint32_t at) {
            ID3D12DescriptorHeap* heaps[1] = {heap};
            l->SetDescriptorHeaps(1, heaps);
            l->SetComputeRootSignature(rs);
            l->SetPipelineState(kernel);
            l->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
            const uint32_t k[3] = {mode, token, at};
            l->SetComputeRoot32BitConstants(1, 3, k, 0);
            l->SetComputeRootUnorderedAccessView(2, (D3D12_GPU_VIRTUAL_ADDRESS)aux);
            l->SetComputeRootUnorderedAccessView(3, (D3D12_GPU_VIRTUAL_ADDRESS)root_out);
        };
        // The pipeline is built on the module's pool (its dispatches are left out until then): run it until it ran.
        bool ready = false;
        for (const ULONGLONG until = GetTickCount64() + 20000; !ready && GetTickCount64() < until; Sleep(20)) {
            finish(c, c.queue[1]);
            c.allocator[1]->Reset();
            c.list[1]->Reset(c.allocator[1], nullptr);
            bind(c.list[1], 0, 0x77, 128);
            c.list[1]->Dispatch(1, 1, 1);
            HR(c.list[1]->Close());
            ID3D12CommandList* one[1] = {c.list[1]};
            c.queue[1]->ExecuteCommandLists(1, one);
            finish(c, c.queue[1]);
            ready = table_out[32] == 0x77;
        }
        expect(ready, "the mid-list hand-off's pipeline runs");
        memset(mem, 0, 1024);
        ID3D12CommandAllocator* da = nullptr;
        ID3D12GraphicsCommandList* dl[2]{};
        HR(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&da)));
        D3D12XBOX_COMMAND_LIST_DESC ld{};
        ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        HR(c.device->CreateCommandListX(&ld, da, nullptr, IID_GRAPHICS_PPV_ARGS(&dl[0])));
        dl[0]->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&m[1], D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1,
                               D3D12XBOX_WAIT_FLAG_NONE);
        HR(dl[0]->Close());
        HR(c.device->CreateCommandListX(&ld, da, nullptr, IID_GRAPHICS_PPV_ARGS(&dl[1])));
        bind(dl[1], 1, 0x5EED0000, 0);
        dl[1]->Dispatch(1, 1, 1);
        dl[1]->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&m[2], 1, D3D12XBOX_FLUSH_NONE,
                                            D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        HR(dl[1]->Close());
        finish(c, c.queue[1]);
        // Barriers around the wait (audit B1): one buffer barrier between the write and the wait (it belongs to the
        // first host list), then one call of 17 buffer barriers on 17 buffers after the wait: the batch holds 16, so it
        // flushes inside that call, before any host work after the wait. Both flushes after the wait must go into the
        // second host list (the part the GPU results below show ran after the direct queue's dispatch); before the fix
        // the first 16 went into the first part, i.e. before the wait. Checked on the host barriers (XsTestBarriers:
        // the part each went into). A barrier's place is not visible in GPU results (it only orders): the barrier log
        // names the host list, and the dispatches prove that list's place.
        const int kBufs = 17;
        ID3D12Resource* bufs[kBufs]{};
        void* host_bufs[kBufs]{};
        D3D12_HEAP_PROPERTIES gpu_heap{};
        gpu_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        const D3D12_RESOURCE_DESC bufd = buffer_desc(65536, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        for (int i = 0; i < kBufs; i++) {
            HR(c.device->CreateCommittedResource(&gpu_heap, D3D12_HEAP_FLAG_NONE, &bufd, D3D12_RESOURCE_STATE_COMMON,
                                                 nullptr, IID_GRAPHICS_PPV_ARGS(&bufs[i])));
            host_bufs[i] = X.host_resource(bufs[i]);
        }
        bool distinct = true;
        for (int i = 0; i < kBufs; i++) {
            for (int j = 0; j < i; j++) distinct &= host_bufs[i] && host_bufs[i] != host_bufs[j];
        }
        expect(distinct, "the 17 barrier buffers of the mid-list hand-off are 17 host buffers (no merged barriers)");
        D3D12_BUFFER_BARRIER bb[kBufs];
        for (int i = 0; i < kBufs; i++) {
            bb[i] = {D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                     D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, bufs[i], 0, UINT64_MAX};
        }
        ID3D12GraphicsCommandList7* l7 = nullptr;
        HR(c.list[1]->QueryInterface(IID_GRAPHICS_PPV_ARGS(&l7)));
        // (counted from here: the cut is made while the list is recorded)
        const uint64_t late = X.counter("late_gates"), need = X.counter("writes_need_split"),
                       cuts = X.counter("list_cuts"), parts = X.counter("cut_lists_submitted");
        c.allocator[1]->Reset();
        c.list[1]->Reset(c.allocator[1], nullptr);
        X.barrier_log(1);
        bind(c.list[1], 0, 0xA1, 0);
        c.list[1]->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&m[0], D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1,
                                   D3D12XBOX_WAIT_FLAG_NONE);
        c.list[1]->Dispatch(1, 1, 1);   // A
        c.list[1]->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&m[1], 1, D3D12XBOX_FLUSH_NONE,
                                                D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        {
            D3D12_BARRIER_GROUP g{D3D12_BARRIER_TYPE_BUFFER, 1};
            g.pBufferBarriers = bb;
            l7->Barrier(1, &g);   // before the wait: the first part
        }
        c.list[1]->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)&m[2], D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1,
                                   D3D12XBOX_WAIT_FLAG_NONE);
        {
            D3D12_BARRIER_GROUP g{D3D12_BARRIER_TYPE_BUFFER, (UINT32)kBufs};
            g.pBufferBarriers = bb;
            l7->Barrier(1, &g);   // after the wait: the batch is full at the 17th and flushes in this call
        }
        l7->Release();
        c.list[1]->SetComputeRoot32BitConstant(1, 4, 2);   // `at`; mode and token stay as set before the cut
        c.list[1]->Dispatch(1, 1, 1);   // B
        c.list[1]->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)&m[3], 1, D3D12XBOX_FLUSH_NONE,
                                                D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        HR(c.list[1]->Close());
        XsBarrierRecord rec[64];
        const uint32_t rec_n = X.barriers(rec, 64);
        X.barrier_log(0);
        uint32_t in_part[3]{}, other = 0;
        for (uint32_t i = 0; i < rec_n; i++) {
            bool ours = false;
            for (int k = 0; k < kBufs; k++) ours |= rec[i].resource == host_bufs[k];
            if (ours && rec[i].kind == 5) in_part[rec[i].part < 2 ? rec[i].part : 2]++;
            else other++;
        }
        printf("  barriers around the mid-list wait: %u host buffer barriers in the first part (1), %u in the second (17), "
               "%u later, %u other host barriers\n",
               in_part[0], in_part[1], in_part[2], other);
        expect(in_part[0] == 1 && in_part[1] == kBufs && in_part[2] == 0,
               "barriers recorded after the mid-list wait go into the part after it, also when the batch flushes before the "
               "next work (audit B1)");
        const uint32_t from_msg = X.message_count();
        LARGE_INTEGER f, t0, t1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        ID3D12CommandList* compute[1] = {c.list[1]};
        c.queue[1]->ExecuteCommandLists(1, compute);
        ID3D12CommandList* direct[2] = {dl[0], dl[1]};
        c.queue[0]->ExecuteCommandLists(2, direct);
        // Done when the compute list's last value is written (by the completion thread, after its queue's fence).
        while (m[3] != 1) {
            QueryPerformanceCounter(&t1);
            if ((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart > 10000) break;
            YieldProcessor();
        }
        QueryPerformanceCounter(&t1);
        const double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
        const bool done = finish(c, c.queue[1]) && finish(c, c.queue[0]);
        const uint64_t late_n = X.counter("late_gates") - late, need_n = X.counter("writes_need_split") - need,
                       cuts_n = X.counter("list_cuts") - cuts, parts_n = X.counter("cut_lists_submitted") - parts;
        printf("  the hand-off with a write between work and a wait in the middle of the list: done %s in %.2f ms; values "
               "%llu %llu %llu %llu; table %#x %#x (0xa1 0xa1), root %#x %#x (0xa1 %#x), aux %#x %#x (0x5eed0000 0xa1); "
               "gates opened late %llu, lists cut %llu, cut lists submitted %llu, writes after work before a wait left "
               "at the end %llu\n",
               done ? "yes" : "NO", ms, m[0], m[1], m[2], m[3], table_out[0], table_out[1], root_out[0], root_out[1],
               0x5EED0000u ^ 0xA1u, aux[0], aux[1], late_n, cuts_n, parts_n, need_n);
        expect(done && m[1] == 1 && m[2] == 1 && m[3] == 1, "every value of the mid-list hand-off is written");
        expect(late_n == 0, "no gate of the mid-list hand-off runs out of time (the write is done before the wait)");
        expect(ms < 250, "the mid-list hand-off completes well before the gates' timeout");
        expect(cuts_n == 1 && parts_n == 1 && need_n == 0, "the compute list is cut once, at its wait, and goes in two parts");
        expect(table_out[0] == 0xA1 && root_out[0] == 0xA1, "dispatch A ran before the direct queue's dispatch");
        expect(aux[1] == 0xA1 && aux[0] == 0x5EED0000, "the direct queue's dispatch saw A's output (the write after A)");
        expect(root_out[1] == (0x5EED0000u ^ 0xA1u), "dispatch B ran after the direct queue's dispatch (the wait before B)");
        expect(table_out[1] == 0xA1, "dispatch B ran with the state set before the cut (heaps, table, signature, constants, pipeline)");
        expect(messages_since(from_msg, "mid-list hand-off") == 0, "no host messages for the mid-list hand-off");
        dl[0]->Release();
        dl[1]->Release();
        da->Release();
        kernel->Release();
        rs->Release();
        heap->Release();
        for (ID3D12Resource* b : bufs) b->Release();
    }

    // --- A direct list with render targets bound, cut twice in one recording; then a cut refused (branch syncsplit,
    // audit B2 / NIT 8, 2026-12-03) ------------------------------------------------------------------------------------
    // direct:  [targets, viewport, scissor, signature, pipeline set] Wait(n0) [draw A: column 0] Write(n1) Wait(n2)
    //          [draw B: column 1] Write(n3) Wait(n4) [draw C: column 2] Write(n5)
    // compute: Wait(n1) Write(n2) | Wait(n3) Write(n4)
    // The direct list is cut at both waits; the second and third host lists get the targets from the cut's own copies of
    // the descriptors (xs_cut.cpp copy_targets), the rest from the shadow. Checked on the pixels: columns 0, 1, 2 hold
    // A's, B's and C's values (B and C rendered into the same target), column 3 the clear. Then the same list with an RTV
    // written after OMSetRenderTargets: the cut is refused by name (target views written), both draws still land, the
    // waits in that recording are for values already written (the old order cannot deadlock there).
    if (want("targets_cut")) {
        const UINT W = 64, H = 16;
        D3D12_HEAP_PROPERTIES gpu_heap{}, readback_heap{};
        gpu_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = W;
        rd.Height = H;
        rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R32_UINT;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = DXGI_FORMAT_R32_UINT;
        ID3D12Resource* target = nullptr;
        HR(c.device->CreateCommittedResource(&gpu_heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                             IID_GRAPHICS_PPV_ARGS(&target)));
        ID3D12Resource* readback = nullptr;
        const D3D12_RESOURCE_DESC bd = buffer_desc(256 * H, D3D12_RESOURCE_FLAG_NONE);
        HR(c.device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_GRAPHICS_PPV_ARGS(&readback)));
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ID3D12DescriptorHeap* rtvs = nullptr;
        HR(c.device->CreateDescriptorHeap(&hd, IID_GRAPHICS_PPV_ARGS(&rtvs)));
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
        D3D12_CPU_DESCRIPTOR_HANDLE rtv_other = rtv;
        rtv_other.ptr += c.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        c.device->CreateRenderTargetView(target, nullptr, rtv);
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p.Constants = {0, 0, 2};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsd{};
        rsd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rsd.Desc_1_1.NumParameters = 1;
        rsd.Desc_1_1.pParameters = &p;
        ID3DBlob* blob = nullptr;
        HR(D3D12SerializeVersionedRootSignature(&rsd, &blob, nullptr));
        ID3D12RootSignature* rs = nullptr;
        HR(c.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_GRAPHICS_PPV_ARGS(&rs)));
        blob->Release();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs;
        pd.VS = {xstest_sync_draw_vs, sizeof xstest_sync_draw_vs};
        pd.PS = {xstest_sync_draw_ps, sizeof xstest_sync_draw_ps};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = ~0u;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
        pd.SampleDesc.Count = 1;
        const uint64_t real0 = X.counter("real_pipelines");
        ID3D12PipelineState* pso = nullptr;
        HR(c.device->CreateGraphicsPipelineState(&pd, IID_GRAPHICS_PPV_ARGS(&pso)));
        for (const ULONGLONG until = GetTickCount64() + 20000; X.counter("real_pipelines") < real0 + 1 && GetTickCount64() < until;) {
            Sleep(10);
        }
        expect(X.counter("real_pipelines") >= real0 + 1, "the cut-with-targets pipeline is built");
        ID3D12CommandAllocator *da = nullptr, *ca = nullptr;
        ID3D12GraphicsCommandList *dl = nullptr, *cl[2]{};
        HR(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&da)));
        HR(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_GRAPHICS_PPV_ARGS(&ca)));
        D3D12XBOX_COMMAND_LIST_DESC ld{};
        ld.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        HR(c.device->CreateCommandListX(&ld, da, nullptr, IID_GRAPHICS_PPV_ARGS(&dl)));
        HR(dl->Close());
        ld.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        auto wait = [](ID3D12GraphicsCommandList* l, volatile UINT64* at) {
            l->Wait64BitValueX((D3D12_GPU_VIRTUAL_ADDRESS)at, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1, D3D12XBOX_WAIT_FLAG_NONE);
        };
        auto write = [](ID3D12GraphicsCommandList* l, volatile UINT64* at) {
            l->Write64BitValueBottomOfPipeX((D3D12_GPU_VIRTUAL_ADDRESS)at, 1, D3D12XBOX_FLUSH_NONE,
                                            D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE);
        };
        const D3D12_VIEWPORT viewport{0, 0, (float)W, (float)H, 0, 1};
        const D3D12_RECT scissor{0, 0, (LONG)W, (LONG)H};
        auto setup = [&](ID3D12GraphicsCommandList* l) {
            l->SetGraphicsRootSignature(rs);
            l->SetPipelineState(pso);
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            l->RSSetViewports(1, &viewport);
            l->RSSetScissorRects(1, &scissor);
            l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        };
        auto draw = [](ID3D12GraphicsCommandList* l, uint32_t value, uint32_t column) {
            const uint32_t k[2] = {value, column};
            l->SetGraphicsRoot32BitConstants(0, 2, k, 0);
            l->DrawInstanced(3, 1, 0, 0);
        };
        auto run_direct = [&](ID3D12CommandList* const* compute, UINT n) {
            if (n) c.queue[1]->ExecuteCommandLists(n, compute);
            ID3D12CommandList* one[1] = {dl};
            c.queue[0]->ExecuteCommandLists(1, one);
        };
        // The pixels at the middle row of each column (one list after everything: copy, back to a target).
        uint32_t px[4]{};
        auto read_pixels = [&]() -> bool {
            da->Reset();
            dl->Reset(da, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = target;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            dl->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION to{}, from{};
            to.pResource = readback;
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_UINT, W, H, 1, 256};
            from.pResource = target;
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            dl->ResourceBarrier(1, &b);
            if (FAILED(dl->Close())) return false;
            run_direct(nullptr, 0);
            if (!finish(c, c.queue[0])) return false;
            void* data = nullptr;
            const D3D12_RANGE range{0, 256 * H};
            if (FAILED(readback->Map(0, &range, &data)) || !data) return false;
            for (int k = 0; k < 4; k++) px[k] = ((const uint32_t*)data)[(H / 2) * 64 + k * 16 + 8];
            const D3D12_RANGE none{0, 0};
            readback->Unmap(0, &none);
            return true;
        };
        {
            da->Reset();
            dl->Reset(da, nullptr);
            const float zero[4] = {0, 0, 0, 0};
            dl->ClearRenderTargetView(rtv, zero, 0, nullptr);
            HR(dl->Close());
            run_direct(nullptr, 0);
            finish(c, c.queue[0]);
        }
        static volatile UINT64 n[6];
        n[0] = 1;
        for (int k = 0; k < 2; k++) {   // (one list open on the allocator at a time)
            HR(c.device->CreateCommandListX(&ld, ca, nullptr, IID_GRAPHICS_PPV_ARGS(&cl[k])));
            wait(cl[k], &n[1 + 2 * k]);
            write(cl[k], &n[2 + 2 * k]);
            HR(cl[k]->Close());
        }
        const uint64_t late = X.counter("late_gates"), need = X.counter("writes_need_split"),
                       cuts = X.counter("list_cuts"), parts = X.counter("cut_lists_submitted"),
                       refused = X.counter("cuts_refused"), refused_targets = X.counter("cuts_refused_targets");
        da->Reset();
        dl->Reset(da, nullptr);
        setup(dl);
        wait(dl, &n[0]);
        draw(dl, 0xA, 0);
        write(dl, &n[1]);
        wait(dl, &n[2]);
        draw(dl, 0xB, 1);
        write(dl, &n[3]);
        wait(dl, &n[4]);
        draw(dl, 0xC, 2);
        write(dl, &n[5]);
        HR(dl->Close());
        uint32_t from_msg = X.message_count();
        const ULONGLONG t0 = GetTickCount64();
        run_direct((ID3D12CommandList* const*)cl, 2);
        for (const ULONGLONG until = t0 + 10000; n[5] != 1 && GetTickCount64() < until;) Sleep(1);
        const double ms = ms_since(t0);
        bool done = finish(c, c.queue[1]) && finish(c, c.queue[0]);
        const uint64_t cuts_n = X.counter("list_cuts") - cuts, parts_n = X.counter("cut_lists_submitted") - parts,
                       late_n = X.counter("late_gates") - late, need_n = X.counter("writes_need_split") - need,
                       refused_n = X.counter("cuts_refused") - refused;
        const bool read = read_pixels();
        printf("  a direct list with render targets cut twice: done %s in %.0f ms; values %llu %llu %llu %llu %llu %llu; "
               "pixels %#x %#x %#x %#x (0xa 0xb 0xc 0); lists cut %llu, cut lists submitted %llu, refused %llu, gates "
               "opened late %llu, writes left at the end %llu\n",
               done && read ? "yes" : "NO", ms, n[0], n[1], n[2], n[3], n[4], n[5], px[0], px[1], px[2], px[3], cuts_n,
               parts_n, refused_n, late_n, need_n);
        expect(done && read && n[1] == 1 && n[2] == 1 && n[3] == 1 && n[4] == 1 && n[5] == 1,
               "every value of the direct list cut twice is written");
        expect(cuts_n == 2 && parts_n == 1 && refused_n == 0 && need_n == 0,
               "the direct list is cut at both waits (two cuts in one recording) and goes in three parts");
        expect(late_n == 0 && ms < 250, "no gate of the direct list cut twice runs out of time");
        expect(px[0] == 0xA, "draw A rendered into the target (first part)");
        expect(px[1] == 0xB && px[2] == 0xC,
               "draws B and C rendered into the same target after the cuts (targets, viewport, scissor, signature, "
               "pipeline, topology given to each new host list)");
        expect(px[3] == 0, "column 3 holds the clear (no draw covered it)");
        expect(messages_since(from_msg, "direct list cut twice") == 0, "no host messages for the direct list cut twice");

        // The same list with an RTV written after the targets were set: the cut is refused (target views written).
        static volatile UINT64 r[4];
        r[0] = r[2] = 1;
        const uint64_t cuts2 = X.counter("list_cuts"), late2 = X.counter("late_gates");
        da->Reset();
        dl->Reset(da, nullptr);
        setup(dl);
        c.device->CreateRenderTargetView(target, nullptr, rtv_other);   // another slot: the bound one is unchanged
        wait(dl, &r[0]);
        draw(dl, 0x1A, 0);
        write(dl, &r[1]);
        wait(dl, &r[2]);
        draw(dl, 0x1B, 1);
        write(dl, &r[3]);
        HR(dl->Close());
        from_msg = X.message_count();
        run_direct(nullptr, 0);
        for (const ULONGLONG until = GetTickCount64() + 10000; r[3] != 1 && GetTickCount64() < until;) Sleep(1);
        done = finish(c, c.queue[0]);
        const uint64_t refused_t = X.counter("cuts_refused_targets") - refused_targets,
                       cuts2_n = X.counter("list_cuts") - cuts2, late2_n = X.counter("late_gates") - late2;
        const bool read2 = read_pixels();
        printf("  the same list with an RTV written after its targets were set: done %s; values %llu %llu %llu %llu; "
               "pixels %#x %#x %#x (0x1a 0x1b 0xc); lists cut %llu, refused (target views written) %llu, gates opened "
               "late %llu\n",
               done && read2 ? "yes" : "NO", r[0], r[1], r[2], r[3], px[0], px[1], px[2], cuts2_n, refused_t, late2_n);
        expect(done && read2 && r[1] == 1 && r[3] == 1, "every value of the list with a refused cut is written");
        expect(cuts2_n == 0 && refused_t == 1, "the cut is refused by name when an RTV was written after the targets were set");
        expect(px[0] == 0x1A && px[1] == 0x1B && px[2] == 0xC, "both draws of the list with a refused cut rendered (one host list)");
        expect(late2_n == 0, "no gate of the list with a refused cut runs out of time");
        expect(messages_since(from_msg, "refused cut") == 0, "no host messages for the list with a refused cut");
        for (auto* l : cl) l->Release();
        dl->Release();
        da->Release();
        ca->Release();
        pso->Release();
        rs->Release();
        rtvs->Release();
        readback->Release();
        target->Release();
    }

    if (gate_stall_cases(c)) {
        return 1;
    }
    if (gate_slow_cases(c)) {
        return 1;
    }
    finish(c, c.queue[0]);
    picture->Release();
    gate->Release();
    for (int t = 0; t < 3; t++) {
        c.list[t]->Release();
        c.allocator[t]->Release();
        c.queue[t]->Release();
    }
    c.fence->Release();
    c.device->Release();
    CloseHandle(c.event);
    printf("xstest --sync: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 5 : 0;
}
