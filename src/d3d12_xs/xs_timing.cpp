// d3d12_xs: XL_D3D_GPU_TIMING=1 (or =<file.csv>): a GPU timeline of every list the title submits.
//
// What it is for: queue overlap (graphics, async compute, copy), GPU bubbles between submissions, and how long each list
// runs, once the title's real frame runs on the host. Two timestamps per list (EndQuery TIMESTAMP at Reset and at Close),
// resolved into one readback buffer by the list itself; when the queue's fence says the list has completed (a fence
// value is signalled after each submission while timing is on), the pair is read and written as one CSV line:
//   frame, queue, queue type, list, submitted_us, start_us, end_us, gpu_us
// with times in microseconds of the CPU's QueryPerformanceCounter since the first entry (GPU ticks are converted with
// each queue's clock calibration), plus one "present" line per frame. Default file:
// C:\gulfstream-work\xl-scratch\gpu-timing\timeline_<pid>.csv (outside the tree: the timeline is of the title's frame).
// Written every 30 presents (the title is ended by the launcher, not shut down).
// Lists of copy queues are not timed (their timestamps need another heap type; this title does not use its copy queue).
// Off by default: nothing is recorded and the hot path pays one byte compare at Reset and Close.
#include "xs_todo.h"

#include <cstdio>
#include "xshader.h"
#include "xs_cost.h"

namespace xs {

bool g_gpu_timing = false;
double g_gpu_frame_ms = -1;   // XL_OVERLAY: GPU busy time (sum of list durations) resolved by the last present; -1: none

void profile_graphics(const Pipeline*, uint64_t*, uint64_t*, int*);
namespace {
// The diagnostic bank never wraps. Even a closed recording replayed much later
// cannot write into a newer recording's timestamps.
// The first world trace used 131,072 list pairs by frame 1,976, before the
// final 394 frames. The larger banks only exist in an explicit world profile.
constexpr uint32_t profile_lists = 524288, profile_ops = 1048576;
// D3D12 direct dispatch counts fit in 16 bits each. The three counts occupy existing padding.
struct Op { uint64_t key, pixel; uint32_t next; int wave; bool compute; uint16_t groups[3]; };
static_assert(sizeof(Op) == 32);
const uint32_t kSlots = 16384;     // pairs of timestamps in flight (a list's recording owns one until it is read)
struct Entry {
    uint32_t slot, queue, list, head, serial;
    uint64_t frame, fence, submitted;
};
const uint32_t kEntries = 16384;
struct State {
    SRWLOCK lock = SRWLOCK_INIT;
    host::ID3D12QueryHeap* heap = nullptr;
    host::ID3D12Resource* readback = nullptr;
    const uint64_t* ticks = nullptr;   // the readback buffer, mapped for good
    std::atomic<uint32_t> next{0};
    Entry entries[kEntries];
    uint32_t first = 0, count = 0;
    FILE* file = nullptr;
    FILE* cpu = nullptr;
    Op* ops = nullptr;
    std::atomic<uint8_t>* replay = nullptr;
    std::atomic<uint32_t> op_count{0};
    std::atomic<uint64_t> op_dropped{0};
    uint32_t profile_from = 0;
    uint64_t qpc_frequency = 0, qpc_origin = 0;
    struct Calibration { uint64_t gpu, cpu, frequency; } calibration[64]{};
    uint32_t own_slot = ~0u;
    uint64_t lines = 0, dropped = 0;
} g;

uint64_t qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}
double us_of_qpc(uint64_t t) { return (double)(int64_t)(t - g.qpc_origin) * 1e6 / (double)g.qpc_frequency; }
double us_of_gpu(uint32_t queue, uint64_t ticks) {
    const State::Calibration& c = g.calibration[queue & 63];
    if (!c.frequency) {
        return 0;
    }
    const double cpu = (double)c.cpu + ((double)(int64_t)(ticks - c.gpu)) * (double)g.qpc_frequency / (double)c.frequency;
    return (cpu - (double)g.qpc_origin) * 1e6 / (double)g.qpc_frequency;
}
uint32_t slot_take() {
    const uint32_t i = g.next.fetch_add(1, std::memory_order_relaxed);
    return g.ops ? (i < profile_lists ? i : UINT32_MAX) : i % kSlots;
}
}  // namespace

void timing_start() {
    static SRWLOCK once = SRWLOCK_INIT;
    static bool done;
    AcquireSRWLockExclusive(&once);
    if (done) {
        ReleaseSRWLockExclusive(&once);
        return;
    }
    done = true;
    wchar_t value[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"XL_D3D_GPU_TIMING", value, MAX_PATH);
    if (!n && g_world_profile) { wcscpy_s(value,L"1"); n = 1; }
    if (!n || n >= MAX_PATH || (value[0] == L'0' && !value[1])) {
        ReleaseSRWLockExclusive(&once);
        return;
    }
    wchar_t path[MAX_PATH];
    if (value[0] == L'1' && !value[1]) {
        CreateDirectoryW(L"C:\\gulfstream-work\\xl-scratch", nullptr);
        CreateDirectoryW(L"C:\\gulfstream-work\\xl-scratch\\gpu-timing", nullptr);
        swprintf_s(path, L"C:\\gulfstream-work\\xl-scratch\\gpu-timing\\timeline_%lu.csv", GetCurrentProcessId());
    } else {
        wcscpy_s(path, value);
    }
    host::D3D12_QUERY_HEAP_DESC qd{};
    qd.Type = host::D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = (g_world_profile ? profile_lists + profile_ops : kSlots) * 2;
    host::D3D12_HEAP_PROPERTIES hp{};
    hp.Type = host::D3D12_HEAP_TYPE_READBACK;
    host::D3D12_RESOURCE_DESC rd{};
    rd.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = uint64_t(qd.Count) * sizeof(uint64_t);
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped = nullptr;
    if (FAILED(g_host.device->CreateQueryHeap(&qd, __uuidof(host::ID3D12QueryHeap), (void**)&g.heap)) ||
        FAILED(g_host.device->CreateCommittedResource(&hp, host::D3D12_HEAP_FLAG_NONE, &rd, host::D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, __uuidof(host::ID3D12Resource), (void**)&g.readback)) ||
        FAILED(g.readback->Map(0, nullptr, &mapped)) || _wfopen_s(&g.file, path, L"w") || !g.file) {
        xl::log("d3d12_xs GPU timing: could not start (query heap, readback buffer or %ls)", path);
        if (g.readback) {
            g.readback->Release();
            g.readback = nullptr;
        }
        if (g.heap) {
            g.heap->Release();
            g.heap = nullptr;
        }
        ReleaseSRWLockExclusive(&once);
        return;
    }
    if (g_world_profile) {
        g.ops = static_cast<Op*>(VirtualAlloc(nullptr, profile_ops * sizeof(Op) + profile_lists, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!g.ops) {
            xl::log("d3d12_xs world profile metadata unavailable");
        } else {
            g.replay = reinterpret_cast<std::atomic<uint8_t>*>(g.ops + profile_ops);
            wchar_t v[16]{}, cpu_path[MAX_PATH + 12];
            g.profile_from = GetEnvironmentVariableW(L"XL_PROFILE_FROM", v, 16) ? _wtoi(v) : 0;
            swprintf_s(cpu_path, L"%ls.cpu.tsv", path);
            if (!_wfopen_s(&g.cpu, cpu_path, L"w")) setvbuf(g.cpu, nullptr, _IOFBF, 1 << 20);
        }
    }
    g.ticks = (const uint64_t*)mapped;
    setvbuf(g.file, nullptr, _IOFBF, 1 << 20);
    fprintf(g.file, "kind,frame,queue,queue_type,list,submitted_us,start_us,end_us,gpu_us,program,pixel,wave_mask,stage,groups_x,groups_y,groups_z\n");
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g.qpc_frequency = (uint64_t)f.QuadPart;
    g.qpc_origin = qpc_now();
    g_gpu_timing = true;
    xl::log("d3d12_xs GPU timing: on, every list's start and end into %ls (%u pairs in flight at most)", path, kSlots);
    ReleaseSRWLockExclusive(&once);
}

void timing_list_begin(List* l) {
    if (l->m_Type == D3D12_COMMAND_LIST_TYPE_COPY || l->m_Type == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        l->timing_slot = ~0u;
        return;
    }
    l->timing_ops = 0;
    l->timing_slot = slot_take();
    if (l->timing_slot == UINT32_MAX) return;
    l->h->EndQuery(g.heap, host::D3D12_QUERY_TYPE_TIMESTAMP, l->timing_slot * 2);
}
void timing_list_end(List* l) {
    l->h->EndQuery(g.heap, host::D3D12_QUERY_TYPE_TIMESTAMP, l->timing_slot * 2 + 1);
    l->h->ResolveQueryData(g.heap, host::D3D12_QUERY_TYPE_TIMESTAMP, l->timing_slot * 2, 2, g.readback,
                           (uint64_t)l->timing_slot * 16);
}

uint32_t timing_program_begin(List* l, bool compute, UINT x, UINT y, UINT z) {
    if (!g.ops || l->timing_slot == UINT32_MAX || counters.frames.load(std::memory_order_relaxed) < g.profile_from) return UINT32_MAX;
    uint32_t id = g.op_count.fetch_add(1, std::memory_order_relaxed);
    if (id >= profile_ops) { ++g.op_dropped; return UINT32_MAX; }
    auto* p = compute ? l->compute_pipeline : l->graphics_pipeline;
    if (p && p->base) p = p->base;
    Op& op = g.ops[id];
    op.compute = compute;
    op.groups[0] = (uint16_t)x;
    op.groups[1] = (uint16_t)y;
    op.groups[2] = (uint16_t)z;
    op.wave = -1;
    if (compute && p) {
        op.key = p->key;
        if (p->dred_reflection) op.wave = (int)static_cast<const Reflection*>(p->dred_reflection)->model;  // compute: 0 lane, 1 wave, 2 paired, 3 hybrid
    } else if (p) profile_graphics(p, &op.key, &op.pixel, &op.wave);
    op.next = l->timing_ops;
    l->timing_ops = id + 1;
    l->h->EndQuery(g.heap, host::D3D12_QUERY_TYPE_TIMESTAMP, 2 * (profile_lists + id));
    return id;
}
void timing_program_end(List* l, uint32_t id) {
    if (id == UINT32_MAX) return;
    uint32_t first = 2 * (profile_lists + id);
    l->h->EndQuery(g.heap, host::D3D12_QUERY_TYPE_TIMESTAMP, first + 1);
    l->h->ResolveQueryData(g.heap, host::D3D12_QUERY_TYPE_TIMESTAMP, first, 2, g.readback, uint64_t(first)*8);
}
void timing_ring(List* list, Queue* q, uint64_t point, uint32_t reserved, uint32_t copied, uint32_t shared,
                 const uint32_t* bins, uint64_t live) {
    uint64_t frame = counters.frames.load(std::memory_order_relaxed);
    if (g.cpu && frame >= g.profile_from)
        fprintf(g.cpu,"ring\t%llu\t%p\t%u\t%llu\t%u\t%u\t%u\t%llu\t%u\t%u\t%u\t%u\t%u\n",
                frame,list,q->serial,point,reserved,copied,shared,live,bins[0],bins[1],bins[2],bins[3],bins[4]);
}
void timing_replay(List* l) {
    if (g.replay && l->timing_slot != UINT32_MAX) g.replay[l->timing_slot].store(1);
}

static void entry_push(Queue* q, uint32_t slot, uint32_t list, uint64_t fence, uint32_t head = 0) {
    State::Calibration& c = g.calibration[q->index & 63];
    if (!c.frequency) {
        q->h->GetTimestampFrequency(&c.frequency);
        q->h->GetClockCalibration(&c.gpu, &c.cpu);
    }
    if (g.count == kEntries) {
        g.dropped++;
        return;
    }
    g.entries[(g.first + g.count) % kEntries] = {slot, q->index, list, head, q->serial, counters.frames.load(std::memory_order_relaxed),
                                                 fence, qpc_now()};
    g.count++;
}

void timing_submitted(Queue* q, List* const* lists, UINT count, uint64_t fence_value) {
    AcquireSRWLockExclusive(&g.lock);
    for (UINT i = 0; i < count; i++) {
        if (lists[i]->timing_slot != ~0u) {
            entry_push(q, lists[i]->timing_slot, (uint32_t)(((uintptr_t)lists[i] >> 4) & 0xFFFFFF), fence_value, lists[i]->timing_ops);
        }
    }
    ReleaseSRWLockExclusive(&g.lock);
}

// Our present copy: begin / end in its list, then (list null) the entry with the fence value of its submission.
void timing_own(Queue* q, host::ID3D12GraphicsCommandList* list, bool begin, uint64_t fence_value) {
    if (list && begin) {
        g.own_slot = slot_take();
        if (g.own_slot == UINT32_MAX) return;
        list->EndQuery(g.heap, host::D3D12_QUERY_TYPE_TIMESTAMP, g.own_slot * 2);
    } else if (g.own_slot == UINT32_MAX) return;
    else if (list) {
        list->EndQuery(g.heap, host::D3D12_QUERY_TYPE_TIMESTAMP, g.own_slot * 2 + 1);
        list->ResolveQueryData(g.heap, host::D3D12_QUERY_TYPE_TIMESTAMP, g.own_slot * 2, 2, g.readback,
                               (uint64_t)g.own_slot * 16);
    } else {
        AcquireSRWLockExclusive(&g.lock);
        entry_push(q, g.own_slot, 0 /* list 0: the layer's present copy */, fence_value);
        ReleaseSRWLockExclusive(&g.lock);
    }
}

// At each present: the entries whose lists have completed go to the file, in submission order per queue.
void timing_frame() {
    AcquireSRWLockExclusive(&g.lock);
    uint64_t completed[64];
    for (auto& c : completed) {
        c = ~0ull;
    }
    uint32_t kept = 0;
    double busy_us = 0;
    for (uint32_t i = 0; i < g.count; i++) {
        Entry& e = g.entries[(g.first + i) % kEntries];
        Queue* q = queue_at(e.queue);
        if (!q || q->serial != e.serial || (g.replay && g.replay[e.slot].load())) { ++g.dropped; continue; }
        if (completed[e.queue & 63] == ~0ull) {
            completed[e.queue & 63] = q ? q->progress->GetCompletedValue() : ~1ull;
        }
        if (q && completed[e.queue & 63] < e.fence) {
            g.entries[(g.first + kept++) % kEntries] = e;
            continue;
        }
        if (q) {
            const uint64_t start = g.ticks[e.slot * 2], end = g.ticks[e.slot * 2 + 1];
            const double s = us_of_gpu(e.queue, start), t = us_of_gpu(e.queue, end);
            fprintf(g.file, "list,%llu,%u,%d,%u,%.1f,%.1f,%.1f,%.1f\n", e.frame, e.queue, (int)q->desc.Type, e.list,
                    us_of_qpc(e.submitted), s, t, end >= start ? t - s : -1.0);
            for (uint32_t link = e.head; link; ) {
                uint32_t id = link - 1;
                const Op& op = g.ops[id];
                uint32_t first = 2*(profile_lists+id);
                uint64_t lo = g.ticks[first], hi = g.ticks[first+1];
                if (g.replay[e.slot].load()) break;
                if (hi >= lo && lo >= start && hi <= end) {
                    double a = us_of_gpu(e.queue,lo), b = us_of_gpu(e.queue,hi);
                    fprintf(g.file,"program,%llu,%u,%d,%u,%.1f,%.1f,%.1f,%.1f,%016llx,%016llx,%d,%s,%u,%u,%u\n",
                        e.frame,e.queue,(int)q->desc.Type,e.list,us_of_qpc(e.submitted),a,b,b-a,op.key,op.pixel,op.wave,
                        op.compute?"CS":"graphics",unsigned(op.groups[0]),unsigned(op.groups[1]),unsigned(op.groups[2]));
                }
                link = op.next;
            }
            g.lines++;
            if (end >= start && e.list != 0) {
                busy_us += t - s;
            }
        }
    }
    g.count = kept;
    if (busy_us > 0) {
        g_gpu_frame_ms = busy_us / 1000.0;   // the lists that completed since the last present
    }
    const uint64_t frame = counters.frames.load(std::memory_order_relaxed);
    fprintf(g.file, "present,%llu,,,,%.1f,,,\n", frame, us_of_qpc(qpc_now()));
    if (g.cpu && frame >= g.profile_from) profile_frame(g.cpu,frame);
    if (frame % 30 == 0) {
        if (g.cpu) fflush(g.cpu);
        fflush(g.file);   // the title is ended, not shut down: what is written must already be in the file
        // The GPU's clock drifts against the CPU's (~8 ppm here: 0.3 ms after 36 s): calibrated again every 30 frames.
        for (uint32_t i = 0; i < 64; i++) {
            Queue* q = queue_at(i);
            if (q && g.calibration[i].frequency) {
                q->h->GetClockCalibration(&g.calibration[i].gpu, &g.calibration[i].cpu);
            }
        }
    }
    ReleaseSRWLockExclusive(&g.lock);
}

void timing_stop() {
    if (!g_gpu_timing) {
        return;
    }
    AcquireSRWLockExclusive(&g.lock);
    g_gpu_timing = false;
    if (g.ops) {
        xl::log("world profile program samples attempted %u dropped at capacity %llu", g.op_count.load(), g.op_dropped.load());
        VirtualFree(g.ops,0,MEM_RELEASE);
        g.ops = nullptr;
    }
    if (g.cpu) { fclose(g.cpu); g.cpu = nullptr; }
    if (g_world_profile) profile_stop();
    if (g.file) {
        fclose(g.file);
        g.file = nullptr;
    }
    xl::log("d3d12_xs GPU timing: %llu lists written, %llu not (the entry ring was full), %u still in flight at the end",
            g.lines, g.dropped, g.count);
    if (g.readback) {
        g.readback->Unmap(0, nullptr);
        g.readback->Release();
        g.readback = nullptr;
    }
    if (g.heap) {
        g.heap->Release();
        g.heap = nullptr;
    }
    ReleaseSRWLockExclusive(&g.lock);
}

}  // namespace xs
