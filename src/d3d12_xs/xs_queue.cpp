// d3d12_xs: command queues, presentation, frame events.
//
// Submission is the host's: ExecuteCommandLists hands the host lists the title recorded to the host queue, on the
// calling thread. Signals and waits are the host's.
//
// The console has no swap chain: the title presents one of its own textures (PresentX) and paces itself with frame
// events (SetFrameIntervalX / ScheduleFrameEventX / WaitFrameEventX). Here PresentX copies that texture into the back
// buffer of a host swap chain on a window of ours, and the frame origin is a waitable timer on absolute deadlines.
#include "xs_todo.h"
#include "xs_cost.h"
#include "xs_queue_group.h"
#include "xs_sync_diag.h"
#include "xs_capture.h"
#include "xs_overlay.h"
#include "xs_gview.h"
#include "xl_mem.h"
#include <memory>

namespace xs {

D3D12CommandQueue_Function_Table queue_table;
host::DXGI_FORMAT host_format(DXGI_FORMAT format);

static inline Queue* Q(ID3D12CommandQueue* queue) { return static_cast<Queue*>(queue); }

// The title's queues: for draining them when memory the GPU may still read goes away (a pinned pool, I3), for frame
// points (xs_sync.cpp) and the GPU timeline. A slot is a queue's index for its life; creation and destruction only.
static SRWLOCK g_queues_lock = SRWLOCK_INIT;
static Queue* g_queues[64];
static std::atomic<uint32_t> g_queue_slots;   // slots ever used (the table is scanned up to here)
static std::atomic<uint32_t> g_queue_serial;
static void queue_remember(Queue* queue) {
    AcquireSRWLockExclusive(&g_queues_lock);
    for (uint32_t i = 0; i < 64; i++) {
        if (!g_queues[i]) {
            g_queues[i] = queue;
            queue->index = i;
            if (i + 1 > g_queue_slots.load()) {
                g_queue_slots.store(i + 1);
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_queues_lock);
}
uint32_t queue_count() { return g_queue_slots.load(std::memory_order_acquire); }
void queues_shared(bool acquire) {
    if (acquire) {
        AcquireSRWLockShared(&g_queues_lock);
    } else {
        ReleaseSRWLockShared(&g_queues_lock);
    }
}
Queue* queue_at(uint32_t index) { return index < 64 ? g_queues[index] : nullptr; }
void screen_forget(Queue* queue);
// Queues the title let go while their work was not done (queue_forget's wait ran out, e.g. parked at a gate; drainfix
// audit S2): their progress fence (a reference of ours) and last value. Until each has reached it, no point counts as
// passed and no drain as through: memory a deferred release holds may still be used by that work. Entries leave once
// reached (a removed device reports UINT64_MAX: reached). Rare: a short table under its own lock (a leaf), its count read
// lock-free. XL_QUEUE_FORGET_OLD=1 (the control of xmem_vram_test --forgotten-queue): nothing is kept, as before.
struct Forgotten {
    host::ID3D12Fence* fence;
    uint64_t value;
};
static const uint32_t kForgotten = 64;
static SRWLOCK g_forgotten_lock = SRWLOCK_INIT;
static Forgotten g_forgotten[kForgotten];
static std::atomic<uint32_t> g_forgotten_n;
static std::atomic<uint64_t> g_forgotten_kept, g_forgotten_full;
static bool forget_old() {
    static const bool on = [] {
        wchar_t v[8];
        const bool set = GetEnvironmentVariableW(L"XL_QUEUE_FORGET_OLD", v, 8) && v[0] == L'1';   // (see forget_old)
        if (set) {
            xl::log("d3d12_xs: XL_QUEUE_FORGET_OLD=1 (control): a queue let go with work outstanding counts as passed");
        }
        return set;
    }();
    return on;
}
static void forgotten_add(host::ID3D12Fence* fence, uint64_t value) {
    if (forget_old()) {
        return;
    }
    AcquireSRWLockExclusive(&g_forgotten_lock);
    const uint32_t n = g_forgotten_n.load(std::memory_order_relaxed);
    const bool room = n < kForgotten;
    if (room) {
        fence->AddRef();
        g_forgotten[n] = {fence, value};
        g_forgotten_n.store(n + 1, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_forgotten_lock);
    if (room) {
        g_forgotten_kept++;
    } else if (g_forgotten_full++ < 4) {
        xl::log("d3d12_xs: no room to remember a queue that went with work outstanding: it counts as passed (counted)");
    }
}
// True when every forgotten queue has reached its value; the entries that have leave (their fence reference with them).
static bool forgotten_done() {
    if (!g_forgotten_n.load(std::memory_order_acquire)) {
        return true;
    }
    AcquireSRWLockExclusive(&g_forgotten_lock);
    const uint32_t n = g_forgotten_n.load(std::memory_order_relaxed);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (g_forgotten[i].fence->GetCompletedValue() >= g_forgotten[i].value) {
            g_forgotten[i].fence->Release();
        } else {
            g_forgotten[kept++] = g_forgotten[i];
        }
    }
    g_forgotten_n.store(kept, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_forgotten_lock);
    return kept == 0;
}
// For queues_drain: each forgotten queue is waited for (bounded, 2 s each; the lock is not held while waiting).
static bool forgotten_drain() {
    if (!g_forgotten_n.load(std::memory_order_acquire)) {
        return true;
    }
    Forgotten copy[kForgotten];
    AcquireSRWLockShared(&g_forgotten_lock);
    const uint32_t n = g_forgotten_n.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; i++) {
        copy[i] = g_forgotten[i];
        copy[i].fence->AddRef();
    }
    ReleaseSRWLockShared(&g_forgotten_lock);
    bool through = true;
    for (uint32_t i = 0; i < n; i++) {
        through = through && cpu_wait_fence(copy[i].fence, copy[i].value, 2000, W_DRAIN);
        copy[i].fence->Release();
    }
    return forgotten_done() && through;
}
// A queue the title lets go: what it still has on the GPU (our present copies, the swap chain's presents) is waited for,
// bounded, before its lists and the swap chain made on it go. Lists still on the GPU after that are parked (released
// when their fence passes), never released under the GPU. Frame points skip it from now on (its serial); points and
// drains wait for it through the forgotten table when its wait ran out.
void queue_forget(Queue* queue) {
    AcquireSRWLockExclusive(&queue->submit_lock);
    const uint64_t last = ++queue->progress_value;
    queue->h->Signal(queue->progress, last);
    ReleaseSRWLockExclusive(&queue->submit_lock);
    const bool done = cpu_wait_fence(queue->progress, last, 2000, W_DRAIN);
    if (!done) {
        xl::log("d3d12_xs: queue %p goes with work the GPU has not done in 2 s: its own lists stay until it has, and no "
                "point of the title's queues counts as passed before it", queue);
        forgotten_add(queue->progress, last);   // before it leaves the table: a reader sees one of the two
    }
    screen_forget(queue);   // the swap chain on its host queue (the next present makes one on its own queue)
    AcquireSRWLockExclusive(&g_queues_lock);
    for (Queue*& q : g_queues) {
        if (q == queue) {
            q = nullptr;
        }
    }
    ReleaseSRWLockExclusive(&g_queues_lock);
    for (OwnList& o : queue->own) {
        if (o.list) {
            if (done || queue->progress->GetCompletedValue() >= o.value) {
                o.list->Release();
                o.allocator->Release();
            } else {
                own_park(queue->progress, o.value, o.allocator, o.list);
            }
            o = {};
        }
    }
}
// Every queue signals its one fence and is waited for, bounded (2 s per queue, said when it times out). Waits on the
// CPU: only for memory that goes away (a pinned pool) or when retirement is full, never per frame.
static std::atomic<uint64_t> g_drain_timeouts;
bool queues_drain(const char* why) {
    AcquireSRWLockShared(&g_queues_lock);
    uint64_t values[64] = {};
    for (uint32_t i = 0; i < 64; i++) {
        if (Queue* q = g_queues[i]) {
            AcquireSRWLockExclusive(&q->submit_lock);
            values[i] = ++q->progress_value;
            q->h->Signal(q->progress, values[i]);
            ReleaseSRWLockExclusive(&q->submit_lock);
        }
    }
    bool timed_out = false;
    for (uint32_t i = 0; i < 64 && !timed_out; i++) {
        if (Queue* q = g_queues[i]) {
            timed_out = !cpu_wait_fence(q->progress, values[i], 2000, W_DRAIN);
        }
    }
    ReleaseSRWLockShared(&g_queues_lock);
    if (!timed_out) {
        timed_out = !forgotten_drain();   // queues the title let go with work outstanding (S2)
    }
    if (timed_out) {
        g_drain_timeouts.fetch_add(1, std::memory_order_relaxed);
        xl::log("d3d12_xs: the title's queues did not drain within 2 s (%s): nothing they may use is freed", why);
    }
    return !timed_out;
}

// Releases behind a point (a drain timed out: a queue waits at a gate, or the GPU is far behind). Rare (pools and page
// homes released while a queue is parked): a short table under its own lock, its count read lock-free by the pollers
// (one relaxed load per present and per texture-worker round while it is empty). An entry's `fn` runs outside the lock.
// Different from before (2026-12-02; the hazard XCL fixed for its own design in f5a57437, no code taken): the callers
// freed after the timed-out drain anyway, and the title's queue then ran into the freed memory when its gate opened.
struct PointRelease {
    void (*fn)(void*);
    void* context;
    const char* what;
    uint64_t values[64];
    uint32_t serials[64];
};
static const uint32_t kPointReleases = 256;
static SRWLOCK g_pr_lock = SRWLOCK_INIT;
static PointRelease* g_pr[kPointReleases];
static std::atomic<uint32_t> g_pr_n;
static std::atomic<uint64_t> g_pr_deferred, g_pr_done, g_pr_full;
// XL_DRAIN_TIMEOUT_FREE=1: the control of xmem_vram_test --gated-release (build.cmd expects it to FAIL): every caller
// frees after a timed-out drain, as before. Read once.
bool drain_timeout_free() {
    static const bool on = [] {
        wchar_t v[8];
        const bool set = GetEnvironmentVariableW(L"XL_DRAIN_TIMEOUT_FREE", v, 8) && v[0] == L'1';
        if (set) {
            xl::log("d3d12_xs: XL_DRAIN_TIMEOUT_FREE=1 (control): memory is freed after a drain that timed out, as before");
        }
        return set;
    }();
    return on;
}
void release_after_point(void (*fn)(void*), void* context, const char* what) {
    PointRelease* e = (PointRelease*)HeapAlloc(GetProcessHeap(), 0, sizeof(PointRelease));
    if (e) {
        e->fn = fn;
        e->context = context;
        e->what = what;
        queues_point(e->values, e->serials);
    }
    AcquireSRWLockExclusive(&g_pr_lock);
    const uint32_t n = g_pr_n.load(std::memory_order_relaxed);
    const bool room = e && n < kPointReleases;
    if (room) {
        g_pr[n] = e;
        g_pr_n.store(n + 1, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_pr_lock);
    if (!room) {
        // No room (256 releases behind points, or no memory for the entry): kept for good, never freed under the GPU.
        if (e) {
            HeapFree(GetProcessHeap(), 0, e);
        }
        if (g_pr_full.fetch_add(1) < 4) {
            xl::log("d3d12_xs: no room to release %s behind a point: it is kept for good (a leak, counted)", what);
        }
        return;
    }
    if (g_pr_deferred.fetch_add(1) < 32) {
        xl::log("d3d12_xs: %s is released only once the title's queues have passed a point (the drain timed out); %u waiting",
                what, n + 1);
    }
}
static std::atomic<uint32_t> g_pr_running;   // taken off the list, their release not finished yet
void point_releases_run(bool at_end) {
    if (!g_pr_n.load(std::memory_order_relaxed)) {
        return;
    }
    PointRelease* due[kPointReleases];
    uint32_t d = 0, kept = 0;
    AcquireSRWLockExclusive(&g_pr_lock);
    const uint32_t n = g_pr_n.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; i++) {
        if (queues_point_done(g_pr[i]->values, g_pr[i]->serials)) {
            due[d++] = g_pr[i];
        } else {
            g_pr[kept++] = g_pr[i];
        }
    }
    g_pr_running.fetch_add(d);   // still waiting (for the counters) until each has run
    g_pr_n.store(kept, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_pr_lock);
    for (uint32_t i = 0; i < d; i++) {
        due[i]->fn(due[i]->context);
        g_pr_running.fetch_sub(1);
        if (g_pr_done.fetch_add(1) < 32) {
            xl::log("d3d12_xs: %s released: the title's queues passed its point", due[i]->what);
        }
        HeapFree(GetProcessHeap(), 0, due[i]);
    }
    if (at_end && kept) {
        xl::log("d3d12_xs: %u releases still wait for a point as the device goes: kept (the process takes them)", kept);
    }
    if (at_end && !forgotten_done()) {
        xl::log("d3d12_xs: %u queues the title let go still have work outstanding as the device goes: their fences are kept",
                g_forgotten_n.load());
    }
}
// The host Waits a title queue was given, noted for stall_report (xs.h). A leaf lock per queue; the entry replaced
// gives its fence reference back outside it.
thread_local Queue* t_submitting;
void host_wait_note(Queue* q, HostWaitKind kind, host::ID3D12Fence* fence, uint64_t value) {
    if (!q) {
        q = t_submitting;
    }
    if (!q || !fence) {
        return;
    }
    fence->AddRef();
    AcquireSRWLockExclusive(&q->wait_lock);
    Queue::HostWait& w = q->waits[q->wait_n++ % _countof(q->waits)];
    host::ID3D12Fence* const old = w.fence;
    w.fence = fence;
    w.value = value;
    w.progress = *(volatile uint64_t*)&q->progress_value;   // the Wait lies behind this signal of the queue's fence
    w.ticks = GetTickCount64();
    w.kind = kind;
    ReleaseSRWLockExclusive(&q->wait_lock);
    if (old) {
        old->Release();
    }
}
// What parks a queue: its fence's completed value C says how far the GPU got; a Wait noted when the last value
// signalled was P >= C lies behind that point, and the oldest such Wait whose fence has not reached its value is
// where the queue sits (the GPU takes a queue's Waits in order). None: the queue is executing lists, or more than the
// ring's Waits were issued since (said). Takes the queue table shared only if it is free (a caller may hold it).
static std::atomic<uint64_t> g_stall_reports, g_stall_parked[HW_COUNT];
void stall_report(host::ID3D12Fence* fence, uint64_t value, const char* where) {
    if (g_stall_reports.fetch_add(1) >= 32) {
        return;
    }
    static const char* const kinds[HW_COUNT] = {"a gate (a value in title memory)", "a fence wait recorded in a list",
                                                "the upload fence",                 "the ticket fence (X4)",
                                                "the title's own Wait",             "the tile-mapping queue",
                                                "target initialisation"};
    char textures[400];
    texture_stall_text(textures, sizeof textures);
    xl::log("d3d12_xs stall report (%s): the awaited fence %p is at %llu of %llu; %s", where, fence,
            fence ? fence->GetCompletedValue() : 0, value, textures);
    if (!TryAcquireSRWLockShared(&g_queues_lock)) {
        xl::log("d3d12_xs stall report: the queue table is being changed: no queue lines");
        return;
    }
    for (uint32_t i = 0; i < 64; i++) {
        Queue* q = g_queues[i];
        if (!q || !q->progress) {
            continue;
        }
        const uint64_t completed = q->progress->GetCompletedValue(), signalled = *(volatile uint64_t*)&q->progress_value;
        const uint64_t raw_done = q->raw_fence ? q->raw_fence->GetCompletedValue() : 0,
                       raw_asked = *(volatile uint64_t*)&q->raw_value;
        const bool awaited = fence && (fence == q->progress || fence == q->raw_fence || fence == q->gate);
        if (!awaited && completed >= signalled && raw_done >= raw_asked) {
            continue;   // nothing outstanding on it
        }
        Queue::HostWait waits[_countof(q->waits)];
        AcquireSRWLockExclusive(&q->wait_lock);
        const uint32_t noted = q->wait_n, kept = noted < _countof(waits) ? noted : (uint32_t)_countof(waits);
        for (uint32_t k = 0; k < kept; k++) {   // oldest first
            waits[k] = q->waits[(noted - kept + k) % _countof(waits)];
            waits[k].fence->AddRef();
        }
        ReleaseSRWLockExclusive(&q->wait_lock);
        const uint64_t now = GetTickCount64();
        sync_diag::WaitNote notes[_countof(q->waits)];
        for (uint32_t k = 0; k < kept; k++) {
            notes[k] = {waits[k].value, waits[k].progress,
                        waits[k].progress < completed ? 0 : waits[k].fence->GetCompletedValue(), waits[k].kind};
        }
        unsigned behind = 0;
        const int at_k = sync_diag::parked_at(notes, kept, completed, &behind);   // (the rule: xs_sync_diag.h)
        const Queue::HostWait* first = at_k < 0 ? nullptr : &waits[at_k];
        const uint64_t first_at = at_k < 0 ? 0 : notes[at_k].at;
        const bool wrapped = kept && noted > kept && waits[0].progress >= completed;
        char text[320];
        if (first) {
            g_stall_parked[first->kind < HW_COUNT ? first->kind : 0].fetch_add(1, std::memory_order_relaxed);
            _snprintf_s(text, sizeof text, _TRUNCATE,
                        "PARKED at a host Wait for %s: fence %p must reach %llu and is at %llu (issued %llu ms ago behind "
                        "progress %llu)",
                        kinds[first->kind < HW_COUNT ? first->kind : 0], first->fence, first->value, first_at,
                        now - first->ticks, first->progress);
        } else {
            _snprintf_s(text, sizeof text, _TRUNCATE,
                        "no unsatisfied host Wait behind its completed point: it is executing lists or the GPU is busy%s",
                        wrapped ? " (or parked at a Wait older than the 16 noted)" : "");
        }
        xl::log("d3d12_xs stall report: queue serial %u (%p, type %d)%s: progress fence completed %llu of %llu signalled, "
                "directory readers completed %llu of %llu, gate %llu of %llu; host Waits noted %u, behind the completed "
                "point %u; %s",
                q->serial, q, (int)q->desc.Type, awaited ? ", THE AWAITED QUEUE" : "", completed, signalled, raw_done,
                raw_asked, q->gate ? q->gate->GetCompletedValue() : 0, q->gate_value, noted, behind, text);
        for (uint32_t k = 0; k < kept; k++) {
            waits[k].fence->Release();
        }
    }
    ReleaseSRWLockShared(&g_queues_lock);
}
// The gate classifier's question (xs_sync.cpp, at a stall only: rare): where does the queue with this serial stand? The
// same rule as stall_report (sync_diag::parked_at over the noted host Waits). Never waits for the queue table (the
// caller holds the completion items' lock); the queue's wait_lock is a leaf.
bool queue_where(uint32_t serial, QueueWhere* out) {
    *out = {};
    if (!TryAcquireSRWLockShared(&g_queues_lock)) {
        return false;
    }
    Queue* q = nullptr;
    for (uint32_t i = 0; i < 64 && !q; i++) {
        if (g_queues[i] && g_queues[i]->serial == serial && g_queues[i]->progress) {
            q = g_queues[i];
        }
    }
    if (q) {
        out->completed = q->progress->GetCompletedValue();
        out->signalled = *(volatile uint64_t*)&q->progress_value;
        Queue::HostWait waits[_countof(q->waits)];
        sync_diag::WaitNote notes[_countof(q->waits)];
        AcquireSRWLockExclusive(&q->wait_lock);
        const uint32_t noted = q->wait_n, kept = noted < _countof(waits) ? noted : (uint32_t)_countof(waits);
        for (uint32_t k = 0; k < kept; k++) {   // oldest first
            waits[k] = q->waits[(noted - kept + k) % _countof(waits)];
            waits[k].fence->AddRef();
        }
        ReleaseSRWLockExclusive(&q->wait_lock);
        for (uint32_t k = 0; k < kept; k++) {
            notes[k] = {waits[k].value, waits[k].progress,
                        waits[k].progress < out->completed ? 0 : waits[k].fence->GetCompletedValue(), waits[k].kind};
        }
        const int at = sync_diag::parked_at(notes, kept, out->completed);
        // More Waits were noted than kept, and the GPU has not passed the oldest kept one: an older Wait, no longer
        // noted, may be where the queue stands (audit N5). The caller takes the queue as unknown.
        out->wrapped = noted > kept && kept && waits[0].progress >= out->completed;
        if (at >= 0) {
            out->parked = true;
            out->kind = waits[at].kind;
            out->fence = waits[at].fence;   // (identity only: the reference goes below)
            out->value = waits[at].value;
            out->at = notes[at].at;
            out->issued_ms_ago = GetTickCount64() - waits[at].ticks;
        }
        for (uint32_t k = 0; k < kept; k++) {
            waits[k].fence->Release();
        }
    }
    ReleaseSRWLockShared(&g_queues_lock);
    return q != nullptr;
}
// A title queue with work outstanding whose fences have not moved for XL_STALL_REPORT_S seconds (default 10): the stall
// report, once per stall (the first 4 of a run). Nothing in the submit path waits for the GPU any more, so a queue
// parked for good no longer ends the process at a wait of ours: this is where its blocker gets named. Called about once
// a second by the census thread (xs_census.cpp, the only caller: the state below is its own); the queue table only if
// it is free. A queue the title parks itself for long (its own Wait, a gate on a value it writes late) is reported too.
static std::atomic<uint64_t> g_stall_idle_reports;
void queues_stall_check() {
    static const uint64_t limit_ms = [] {
        wchar_t v[16];
        const int s = GetEnvironmentVariableW(L"XL_STALL_REPORT_S", v, 16) ? _wtoi(v) : 10;
        return (uint64_t)(s < 1 ? 1 : s) * 1000;
    }();
    static uint64_t seen[64][2], since[64];
    static uint32_t serial[64];
    static bool said[64];
    if (!TryAcquireSRWLockShared(&g_queues_lock)) {
        return;
    }
    const uint64_t now = GetTickCount64();
    bool stalled = false;
    for (uint32_t i = 0; i < 64; i++) {
        Queue* q = g_queues[i];
        if (!q || !q->progress || !q->raw_fence) {
            since[i] = 0;
            continue;
        }
        const uint64_t done = q->progress->GetCompletedValue(), raw_done = q->raw_fence->GetCompletedValue();
        const bool outstanding = done < *(volatile uint64_t*)&q->progress_value || raw_done < *(volatile uint64_t*)&q->raw_value;
        if (!outstanding || !since[i] || serial[i] != q->serial || seen[i][0] != done || seen[i][1] != raw_done) {
            serial[i] = q->serial;
            seen[i][0] = done;
            seen[i][1] = raw_done;
            since[i] = outstanding ? now : 0;
            said[i] = false;
            continue;
        }
        if (now - since[i] >= limit_ms && !said[i]) {
            said[i] = true;
            stalled = true;
        }
    }
    ReleaseSRWLockShared(&g_queues_lock);
    if (stalled && g_stall_idle_reports.fetch_add(1) < 4) {
        xl::log("d3d12_xs: a title queue has had work outstanding for %llu s without progress on the GPU",
                limit_ms / 1000);
        stall_report(nullptr, 0, "a queue without progress");
    }
}
uint64_t release_test_counter(const char* name) {
    if (!name) return ~0ull;
    if (!strcmp(name, "stall_idle_reports")) return g_stall_idle_reports.load();
    if (!strcmp(name, "stall_reports")) return g_stall_reports.load();
    if (!strcmp(name, "stall_parked_title")) return g_stall_parked[HW_TITLE].load();
    if (!strcmp(name, "stall_parked_gate")) return g_stall_parked[HW_GATE].load();
    if (!strcmp(name, "stall_parked_upload")) return g_stall_parked[HW_UPLOAD].load();
    if (!strcmp(name, "stall_parked_ticket")) return g_stall_parked[HW_TICKET].load();
    if (!strcmp(name, "drain_timeouts")) return g_drain_timeouts.load();
    if (!strcmp(name, "point_releases_deferred")) return g_pr_deferred.load();
    if (!strcmp(name, "point_releases_done")) return g_pr_done.load();
    if (!strcmp(name, "point_releases_waiting")) return g_pr_n.load() + g_pr_running.load();
    if (!strcmp(name, "point_releases_full")) return g_pr_full.load();
    if (!strcmp(name, "queues_forgotten")) return g_forgotten_kept.load();
    if (!strcmp(name, "queues_forgotten_waiting")) return g_forgotten_n.load();
    return ~0ull;
}

// Taking each queue's submit lock is load-bearing: sync_execute holds it across all parts of a list cut at a wait, so
// the point lies behind the last part of a cut list in flight, which raw_window::forget's owners rely on (README
// invariant 6; audit N3). Keep it when changing this.
void queues_point(uint64_t values[64], uint32_t serials[64]) {
    AcquireSRWLockShared(&g_queues_lock);
    for (uint32_t i = 0; i < 64; i++) {
        values[i] = 0;
        serials[i] = 0;
        if (Queue* q = g_queues[i]) {
            AcquireSRWLockExclusive(&q->submit_lock);
            values[i] = ++q->progress_value;
            q->h->Signal(q->progress, values[i]);
            serials[i] = q->serial;
            ReleaseSRWLockExclusive(&q->submit_lock);
        }
    }
    ReleaseSRWLockShared(&g_queues_lock);
}
bool queues_point_done(const uint64_t values[64], const uint32_t serials[64]) {
    bool done = true;
    AcquireSRWLockShared(&g_queues_lock);
    for (uint32_t i = 0; i < 64 && done; i++) {
        Queue* q = g_queues[i];
        if (values[i] && q && q->serial == serials[i]) {
            done = q->progress->GetCompletedValue() >= values[i];
        }
    }
    ReleaseSRWLockShared(&g_queues_lock);
    return done && forgotten_done();   // (after the table: a queue that left it is in the forgotten table by then)
}

HRESULT queue_create(const D3D12XBOX_COMMAND_QUEUE_DESC* desc, REFIID iid, void** out) {
    if (!desc || !out) {
        return E_INVALIDARG;
    }
    host::D3D12_COMMAND_QUEUE_DESC d{};
    d.Type = desc->Type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? host::D3D12_COMMAND_LIST_TYPE_COMPUTE
             : desc->Type == D3D12_COMMAND_LIST_TYPE_COPY  ? host::D3D12_COMMAND_LIST_TYPE_COPY
                                                           : host::D3D12_COMMAND_LIST_TYPE_DIRECT;
    // Priority (flags bits 24-27, relative to other queues of the same pipe on the console): the console's high ones
    // become the host's HIGH (scheduled ahead of normal queues where the driver supports it); the host has nothing
    // below NORMAL. DISABLE_GPU_TIMEOUT is never passed on: a hang would no longer reset the user's display driver.
    const unsigned priority = ((unsigned)desc->Flags & D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_MASK) >>
                              D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_SHIFT;
    if (priority == D3D12XBOX_COMMAND_QUEUE_PRIORITY_HIGH || priority == D3D12XBOX_COMMAND_QUEUE_PRIORITY_HIGHER ||
        priority == D3D12XBOX_COMMAND_QUEUE_PRIORITY_HIGHEST) {
        d.Priority = host::D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    }
    host::ID3D12CommandQueue* h = nullptr;
    const UINT serial = ++g_queue_serial;
    XS_HR(create_title_queue(g_host.device, d, serial, &h));
    if (serial == 1) {
        host::D3D12_FEATURE_DATA_HARDWARE_SCHEDULING_QUEUE_GROUPINGS caps{};
        const HRESULT hr = g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_HARDWARE_SCHEDULING_QUEUE_GROUPINGS,
                                                              &caps, sizeof caps);
        xl::log("d3d12_xs: host scheduling groups: query %#lx, compute queues per direct queue %u",
                hr, caps.ComputeQueuesPer3DQueue);
    }
    timing_start();   // XL_D3D_GPU_TIMING (xs_timing.cpp), before the first list
    Queue* queue = pool_new<Queue>();
    object_init(queue, &queue_table, K_Queue);
    queue->h = h;
    queue->m_Type = desc->Type;
    queue->desc = *desc;
    queue->serial = serial;
    sync_queue_start(queue);
    queue_remember(queue);
    xl::log("d3d12_xs: command queue %p (type %d, flags %#x, engine or pipe %u, queue %u) is host queue %p (priority %s, creator %u)",
            queue, (int)desc->Type, (unsigned)desc->Flags, desc->EngineOrPipeIndex, desc->QueueIndex, h,
            d.Priority ? "high" : "normal", d.Type == host::D3D12_COMMAND_LIST_TYPE_COPY ? 0u : serial);
    HRESULT hr = queue->m_pFunction->QueryInterface(queue, iid, out);
    queue->m_pFunction->Release(queue);
    return hr;
}

bool queue_value_pending(Queue* q, uint32_t serial, uint64_t value) {
    if (!q || !value || q->serial != serial) {
        return false;   // never executed, or its queue went (queue_forget waited for it, bounded)
    }
    if (q->progress->GetCompletedValue() >= value) {
        return false;
    }
    if (*(volatile uint64_t*)&q->progress_value < value) {
        AcquireSRWLockExclusive(&q->submit_lock);
        if (q->progress_value < value) {
            q->h->Signal(q->progress, ++q->progress_value);   // >= value: after everything the queue was given
        }
        ReleaseSRWLockExclusive(&q->submit_lock);
    }
    return q->progress->GetCompletedValue() < value;
}

// A title list executed while open (the console's asynchronous execution), again without a Reset (the console allows
// a closed list to be executed repeatedly), or after its host Close failed: counted, and the first of each said with
// what the host's rules need to know (the host may assume a list is not executed again before its previous execution
// has completed; an open or failed list removes the device).
// Returns whether the list must not go to the host (its recording cannot run there: a failed Close, or closed by us when
// the title reset its allocator under it, so its commands' memory is gone).
// The host list's own state against what an execution needs (List::host_open, host_stamp; xs_list.cpp keeps them from
// the host's answers): the host removes the device, DXGI_ERROR_INVALID_CALL, for a list executed while open and for one
// executed after its allocator was reset, whatever the title or our other marks believe. Such an execution is left out
// (counted, the first said in full): the recording cannot run on the host. Before, only recordings with bind-ring
// copies were marked when their allocator was reset (ring_allocator_reset); with heap windows hardly any list has one.
// XL_LIST_HOST_STATE=0: not looked at (the control of xstest --lists check 5: the device is removed).
static const bool g_host_state_check = [] {
    wchar_t v[8];
    return !(GetEnvironmentVariableW(L"XL_LIST_HOST_STATE", v, 8) && v[0] == L'0');
}();
static bool host_refuses(Queue* q, List* l) {
    const bool reset = !l->host_allocator || l->host_allocator->reset_stamp != l->host_stamp;
    // The title's mark first (train103 audit I1, Fable): a list still being recorded never goes on, whatever its host
    // list's state is at this instant (list_cut closes one host list and opens the next mid-recording; list_reset marks
    // the list open before the host's Reset; a failed host Reset leaves a closed host list under an open recording), and
    // also with XL_LIST_HOST_STATE=0. host_refused then removes it from the batch (execute: not the N2 path).
    const bool open = l->open || (g_host_state_check && l->host_open);
    if (!open && !(g_host_state_check && reset)) {
        return false;
    }
    SubmitCounters& s = submit_counters;
    std::atomic<uint64_t>& counter = open ? s.lists_host_open_left_out : s.lists_allocator_reset_left_out;
    if (counter.fetch_add(1, std::memory_order_relaxed) < 8) {
        const ListCalls& c = l->recorded;
        xl::log("d3d12_xs: list %p (host %p, type %d) is LEFT OUT of a submission to queue %p (type %d) in frame %llu: %s "
                "(the host removes the device for it). The title's allocator of the list %p, the host recording's "
                "allocator %p (generation %llu, now %llu); marks: open %d, closed by us %d, Close failed %d, bind-ring "
                "records %s; executions since its Reset %u; recorded by thread %lu; its recording: draws %u, dispatches "
                "%u, barriers %u, copies %u, clears %u, pipelines %u, table binds %u, other %u; host work %u",
                l, l->h, (int)l->m_Type, q, (int)q->desc.Type, (unsigned long long)counters.frames.load(),
                open ? "the list is still OPEN" : "its allocator was reset after it was recorded",
                l->allocator, l->host_allocator, (unsigned long long)l->host_stamp,
                (unsigned long long)(l->host_allocator ? l->host_allocator->reset_stamp : 0), (int)l->open,
                (int)l->closed_by_us, (int)l->close_failed, l->ring_recordings ? "yes" : "none", l->executions,
                (unsigned long)l->record_thread, c.draws, c.dispatches, c.barriers, c.copies, c.clears, c.pipelines,
                c.table_binds, c.other, l->host_work);
    }
    return true;
}

static bool execute_unusual(Queue* q, List* l, UINT count, ID3D12CommandList* const* lists, UINT at) {
    SubmitCounters& s = submit_counters;
    const bool drop = l->close_failed || l->closed_by_us;
    if (!drop && !l->open && l->executions && queue_value_pending(l->exec_queue, l->exec_serial, l->exec_value)) {
        // The same recording again while its previous execution may still run: the host's driver may assume it does
        // not happen (nothing of ours can make two executions of one host list; the title has not done this so far).
        if (s.lists_reexecuted_in_flight.fetch_add(1, std::memory_order_relaxed) < 8) {
            const ListCalls& c = l->recorded;
            xl::log("TODO d3d12_xs: list %p (host %p, type %d) executed again on queue %p (type %d) while its previous "
                    "execution (queue %p, fence value %llu, at %llu) is still in flight; its recording: draws %u, "
                    "dispatches %u, barriers %u, copies %u, clears %u, pipelines %u, table binds %u, root binds %u, "
                    "render targets %u, other %u; executions since its reset %u; host work %u, barriers given %d, "
                    "timing slot %#x, memory values %u",
                    l, l->h, (int)l->m_Type, q, (int)q->desc.Type, l->exec_queue, l->exec_value,
                    l->exec_queue ? l->exec_queue->progress->GetCompletedValue() : 0, c.draws, c.dispatches, c.barriers,
                    c.copies, c.clears, c.pipelines, c.table_binds, c.root_binds, c.render_targets, c.other,
                    l->executions, l->host_work, (int)l->barriers_out, l->timing_slot, l->sync_writes + l->sync_waits);
        }
    }
    std::atomic<uint64_t>& counter = l->close_failed  ? s.lists_failed_at_execute
                                     : l->closed_by_us ? s.lists_dropped_reset_under
                                     : l->open         ? s.lists_open_at_execute
                                                       : s.lists_reexecuted;
    if (counter.fetch_add(1, std::memory_order_relaxed) >= 8) {
        return drop;
    }
    UINT twice = 0;   // the same list earlier in this batch
    for (UINT j = 0; j < at; j++) {
        twice += lists[j] == lists[at];
    }
    xl::log("d3d12_xs: list %p (host %p, type %d) executed %s on queue %p (type %d); executions since its reset %u, the "
            "latest on queue %p; %u times earlier in this batch of %u; queue fence at %llu of %llu",
            l, l->h, (int)l->m_Type,
            l->close_failed   ? "after its Close FAILED (left out)"
            : l->closed_by_us ? "after its allocator was reset under it (left out)"
            : l->open         ? "while OPEN"
                              : "AGAIN without a reset",
            q, (int)q->desc.Type, l->executions, l->exec_queue, twice, count, q->progress->GetCompletedValue(),
            q->progress_value);
    return drop;
}

// XL_LEFT_OUT_VALUES=0: a list left out by a check at submission is removed from the batch and its recorded memory
// values and fence signals are lost (the behaviour before audit N2; the control of xstest --left-out-values, which then
// shows the missing signal). Default: kept in the batch with List::gpu_left_out.
static const bool g_left_out_values = [] {
    wchar_t v[8];
    return !(GetEnvironmentVariableW(L"XL_LEFT_OUT_VALUES", v, 8) && v[0] == L'0');
}();

// The lists' recorded memory values (xs_sync.cpp) put host waits before and host signals after lists that have them;
// lists without them go to the host as they are.
static void D3DAPI execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
    counters.submissions.fetch_add(1, std::memory_order_relaxed);
    counters.lists_executed.fetch_add(count, std::memory_order_relaxed);
    host_device_check("ExecuteCommandLists");   // a flag the runtime keeps: nothing is submitted to a lost device
    if (trace_sync_left() > 0) {
        char hosts[200] = "";
        for (UINT i = 0; i < count && i < 8; i++) {
            List* l = static_cast<List*>(static_cast<ID3D12GraphicsCommandList*>(lists[i]));
            sprintf_s(hosts + strlen(hosts), sizeof hosts - strlen(hosts), " %p(%u writes, %u waits, %s)", l->h,
                      l->sync_writes, l->sync_waits, l->open ? "OPEN" : "closed");
        }
        xl::log("d3d12_xs sync: queue %p (type %d) ExecuteCommandLists(%u):%s", queue, (int)Q(queue)->desc.Type, count,
                hosts);
    }
    UINT dropped = 0;
    for (UINT i = 0; i < count; i++) {   // one compare per list; the cases are rare and said
        List* l = static_cast<List*>(static_cast<ID3D12GraphicsCommandList*>(lists[i]));
        if (l->far_check) root_far_check_submit(l);   // (rootfar2, diagnosis, XL_ROOT_FAR_CHECK=1)
        if (l->host_empty) {
            // Nothing for the host's GPU (the game: one empty recording executed every frame): its memory values are
            // done as for any list, the host list itself is not given (xs_sync.cpp execute_host).
            submit_counters.lists_empty_left_out.fetch_add(1, std::memory_order_relaxed);
        } else if (l->open || l->executions || l->close_failed || l->closed_by_us) {
            dropped += execute_unusual(Q(queue), l, count, lists, i);
        }
        // (one compare of two loads per list; a list our marks already leave out is not counted twice)
        l->host_refused = !l->host_empty && !l->closed_by_us && !l->close_failed && host_refuses(Q(queue), l);
        dropped += l->host_refused;
        if (l->d16_checks) {   // (a list the host refuses is left out already: its d16 evidence is not counted)
            l->d16_refused_at_submit = !l->host_refused && !d16_execute_check(l);
            dropped += l->d16_refused_at_submit;
        }
        if (l->typed_checks) {
            l->typed_refused_at_submit = !l->host_refused && (!l->d16_checks || !l->d16_refused_at_submit) &&
                                         !typed_execute_check(l);
            dropped += l->typed_refused_at_submit;
        }
        l->alias_refused_at_submit = l->volatile_alias_proofs && !l->open && !l->closed_by_us && !l->host_refused &&
                                     !(l->d16_checks && l->d16_refused_at_submit) &&
                                     !l->typed_refused_at_submit && !ring_check_aliases(l);
        dropped += l->alias_refused_at_submit;
        // eitaint R1b: an ExecuteIndirect of this list reads a range an earlier list on this queue left tainted (its
        // producer was left out there): the list is left out whole, counted (xs_list.cpp ei_queue_submit). Its own
        // residual taints join the queue's always; when it is left out whole (here or by a check above, or it has
        // nothing for the host), also the ranges its writers wrote, and its clears do not apply.
        const bool ei_hit = ei_queue_submit(Q(queue), l, l->host_empty || l->open || l->closed_by_us || l->close_failed ||
                                                             l->host_refused || (l->d16_checks && l->d16_refused_at_submit) ||
                                                             l->typed_refused_at_submit || l->alias_refused_at_submit);
        l->ei_refused_at_submit = !l->host_empty && ei_hit;
        dropped += l->ei_refused_at_submit;
        // Audit N2: a list left out by a check at submission keeps its place in the batch (its GPU work is left out
        // whole, its recorded values and fence signals are applied in order, xs_sync.cpp). Lists closed by us or whose
        // Close failed, and lists executed while still OPEN (AUDIT-N2 F1: another thread may still be recording; its
        // ops would be applied early and race op_new), are still removed: their recordings are incomplete.
        l->gpu_left_out = g_left_out_values && !l->open && !l->closed_by_us && !l->close_failed &&
                          (l->host_refused || (l->d16_checks && l->d16_refused_at_submit) || l->typed_refused_at_submit ||
                           l->alias_refused_at_submit || l->ei_refused_at_submit);
        if (l->gpu_left_out) {
            submit_counters.lists_left_out_kept.fetch_add(1, std::memory_order_relaxed);
            if (l->sync_writes + l->sync_waits) {
                submit_counters.lists_left_out_values.fetch_add(1, std::memory_order_relaxed);
            }
        }
        l->executions++;
        if (!l->gpu_left_out) l->exec_queue = Q(queue);   // with exec_serial/exec_value below (AUDIT-N2 F2)
        if (l->m_Type != Q(queue)->desc.Type && !l->host_empty) {
            static std::atomic<long> said;
            if (said.fetch_add(1) < 8) {
                xl::log("TODO d3d12_xs: list %p of type %d (host list %p) is executed on queue %p of type %d (pipe %u, "
                        "queue %u); its recording: dispatches %u, draws %u, copies %u, host work %u",
                        l, (int)l->m_Type, l->h, queue, (int)Q(queue)->desc.Type, (unsigned)Q(queue)->desc.EngineOrPipeIndex,
                        (unsigned)Q(queue)->desc.QueueIndex, l->recorded.dispatches, l->recorded.draws, l->recorded.copies,
                        l->host_work);
            }
        }
    }
    ID3D12CommandList* local[256];
    std::unique_ptr<ID3D12CommandList*[]> large_batch;
    if (dropped) {
        ID3D12CommandList** kept = local;
        if (count > _countof(local)) {
            large_batch = std::make_unique<ID3D12CommandList*[]>(count);
            kept = large_batch.get();
        }
        UINT n = 0;
        for (UINT i = 0; i < count; ++i) {
            List* l = static_cast<List*>(static_cast<ID3D12GraphicsCommandList*>(lists[i]));
            if (l->gpu_left_out)
                kept[n++] = lists[i];   // stays for its values; given as left out below
            else if (l->closed_by_us || l->close_failed || l->host_refused ||
                     (l->d16_checks && l->d16_refused_at_submit) || l->typed_refused_at_submit || l->alias_refused_at_submit ||
                     l->ei_refused_at_submit)
                recording_given(l, false);
            else
                kept[n++] = lists[i];
        }
        count = n;
        lists = kept;
        if (!count) {
            return;
        }
    }
    const uint64_t waited = Q(queue)->texture_waited;
    t_submitting = Q(queue);   // the host Waits put before this submission are noted with their queue (host_wait_note)
    texture_before_execute(Q(queue)->h, &Q(queue)->texture_waited);   // D10: uploads before the lists, on the GPU
    if (Q(queue)->texture_waited != waited) {
        submit_counters.gpu_waits_texture.fetch_add(1, std::memory_order_relaxed);
    }
    texture_sync_before_execute(Q(queue));   // X4 D19-D21: textures the title's CPU wrote, before the lists
    target_before_execute(Q(queue)->h, &Q(queue)->target_waited);   // placed targets' discards, on the GPU
    home::arena_before_execute(Q(queue)->h, &Q(queue)->arena_waited);   // tile mappings whose CPU wait timed out
    t_submitting = nullptr;
    sync_execute(Q(queue), count, lists);
    // Where these executions complete: any value of the queue's fence above the one it has now is signalled after them
    // (values are taken and signalled in that order under the submit lock), so the next one is a safe bound. A batch
    // with a recording the title executes again without a Reset (once per frame in the game) gets a signal of its own
    // right after it, so that the next execution can tell exactly whether this one has completed.
    bool replayed = false;
    for (UINT i = 0; i < count && !replayed; i++) {
        const List* l = static_cast<List*>(static_cast<ID3D12GraphicsCommandList*>(lists[i]));
        replayed = l->executions > 1 && !l->host_empty && !l->gpu_left_out;
    }
    uint64_t done_at;
    if (replayed) {
        AcquireSRWLockExclusive(&Q(queue)->submit_lock);
        done_at = ++Q(queue)->progress_value;
        Q(queue)->h->Signal(Q(queue)->progress, done_at);
        ReleaseSRWLockExclusive(&Q(queue)->submit_lock);
    } else {
        done_at = *(volatile uint64_t*)&Q(queue)->progress_value + 1;
    }
    for (UINT i = 0; i < count; i++) {
        List* l = static_cast<List*>(static_cast<ID3D12GraphicsCommandList*>(lists[i]));
        if (!l->gpu_left_out) {   // AUDIT-N2 F2: a left-out execution is not in flight on the host queue
            l->exec_serial = Q(queue)->serial;
            l->exec_value = done_at;
        }
        recording_given(l, !l->gpu_left_out);   // after the host queue has it: a point taken from now on lies behind it
    }
}
static void D3DAPI execute2(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists,
                            D3D12XBOX_FRAME_PIPELINE_TOKEN, D3D12XBOX_EXECUTE_COMMAND_LIST_FLAGS) {
    execute(queue, count, lists);
}

// XL_D3D_TRACE_SYNC=<n>: the first n signals and waits of queues and fences, with the fence's state.
long trace_sync_left() {
    static std::atomic<long> left = [] {
        wchar_t value[16];
        return GetEnvironmentVariableW(L"XL_D3D_TRACE_SYNC", value, 16) ? (long)_wtoi(value) : 0L;
    }();
    return left.load(std::memory_order_relaxed) > 0 ? left.fetch_sub(1) : 0;
}
static HRESULT D3DAPI signal(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) {
    counters.signals.fetch_add(1, std::memory_order_relaxed);
    Fence* f = static_cast<Fence*>(fence);
    if (trace_sync_left() > 0) {
        xl::log("d3d12_xs sync: queue %p (type %d) Signal(fence %p, %llu); completed %llu", queue, (int)Q(queue)->desc.Type,
                f, value, f->h->GetCompletedValue());
    }
    Q(queue)->title_signals.fetch_add(1, std::memory_order_relaxed);
    HRESULT hr = Q(queue)->h->Signal(f->h, value);
    XS_PROBE("queue: title Signal(fence, value) -> a = fence, b = value | hr << 32", f, value | ((uint64_t)(uint32_t)hr << 32));
    sync_after_signal(f, value);   // the fence's memory follows, when the title asked for its address
    return hr;
}
static HRESULT D3DAPI signal_x(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, D3D12XBOX_FLUSH) {
    return signal(queue, fence, value);
}
static HRESULT D3DAPI signal2_x(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, D3D12XBOX_SYNC_PARAMS*,
                                D3D12XBOX_SYNC_PARAMS*) {
    return signal(queue, fence, value);
}
static HRESULT D3DAPI wait(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) {
    Fence* f = static_cast<Fence*>(fence);
    if (trace_sync_left() > 0) {
        xl::log("d3d12_xs sync: queue %p (type %d) Wait(fence %p, %llu); completed %llu, highest signal so far %llu", queue,
                (int)Q(queue)->desc.Type, f, value, f->h->GetCompletedValue(), f->signalled.load());
    }
    Q(queue)->title_waits.fetch_add(1, std::memory_order_relaxed);
    const HRESULT hr = Q(queue)->h->Wait(f->h, value);
    host_wait_note(Q(queue), HW_TITLE, f->h, value);
    XS_PROBE("queue: title Wait(fence, value) -> a = fence, b = value | hr << 32", f, value | ((uint64_t)(uint32_t)hr << 32));
    return hr;
}
static HRESULT D3DAPI wait_x(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, D3D12XBOX_SYNC_PARAMS*) {
    return wait(queue, fence, value);
}
// A constant of the queue (the title asks every frame; the host's call costs ~7 us): asked once.
static HRESULT D3DAPI timestamp_frequency(ID3D12CommandQueue* queue, UINT64* frequency) {
    Queue* q = Q(queue);
    if (!q->timestamp_frequency) {
        HRESULT hr = q->h->GetTimestampFrequency(&q->timestamp_frequency);
        if (FAILED(hr)) {
            return hr;
        }
    }
    *frequency = q->timestamp_frequency;
    return S_OK;
}
static HRESULT D3DAPI clock_calibration(ID3D12CommandQueue* queue, UINT64* gpu, UINT64* cpu) {
    return Q(queue)->h->GetClockCalibration(gpu, cpu);
}
static void D3DAPI queue_marker(ID3D12CommandQueue*, UINT, const void*, UINT) {}
static void D3DAPI queue_end_event(ID3D12CommandQueue*) {}
static void D3DAPI queue_kickoff(ID3D12CommandQueue*) {}
static void D3DAPI queue_tlb(ID3D12CommandQueue*) {}
static void D3DAPI queue_desc(ID3D12CommandQueue* queue, D3D12_COMMAND_QUEUE_DESC* desc) {
    *desc = {Q(queue)->desc.Type, 0, Q(queue)->desc.Flags, 0};
}
static HRESULT D3DAPI suspend_x(ID3D12CommandQueue*, UINT flags) {
    xl::log("d3d12_xs: SuspendX(%#x): TODO stop presenting until ResumeX", flags);
    return S_OK;
}
static HRESULT D3DAPI resume_x(ID3D12CommandQueue*) { return S_OK; }

// Page mappings: the title maps pages of a registered pool into other graphics addresses, on the GPU's timeline.
// See README "Title memory": these become tile mappings of host reserved resources / views of sections. Counted and
// logged until then.
static std::atomic<uint64_t> g_page_mapping_calls, g_pages_mapped, g_page_ranges_refused;
static HRESULT D3DAPI copy_page_mappings_batch(ID3D12CommandQueue*, UINT batch_count,
                                               const D3D12XBOX_PAGE_MAPPING_BATCH* batches, D3D12_GPU_VIRTUAL_ADDRESS pool,
                                               UINT pool_pages, D3D12XBOX_PAGE_MAPPING_FLAGS flags) {
    uint64_t pages = 0;
    for (UINT b = 0; b < batch_count; b++) {
        for (UINT r = 0; r < batches[b].RangeCount; r++) {
            pages += batches[b].pRanges[r].PageCount;
        }
    }
    g_pages_mapped += pages;
    // The console GPU's page table: "this address shows that pool page" (design 5.2), written into xmem's tables with
    // xl_mem_alias (table entries, no system call for the title's GPU-only reservations); the journal's ALIASED
    // entries tell the texture worker which host textures to upload again. Applied at the call, not on the GPU's
    // timeline yet (TODO D10: a job number the next submission waits for); counted.
    const uint64_t page = (flags & D3D12XBOX_PAGE_MAPPING_FLAG_2MB_PAGES) ? (2ull << 20) : 65536;
    const size_t units = (size_t)(page >> 16);
    uint64_t refused = 0;
    for (UINT b = 0; b < batch_count; b++) {
        uint64_t to = batches[b].DestinationAddress;
        for (UINT r = 0; r < batches[b].RangeCount; r++) {
            const D3D12XBOX_PAGE_MAPPING_RANGE& range = batches[b].pRanges[r];
            const uint64_t from = pool + (uint64_t)range.StartPageIndexInPool * page;
            bool ok = true;
            switch (range.RangeType) {
            case D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES:
                ok = xl_mem_alias((void*)(uintptr_t)to, (const void*)(uintptr_t)from, range.PageCount * units);
                break;
            case D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_CONSTANT_PAGE_INDEX:
                for (UINT k = 0; k < range.PageCount; k++) {
                    ok &= xl_mem_alias((void*)(uintptr_t)(to + k * page), (const void*)(uintptr_t)from, units);
                }
                break;
            case D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_NULL_PAGES:
                ok = xl_mem_alias((void*)(uintptr_t)to, nullptr, range.PageCount * units);
                break;
            default: break;   // SKIP_RANGE
            }
            refused += !ok;
            to += (uint64_t)range.PageCount * page;
        }
    }
    g_page_ranges_refused += refused;
    if (g_page_mapping_calls.fetch_add(1) < 8 || (refused && g_page_ranges_refused.load() == refused)) {
        xl::log("d3d12_xs: CopyPageMappingsBatchX(%u batches, %llu pages, pool %#llx of %u pages, flags %#x), first "
                "destination %#llx: aliased in xmem (%llu ranges refused)",
                batch_count, pages, pool, pool_pages, (unsigned)flags, batch_count ? batches[0].DestinationAddress : 0,
                refused);
    }
    return S_OK;
}
static HRESULT D3DAPI copy_page_mappings(ID3D12CommandQueue* queue, D3D12_GPU_VIRTUAL_ADDRESS destination, UINT range_count,
                                         const D3D12XBOX_PAGE_MAPPING_RANGE* ranges, D3D12_GPU_VIRTUAL_ADDRESS pool,
                                         UINT pool_pages, D3D12XBOX_PAGE_MAPPING_FLAGS flags) {
    D3D12XBOX_PAGE_MAPPING_BATCH batch{destination, range_count, ranges};
    return copy_page_mappings_batch(queue, 1, &batch, pool, pool_pages, flags);
}

// ---------------------------------------------------------------------------------------------------------------
// Frame events
// ---------------------------------------------------------------------------------------------------------------
static const unsigned kFrameRing = 64;
struct FrameRecord {
    uint64_t token, origin, presented;   // ticks; presented 0: not yet
};
static struct Frame {
    SRWLOCK lock = SRWLOCK_INIT;
    CONDITION_VARIABLE presented = CONDITION_VARIABLE_INIT;
    uint64_t interval_ticks = 0;     // QueryPerformanceCounter ticks; 0: no interval set
    uint64_t next_origin = 0;
    uint64_t token = 0;
    uint64_t frequency = 0;
    FrameRecord ring[kFrameRing]{};  // the last frames: their origins and when they were presented
    std::atomic<uint64_t> late{0}, early_tokens{0}, present_waits{0}, flip_waits{0}, present_wait_ticks{0};
} g_frame;

static uint64_t ticks_now() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)now.QuadPart;
}
static uint64_t frequency() {
    if (!g_frame.frequency) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_frame.frequency = (uint64_t)f.QuadPart;
    }
    return g_frame.frequency;
}
// Sleeps until an absolute time on a high-resolution waitable timer of the calling thread (ends within about half a
// millisecond of the deadline without raising the system's timer rate for everyone); never longer than `max_ms`.
static void sleep_until(uint64_t deadline, DWORD max_ms) {
    static thread_local HANDLE timer = [] {
        HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/,
                                          TIMER_ALL_ACCESS);
        return t ? t : CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }();
    uint64_t now = ticks_now();
    if (deadline <= now || !timer) {
        return;
    }
    uint64_t ticks = deadline - now, limit = (uint64_t)max_ms * frequency() / 1000;
    if (max_ms != INFINITE && ticks > limit) {
        ticks = limit;
    }
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)(ticks * 10000000ull / frequency());
    if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, INFINITE);
    }
}

HRESULT frame_interval(UINT microseconds, UINT period, D3D12XBOX_FRAME_INTERVAL_FLAGS flags) {
    AcquireSRWLockExclusive(&g_frame.lock);
    // The interval is the length alone; the period (in intervals) is how deep the title lets its frame pipeline
    // get, from a frame's origin to its display. It does not stretch the rhythm.
    uint64_t length = microseconds;
    // XL_FRAME_INTERVAL_US replaces what the title asks for (0: frames are not held back at all).
    wchar_t value[32];
    if (GetEnvironmentVariableW(L"XL_FRAME_INTERVAL_US", value, 32)) {
        length = (uint64_t)_wtoi64(value);
    }
    g_frame.interval_ticks = length * frequency() / 1000000;
    g_frame.next_origin = ticks_now() + g_frame.interval_ticks;
    ReleaseSRWLockExclusive(&g_frame.lock);
    xl::log("d3d12_xs: SetFrameIntervalX(%u us, period %u intervals, flags %#x): a frame every %.3f ms", microseconds, period,
            (unsigned)flags, length / 1000.0);
    return S_OK;
}

HRESULT frame_schedule(D3D12XBOX_FRAME_EVENT_TYPE type, UINT offset, D3D12XBOX_SCHEDULE_FRAME_EVENT_FLAGS flags) {
    static std::atomic<long> said;
    if (said.fetch_add(1) < 4) {
        xl::log("d3d12_xs: ScheduleFrameEventX(type %d, offset %u us, flags %#x)", (int)type, offset, (unsigned)flags);
    }
    return S_OK;
}

static FrameRecord* frame_record(uint64_t token) {   // under the lock
    FrameRecord* r = &g_frame.ring[token % kFrameRing];
    return r->token == token ? r : nullptr;
}

// Frame events, as the docs describe them:
// - ORIGIN: origins lie on an absolute rhythm (origin n+1 = origin n + interval), so a frame that took long is
//   followed by a shorter wait; a title more than an interval late starts a new rhythm instead of racing. A wait
//   that times out returns S_FALSE; with PROCESS_TOKEN_ON_TIMEOUT it still hands out the frame's token (the frame
//   begins early), and PresentX of such a frame waits for its origin (present_wait below).
// - DISPLAY_FLIP: for the frame of the given token, when it has been presented and reached the display: here the
//   later of its present and the end of its origin's interval.
// - DISPLAY_VBLANK: the next tick of the rhythm.
// This title polls the origin (timeout 0, PROCESS_TOKEN_ON_TIMEOUT), presents, and waits for the flip: one frame per
// interval (it asks for 33.3 ms).
HRESULT frame_wait(D3D12XBOX_FRAME_EVENT_TYPE type, UINT timeout, D3D12XBOX_WAIT_FRAME_OBJECT_LIST* list,
                   D3D12XBOX_WAIT_FRAME_EVENT_FLAGS flags, D3D12XBOX_FRAME_PIPELINE_TOKEN* token) {
    static std::atomic<long> said;
    if (said.fetch_add(1) < 6) {
        xl::log("d3d12_xs: WaitFrameEventX(type %d, timeout %u, objects %u, flags %#x)", (int)type, timeout,
                list ? list->Count : 0u, (unsigned)flags);
    }
    const uint64_t f = frequency();
    const uint64_t timeout_ticks = timeout == D3D12XBOX_WAIT_FRAME_EVENT_INFINITE ? UINT64_MAX : (uint64_t)timeout * f / 1000;
    bool signalled = true;
    if (type == D3D12XBOX_FRAME_EVENT_ORIGIN) {
        AcquireSRWLockExclusive(&g_frame.lock);
        const uint64_t interval = g_frame.interval_ticks, now = ticks_now();
        uint64_t deadline = interval ? g_frame.next_origin : now;
        if (interval && now > deadline + interval) {
            deadline = now;
            g_frame.late.fetch_add(1, std::memory_order_relaxed);
        }
        const uint64_t wait = deadline > now ? deadline - now : 0;
        signalled = wait <= timeout_ticks;
        uint64_t number = 0;
        if (signalled || (flags & D3D12XBOX_WAIT_FRAME_EVENT_FLAG_PROCESS_TOKEN_ON_TIMEOUT)) {
            number = ++g_frame.token;
            g_frame.ring[number % kFrameRing] = {number, deadline, 0};
            if (interval) {
                g_frame.next_origin = deadline + interval;
            }
            if (!signalled) {
                g_frame.early_tokens.fetch_add(1, std::memory_order_relaxed);
            }
        }
        ReleaseSRWLockExclusive(&g_frame.lock);
        sleep_until(signalled ? deadline : now + timeout_ticks, timeout);
        if (token && number) {
            *token = number;
        }
    } else {
        AcquireSRWLockExclusive(&g_frame.lock);
        uint64_t until = g_frame.next_origin;
        if (type == D3D12XBOX_FRAME_EVENT_DISPLAY_FLIP && token) {
            g_frame.flip_waits.fetch_add(1, std::memory_order_relaxed);
            const uint64_t started = ticks_now();
            FrameRecord* r = frame_record(*token);
            // not presented yet: wait for the present (bounded: a title that never presents must not hang here)
            while (r && !r->presented && ticks_now() - started < timeout_ticks && ticks_now() - started < f) {
                SleepConditionVariableSRW(&g_frame.presented, &g_frame.lock, timeout == INFINITE ? 100 : timeout, 0);
                r = frame_record(*token);
            }
            until = r ? (r->presented ? (r->presented > r->origin + g_frame.interval_ticks ? r->presented : r->origin + g_frame.interval_ticks) : r->origin) : 0;
            signalled = !r || r->presented;
        }
        ReleaseSRWLockExclusive(&g_frame.lock);
        const uint64_t now = ticks_now();
        if (until > now && until - now > timeout_ticks) {
            sleep_until(now + timeout_ticks, timeout);
            signalled = false;
        } else {
            sleep_until(until, timeout);
        }
    }
    if (list && list->pSignaledObjectIndex) {
        *list->pSignaledObjectIndex = signalled ? D3D12XBOX_SIGNALED_OBJECT_INDEX_PRIMARY : D3D12XBOX_SIGNALED_OBJECT_INDEX_NONE;
    }
    return signalled ? S_OK : S_FALSE;
}

// PresentX of a frame begun before its origin (an early token) waits for the origin; afterwards the frame is
// presented (for DISPLAY_FLIP waits).
static void present_wait(uint64_t token) {
    AcquireSRWLockShared(&g_frame.lock);
    FrameRecord* r = frame_record(token);
    uint64_t origin = r ? r->origin : 0;
    ReleaseSRWLockShared(&g_frame.lock);
    const uint64_t from = ticks_now();
    if (origin > from) {
        g_frame.present_waits.fetch_add(1, std::memory_order_relaxed);
        sleep_until(origin, 1000);
        g_frame.present_wait_ticks.fetch_add(ticks_now() - from, std::memory_order_relaxed);
    }
}
static void present_done(uint64_t token) {
    AcquireSRWLockExclusive(&g_frame.lock);
    if (FrameRecord* r = frame_record(token)) {
        r->presented = ticks_now();
    }
    ReleaseSRWLockExclusive(&g_frame.lock);
    WakeAllConditionVariable(&g_frame.presented);
}
// Frame times: the time between the starts of two presents, in 0.1 ms bins up to 200 ms (one bin beyond), since the
// last report: p50 / p99 / max per report. Written by the presenting thread only.
static uint32_t g_frame_bins[2001];
static uint64_t g_frame_last_qpc, g_frame_max_ticks, g_frame_samples;
static void frame_time_note() {
    const uint64_t now = ticks_now();
    if (g_frame_last_qpc) {
        const uint64_t d = now - g_frame_last_qpc;
        uint64_t bin = d * 10000 / frequency();
        g_frame_bins[bin > 2000 ? 2000 : bin]++;
        g_frame_samples++;
        if (d > g_frame_max_ticks) {
            g_frame_max_ticks = d;
        }
    }
    g_frame_last_qpc = now;
}
static double frame_percentile(double p) {
    uint64_t want = (uint64_t)(p * (double)g_frame_samples), seen = 0;
    for (unsigned b = 0; b <= 2000; b++) {
        seen += g_frame_bins[b];
        if (seen > want) {
            return b / 10.0 + 0.05;
        }
    }
    return 200.0;
}
uint64_t frame_pacing_ticks() { return g_frame.present_wait_ticks.load(std::memory_order_relaxed); }
void frame_log() {
    if (g_frame_samples) {
        xl::log("d3d12_xs frame times since the last report: %llu frames, p50 %.2f ms, p90 %.2f ms, p99 %.2f ms, max %.2f ms "
                "(present to present)",
                g_frame_samples, frame_percentile(0.5), frame_percentile(0.9), frame_percentile(0.99),
                g_frame_max_ticks * 1000.0 / frequency());
        memset(g_frame_bins, 0, sizeof g_frame_bins);
        g_frame_samples = g_frame_max_ticks = 0;
    }
    xl::log("d3d12_xs frames: tokens %llu (begun before their origin %llu), late starts of the rhythm %llu, presents "
            "that waited for their origin %llu (%.3f ms each: the frame's pacing, inside PresentX's time in the cost "
            "table), flip waits %llu",
            g_frame.token, g_frame.early_tokens.load(), g_frame.late.load(), g_frame.present_waits.load(),
            g_frame.present_waits.load() ? g_frame.present_wait_ticks.load() * 1000.0 / frequency() / g_frame.present_waits.load() : 0.0,
            g_frame.flip_waits.load());
}

// ---------------------------------------------------------------------------------------------------------------
// Presentation
// ---------------------------------------------------------------------------------------------------------------
static struct Screen {
    HWND window = nullptr;
    HANDLE ready = nullptr;
    host::IDXGISwapChain3* chain = nullptr;
    host::ID3D12Resource* buffers[3]{};
    UINT width = 0, height = 0;
    host::DXGI_FORMAT format = host::DXGI_FORMAT_UNKNOWN;
    bool tearing = false, hidden = false;
    std::atomic<bool> closed{false};
    Queue* queue = nullptr;   // the queue the swap chain was made on (presents from it only)
} g_screen;

// Closing the window ends the run: a console title has no way to be told to stop, and a title left running after its
// window went holds its 20 GB, its GPU slot and the launcher's game-run lock (2026-12-04: the picture went into the
// title's own window, whose close reached only the title's window procedure; the title ran on for minutes).
//
// The end is the one the launcher's --seconds limit makes (src\launch\xlaunch.cpp): the exit-report request
// "gulfstream-report-<pid>", at most 3 s for every module's answer (xmem's ledger and budget, gameinput's counters and rumble
// stop, ours), then TerminateProcess with kWindowClosedExit, which xlaunch reports as "the game window was closed".
// It runs on a thread of its own: the window's thread returns at once (the title's, when we present into its window:
// it must not stall in our wait), and no other thread of the process is needed: a render thread blocked in a GPU wait
// or on a lock delays the end by the 3 s at most (its module's report is then missing; the process still ends).
// Not ExitProcess (the old path): its DLL detach runs under the loader lock and can wait on threads that never return.
std::atomic<const char*> g_run_end_why{nullptr};
static constexpr UINT kWindowClosedExit = 0x7fff0002;   // xlaunch.cpp: 0x7fff0001 is its own --seconds end
static std::atomic<bool> g_run_ending{false};

static DWORD WINAPI own_report_thread(void*) {   // the module's report when its report thread does not run
    log_counters("exit (the window was closed)");
    return 0;
}
static DWORD WINAPI end_run_thread(void*) {
    const DWORD pid = GetCurrentProcessId();
    wchar_t name[64];
    swprintf_s(name, L"Local\\gulfstream-report-%lu", pid);
    HANDLE ask = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    HANDLE done[4];
    DWORD answers = 0;
    bool ours = false;
    for (const wchar_t* who : {L"", L"-input", L"-d3d"}) {   // xmem's, gameinput's, ours (xs_home.cpp report_thread)
        swprintf_s(name, L"Local\\gulfstream-reported%s-%lu", who, pid);
        if (HANDLE h = ask ? OpenEventW(SYNCHRONIZE, FALSE, name) : nullptr) {
            done[answers++] = h;
            ours |= !wcscmp(who, L"-d3d");
        }
    }
    if (!ours) {
        if (HANDLE t = CreateThread(nullptr, 0, own_report_thread, nullptr, 0, nullptr)) done[answers++] = t;
    }
    if (ask) SetEvent(ask);
    const bool all = !answers || WaitForMultipleObjects(answers, done, TRUE, 3000) == WAIT_OBJECT_0;
    xl::log("d3d12_xs: the window was closed: exit reports %s (%lu modules asked); the process ends now (exit code %#x)",
            all ? "written" : "not all written in 3 s", answers, kWindowClosedExit);
    TerminateProcess(GetCurrentProcess(), kWindowClosedExit);
    return 0;
}
// From the window's thread, at its close; the first close counts, later ones are swallowed.
static void end_run(const char* how) {
    g_screen.closed = true;
    if (g_run_ending.exchange(true)) return;
    g_run_end_why = "exit (the window was closed)";
    xl::log("d3d12_xs: the window was closed (%s); the run ends: exit reports, then the end of the process", how);
    if (HANDLE t = CreateThread(nullptr, 0, end_run_thread, nullptr, 0, nullptr)) {
        CloseHandle(t);
    } else {
        end_run_thread(nullptr);
    }
}
// The close button, Alt+F4 and the taskbar's "Close window" all arrive as WM_SYSCOMMAND SC_CLOSE, whose default handling
// sends WM_CLOSE; another program may send WM_CLOSE directly.
static const char* close_kind(UINT message, WPARAM w) {
    if (message == WM_CLOSE) return "WM_CLOSE";
    if (message == WM_SYSCOMMAND && (w & 0xFFF0) == SC_CLOSE) return "SC_CLOSE";
    return nullptr;
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (const char* how = close_kind(message, w)) {
        end_run(how);
        return 0;
    }
    return DefWindowProcW(window, message, w, l);
}

// The title's own window (we present into it): its window procedure is wrapped, so that a close ends the run before the
// title's procedure sees it (what the title does with it on a PC is not a console title's contract: this title passes
// it on to DefWindowProc, which destroys the window, and runs on, presenting into a window that is gone: 2026-12-04,
// serve.log, no top-level window left 10 minutes after the close, frames going on, no close line; run94.log the same). One compare per message of that window; nothing per frame. XL_WINDOW_CLOSE_WATCH=0: not wrapped (the
// behaviour before 2026-12-04; the negative control of xstest --window-close).
static std::atomic<WNDPROC> g_title_proc{nullptr};
static bool g_title_ansi = false;
static LRESULT CALLBACK title_window_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (const char* how = close_kind(message, w)) {
        end_run(how);
        return 0;
    }
    // A backstop for a way to the window's end that is not a close (the title's own DestroyWindow, a close message we do
    // not know): the picture has nowhere to go, so the run ends too. The title's procedure still sees the message.
    if (message == WM_DESTROY) end_run("WM_DESTROY: the window was destroyed");
    WNDPROC next = g_title_proc.load(std::memory_order_relaxed);
    return g_title_ansi ? CallWindowProcA(next, window, message, w, l) : CallWindowProcW(next, window, message, w, l);
}
static void watch_title_window(HWND window) {
    wchar_t value[8];
    if (GetEnvironmentVariableW(L"XL_WINDOW_CLOSE_WATCH", value, 8) && value[0] == L'0') {
        xl::log("d3d12_xs: XL_WINDOW_CLOSE_WATCH=0: closing the title's window %p is left to the title", window);
        return;
    }
    HMODULE self = nullptr;   // the wrapper stays in the window for the rest of the process: the module must stay too
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&title_window_proc, &self);
    // The same character set as the window's own procedure: no message is converted on its way to the title.
    g_title_ansi = !IsWindowUnicode(window);
    const LONG_PTR before = g_title_ansi ? GetWindowLongPtrA(window, GWLP_WNDPROC) : GetWindowLongPtrW(window, GWLP_WNDPROC);
    g_title_proc = reinterpret_cast<WNDPROC>(before);   // before the wrapper is in: its first message may come at once
    SetLastError(0);
    const LONG_PTR replaced = g_title_ansi ? SetWindowLongPtrA(window, GWLP_WNDPROC, (LONG_PTR)title_window_proc)
                                           : SetWindowLongPtrW(window, GWLP_WNDPROC, (LONG_PTR)title_window_proc);
    if (!replaced && GetLastError()) {
        xl::log("d3d12_xs: the title's window %p could not be watched for its close (%lu): closing it leaves the title "
                "running", window, GetLastError());
        return;
    }
    if (replaced != before) g_title_proc = reinterpret_cast<WNDPROC>(replaced);   // the title changed it in between
    xl::log("d3d12_xs: closing the title's window %p ends the run (its %s window procedure is wrapped; "
            "XL_WINDOW_CLOSE_WATCH=0: left to the title)", window, g_title_ansi ? "ANSI" : "Unicode");
}

// Where the window opens: test programs (xstest) run without xlrt, whose placement covers only the game, so the
// window is put on the monitor GULFSTREAM_MONITOR names (default DISPLAY2; "any": where Windows puts it), else on the
// first secondary monitor, never activated: tests must not cover the user's work or take the focus.
struct MonitorPick {
    wchar_t want[64];
    bool found, have_secondary;
    RECT rect, secondary;
};
// HMONITOR__*: the console SDK headers this module compiles against declare HMONITOR differently from user32.
static BOOL CALLBACK pick_monitor(HMONITOR__* monitor, HDC, LPRECT, LPARAM data) {
    auto* p = reinterpret_cast<MonitorPick*>(data);
    MONITORINFOEXW info{};
    info.cbSize = sizeof info;
    if (!GetMonitorInfoW(monitor, &info)) return TRUE;
    const wchar_t* name = wcsrchr(info.szDevice, L'\\');
    name = name ? name + 1 : info.szDevice;
    if (!p->found && !_wcsicmp(name, p->want)) {
        p->rect = info.rcWork;
        p->found = true;
    }
    if (!(info.dwFlags & MONITORINFOF_PRIMARY) && !p->have_secondary) {
        p->secondary = info.rcWork;
        p->have_secondary = true;
    }
    return TRUE;
}
static bool test_window_place(LONG w, LONG h, LONG* x, LONG* y) {
    MonitorPick p{};
    wcscpy_s(p.want, L"DISPLAY2");
    wchar_t value[64];
    DWORD n = GetEnvironmentVariableW(L"GULFSTREAM_MONITOR", value, 64);
    if (n && n < 64) {
        if (!_wcsicmp(value, L"any")) return false;
        wcscpy_s(p.want, value);
    }
    EnumDisplayMonitors(nullptr, nullptr, pick_monitor, reinterpret_cast<LPARAM>(&p));
    if (!p.found && !p.have_secondary) return false;
    RECT t = p.found ? p.rect : p.secondary;
    *x = t.left + ((t.right - t.left) - w) / 2;
    *y = t.top + ((t.bottom - t.top) - h) / 2;
    if (*x < t.left) *x = t.left;
    if (*y < t.top) *y = t.top;
    return true;
}

static DWORD WINAPI window_thread(void*) {
    WNDCLASSW cls{};
    cls.lpfnWndProc = window_proc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    cls.lpszClassName = L"gulfstream";
    RegisterClassW(&cls);
    // The window shows the title's picture scaled; its client area starts at the picture's size or 1280 wide.
    UINT w = g_screen.width, h = g_screen.height;
    while (w > 1920) {
        w /= 2;
        h /= 2;
    }
    RECT r{0, 0, (LONG)w, (LONG)h};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    LONG x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (test_window_place(r.right - r.left, r.bottom - r.top, &x, &y))
        xl::log("d3d12_xs: window at %ld,%ld (GULFSTREAM_MONITOR, default DISPLAY2), shown without activation", x, y);
    g_screen.window = CreateWindowExW(0, L"gulfstream", L"gulfstream", WS_OVERLAPPEDWINDOW, x, y,
                                      r.right - r.left, r.bottom - r.top, nullptr, nullptr, cls.hInstance, nullptr);
    if (!g_screen.hidden) {
        ShowWindow(g_screen.window, SW_SHOWNOACTIVATE);
    }
    SetEvent(g_screen.ready);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return 0;
}

// The title's own top-level window, if it made one before its first present: we present into it, so the user sees one
// window (the title's, which stayed white because nothing drew into it) and keyboard focus lands where the picture is.
static BOOL CALLBACK find_title_window(HWND window, LPARAM data) {
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid != GetCurrentProcessId() || GetParent(window) || !IsWindowVisible(window)) return TRUE;
    wchar_t cls[64] = {};
    GetClassNameW(window, cls, 64);
    if (!wcscmp(cls, L"gulfstream") || !wcscmp(cls, L"ConsoleWindowClass") || !wcscmp(cls, L"IME")) return TRUE;
    *reinterpret_cast<HWND*>(data) = window;
    return FALSE;
}

static HRESULT screen_start(Queue* queue, UINT width, UINT height, host::DXGI_FORMAT format) {
    wchar_t value[8];
    g_screen.hidden = GetEnvironmentVariableW(L"XL_WINDOW_HIDDEN", value, 8) && value[0] == L'1';
    g_screen.width = width;
    g_screen.height = height;
    g_screen.format = format;
    // XL_OWN_WINDOW=1: always present into a window of ours (the old behaviour; tests without a title window get it anyway).
    bool own = GetEnvironmentVariableW(L"XL_OWN_WINDOW", value, 8) && value[0] == L'1';
    if (!g_screen.window && !own && !g_screen.hidden) {
        HWND title = nullptr;
        EnumWindows(find_title_window, reinterpret_cast<LPARAM>(&title));
        if (title) {
            g_screen.window = title;
            xl::log("d3d12_xs: presenting into the title's own window %p (XL_OWN_WINDOW=1: a window of ours instead)", title);
            watch_title_window(title);
        }
    }
    if (!g_screen.window) {   // the window is made once; a swap chain may come and go on it
        g_screen.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CloseHandle(CreateThread(nullptr, 0, window_thread, nullptr, 0, nullptr));
        WaitForSingleObject(g_screen.ready, INFINITE);
    }
    BOOL tearing = FALSE;
    g_host.factory->CheckFeatureSupport(host::DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing);
    g_screen.tearing = tearing;
    host::DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = width;
    d.Height = height;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.BufferUsage = 0x20 /*DXGI_USAGE_RENDER_TARGET_OUTPUT*/;
    d.BufferCount = 3;
    d.Scaling = host::DXGI_SCALING_STRETCH;
    d.SwapEffect = host::DXGI_SWAP_EFFECT_FLIP_DISCARD;
    d.Flags = tearing ? host::DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    host::IDXGISwapChain1* chain = nullptr;
    XS_HR(g_host.factory->CreateSwapChainForHwnd(queue->h, g_screen.window, &d, nullptr, nullptr, &chain));
    g_host.factory->MakeWindowAssociation(g_screen.window, 2 /*DXGI_MWA_NO_ALT_ENTER*/);
    HRESULT hr = chain->QueryInterface(__uuidof(host::IDXGISwapChain3), (void**)&g_screen.chain);
    chain->Release();
    XS_HR(hr);
    for (UINT i = 0; i < 3; i++) {
        XS_HR(g_screen.chain->GetBuffer(i, __uuidof(host::ID3D12Resource), (void**)&g_screen.buffers[i]));
        counters.window_buffers++;
    }
    g_screen.queue = queue;
    xso::create(g_host.device, queue->h, g_host.adapter, (void* const*)g_screen.buffers, 3, (unsigned)format, width, height);
    if (xsg::g_on) {   // XL_DEBUG_VIEW (xs_gview.h)
        xsg::create(g_host.device, (void* const*)g_screen.buffers, 3, (unsigned)format, width, height);
    }
    xl::log("d3d12_xs: presenting %u x %u (host format %d) into a window, tearing %s", width, height, (int)format,
            tearing ? "allowed" : "not available");
    return S_OK;
}

// The swap chain and its buffers go back to the host (the window stays: it is the process's).
void screen_stop() {
    if (!g_screen.chain) {
        return;
    }
    xso::destroy();   // its views are of these buffers
    xsg::destroy();
    for (auto& buffer : g_screen.buffers) {
        if (buffer) {
            buffer->Release();
            buffer = nullptr;
            counters.window_buffers--;
        }
    }
    g_screen.chain->Release();
    g_screen.chain = nullptr;
}
// The queue the swap chain was made on goes (queue_forget, after its work was waited for): the swap chain goes too, and
// the next present makes one on its own queue (before, the pointer stayed and a later queue at the same address used a
// swap chain of a host queue that was gone).
void screen_forget(Queue* queue) {
    if (g_screen.queue != queue) {
        return;
    }
    screen_stop();
    g_screen.queue = nullptr;
}

// Flip-model swap chains take no sRGB formats; the bytes are the same as their plain sibling's.
static host::DXGI_FORMAT presentable(host::DXGI_FORMAT format) {
    switch (format) {
    case host::DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case host::DXGI_FORMAT_R8G8B8A8_TYPELESS: return host::DXGI_FORMAT_R8G8B8A8_UNORM;
    case host::DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case host::DXGI_FORMAT_B8G8R8A8_TYPELESS: return host::DXGI_FORMAT_B8G8R8A8_UNORM;
    case host::DXGI_FORMAT_R10G10B10A2_TYPELESS: return host::DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return format;
    }
}

// A list of ours to record work on this queue: the ring's next entry, reset once the queue's fence says its last use has
// completed. Normally that is long past (the ring is 4 deep and a present comes every frame); when it is not, a new
// entry is made while there is room, and only a full ring waits (bounded, counted). Caller: the queue's presenting
// thread (one at a time per queue).
static host::ID3D12GraphicsCommandList* own_list(Queue* q) {
    OwnList& o = q->own[q->own_next];
    if (o.list && q->progress->GetCompletedValue() < o.value &&
        !cpu_wait_fence(q->progress, o.value, 1000, W_PRESENT_RING)) {
        own_park(q->progress, o.value, o.allocator, o.list);   // still on the GPU: never reset; a new entry here
        o = {};
    }
    if (!o.list) {
        if (FAILED(g_host.device->CreateCommandAllocator(host::D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                         __uuidof(host::ID3D12CommandAllocator), (void**)&o.allocator)) ||
            FAILED(g_host.device->CreateCommandList(0, host::D3D12_COMMAND_LIST_TYPE_DIRECT, o.allocator, nullptr,
                                                    __uuidof(host::ID3D12GraphicsCommandList), (void**)&o.list))) {
            if (o.allocator) {
                o.allocator->Release();
            }
            o = {};
            return nullptr;
        }
        submit_counters.own_lists_made.fetch_add(1, std::memory_order_relaxed);
        xl::log("d3d12_xs: present list %u of queue %p is host list %p", q->own_next, q, o.list);
        return o.list;
    }
    o.allocator->Reset();
    o.list->Reset(o.allocator, nullptr);
    submit_counters.own_allocator_resets.fetch_add(1, std::memory_order_relaxed);
    return o.list;
}
// The list from own_list is submitted: its entry is in flight until the fence value that follows it.
static uint64_t own_submit(Queue* q, host::ID3D12GraphicsCommandList* list) {
    host::ID3D12CommandList* lists[1] = {list};
    AcquireSRWLockExclusive(&q->submit_lock);
    q->h->ExecuteCommandLists(1, lists);
    const uint64_t value = ++q->progress_value;
    q->h->Signal(q->progress, value);
    XS_PROBE("queue: ExecuteCommandLists (a list of ours on a title queue)", q, value);
    ReleaseSRWLockExclusive(&q->submit_lock);
    submit_counters.host_executes.fetch_add(1, std::memory_order_relaxed);
    submit_counters.host_lists.fetch_add(1, std::memory_order_relaxed);
    q->own[q->own_next].value = value;
    q->own_next = (q->own_next + 1) % kOwnLists;
    return value;
}

HRESULT present(Queue* queue, UINT plane_count, const D3D12XBOX_PRESENT_PLANE_PARAMETERS* planes,
                const D3D12XBOX_PRESENT_PARAMETERS* parameters) {
    frame_time_note();
    static const bool overlay_configured = (xso::configure(), true);
    (void)overlay_configured;
    if (xso::g_armed) {
        xso::frame_begin(ticks_now(), g_screen.window);
    }
    if (xsg::g_on) {
        xsg::frame(g_screen.window);   // XL_DEBUG_VIEW: the key; last frame's G-buffer pass becomes this frame's choice
    }
    uint64_t frame = counters.frames.fetch_add(1, std::memory_order_relaxed) + 1;
    counters.presents.fetch_add(1, std::memory_order_relaxed);
    descriptor_frame();   // (the bind counts' per-frame most: one sum of per-thread cells)
    if (frame == 1) {
        mem::first_present();   // the title's set-up is done: ledger baselines (here and in xmem)
    }
    frame_point();   // the queues' fences: what this frame submitted (retirement by fence value)
    if (g_gpu_timing) {
        timing_frame();
    }
    texture_frame();
    home::frame();
    paged::frame();     // the address map: retired region slots whose frame the GPU is past become free
    pipeline_frame();   // frame times while pipelines are built, frames with draws left out for pending pipelines
    for (auto& calls : counters.frame) {
        calls.store(0, std::memory_order_relaxed);
    }
    static uint64_t log_every = [] {
        wchar_t value[16];
        return GetEnvironmentVariableW(L"XL_D3D_STATS", value, 16) ? (uint64_t)_wtoi64(value) : 0;
    }();
    if (log_every && frame % log_every == 0) {
        log_counters("XL_D3D_STATS");
    }
    const uint64_t frame_token = plane_count && planes ? planes[0].Token : 0;
    if (frame_token) {
        present_wait(frame_token);
    }
    struct Done {
        uint64_t token;
        ~Done() {
            if (token) {
                present_done(token);
            }
        }
    } done{frame_token};
    if (!plane_count || !planes || !planes[0].ResourceCount || !planes[0].ppResources[0]) {
        return S_OK;
    }
    if (plane_count > 1) {
        static std::atomic<long> said;
        if (said.fetch_add(1) < 2) {
            xl::log("TODO d3d12_xs: PresentX with %u planes; only the first is shown", plane_count);
        }
    }
    Resource* source = static_cast<Resource*>(planes[0].ppResources[0]);
    if (!source->h) {
        return S_OK;
    }
    touch(source);
    host::DXGI_FORMAT format = presentable(host_format((DXGI_FORMAT)source->format));
    if (!g_screen.chain) {
        static SRWLOCK lock = SRWLOCK_INIT;
        AcquireSRWLockExclusive(&lock);
        HRESULT hr = g_screen.chain ? S_OK : screen_start(queue, (UINT)source->width, (UINT)source->height, format);
        ReleaseSRWLockExclusive(&lock);
        XS_HR(hr);
        xl::log("d3d12_xs: first PresentX: %u planes, source %llu x %u format %u, color space %d, flags %#x", plane_count,
                (uint64_t)source->width, (unsigned)source->height, (unsigned)source->format, (int)planes[0].ColorSpace,
                parameters ? (unsigned)parameters->Flags : 0);
    }
    if (queue != g_screen.queue || source->width != g_screen.width || source->height != g_screen.height ||
        format != g_screen.format) {
        static std::atomic<long> said;
        if (said.fetch_add(1) < 4) {
            xl::log("TODO d3d12_xs: PresentX of %llu x %u format %u on another queue or of another size than the swap "
                    "chain's %u x %u: scale with a blit",
                    (uint64_t)source->width, (unsigned)source->height, (unsigned)source->format, g_screen.width,
                    g_screen.height);
        }
        return S_OK;
    }
    // The title leaves its texture in the present state (= common); it is copied into the back buffer. The copy is a list
    // of the queue's own ring: nothing here waits for the GPU (before: a CPU wait for the copy every frame, which held the
    // presenting thread until the GPU had finished the whole frame).
    host::ID3D12Resource* back = g_screen.buffers[g_screen.chain->GetCurrentBackBufferIndex()];
    host::ID3D12GraphicsCommandList* list = own_list(queue);
    if (!list) {
        return E_OUTOFMEMORY;
    }
    if (g_gpu_timing) {
        timing_own(queue, list, true, 0);
    }
    host::D3D12_RESOURCE_BARRIER b[2]{};
    b[0].Transition.pResource = source->h;
    b[0].Transition.StateBefore = host::D3D12_RESOURCE_STATE_PRESENT;
    b[0].Transition.StateAfter = host::D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.pResource = back;
    b[1].Transition.StateBefore = host::D3D12_RESOURCE_STATE_PRESENT;
    b[1].Transition.StateAfter = host::D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(2, b);
    list->CopyResource(back, source->h);
    // XL_DEBUG_VIEW (diagnosis, default off): the layer's copy of a G-buffer target over the title's picture (xs_gview.h)
    const bool viewed = xsg::g_on && xsg::record(list, back, g_screen.chain->GetCurrentBackBufferIndex(), queue->own_next);
    // XL_OVERLAY: the statistics box into the copy, in the same list (xs_overlay.cpp); the back buffer is left in COPY_DEST
    bool overlaid = false;
    if (xso::visible()) {
        xso::Extra extra{0, 0, g_gpu_timing ? g_gpu_frame_ms : -1.0};
        if (xsg::g_on) {
            xso::banner(viewed ? xsg::banner() : nullptr);
        }
        if (xso::due()) {   // twice a second: the numbers only the layer knows
            const TextureVram sample = texture_vram_sample();
            extra.live_bytes = sample.live;
            extra.cache_bytes = sample.cache;
        }
        overlaid = xso::record(list, back, g_screen.chain->GetCurrentBackBufferIndex(), queue->own_next, extra);
        if (frame % 600 == 0) {
            xso::log();
        }
    }
    // XL_CAPTURE: the picture is copied here, in the same list, while the texture is a copy source (xs_capture.h).
    // With the overlay drawn the back buffer is what is captured (it includes the box); otherwise the title's texture.
    bool captured = false;
    if (xsc::due()) {
        if (overlaid || viewed) {
            host::D3D12_RESOURCE_BARRIER r{};
            r.Transition.pResource = back;
            r.Transition.StateBefore = host::D3D12_RESOURCE_STATE_COPY_DEST;
            r.Transition.StateAfter = host::D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &r);
            captured = xsc::record(g_host.device, list, back, frame);
            std::swap(r.Transition.StateBefore, r.Transition.StateAfter);
            list->ResourceBarrier(1, &r);
        } else {
            captured = xsc::record(g_host.device, list, source->h, frame);
        }
    }
    std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
    std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
    list->ResourceBarrier(2, b);
    if (g_gpu_timing) {
        timing_own(queue, list, false, 0);
    }
    own_close(list, "a present list");
    const uint64_t copied = own_submit(queue, list);
    if (captured) {
        xsc::submitted(queue->progress, copied);
    }
    if (g_gpu_timing) {
        timing_own(queue, nullptr, false, copied);
    }
    XS_PROBE("queue: before Present", counters.frames.load(), 0);
    HRESULT hr = g_screen.chain->Present(0, g_screen.tearing ? 0x200 /*DXGI_PRESENT_ALLOW_TEARING*/ : 0);
    XS_PROBE("queue: Present", counters.frames.load(), hr);
    // XL_PRESENT_WAIT=1: the old behaviour (wait on the CPU for the copy every frame), as the control of the A/B.
    static const bool wait_each = [] {
        wchar_t value[8];
        return GetEnvironmentVariableW(L"XL_PRESENT_WAIT", value, 8) && value[0] == L'1';
    }();
    if (wait_each) {
        cpu_wait_fence(queue->progress, copied, 1000, W_PRESENT_RING);
    }
    if (FAILED(hr)) {
        xl::log("d3d12_xs: the host's Present failed: %#lx (device removed reason %#lx)", hr,
                g_host.device->GetDeviceRemovedReason());
        host_device_lost("Present", g_host.device->GetDeviceRemovedReason());
    }
    return hr;
}

static HRESULT D3DAPI present_x(ID3D12CommandQueue* queue, UINT plane_count,
                                const D3D12XBOX_PRESENT_PLANE_PARAMETERS* planes,
                                const D3D12XBOX_PRESENT_PARAMETERS* parameters) {
    return present(Q(queue), plane_count, planes, parameters);
}

void queue_table_init() {
    XS_TODO_FILL(3, queue_table, D3D12CommandQueue_Function_Table);
    XS_SET(3, queue_table, queue_table.ExecuteCommandLists, execute);
    XS_SET(3, queue_table, queue_table.ExecuteCommandLists2X, execute2);
    XS_SET(3, queue_table, queue_table.SetMarker, queue_marker);
    XS_SET(3, queue_table, queue_table.BeginEvent, queue_marker);
    XS_SET(3, queue_table, queue_table.EndEvent, queue_end_event);
    XS_SET(3, queue_table, queue_table.Signal, signal);
    XS_SET(3, queue_table, queue_table.SignalX, signal_x);
    XS_SET(3, queue_table, queue_table.Signal2X, signal2_x);
    XS_SET(3, queue_table, queue_table.Wait, wait);
    XS_SET(3, queue_table, queue_table.WaitX, wait_x);
    XS_SET(3, queue_table, queue_table.GetTimestampFrequency, timestamp_frequency);
    XS_SET(3, queue_table, queue_table.GetClockCalibration, clock_calibration);
    XS_SET(3, queue_table, queue_table.SuspendX, suspend_x);
    XS_SET(3, queue_table, queue_table.ResumeX, resume_x);
    XS_SET(3, queue_table, queue_table.InvalidateGraphicsTLBX, queue_tlb);
    XS_SET(3, queue_table, queue_table.KickoffX, queue_kickoff);
    XS_SET(3, queue_table, queue_table.GetDesc, queue_desc);
    XS_SET(3, queue_table, queue_table.CopyPageMappingsX, copy_page_mappings);
    XS_SET(3, queue_table, queue_table.CopyPageMappingsBatchX, copy_page_mappings_batch);
    XS_SET(3, queue_table, queue_table.PresentX, present_x);
}

}  // namespace xs
