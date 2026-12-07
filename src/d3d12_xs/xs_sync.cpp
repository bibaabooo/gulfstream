// d3d12_xs: values in memory that the console GPU writes and waits on.
//
// The console's command processor writes 32/64-bit values to any graphics address (Write32/64BitValueBottomOfPipeX,
// ...TopOfPipeX, ...BottomOfPipe2X, GPU timestamps) and waits until a value at an address compares true
// (Wait32/64BitValueX). A fence is such a value too: ID3D12Fence1::GetGpuAddressX gives its address, the title reads
// the completed value there with the CPU (this title does: `mov rdx,[rax]` right after the call, title+0x4FB0AEC),
// and it can signal and wait on the fence with the same list calls. The host has none of this: it signals and waits
// on fences per submission, and its only memory write from a list (WriteBufferImmediate) reaches host buffers only.
//
// What is done here, and why it is the cheapest correct choice for what this title does with them:
// - A fence's memory is 8 bytes of ours (`slot`, plain CPU memory, made on the first GetGpuAddressX). It holds the
//   completed value: every signal of a fence that has a slot (queue Signal, CPU Signal, a list's write to the slot)
//   is "mirrored" into it by the completion thread when the host fence reaches the value. Fences whose address was
//   never asked for cost nothing extra.
// - A list's writes are recorded (40 bytes each, in pooled chunks) and done by the CPU when the host has completed
//   the list: ExecuteCommandLists signals the queue's `progress` fence after such lists, and the completion thread
//   writes the values when it is reached. A write to a fence's slot becomes a host Signal of that fence after the
//   list. Why not WriteBufferImmediate: the title's addresses here are title memory (its label page at 0xE1C800000,
//   its timestamp array at 0xD04196xxx) that no host buffer covers yet (that is the unified memory work), and the
//   title reads them only with the CPU. The cost is one host Signal per submission that has writes, one
//   SetEventOnCompletion, and one wake of the completion thread, which writes all values due at once.
// - Waits: on a fence's slot (the usual case for GREATER_EQUAL) the host queue waits on the host fence before the
//   list. On title memory: if the value already satisfies the comparison at submission (checked by the CPU), there
//   is nothing to wait for; otherwise the queue waits on its `gate` fence, which the completion thread signals when
//   the memory satisfies it (checked after each round of writes and every millisecond while a gate is closed), and
//   ONLY then (I1; branch gatefix 2026-12-06, README "Gates that do not open"). Until then a gate whose queue has
//   reached it (its progress fence at the value signalled just before the gate's Wait) runs a stall clock that starts
//   again whenever a queue its value depends on moves; a stall of XL_GATE_STALL_MS (3 s) is classified: a closed
//   wait-for graph found twice 1 s apart ends the process by name (CYCLE), a producer that runs is waited for (SLOW),
//   a value nobody known writes is said every 5 s and waited for (STARVED; it ends the process only when
//   XL_GATE_STARVED_MS is set, Fable audit M1). The old rule (open after
//   XL_GATE_TIMEOUT_MS = 500 ms since submission, unsatisfied) is the negative control XL_GATE_LEGACY_OPEN=1: it let
//   a consumer read unwritten data. A queue parked at a fence Wait executes nothing: no host GPU timeout.
// - The position of a wait: the host cannot wait inside a list, so a wait is placed before the list it is in. A wait
//   recorded after work of the same list that writes the awaited value (a pipeline drain) is dropped; any other
//   wait after work is moved to the list's start ("hoisted"). Both are counted.
// - Order: the completion thread reads the title fences' values before the progress fences', does the writes, then
//   mirrors fences and sets the events the title asked for on them, so that a title that wakes on a fence sees the
//   writes of the lists before it. For that, SetEventOnCompletion goes through the thread once the title has
//   recorded any write (one thread wake more per wait, ~10 us).
// - Timestamps are written at completion as host GPU ticks from the queue's clock calibration (the title's
//   frequency is the host's, GetTimestampFrequency); system timestamps as QueryPerformanceCounter.
// Everything is counted (sync_counters, printed with the other counters) and every item the thread holds is a
// reference that returns at the end.
#include "xs_todo.h"
#include "xs_sync_diag.h"
#include "xs_cost.h"
#include "xl_mem.h"
#include "xs_test.h"

namespace xs {

SyncCounters sync_counters;
SubmitCounters submit_counters;

// ---------------------------------------------------------------------------------------------------------------
// What a list records.
// ---------------------------------------------------------------------------------------------------------------
enum OpKind : uint8_t { OP_WRITE32, OP_WRITE64, OP_TIMESTAMP, OP_SYSTEM_TIME, OP_FENCE_SIGNAL, OP_WAIT_FENCE, OP_WAIT_MEMORY };
struct SyncOp {
    uint8_t kind, func, size;
    uint8_t seg;                   // the part of the list it belongs to (List::cut: one per host list; 0 when not cut)
    uint32_t work;                 // the list's host work (draws, dispatches, copies...) before it: where in the list
    uint64_t address, value, mask;
    Fence* fence;
};
struct SyncChunk {
    SyncChunk* next;
    uint32_t count;
    SyncOp ops[31];
};

static bool trace_on(uint64_t address);   // XL_D3D_TRACE_VALUES (below)

static const uint32_t kSlots = 131072;               // fences with an address at once
static uint8_t* g_slot_memory;                        // kSlots x 8 bytes reserved, committed by 64 KiB
static uint32_t g_slot_committed;                     // bytes
static Fence* g_slot_owner[kSlots];
static uint32_t g_slot_free[kSlots], g_slot_free_count, g_slot_next;
static SRWLOCK g_slot_lock = SRWLOCK_INIT;

static Fence* fence_at(uint64_t address) {
    uint64_t at = address - (uint64_t)(uintptr_t)g_slot_memory;
    if (!g_slot_memory || at >= (uint64_t)kSlots * 8 || (at & 7)) {
        return nullptr;
    }
    return g_slot_owner[at / 8];
}

// ---------------------------------------------------------------------------------------------------------------
// The completion thread's items.
// ---------------------------------------------------------------------------------------------------------------
enum ItemKind : uint8_t { IT_WRITE32, IT_WRITE64, IT_TIMESTAMP, IT_SYSTEM_TIME, IT_MIRROR, IT_EVENT, IT_GATE, IT_MESH_POINT };
struct Item {
    xl_mem_word word;           // backing captured for writes; only valid for is_write(kind)
    host::ID3D12Fence* when;    // due when when->GetCompletedValue() >= value; null: due now (gates)
    uint64_t value;             // due fence point (not used by gates: their point is `reach`)
    uint64_t address;           // writes and gates: the title address
    uint64_t data;              // writes: the value; gates: the reference
    uint64_t mask;              // gates
    Fence* fence;               // mirrors and events (a reference)
    Queue* queue;               // gates (a reference)
    HANDLE event;               // events
    uint64_t gate_value, since;
    uint64_t reach;             // gates: the queue's progress value signalled immediately before the gate's Wait (I4)
    sync_diag::Clock clock;     // gates: the stall clock (completion thread only, under the lock)
    uint32_t producer_serial; // writes: the queue whose progress fence `when` is (identity only, no reference)
    uint8_t kind, func, size;
    bool close_event;           // events: close the handle instead of setting it (a title wait that ran out of time)
};
static const uint32_t kItems = 8192;
static Item g_items[kItems];
static uint32_t g_item_count;
static SRWLOCK g_item_lock = SRWLOCK_INIT;
static HANDLE g_wake, g_thread;
static std::atomic<bool> g_stop;
static std::atomic<bool> g_writes_seen;
static std::atomic<uint32_t> g_gates_closed;
static std::atomic<uint32_t> g_writes_pending;   // write items not done yet (title events are routed while any are)
static std::atomic<uint64_t> g_item_lock_contended;
static uint64_t g_qpc_frequency, g_gpu_frequency, g_calibration_gpu, g_calibration_cpu;
// The gate policy (sync_diag::Policy), read once by thread_start (no namespace-scope initialiser: review of 5430621,
// point 8): XL_GATE_STALL_MS (default 3000), XL_GATE_STARVED_MS (default unset: a STARVED gate never ends the process,
// audit M1), XL_GATE_LEGACY_OPEN=1 (the old open after XL_GATE_TIMEOUT_MS since submission, default 500, at most 1000:
// the negative control only). Both times clamped to 100 ms .. 1 h.
static sync_diag::Policy g_gate_policy;
// The title's blocking wait (SetEventOnCompletion with a null event): bounded, XL_TITLE_WAIT_MS (default 10 s). And
// XL_TEST_EVENT_DELAY_MS: a pause of the completion thread after it set a title's event (xstest --sync only).
static DWORD g_test_event_delay_ms;
// Read at every blocking wait (they are rare: none per frame in the game; the test changes it between waits).
static DWORD title_wait_ms() {
    wchar_t value[16];
    return GetEnvironmentVariableW(L"XL_TITLE_WAIT_MS", value, 16) ? (DWORD)_wtoi(value) : 10000;
}

static DWORD WINAPI completion_thread(void*);
static void retire_run(bool all);

static void thread_start() {
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    if (!g_wake) {
        g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);   // kept for the process: host fences may hold it
    }
    if (!g_thread) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_qpc_frequency = (uint64_t)f.QuadPart;
        wchar_t value[16];
        auto env_ms = [&](const wchar_t* name, uint64_t fallback) -> uint64_t {   // (audit N2: length, clamp)
            const DWORD got = GetEnvironmentVariableW(name, value, 16);
            if (!got || got >= 16) return fallback * g_qpc_frequency / 1000;
            uint64_t ms = (uint64_t)_wtoi64(value);
            ms = ms < 100 ? 100 : ms > 3600000 ? 3600000 : ms;
            return ms * g_qpc_frequency / 1000;
        };
        // A parked gate whose producers stood still this long is classified (CYCLE ends the process, SLOW waits on).
        g_gate_policy.stall = env_ms(L"XL_GATE_STALL_MS", 3000);
        // Set: a STARVED gate (nobody known can write its value) ends the process after this much stall. Unset (the
        // default): it is said every 5 s and never ends the process (audit M1).
        g_gate_policy.starved = env_ms(L"XL_GATE_STARVED_MS", 0);
        g_gate_policy.say = 5 * g_qpc_frequency;
        g_gate_policy.confirm = g_qpc_frequency;   // a CYCLE ends only when a look 1 s later finds it again (S2)
        // The negative control: the old open of an unsatisfied gate XL_GATE_TIMEOUT_MS after its submission.
        if (GetEnvironmentVariableW(L"XL_GATE_LEGACY_OPEN", value, 16) && value[0] == L'1') {
            // The old timeout: below the host's GPU timeout (2 s); opened UNSATISFIED (the negative control).
            uint64_t ms = GetEnvironmentVariableW(L"XL_GATE_TIMEOUT_MS", value, 16) ? (uint64_t)_wtoi64(value) : 500;
            g_gate_policy.legacy = (!ms || ms > 1000 ? 1000 : ms) * g_qpc_frequency / 1000;
            xl::log("d3d12_xs: XL_GATE_LEGACY_OPEN=1 (control): a gate not satisfied %llu ms after its submission is "
                    "opened anyway, as before branch gatefix", g_gate_policy.legacy * 1000 / g_qpc_frequency);
        }
        if (GetEnvironmentVariableW(L"XL_TEST_EVENT_DELAY_MS", value, 16)) {
            g_test_event_delay_ms = (DWORD)_wtoi(value);
        }
        g_stop = false;
        g_thread = CreateThread(nullptr, 0, completion_thread, nullptr, 0, nullptr);
        SetThreadPriority(g_thread, THREAD_PRIORITY_ABOVE_NORMAL);
    }
    ReleaseSRWLockExclusive(&lock);
}

static uint64_t qpc() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)now.QuadPart;
}

static bool is_write(uint8_t kind) { return kind <= IT_SYSTEM_TIME; }
static uint64_t qpc();

// Puts an item in; the host wakes the thread when its fence reaches the value (or now, for gates). `event` false: the
// caller registers one wake for several items of the same fence value (apply_writes).
static void item_push(const Item& item, bool event = true) {
    if (!g_thread) {
        thread_start();
    }
    uint64_t full_since = 0;
    bool said_full = false;
    for (;;) {
        if (!TryAcquireSRWLockExclusive(&g_item_lock)) {
            g_item_lock_contended.fetch_add(1, std::memory_order_relaxed);
            AcquireSRWLockExclusive(&g_item_lock);
        }
        if (g_item_count < kItems) {
            break;
        }
        ReleaseSRWLockExclusive(&g_item_lock);   // full: the thread frees room as the GPU completes
        if (!full_since) {
            full_since = qpc();
            g_items_full_waiting.fetch_add(1, std::memory_order_relaxed);
        } else if (!said_full && qpc() - full_since > g_qpc_frequency) {
            // Invariant I6 (README "Gates that do not open"): this thread usually holds a queue's submit lock here
            // (sync_execute). If the items are full of work behind a parked gate whose value only a later submission
            // of this thread writes, nothing frees them: the gate's classification (STARVED) ends the process by name,
            // and this line says which wait it was. Before branch gatefix the 500 ms open rescued it silently.
            said_full = true;
            static std::atomic<long> said;
            if (said.fetch_add(1) < 4) {
                xl::log("d3d12_xs: the completion items (%u) have been full for 1 s; thread %lu waits for room, usually "
                        "holding a queue's submit lock (gates closed %u)",
                        kItems, GetCurrentThreadId(), g_gates_closed.load());
            }
        }
        SetEvent(g_wake);
        Sleep(1);
    }
    if (full_since) {
        g_items_full_waiting.fetch_sub(1, std::memory_order_relaxed);
        submit_counters.cpu_waits[W_ITEMS_FULL].fetch_add(1, std::memory_order_relaxed);
        submit_counters.cpu_wait_ticks[W_ITEMS_FULL].fetch_add(qpc() - full_since, std::memory_order_relaxed);
    }
    Item& it = g_items[g_item_count++];
    it = item;
    it.since = qpc();
    if (it.when) {
        it.when->AddRef();
    }
    sync_counters.items_alive++;
    if (it.kind == IT_GATE) {
        g_gates_closed++;
    }
    if (is_write(it.kind)) {
        g_writes_pending.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_item_lock);
    if (!event) {
        return;
    }
    if (item.when) {
        item.when->SetEventOnCompletion(item.value, g_wake);
    } else {
        SetEvent(g_wake);
    }
}

// Title memory may be anything the title names: reads and writes that fault are counted, not fatal.
static bool memory_read(uint64_t address, uint8_t size, uint64_t* out) {
    __try {
        *out = size == 4 ? *(volatile uint32_t*)(uintptr_t)address : *(volatile uint64_t*)(uintptr_t)address;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sync_counters.faults++;
        return false;
    }
}
static bool compare(uint8_t func, uint64_t value, uint64_t reference) {
    switch (func) {
    case D3D12_COMPARISON_FUNC_NEVER: return false;
    case D3D12_COMPARISON_FUNC_LESS: return value < reference;
    case D3D12_COMPARISON_FUNC_EQUAL: return value == reference;
    case D3D12_COMPARISON_FUNC_LESS_EQUAL: return value <= reference;
    case D3D12_COMPARISON_FUNC_GREATER: return value > reference;
    case D3D12_COMPARISON_FUNC_NOT_EQUAL: return value != reference;
    case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return value >= reference;
    default: return true;   // ALWAYS
    }
}
static bool gate_open(const Item& it) {
    uint64_t value;
    return memory_read(it.address, it.size, &value) && compare(it.func, value & it.mask, it.data);
}

static void slot_raise(Fence* fence, uint64_t value) {
    // The slot only grows: signals can be mirrored out of order (a CPU signal and a queue's at once).
    uint64_t have = *fence->slot;
    while (have < value) {
        uint64_t seen = (uint64_t)_InterlockedCompareExchange64((volatile long long*)fence->slot, (long long)value,
                                                                (long long)have);
        if (seen == have) {
            break;
        }
        have = seen;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Gates that do not open (branch gatefix 2026-12-06; README "Gates that do not open"; the rules: xs_sync_diag.h).
// Only the completion thread runs this, under g_item_lock; what it says is written after the lock (gates_say).
// ---------------------------------------------------------------------------------------------------------------
std::atomic<uint32_t> g_cpu_waiting[W_COUNT];
std::atomic<uint32_t> g_items_full_waiting;
void compile_queue_counts(uint32_t* queued, uint32_t* in_flight, uint64_t* compiles);   // xs_pipeline.cpp

// A round's reads of host fences: each fence once per round (what is seen complete stays one view for the round).
struct Round {
    struct Seen { host::ID3D12Fence* fence; uint64_t completed; };
    Seen seen[64];
    uint32_t seen_count = 0;
    uint64_t completed(host::ID3D12Fence* f) {
        for (uint32_t i = 0; i < seen_count; i++) {
            if (seen[i].fence == f) {
                return seen[i].completed;
            }
        }
        uint64_t c = f->GetCompletedValue();
        if (c == UINT64_MAX) {
            // A removed host device reports every fence as complete at UINT64_MAX. (The lock is let go first: the
            // end of the process must not wait for this thread.)
            HRESULT reason = g_host.device->GetDeviceRemovedReason();
            if (FAILED(reason)) {
                ReleaseSRWLockExclusive(&g_item_lock);
                host_device_lost("a fence's value", reason);
                AcquireSRWLockExclusive(&g_item_lock);
            }
        }
        if (seen_count < 64) {
            seen[seen_count++] = {f, c};
        }
        return c;
    }
};

// When each fence a parked gate depends on last moved (I5; sync_diag::History), kept from round to round while any
// gate is parked.
static sync_diag::History g_history;
static bool g_history_said;
static uint64_t track(Round& r, host::ID3D12Fence* f, uint64_t now) {
    const uint64_t at = g_history.track(f, r.completed(f), now);
    if (g_history.overflowed && !g_history_said) {   // (audit N1: past 64 fences each counts as moving; said once)
        g_history_said = true;
        xl::log("d3d12_xs gates: more than %u fences in one parked gates' closure: the rest counts as moving (no stall "
                "is proven from them)", sync_diag::History::kFences);
    }
    return at;
}

// One producer of a gate's value: a queue with matching writes pending (or a mirrored title fence).
struct Prod {
    uint32_t serial;            // the producer queue; 0: a fence's mirror (whoever signals that fence)
    host::ID3D12Fence* fence;   // its progress fence (or the mirrored fence)
    uint64_t point, since;      // the earliest matching write: its point on the fence, when it was pushed
    uint64_t pushed;            // the latest push of a matching write of it
    sync_diag::Dep dep;
    uint8_t gate;               // dep Gate: the node it is parked at
    bool looked, found;         // queue_where asked (at a classification only)
    QueueWhere where;
};
// The oldest closed gate of a queue in this round (a node of the wait-for graph).
struct GateNode {
    static const uint32_t kMax = 32, kProds = 8;
    uint32_t item;
    bool parked, late;         // late: opened unsatisfied this round (XL_GATE_LEGACY_OPEN, the control only)
    bool scanned, more;
    uint32_t serial;
    Item g;                    // the gate as it was (a late one is opened already)
    Prod prod[kProds];
    uint32_t prods, same_address, matching;
    // Writers of the same address whose values do not satisfy the gate (yet): their moves restart the clock too
    // (audit S3: a queue counting up towards the value), they are no edge of the graph.
    static const uint32_t kAlso = 4;
    host::ID3D12Fence* also[kAlso];
    uint32_t also_n;
    uint64_t also_pushed;
};
static GateNode g_nodes[GateNode::kMax];
// What a classification says, written after the lock (the first 64 in full, then counted; a stall that ends the
// process always).
struct Expiry {
    sync_diag::Class cls;
    bool legacy, ends;
    uint64_t now, value_now, gate_done, consumer_done, consumer_signalled;
    Item g;
    uint32_t serial, same_address, matching, opened_same_queue, prods;
    bool more, advanced_100ms, value_read;
    Prod prod[4];
    bool prod_has_gate[4], prod_gate_parked[4];
    uint64_t prod_gate_value[4], prod_gate_reach[4];
};
static Expiry g_expiry[8];
static uint32_t g_expiry_n, g_expiry_said;
static char g_fatal_why[300];   // set once: no stall is classified after it (audit N4)
static HRESULT g_fatal_code;
static bool g_fatal_said;

// Whether a pending item writes a value that may satisfy gate g (same address; a constant write that compares true,
// or one whose value is known only when written: timestamps, another width; a mirror of the fence whose memory it is).
static bool may_satisfy(const Item& g, const Item& w) {
    if (w.kind <= IT_SYSTEM_TIME) {
        if (w.address != g.address) return false;
        if (w.kind >= IT_TIMESTAMP || (w.kind == IT_WRITE32 ? 4u : 8u) != g.size) return true;
        return compare(g.func, w.data & g.mask, g.data);
    }
    return w.kind == IT_MIRROR && w.fence && w.fence->slot && (uint64_t)(uintptr_t)w.fence->slot == g.address;
}

// The producers of a node's value (once per round).
static void node_scan(GateNode& nd, uint32_t n) {
    if (nd.scanned) return;
    nd.scanned = true;
    nd.prods = nd.same_address = nd.matching = nd.also_n = 0;
    nd.also_pushed = 0;
    nd.more = false;
    for (uint32_t k = 0; k < n; k++) {
        const Item& w = g_items[k];
        if (w.kind > IT_SYSTEM_TIME && w.kind != IT_MIRROR) continue;
        if (w.kind <= IT_SYSTEM_TIME && w.address == nd.g.address) nd.same_address++;
        if (!may_satisfy(nd.g, w)) {
            if (w.kind <= IT_SYSTEM_TIME && w.address == nd.g.address && w.when) {
                uint32_t a = 0;
                while (a < nd.also_n && nd.also[a] != w.when) a++;
                if (a == nd.also_n && nd.also_n < GateNode::kAlso) nd.also[nd.also_n++] = w.when;
                if (w.since > nd.also_pushed) nd.also_pushed = w.since;
            }
            continue;
        }
        nd.matching++;
        const uint32_t serial = w.kind == IT_MIRROR ? 0 : w.producer_serial;
        uint32_t p = 0;
        while (p < nd.prods && !(nd.prod[p].serial == serial && nd.prod[p].fence == w.when)) p++;
        if (p == nd.prods) {
            if (nd.prods == GateNode::kProds) {
                nd.more = true;
                continue;
            }
            nd.prod[nd.prods++] = {serial, w.when, w.value, w.since, w.since};
        } else {
            Prod& x = nd.prod[p];
            if (w.value < x.point) {
                x.point = w.value;
                x.since = w.since;
            }
            if (w.since > x.pushed) x.pushed = w.since;
        }
    }
}

// The dependency of each producer of a node: due, executing, parked at its own gate (a node), or unknown.
static void node_deps(GateNode* nodes, uint32_t count, GateNode& nd, Round& r) {
    for (uint32_t p = 0; p < nd.prods; p++) {
        Prod& x = nd.prod[p];
        x.gate = 0;
        if (!x.serial) {
            x.dep = r.completed(x.fence) >= x.point ? sync_diag::Dep::Due : sync_diag::Dep::Unknown;
            continue;
        }
        if (r.completed(x.fence) >= x.point) {
            x.dep = sync_diag::Dep::Due;
            continue;
        }
        // Executing unless it stands at its own parked gate (a node), or a classification looked and found it at a
        // host Wait of another kind / could not look (node_refine): a fence we cannot follow.
        // (audit N5: when the queue's noted waits wrapped, it may stand at an older Wait no longer noted: unknown.)
        x.dep = x.looked && (!x.found || x.where.wrapped || (x.where.parked && x.where.kind != HW_GATE))
                    ? sync_diag::Dep::Unknown
                    : sync_diag::Dep::Executing;
        for (uint32_t b = 0; b < count; b++) {
            if (!nodes[b].late && nodes[b].serial == x.serial) {
                if (nodes[b].parked) {
                    x.dep = sync_diag::Dep::Gate;   // every write of it not yet due lies behind that gate
                    x.gate = (uint8_t)b;
                }
                break;
            }
        }
    }
}
// At a classification only (rare): where each producer queue stands (queue_where; never waits for the queue table).
// A producer at a host Wait of another kind (a title fence, the uploads, the tickets, the tile mappings) waits for a
// fence we cannot follow: never a CYCLE. (At HW_GATE but not a node: its gate was opened this round; it moves on.)
static void node_refine(GateNode& nd) {
    for (uint32_t p = 0; p < nd.prods; p++) {
        Prod& x = nd.prod[p];
        if (!x.serial || x.looked) continue;
        x.looked = true;
        x.found = queue_where(x.serial, &x.where);
    }
}

// The wait-for graph over this round's nodes, and the class of node `start`.
static sync_diag::Class nodes_classify(GateNode* nodes, uint32_t count, uint32_t start, uint32_t n, Round& r) {
    sync_diag::Graph graph;
    graph.gates = count;
    for (uint32_t b = 0; b < count; b++) {
        node_scan(nodes[b], n);
        node_refine(nodes[b]);
        node_deps(nodes, count, nodes[b], r);
        graph.more[b] = nodes[b].more || nodes[b].late;   // (a late gate is open: what waits on it is not stuck)
        for (uint32_t p = 0; p < nodes[b].prods && graph.edges[b] < sync_diag::Graph::kEdges; p++) {
            graph.edge[b][graph.edges[b]++] = {nodes[b].prod[p].dep, nodes[b].prod[p].gate};
        }
        graph.more[b] |= nodes[b].prods > sync_diag::Graph::kEdges;
    }
    graph.more[start] = nodes[start].more;   // (the late gate itself is classified as it stood)
    return sync_diag::classify(graph, start);
}

// The latest move of the node's producer closure (I5): any fence of a producer of it or of a gate it reaches moved, or
// a matching write of them was pushed.
static uint64_t closure_moved(GateNode* nodes, uint32_t count, uint32_t start, uint32_t n, Round& r, uint64_t now) {
    return sync_diag::closure_latest(start, count, [&](unsigned i, uint8_t* succ, unsigned& succ_n) -> uint64_t {
        GateNode& nd = nodes[i];
        node_scan(nd, n);
        node_deps(nodes, count, nd, r);
        uint64_t moved = nd.also_pushed;
        for (uint32_t a = 0; a < nd.also_n; a++) {
            const uint64_t at = track(r, nd.also[a], now);
            moved = at > moved ? at : moved;
        }
        for (uint32_t p = 0; p < nd.prods; p++) {
            const Prod& x = nd.prod[p];
            const uint64_t at = track(r, x.fence, now);
            moved = at > moved ? at : moved;
            moved = x.pushed > moved ? x.pushed : moved;
            if (x.dep == sync_diag::Dep::Gate) succ[succ_n++] = x.gate;
        }
        return moved;
    });
}

static void expiry_note(GateNode* nodes, uint32_t count, uint32_t b, sync_diag::Class cls, bool ends, uint64_t now,
                        Round& r) {
    switch (cls) {
    case sync_diag::Class::Slow: sync_counters.gate_stalls_slow++; break;
    case sync_diag::Class::Starved: sync_counters.gate_stalls_starved++; break;
    case sync_diag::Class::Cycle: sync_counters.gate_stalls_cycle++; break;
    default: break;
    }
    if (!ends && (g_expiry_said >= 64 || g_expiry_n == _countof(g_expiry))) {
        sync_counters.gate_stalls_unsaid++;
        return;
    }
    if (g_expiry_n == _countof(g_expiry)) g_expiry_n--;   // (an end is always said: it takes the last place)
    GateNode& nd = nodes[b];
    Expiry& e = g_expiry[g_expiry_n++];
    e = {};
    e.cls = cls;
    e.legacy = nd.late;
    e.ends = ends;
    e.now = now;
    e.g = nd.g;
    e.g.clock = nd.late ? nd.g.clock : g_items[nd.item].clock;   // (the copy was taken before pass B)
    e.serial = nd.serial;
    e.value_read = memory_read(nd.g.address, nd.g.size, &e.value_now);
    e.gate_done = nd.g.queue->gate->GetCompletedValue();
    e.consumer_done = r.completed(nd.g.queue->progress);
    e.consumer_signalled = *(volatile uint64_t*)&nd.g.queue->progress_value;
    e.same_address = nd.same_address;
    e.matching = nd.matching;
    e.more = nd.more;
    for (uint32_t k = 0; k < count; k++) {
        e.opened_same_queue += nodes[k].late && nodes[k].serial == nd.serial;
    }
    e.advanced_100ms = g_history.moved_since(now > g_qpc_frequency / 10 ? now - g_qpc_frequency / 10 : 0);
    e.prods = nd.prods < 4 ? nd.prods : 4;
    for (uint32_t p = 0; p < e.prods; p++) {
        e.prod[p] = nd.prod[p];
        for (uint32_t k = 0; k < count; k++) {
            if (!nodes[k].late && nd.prod[p].serial && nodes[k].serial == nd.prod[p].serial) {
                e.prod_has_gate[p] = true;
                e.prod_gate_parked[p] = nodes[k].parked;
                e.prod_gate_value[p] = nodes[k].g.gate_value;
                e.prod_gate_reach[p] = nodes[k].g.reach;
            }
        }
    }
}

// Pass B of the gates (process): the stall clocks of the parked nodes and their classifications; the diagnostics of
// gates the legacy control opened late. Nothing is signalled here.
static void gates_pass_b(GateNode* nodes, uint32_t count, uint32_t n, uint64_t now, Round& r) {
    g_history.begin();
    for (uint32_t b = 0; b < count; b++) {
        GateNode& nd = nodes[b];
        if (nd.late || !nd.parked || g_gate_policy.legacy) continue;   // (the control decided in pass A)
        Item& it = g_items[nd.item];
        const uint64_t moved = closure_moved(nodes, count, b, n, r, now);
        const bool was = it.clock.parked_at != 0;
        const sync_diag::Act act = sync_diag::step(it.clock, false, false, true, moved, now, it.since, g_gate_policy);
        if (!was && it.clock.parked_at) {
            sync_counters.gates_parked++;
        }
        if (act != sync_diag::Act::Classify) continue;
        const sync_diag::Class cls = nodes_classify(nodes, count, b, n, r);
        const bool ends = sync_diag::settle(it.clock, cls, now, g_gate_policy);
        expiry_note(nodes, count, b, cls, ends, now, r);
        if (ends && !g_fatal_why[0]) {
            sync_counters.gate_ends++;
            g_fatal_code = cls == sync_diag::Class::Cycle ? HRESULT_FROM_WIN32(ERROR_POSSIBLE_DEADLOCK)
                                                          : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            _snprintf_s(g_fatal_why, sizeof g_fatal_why, _TRUNCATE,
                        cls == sync_diag::Class::Cycle
                            ? "gate CYCLE: queue %u waits at gate %llu for the value at %#llx, and every writer of it "
                              "stands at a gate that waits (through others) for it, found twice 1 s apart; the gate "
                              "was never signalled"
                            : "gate STARVED: queue %u waits at gate %llu for the value at %#llx and nobody known writes "
                              "it; the gate was never signalled",
                        nd.serial, it.gate_value, it.address);
        }
    }
    for (uint32_t b = 0; b < count; b++) {   // the legacy control: what each late gate was waiting for
        if (nodes[b].late) {
            expiry_note(nodes, count, b, nodes_classify(nodes, count, b, n, r), false, now, r);
        }
    }
    g_history.commit();
}

// After the lock: the classifications of this round, and the end when one was proven.
static void gates_say() {
    static const char* const kinds[HW_COUNT] = {"a gate", "a fence wait of a list", "the upload fence", "the ticket fence",
                                                "the title's own Wait", "the tile-mapping queue", "target initialisation"};
    static const char* const deps[] = {"due", "EXECUTING", "unknown", "parked at its own gate"};
    static const char* const sites[W_COUNT] = {"present ring", "title wait", "drain", "items full", "own", "raw"};
    const double ms = 1000.0 / (double)g_qpc_frequency;
    for (uint32_t i = 0; i < g_expiry_n; i++) {
        const Expiry& e = g_expiry[i];
        const uint32_t number = ++g_expiry_said;
        char waits[160];
        int w = _snprintf_s(waits, sizeof waits, _TRUNCATE, "CPU waits of ours now:");
        for (unsigned s = 0; s < W_COUNT && w > 0; s++) {
            if (const uint32_t k = g_cpu_waiting[s].load(std::memory_order_relaxed)) {
                const int m = _snprintf_s(waits + w, sizeof waits - w, _TRUNCATE, " %s %u", sites[s], k);
                w = m < 0 ? -1 : w + m;
            }
        }
        if (const uint32_t k = g_items_full_waiting.load(std::memory_order_relaxed); k && w > 0) {
            _snprintf_s(waits + w, sizeof waits - w, _TRUNCATE, " spinning on full items %u", k);
        }
        uint32_t queued = 0, running = 0;
        uint64_t compiles = 0;
        compile_queue_counts(&queued, &running, &compiles);
        char uploads[400];
        texture_stall_text(uploads, sizeof uploads);
        xl::log("d3d12_xs gate stall %u (%s%s) at %.0f ms: queue %u waits for the %u-bit value at %#llx (now %#llx%s) %s "
                "%#llx mask %#llx: gate %llu (its fence at %llu), reach %llu (progress at %llu of %llu); since submission "
                "%.0f ms, parked %.0f ms, stalled %.0f ms; pending writes to that address %u, may satisfy %u%s; late "
                "gates of the queue this round %u; a fence it depends on moved in the last 100 ms: %s; %s; compiles "
                "queued %u running %u; %s",
                number, sync_diag::class_name(e.cls),
                e.ends ? ", ENDS THE PROCESS" : e.legacy ? ", opened UNSATISFIED by XL_GATE_LEGACY_OPEN" : "",
                e.now * ms, e.serial, e.g.size * 8, e.g.address, e.value_now, e.value_read ? "" : ", unreadable",
                e.g.func == 7 ? ">=" : e.g.func == 3 ? "==" : "compared with", e.g.data, e.g.mask, e.g.gate_value,
                e.gate_done, e.g.reach, e.consumer_done, e.consumer_signalled,
                e.now > e.g.since ? (e.now - e.g.since) * ms : 0.0,
                e.g.clock.parked_at && e.now > e.g.clock.parked_at ? (e.now - e.g.clock.parked_at) * ms : 0.0,
                e.g.clock.stall_since && e.now > e.g.clock.stall_since ? (e.now - e.g.clock.stall_since) * ms : 0.0,
                e.same_address, e.matching, e.more ? " (more producers than kept)" : "", e.opened_same_queue,
                e.advanced_100ms ? "yes" : "no", waits, queued, running, uploads);
        for (uint32_t p = 0; p < e.prods; p++) {
            const Prod& x = e.prod[p];
            char where[200] = "not looked at", flight[400] = "", gate[120] = "no closed gate";
            if (x.looked && !x.found) {
                _snprintf_s(where, sizeof where, _TRUNCATE, "not found (gone, or the queue table busy)");
            } else if (x.looked && x.where.wrapped) {
                _snprintf_s(where, sizeof where, _TRUNCATE,
                            "unknown: more host Waits than noted since its completed point (it may stand at an older "
                            "one; progress %llu of %llu)", x.where.completed, x.where.signalled);
            } else if (x.looked && x.where.parked) {
                _snprintf_s(where, sizeof where, _TRUNCATE,
                            "PARKED at a host Wait for %s: fence %p must reach %llu, is at %llu (issued %llu ms ago)",
                            kinds[x.where.kind < HW_COUNT ? x.where.kind : 0], x.where.fence, x.where.value, x.where.at,
                            x.where.issued_ms_ago);
            } else if (x.looked) {
                _snprintf_s(where, sizeof where, _TRUNCATE, "no unsatisfied host Wait (progress %llu of %llu)",
                            x.where.completed, x.where.signalled);
            }
            if (e.prod_has_gate[p]) {
                _snprintf_s(gate, sizeof gate, _TRUNCATE, "its oldest closed gate %llu, reach %llu (%s)",
                            e.prod_gate_value[p], e.prod_gate_reach[p], e.prod_gate_parked[p] ? "parked" : "not reached");
            }
            if (x.serial) dred_part_in_flight(x.serial, x.fence->GetCompletedValue(), flight, sizeof flight);
            xl::log("d3d12_xs gate stall %u: %s %u: matching write at point %llu (its fence at %llu), pushed %.0f ms ago: "
                    "%s; %s; %s%s%s",
                    number, x.serial ? "producer queue" : "fence mirror (signalled by whoever signals it)",
                    x.serial, x.point, x.fence->GetCompletedValue(), e.now > x.since ? (e.now - x.since) * ms : 0.0,
                    deps[(int)x.dep < 4 ? (int)x.dep : 2], gate, where, flight[0] ? "; " : "", flight);
        }
    }
    g_expiry_n = 0;
    if (g_fatal_why[0] && !g_fatal_said) {
        g_fatal_said = true;   // (XL_D3D_LOST_CONTINUE=1 or a device already lost: host_fatal returns; said once, N4)
        char why[sizeof g_fatal_why];
        memcpy(why, g_fatal_why, sizeof why);
        host_fatal(why, g_fatal_code);
    }
}

// Signals a gate's fence (pass A: satisfied, or the legacy control's late open). The time its queue stood there is
// added to the queue's parked time.
static void gate_signal(Item& it, uint64_t now, IGraphicsUnknown** title_done, uint32_t& title_done_count) {
    if (it.clock.parked_at && now > it.clock.parked_at) {
        it.queue->gate_parked_ticks.fetch_add(now - it.clock.parked_at, std::memory_order_relaxed);
        it.queue->gate_parked_gates.fetch_add(1, std::memory_order_relaxed);
    }
    if (trace_on(it.address)) {
        uint64_t value = 0;
        memory_read(it.address, it.size, &value);
        xl::log("d3d12_xs trace values: gate of queue %p for %#llx >= %#llx opened after %.2f ms (value %#llx)%s",
                it.queue, it.address, it.data, (now - it.since) * 1000.0 / g_qpc_frequency, value,
                gate_open(it) ? "" : ": LATE, not satisfied");
    }
    const uint64_t gate_before = it.queue->gate->GetCompletedValue();
    const HRESULT gate_hr = it.queue->gate->Signal(it.gate_value);
    XS_PROBE(gate_before > it.gate_value ? "sync: gate CPU Signal BACKWARDS (a = queue, b = value | hr << 32)"
                                         : "sync: gate CPU Signal (a = queue, b = value | hr << 32)",
             it.queue, it.gate_value | ((uint64_t)(uint32_t)gate_hr << 32));
    title_done[title_done_count++] = it.queue;
    g_gates_closed--;
    it.kind = 0xFF;
}


// One round: everything that is due is done, in the order described at the top.
static void process() {
    Round r;
    auto completed = [&](host::ID3D12Fence* f) -> uint64_t { return r.completed(f); };
    // References to give back after the lock (a release may end an object, which may come back here).
    host::ID3D12Fence* host_done[256];
    IGraphicsUnknown* title_done[256];
    // Only the completion thread calls process(). Releasing a page may call the
    // graphics owner, so retire these holds after dropping g_item_lock.
    static uint32_t completed_pages[kItems * 2];
    size_t completed_page_count = 0;
    uint32_t host_done_count = 0, title_done_count = 0;
    AcquireSRWLockExclusive(&g_item_lock);
    // The time is read under the lock: an item pushed while this round waited for the lock has `since` after a
    // time read before it, and `now - since` wrapped around: such a gate was opened at once as "late" (seen in the
    // game: "not satisfied in 1844674407370 ms", three times in two minutes; the queue went on without the value).
    const uint64_t now = qpc();
    const uint32_t n = g_item_count;
    // Title fences first, then the progress fences: what is seen complete of the latter includes all the former imply.
    for (uint32_t i = 0; i < n; i++) {
        if ((g_items[i].kind == IT_MIRROR || g_items[i].kind == IT_EVENT) && g_items[i].when) {
            completed(g_items[i].when);
        }
    }
    // Writes.
    for (uint32_t i = 0; i < n; i++) {
        Item& it = g_items[i];
        if (it.kind == IT_MESH_POINT) {
            const uint64_t observed = completed(it.when);
            if (observed >= it.value) {
                xl::log("d3d12_xs DRED mesh %s %016llx groups %llu 1 1 recording %llu queue %u fence %llu observed %llu",
                        observed == UINT64_MAX ? "device removed" : "completed", it.address, it.mask, it.data,
                        it.producer_serial, it.value, observed);
                it.kind = 0xff;
            }
            continue;
        }
        if (it.kind > IT_SYSTEM_TIME || completed(it.when) < it.value) {
            continue;
        }
        uint64_t value = it.data;
        if (it.kind == IT_TIMESTAMP) {
            value = g_calibration_gpu + (uint64_t)((double)(now - g_calibration_cpu) * g_gpu_frequency / g_qpc_frequency);
        } else if (it.kind == IT_SYSTEM_TIME) {
            value = now;
        }
        if (!xl_mem_word_store(&it.word, reinterpret_cast<void*>(it.address), value)) ++sync_counters.faults;
        for (uint32_t page : it.word.page)
            if (page != ~0u) completed_pages[completed_page_count++] = page;
        if (trace_on(it.address)) {
            xl::log("d3d12_xs trace values: written %#llx = %#llx (%.2f ms after its submission)", it.address, value,
                    (now - it.since) * 1000.0 / g_qpc_frequency);
        }
        sync_counters.cpu_writes++;
        g_writes_pending.fetch_sub(1, std::memory_order_relaxed);
        it.kind = 0xFF;   // done
    }
    // Gates, in each queue's order: a gate opens only after the ones before it on its queue, and only when its
    // comparison holds (I1). Pass A: what is satisfied opens; the oldest closed gate of each queue becomes a node of
    // the wait-for graph (parked: its queue's progress reached the gate's reach, I4). Pass B, only when a node is
    // parked (or, in the legacy control, timed out): the stall clocks (I5) and, at a stall, the classification.
    GateNode* const nodes = g_nodes;
    const bool stopping = g_stop.load();
    uint32_t node_count = 0;
    bool any_parked = false, nodes_full = false;
    auto node_of = [&](const Queue* q) -> int {
        for (uint32_t b = 0; b < node_count; b++) {
            if (g_items[nodes[b].item].queue == q && !nodes[b].late) return (int)b;
        }
        return -1;
    };
    for (uint32_t i = 0; i < n; i++) {
        Item& it = g_items[i];
        if (it.kind != IT_GATE) {
            continue;
        }
        if (title_done_count >= 255 || nodes_full) {
            break;   // another round (process wakes itself; a closed gate is polled every millisecond)
        }
        const bool queue_blocked = node_of(it.queue) >= 0;
        const bool satisfied = !queue_blocked && gate_open(it);
        if (stopping && !satisfied) {
            // The device is released (sync_stop): nothing will run behind this gate. Retired without a signal, so that
            // the thread can end; no classification on a released device (audit S1).
            sync_counters.gates_abandoned++;
            title_done[title_done_count++] = it.queue;
            g_gates_closed--;
            it.kind = 0xFF;
            continue;
        }
        const bool parked = !queue_blocked && !satisfied && completed(it.queue->progress) >= it.reach;
        if (parked && g_gate_policy.legacy && !it.clock.parked_at) {
            sync_counters.gates_parked++;
            it.clock.parked_at = now ? now : 1;   // (step keeps no clock in the control: only the parked time)
        }
        sync_diag::Act act = sync_diag::Act::Hold;
        if (!(parked && !g_gate_policy.legacy)) {   // a parked gate's step needs its closure: pass B
            act = sync_diag::step(it.clock, queue_blocked, satisfied, parked, 0, now, it.since, g_gate_policy);
        }
        if (act == sync_diag::Act::Open) {
            gate_signal(it, now, title_done, title_done_count);
            continue;
        }
        if (queue_blocked) {
            continue;
        }
        if (node_count == GateNode::kMax) {
            nodes_full = true;   // (more than 32 queues with closed gates: the rest waits for a later round)
            break;
        }
        const bool late = act == sync_diag::Act::LateOpen;
        GateNode& nd = nodes[node_count++];
        nd.item = i;
        nd.parked = parked;
        nd.late = late;
        nd.scanned = nd.more = false;
        nd.prods = nd.same_address = nd.matching = 0;
        nd.serial = it.queue->serial;
        nd.g = it;   // (before a late open: the item is done after it)
        any_parked |= parked || late;
        if (late) {   // XL_GATE_LEGACY_OPEN=1 only: opened now, in its queue's order; said in pass B
            sync_counters.late_gates++;
            gate_signal(it, now, title_done, title_done_count);
        }
    }
    if (!any_parked) {
        g_history.reset();   // nothing parked: no clock runs, the fences' history starts again at the next park
    } else if (!g_fatal_why[0]) {   // (after an end was proven nothing more is classified, N4)
        gates_pass_b(nodes, node_count, n, now, r);
    }
    // Fences' memory and the events the title waits for.
    for (uint32_t i = 0; i < n && title_done_count < 255; i++) {
        Item& it = g_items[i];
        if ((it.kind != IT_MIRROR && it.kind != IT_EVENT) || completed(it.when) < it.value) {
            continue;
        }
        if (it.kind == IT_MIRROR) {
            if (it.fence->slot) {
                slot_raise(it.fence, completed(it.when));
            }
            sync_counters.mirrors++;
        } else if (it.close_event) {
            CloseHandle(it.event);   // the title's blocking wait gave up on it (sync_fence_event): nobody waits
        } else {
            // A title woken by the event reads the fence's memory next: it holds the value before the event is set
            // (a mirror item of the same signal may lie behind this item).
            if (it.fence->slot) {
                slot_raise(it.fence, completed(it.when));
            }
            SetEvent(it.event);
            sync_counters.events++;
            if (g_test_event_delay_ms) {
                Sleep(g_test_event_delay_ms);   // XL_TEST_EVENT_DELAY_MS (xstest --sync only): widens what follows
            }
        }
        title_done[title_done_count++] = it.fence;
        it.kind = 0xFF;
    }
    // Out with what is done; order kept.
    uint32_t kept = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (g_items[i].kind == 0xFF) {
            if (g_items[i].when) {
                if (host_done_count < 256) {
                    host_done[host_done_count++] = g_items[i].when;
                } else {
                    g_items[i].when->Release();   // host fences end nothing of ours
                }
            }
            sync_counters.items_alive--;
            continue;
        }
        if (kept != i) {
            g_items[kept] = g_items[i];
        }
        kept++;
    }
    // Items pushed while this round ran lie behind n: keep them too.
    for (uint32_t i = n; i < g_item_count; i++) {
        g_items[kept++] = g_items[i];
    }
    g_item_count = kept;
    ReleaseSRWLockExclusive(&g_item_lock);
    if (g_expiry_n || (g_fatal_why[0] && !g_fatal_said)) {
        gates_say();   // (before the references go: the producers' fences named there are still held; may end here)
    }
    for (size_t i = 0; i < completed_page_count; ++i) xl_mem_unhold(completed_pages[i]);
    if (title_done_count >= 255) {
        SetEvent(g_wake);   // more was due than one round gives back: another round
    }
    for (uint32_t i = 0; i < host_done_count; i++) {
        host_done[i]->Release();
    }
    for (uint32_t i = 0; i < title_done_count; i++) {
        title_done[i]->m_pFunction->Release(title_done[i]);
    }
}

static DWORD WINAPI completion_thread(void*) {
    for (;;) {
        // While a gate is closed, title memory has to be looked at: nothing tells us when the title's CPU writes it.
        WaitForSingleObject(g_wake, g_gates_closed.load() ? 1 : INFINITE);
        if (g_gates_closed.load()) {
            sync_counters.gate_polls++;
        }
        process();
        if (g_stop) {
            AcquireSRWLockShared(&g_item_lock);
            bool empty = g_item_count == 0;
            ReleaseSRWLockShared(&g_item_lock);
            if (empty) {
                return 0;
            }
        }
    }
}

void sync_stop() {
    retire_run(true);   // the device is released: the title has waited for its GPU work
    own_reclaim(true);
    point_releases_run(true);   // what passed its point goes; the rest is said and kept
    raw_window::poll(true);     // the directory's headers, slots and buffers the readers have passed
    timing_stop();
    if (!g_thread) {
        return;
    }
    g_stop = true;
    SetEvent(g_wake);
    if (WaitForSingleObject(g_thread, 2000) == WAIT_TIMEOUT) {
        xl::log("d3d12_xs: the completion thread still has %u items 2 s after the device was released", g_item_count);
        return;   // what it holds stays counted
    }
    CloseHandle(g_thread);
    g_thread = nullptr;
    AcquireSRWLockExclusive(&g_slot_lock);
    if (g_slot_memory && !sync_counters.fence_slots.load()) {
        VirtualFree(g_slot_memory, 0, MEM_RELEASE);
        counters.pool_bytes -= g_slot_committed;
        g_slot_memory = nullptr;
        g_slot_committed = 0;
        g_slot_next = g_slot_free_count = 0;
    }
    ReleaseSRWLockExclusive(&g_slot_lock);
}

// ---------------------------------------------------------------------------------------------------------------
// Fences
// ---------------------------------------------------------------------------------------------------------------
static void signalled_raise(Fence* fence, uint64_t value) {
    uint64_t have = fence->signalled.load(std::memory_order_relaxed);
    while (have < value && !fence->signalled.compare_exchange_weak(have, value)) {
    }
}

static Item mirror_item(Fence* fence, uint64_t value) {
    Item it{};
    it.kind = IT_MIRROR;
    it.when = fence->h;
    it.value = value;
    it.fence = fence;
    fence->m_pFunction->AddRef(fence);
    return it;
}

void sync_after_signal(Fence* fence, uint64_t value) {
    signalled_raise(fence, value);
    if (fence->slot) {
        item_push(mirror_item(fence, value));
    }
}

uint64_t sync_fence_address(Fence* fence) {
    if (fence->slot) {
        return (uint64_t)(uintptr_t)fence->slot;
    }
    AcquireSRWLockExclusive(&g_slot_lock);
    if (!fence->slot) {
        if (!g_slot_memory) {
            g_slot_memory = (uint8_t*)VirtualAlloc(nullptr, (size_t)kSlots * 8, MEM_RESERVE, PAGE_READWRITE);
        }
        uint32_t index = g_slot_free_count ? g_slot_free[--g_slot_free_count] : g_slot_next < kSlots ? g_slot_next++ : kSlots;
        if (g_slot_memory && index < kSlots) {
            uint32_t end = (index + 1) * 8;
            while (g_slot_committed < end) {
                VirtualAlloc(g_slot_memory + g_slot_committed, 65536, MEM_COMMIT, PAGE_READWRITE);
                g_slot_committed += 65536;
                counters.pool_bytes += 65536;
            }
            volatile uint64_t* slot = (volatile uint64_t*)(g_slot_memory + (size_t)index * 8);
            *slot = fence->h->GetCompletedValue();
            g_slot_owner[index] = fence;
            fence->slot = slot;
            sync_counters.fence_slots++;
        }
    }
    ReleaseSRWLockExclusive(&g_slot_lock);
    if (!fence->slot) {
        xl::log("d3d12_xs: no memory for a fence's value (%u fences have one)", (unsigned)sync_counters.fence_slots.load());
        return 0;
    }
    // Signals already on their way reach the slot too.
    uint64_t signalled = fence->signalled.load();
    if (signalled > *fence->slot) {
        item_push(mirror_item(fence, signalled));
    }
    static std::atomic<long> said;
    if (said.fetch_add(1) < 4) {
        xl::log("d3d12_xs: fence %p: its value is at %p (now %llu); signals are mirrored there when the host completes "
                "them",
                fence, fence->slot, *fence->slot);
    }
    return (uint64_t)(uintptr_t)fence->slot;
}

void sync_fence_destroy(Fence* fence) {
    if (!fence->slot) {
        return;
    }
    AcquireSRWLockExclusive(&g_slot_lock);
    uint32_t index = (uint32_t)(((uint8_t*)fence->slot - g_slot_memory) / 8);
    g_slot_owner[index] = nullptr;
    g_slot_free[g_slot_free_count++] = index;
    fence->slot = nullptr;
    sync_counters.fence_slots--;
    ReleaseSRWLockExclusive(&g_slot_lock);
}

uint64_t sync_fence_completed(Fence* fence) {
    return fence->slot ? *fence->slot : fence->h->GetCompletedValue();
}

HRESULT sync_fence_signal(Fence* fence, uint64_t value) {
    const uint64_t fence_before = fence->h->GetCompletedValue();
    HRESULT hr = fence->h->Signal(value);
    XS_PROBE(fence_before > value ? "sync: title fence CPU Signal BACKWARDS (a = fence, b = value | hr << 32)"
                                  : "sync: title fence CPU Signal (a = fence, b = value | hr << 32)",
             fence, value | ((uint64_t)(uint32_t)hr << 32));
    signalled_raise(fence, value);
    if (fence->slot && SUCCEEDED(hr)) {
        slot_raise(fence, value);
    }
    return hr;
}

// The title's SetEventOnCompletion. Through the completion thread only when a title woken by the event could otherwise
// miss writes of ours (values its lists wrote, done at completion, or the fence's own memory): when write items are
// still pending, or the signal of `value` has not been submitted yet (writes may come before it). Otherwise the host's
// own event, with no thread wake in between.
HRESULT sync_fence_event(Fence* fence, uint64_t value, HANDLE event) {
    const bool direct = !fence->slot && (!g_writes_seen.load(std::memory_order_relaxed) ||
                                         (g_writes_pending.load(std::memory_order_acquire) == 0 &&
                                          fence->signalled.load(std::memory_order_acquire) >= value));
    if (direct && event) {
        submit_counters.event_direct.fetch_add(1, std::memory_order_relaxed);
        return fence->h->SetEventOnCompletion(value, event);   // nothing to be ordered behind: the host's own
    }
    if (direct) {   // a null event: block until the value is reached (bounded, see below)
        submit_counters.event_direct.fetch_add(1, std::memory_order_relaxed);
        if (!g_thread) {
            thread_start();   // reads the bounds
        }
        if (!cpu_wait_fence(fence->h, value, title_wait_ms(), W_TITLE_EVENT)) {
            submit_counters.title_waits_failed.fetch_add(1, std::memory_order_relaxed);
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);   // not S_OK: the value was not reached
        }
        return S_OK;
    }
    submit_counters.event_routed.fetch_add(1, std::memory_order_relaxed);
    HANDLE own = event ? nullptr : CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Item it{};
    it.kind = IT_EVENT;
    it.when = fence->h;
    it.value = value;
    it.fence = fence;
    it.event = event ? event : own;
    fence->m_pFunction->AddRef(fence);
    item_push(it);
    if (own) {   // a null event means: wait here until the value is reached (bounded: 10 s, then said)
        const uint64_t from = qpc();
        DWORD r = WAIT_TIMEOUT;
        const DWORD bound = title_wait_ms();
        for (DWORD waited = 0; waited < bound && r == WAIT_TIMEOUT; waited += 2000) {
            r = WaitForSingleObject(own, bound - waited < 2000 ? bound - waited : 2000);
            host_device_check("a title's wait on a fence");
        }
        submit_counters.cpu_waits[W_TITLE_EVENT].fetch_add(1, std::memory_order_relaxed);
        submit_counters.cpu_wait_ticks[W_TITLE_EVENT].fetch_add(qpc() - from, std::memory_order_relaxed);
        if (r != WAIT_OBJECT_0) {
            // The item may still be due later: under the items' lock it either is still there (then the completion
            // thread closes the event when it comes) or it has fired (then the value came after all).
            bool fired = true;
            AcquireSRWLockExclusive(&g_item_lock);
            for (uint32_t i = 0; i < g_item_count; i++) {
                if (g_items[i].kind == IT_EVENT && g_items[i].event == own) {
                    g_items[i].close_event = true;
                    fired = false;
                    break;
                }
            }
            ReleaseSRWLockExclusive(&g_item_lock);
            if (!fired) {
                submit_counters.title_waits_failed.fetch_add(1, std::memory_order_relaxed);
                static std::atomic<long> said;
                if (said.fetch_add(1) < 8) {
                    xl::log("d3d12_xs: the title waited %lu ms for fence %p to reach %llu (it is at %llu, highest signal "
                            "%llu): the wait fails",
                            bound, fence, value, fence->h->GetCompletedValue(), fence->signalled.load());
                }
                return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            }
        }
        CloseHandle(own);
    }
    return S_OK;
}

// ---------------------------------------------------------------------------------------------------------------
// Queues
// ---------------------------------------------------------------------------------------------------------------
void sync_queue_start(Queue* queue) {
    InitializeSRWLock(&queue->submit_lock);
    queue->executes_since_point.store(0);
    g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&queue->progress);
    g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence), (void**)&queue->gate);
    // The raw-window directory's readers on this queue (xs.h Queue::raw_fence, xs_raw_window.cpp). Without it the first
    // raw batch would crash in raw_window's Points::add (audit N7): a failure here is named, like a lost device.
    if (const HRESULT hr = g_host.device->CreateFence(0, host::D3D12_FENCE_FLAG_NONE, __uuidof(host::ID3D12Fence),
                                                      (void**)&queue->raw_fence);
        FAILED(hr) || !queue->raw_fence)
        host_device_lost("creating a queue's raw directory reader fence", FAILED(hr) ? hr : E_FAIL);
    InitializeSRWLock(&queue->wait_lock);
    if (!g_gpu_frequency) {
        // The clock the title's timestamps are given in: the host's, calibrated once against the CPU's counter.
        uint64_t frequency = 0, gpu = 0, cpu = 0;
        if (SUCCEEDED(queue->h->GetTimestampFrequency(&frequency)) &&
            SUCCEEDED(queue->h->GetClockCalibration(&gpu, &cpu))) {
            g_calibration_gpu = gpu;
            g_calibration_cpu = cpu;
            g_gpu_frequency = frequency;
        }
    }
}

void sync_queue_stop(Queue* queue) {
    ei_queue_forget(queue);   // (eitaint R1b: the queue's residual taints)
    if (queue->progress) {
        queue->progress->Release();
    }
    if (queue->gate) {
        queue->gate->Release();
    }
    if (queue->raw_fence) {
        queue->raw_fence->Release();   // (the directory's readers hold references of their own)
    }
    for (Queue::HostWait& w : queue->waits) {   // the noted host Waits' fences (host_wait_note)
        if (w.fence) {
            w.fence->Release();
            w.fence = nullptr;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Lists: recording
// ---------------------------------------------------------------------------------------------------------------
static SyncOp* op_new(List* l) {
    SyncChunk* c = l->sync_last;
    if (c && c->count == 31 && c->next) {
        c = l->sync_last = c->next;   // (never: chunks after the first are given back at reset)
    }
    if (!c || c->count == 31) {
        SyncChunk* fresh = pool_new<SyncChunk>();
        if (!fresh) {
            return nullptr;
        }
        fresh->next = nullptr;
        if (c) {
            c->next = fresh;
        } else {
            l->sync_first = fresh;
        }
        l->sync_last = c = fresh;
    }
    return &c->ops[c->count++];
}

// The list keeps its first chunk for the next recording (a list that writes values every frame takes no pool lock per
// frame); the rest goes back to the pool. `all`: the list goes away, the first chunk too.
static void sync_list_release(List* l, bool all) {
    for (SyncChunk* c = l->sync_first; c;) {
        SyncChunk* next = c->next;
        for (uint32_t i = 0; i < c->count; i++) {
            if (c->ops[i].fence) {
                c->ops[i].fence->m_pFunction->Release(c->ops[i].fence);
            }
        }
        if (c != l->sync_first || all) {
            pool_delete(c);
        }
        c = next;
    }
    if (all || !l->sync_first) {
        l->sync_first = l->sync_last = nullptr;
    } else {
        l->sync_first->count = 0;
        l->sync_first->next = nullptr;
        l->sync_last = l->sync_first;
    }
    l->sync_writes = l->sync_waits = 0;
}
void sync_list_reset(List* l) { sync_list_release(l, false); }
void sync_list_forget(List* l) { sync_list_release(l, true); }

// XL_D3D_TRACE_VALUES=<lo>-<hi>[:<n>] (hex addresses): the first n (default 4000) events of memory values in [lo, hi):
// each recorded write and wait (list, where in the list, the title's code that called), each submission of a list that
// has one (queue, the list's place in the batch, its values in order), gates opened (in time or late) and writes done.
// Development switch: what owes a value a queue waits for.
static uint64_t g_trace_lo, g_trace_hi;
static std::atomic<long> g_trace_left;
static uintptr_t g_title_base;
static bool trace_init() {
    wchar_t value[80];
    if (GetEnvironmentVariableW(L"XL_D3D_TRACE_VALUES", value, 80)) {
        wchar_t* end = nullptr;
        g_trace_lo = _wcstoui64(value, &end, 16);
        g_trace_hi = end && *end == L'-' ? _wcstoui64(end + 1, &end, 16) : g_trace_lo + 8;
        g_trace_left = end && *end == L':' ? _wtoi(end + 1) : 4000;
        g_title_base = (uintptr_t)GetModuleHandleW(nullptr);
        xl::log("d3d12_xs: XL_D3D_TRACE_VALUES: memory values in [%#llx, %#llx), %ld lines", g_trace_lo, g_trace_hi,
                g_trace_left.load());
    }
    return true;
}
static bool trace_in(uint64_t address);
static bool trace_on(uint64_t address) { return trace_in(address) && g_trace_left.fetch_sub(1) > 0; }
static bool trace_in(uint64_t address) {
    static const bool init = trace_init();
    (void)init;
    return address >= g_trace_lo && address < g_trace_hi && g_trace_left.load(std::memory_order_relaxed) > 0;
}
static uint64_t title_offset(void* from) { return (uint64_t)((uintptr_t)from - g_title_base); }
static const char* op_name(uint8_t kind) {
    static const char* names[] = {"W32", "W64", "TS", "SYSTS", "FENCE", "WAITF", "WAIT"};
    return kind < 7 ? names[kind] : "?";
}

static bool in_order();
static bool split_on();
static void record_write(List* l, uint64_t address, uint64_t value, uint8_t kind, void* from = nullptr) {
    SyncOp* op = op_new(l);
    if (!op) {
        return;
    }
    *op = {};
    op->kind = kind;
    op->work = l->host_work;
    op->seg = (l->cut ? l->cut->n : 0) + (l->cut_pending ? 1 : 0);
    op->address = address;
    op->value = value;
    if (l->host_work > l->seg_work) {
        l->seg_wrote = true;   // a write after work of this part: a later wait of the list cuts it there (record_wait)
    }
    if (trace_on(address)) {
        xl::log("d3d12_xs trace values: list %p thread %lu records %s %#llx = %#llx after work %u (draws %u dispatches %u "
                "copies %u clears %u barriers %u; values before %u) from title+%#llx",
                l, GetCurrentThreadId(), op_name(kind), address, value, l->host_work, l->calls.draws, l->calls.dispatches,
                l->calls.copies, l->calls.clears, l->calls.barriers, l->sync_writes + l->sync_waits, title_offset(from));
    }
    if (kind == OP_WRITE64) {
        if (Fence* fence = fence_at(address)) {
            op->kind = OP_FENCE_SIGNAL;
            op->fence = fence;
            fence->m_pFunction->AddRef(fence);
            sync_counters.fence_writes++;
        }
    }
    l->sync_writes++;
    g_writes_seen.store(true, std::memory_order_relaxed);
    if (op->kind == OP_TIMESTAMP || op->kind == OP_SYSTEM_TIME) {
        sync_counters.timestamps++;
    } else {
        sync_counters.writes++;
    }
}

static void record_wait(List* l, uint64_t address, uint8_t func, uint64_t reference, uint64_t mask, uint8_t size,
                        void* from = nullptr) {
    sync_counters.waits++;
    if (trace_on(address)) {
        xl::log("d3d12_xs trace values: list %p thread %lu records WAIT%u %#llx func %u ref %#llx after work %u (draws %u "
                "dispatches %u copies %u clears %u barriers %u; values before %u) from title+%#llx",
                l, GetCurrentThreadId(), size * 8, address, func, reference, l->host_work, l->calls.draws,
                l->calls.dispatches, l->calls.copies, l->calls.clears, l->calls.barriers, l->sync_writes + l->sync_waits,
                title_offset(from));
    }
    const ListCalls& c = l->calls;
    const bool after_work = c.draws || c.dispatches || c.copies || c.clears || c.standin_draws || c.barriers ||
                            l->sync_writes;
    if (after_work) {
        // A wait for a value this list itself writes before it: the console GPU drains its pipeline there. The host
        // runs a list in order; nothing to wait for.
        for (SyncChunk* ch = l->sync_first; ch; ch = ch->next) {
            for (uint32_t i = 0; i < ch->count; i++) {
                const SyncOp& w = ch->ops[i];
                if ((w.kind == OP_WRITE32 || w.kind == OP_WRITE64 || w.kind == OP_FENCE_SIGNAL) && w.address == address &&
                    compare(func, w.value & mask, reference)) {
                    sync_counters.waits_dropped++;
                    return;
                }
            }
        }
    }
    // A write after work of the current part, then this wait: the console writes before it waits, so the list is cut
    // here (xs_cut.cpp) and this wait goes before the second host list, after the first one and its writes. The cut
    // itself is made at the next host work (list_cut_now): with none after the wait it stays the list's tail wait.
    // Barriers recorded before the wait go out into the first part now.
    if (!l->cut_pending && l->seg_wrote && split_on() && in_order()) {
        list_flush_barriers(l);
        l->cut_pending = true;
    }
    if (after_work && !l->cut_pending) {
        sync_counters.waits_hoisted++;
        static std::atomic<long> said;
        if (said.fetch_add(1) < 4) {
            xl::log("d3d12_xs: Wait%uBitValueX(%#llx %s %#llx) after work in the same list: waited for before the list (after it when no work follows)",
                    size * 8, address, func == 7 ? ">=" : "compared with", reference);
        }
    }
    SyncOp* op = op_new(l);
    if (!op) {
        return;
    }
    *op = {};
    op->work = l->host_work;
    op->seg = (l->cut ? l->cut->n : 0) + (l->cut_pending ? 1 : 0);
    op->func = func;
    op->size = size;
    op->address = address;
    op->value = reference;
    op->mask = mask;
    Fence* fence = size == 8 ? fence_at(address) : nullptr;
    if (fence) {
        op->kind = OP_WAIT_FENCE;
        op->fence = fence;
        fence->m_pFunction->AddRef(fence);
    } else {
        op->kind = OP_WAIT_MEMORY;
    }
    l->sync_waits++;
}

// A pending cut not made (no work after the wait, or refused): the ops recorded since the wait go back to the current
// part; its waits are then waits after work done before the list or after it, as without cuts. They are counted in
// `waits_hoisted` as record_wait counts every wait recorded after work when no cut is pending: that counter is "waits
// recorded after work of their list", tail waits included (those are done AFTER the list and counted again in
// `waits_after_list` at submission), not only waits moved before the list.
void list_cut_settle(List* l) {
    const uint8_t cur = l->cut ? l->cut->n : 0;
    for (SyncChunk* ch = l->sync_first; ch; ch = ch->next) {
        for (uint32_t i = 0; i < ch->count; i++) {
            SyncOp& op = ch->ops[i];
            if (op.seg == cur + 1) {
                op.seg = cur;
                if (op.kind >= OP_WAIT_FENCE) {
                    sync_counters.waits_hoisted++;
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Lists: submission
// ---------------------------------------------------------------------------------------------------------------
static uint64_t queue_signal(Queue* q);
static void apply_wait(Queue* q, const SyncOp& op) {
    if (op.kind == OP_WAIT_FENCE &&
        (op.func == D3D12_COMPARISON_FUNC_GREATER_EQUAL || op.func == D3D12_COMPARISON_FUNC_GREATER)) {
        const HRESULT wait_hr = q->h->Wait(op.fence->h, op.func == D3D12_COMPARISON_FUNC_GREATER ? op.value + 1 : op.value);
        host_wait_note(q, HW_FENCE, op.fence->h, op.func == D3D12_COMPARISON_FUNC_GREATER ? op.value + 1 : op.value);
        XS_PROBE("sync: list's fence Wait on its queue (a = queue, b = value | hr << 32)", q, op.value | ((uint64_t)(uint32_t)wait_hr << 32));
        sync_counters.waits_on_fences++;
        submit_counters.gpu_waits_fence.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Item it{};
    it.kind = IT_GATE;
    it.address = op.address;
    it.size = op.size;
    it.func = op.func;
    it.data = op.value;
    it.mask = op.mask;
    if (gate_open(it)) {
        sync_counters.gates_open_at_submit++;
        return;
    }
    sync_counters.gates++;
    it.queue = q;
    // I4: one signal of the queue's fence immediately before the gate's Wait (submit_lock held: no other value of the
    // fence lies between). Its completion says the GPU stands at the gate: everything before it is done, every host
    // Wait before it passed. Only then does the gate get a stall clock (process). Was: no such point; the timeout ran
    // from the submission (review of 5430621, points 1 and 2: the last value issued is necessary, not sufficient).
    it.reach = queue_signal(q);
    it.gate_value = ++q->gate_value;
    q->m_pFunction->AddRef(q);
    const HRESULT gate_hr = q->h->Wait(q->gate, it.gate_value);
    host_wait_note(q, HW_GATE, q->gate, it.gate_value);
    XS_PROBE("sync: gate Wait on its queue (a = queue, b = gate value | hr << 32)", q, it.gate_value | ((uint64_t)(uint32_t)gate_hr << 32));
    submit_counters.gpu_waits_gate.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<long> said;
    if (said.fetch_add(1) < 8) {
        uint64_t value = 0;
        memory_read(it.address, it.size, &value);
        xl::log("d3d12_xs: queue %p waits for the %u-bit value at %#llx (now %#llx) to be %s %#llx: a gate the "
                "completion thread opens",
                q, it.size * 8, it.address, value, it.func == 7 ? ">=" : "compared with", it.data);
    }
    item_push(it);
}

// The queue's one fence: the next value, signalled after everything given to the host queue so far (submit_lock held).
static uint64_t queue_signal(Queue* q) {
    const uint64_t value = ++q->progress_value;
    q->h->Signal(q->progress, value);
    return value;
}

// Waits and writes in the order the list has them (2026-11-30, branch gates). The host cannot wait inside a list, so a
// list's waits are waited for before it; its writes used to be done after it, ALL of them. A write that comes before a
// wait in the same list was then done after that wait, which deadlocks two queues that hand work to each other: the game
// (after the legal screens, every frame) records on a compute queue
//     Wait(fe00 >= n); Write(fe08 = n); Wait(fef8 >= n); Write(ff00 = n)        (no host work in between)
// while its direct queue has Wait(fe08 >= n) in list 18 of a batch and Write(fef8 = n) in list 25. On the console the
// compute queue writes fe08 before it waits for fef8; here it waited for fef8 first, the direct queue waited for fe08,
// and both waited until the gates' timeout (500 ms, two or three times a frame: 816 late gates in a 4-minute run).
// Now a list with a wait that is not yet satisfied is taken in order: a write recorded before any host work of the list
// ("work 0": bottom of pipe of everything before the list) and before a later wait is done before that wait (one
// signal of the queue's fence after what was given to the host so far, the write when the fence is there), then the
// wait. Writes after host work stay after the list. XL_SYNC_IN_ORDER=0 restores the old order (the test's negative
// control).
// A write after host work and before a later wait of the same list (the game's compute queues in every frame of play,
// 2026-12-03: Wait(fe00)@0 [1 dispatch] Write(fe08)@1 Wait(fef8)@1 [8 dispatches] Write(ff00)@9, while the direct queue
// waits for fe08 before it writes fef8: both stood until the gates' timeout in 45 % of the frames) cuts the host list
// there while it is recorded (record_wait -> list_cut, xs_cut.cpp): each part goes to the host on its own, its writes
// after it, the next part's waits before that (submit_part). XL_SYNC_SPLIT=0: no cuts, the write is done at the list's
// end as before (counted as writes_need_split, said; the control of xstest --sync case handoff_mid). A cut that is
// refused (xs_cut.cpp says why) leaves that list in the old order too.
static bool in_order() {
    static const bool on = [] {
        wchar_t value[8];
        return !(GetEnvironmentVariableW(L"XL_SYNC_IN_ORDER", value, 8) && value[0] == L'0');
    }();
    return on;
}
// XL_SYNC_SPLIT (read in xs_cut.cpp, g_cut_split): 0 = no cuts, the old order (the control of handoff_mid).
static bool split_on() { return g_cut_split; }
static bool op_writes(uint8_t kind) { return kind <= OP_SYSTEM_TIME || kind == OP_FENCE_SIGNAL; }

// A part of a title list: the ops and commands of one of its host lists. A list cut at a wait (xs_cut.cpp: a write
// after work, then a wait) has one part per host list, given to the host queue one after the other with the writes of
// each after it and the waits of the next before that; a list that was not cut is one part, as before. An op's `seg`
// says which part it belongs to; its `work` counts the list's host work from the list's start, so "at the start of the
// part" is work == part_work0.
struct Part {
    List* l;
    uint32_t seg;
};
static inline uint32_t parts_of(const List* l) { return l->cut ? l->cut->n + 1u : 1u; }
static inline host::ID3D12GraphicsCommandList7* part_host(const Part& p) {
    return p.l->cut && p.l->cut->n ? p.l->cut->hosts[p.seg] : p.l->h;
}
static inline uint32_t part_work0(const Part& p) { return p.seg ? p.l->cut->work[p.seg - 1] : 0; }
static inline uint32_t part_end(const Part& p) {
    return p.l->cut && p.seg < p.l->cut->n ? p.l->cut->work[p.seg] : p.l->host_work;
}
static inline bool part_last(const Part& p) { return !p.l->cut || p.seg == p.l->cut->n; }

// One past the position (counted over the part's ops, from 1) of the part's last wait; 0: none. Writes before it at
// the part's start are done early.
static uint32_t last_wait_end(const Part& p) {
    uint32_t index = 0, end = 0;
    for (const SyncChunk* c = p.l->sync_first; c; c = c->next) {
        for (uint32_t k = 0; k < c->count; k++) {
            if (c->ops[k].seg != p.seg) continue;
            index++;
            if (c->ops[k].kind >= OP_WAIT_FENCE) {
                end = index;
            }
        }
    }
    return end;
}
static bool done_early(const SyncOp& op, uint32_t index, uint32_t early_end, uint32_t work0) {
    return index < early_end && op.work == work0 && op_writes(op.kind);
}

// One write of a list: a fence's signal goes to the host queue now (in its order there); a value in memory becomes an
// item the completion thread writes when the queue's fence reaches `value`.
static void push_write(Queue* q, const SyncOp& op, uint64_t value) {
    if (op.kind == OP_FENCE_SIGNAL) {
        const HRESULT signal_hr = q->h->Signal(op.fence->h, op.value);
        XS_PROBE("sync: list's fence Signal on its queue (a = fence, b = value | hr << 32)", op.fence, op.value | ((uint64_t)(uint32_t)signal_hr << 32));
        counters.signals++;
        sync_after_signal(op.fence, op.value);
        return;
    }
    Item it{};
    it.kind = op.kind == OP_WRITE32 ? IT_WRITE32 : op.kind == OP_WRITE64 ? IT_WRITE64
              : op.kind == OP_TIMESTAMP ? IT_TIMESTAMP : IT_SYSTEM_TIME;
    it.when = q->progress;
    it.producer_serial = q->serial;
    it.value = value;
    it.address = op.address;
    it.data = op.value;
    xl_mem_word_begin(reinterpret_cast<void*>(it.address), it.kind == IT_WRITE32 ? 4 : 8, &it.word);
    item_push(it, false);
}

// After parts that write: one host signal of the queue's fence, the items for its values, and ONE wake registered for
// all of them (was: one SetEventOnCompletion per item). `split`: parts[0] was taken in order (apply_in_order) and its
// writes done early are not done again.
static void apply_writes(Queue* q, const Part* parts, UINT count, bool split = false) {
    const uint32_t early_end = split && count ? last_wait_end(parts[0]) : 0;
    const uint32_t work0 = count ? part_work0(parts[0]) : 0;
    bool writes = false;
    for (UINT i = 0; i < count && !writes; i++) {
        uint32_t index = 0;
        for (SyncChunk* c = parts[i].l->sync_first; c && !writes; c = c->next) {
            for (uint32_t k = 0; k < c->count; k++) {
                if (c->ops[k].seg != parts[i].seg) continue;
                index++;
                writes |= c->ops[k].kind <= OP_SYSTEM_TIME && !(i == 0 && done_early(c->ops[k], index, early_end, work0));
            }
        }
    }
    uint64_t value = 0;
    if (writes) {
        value = queue_signal(q);
        sync_counters.completions++;
    }
    for (UINT i = 0; i < count; i++) {
        uint32_t index = 0;
        for (SyncChunk* c = parts[i].l->sync_first; c; c = c->next) {
            for (uint32_t k = 0; k < c->count; k++) {
                const SyncOp& op = c->ops[k];
                if (op.seg != parts[i].seg) continue;
                index++;
                if (op_writes(op.kind) && !(i == 0 && done_early(op, index, early_end, work0))) {
                    push_write(q, op, value);
                }
            }
        }
    }
    if (writes) {
        q->progress->SetEventOnCompletion(value, g_wake);
    }
}

// The part's waits, before it, in its order, with the writes it records before each of them at its start done first:
// after what this queue was given so far (one signal of its fence per run of such writes) and after the waits before
// them.
static void apply_in_order(Queue* q, const Part& p) {
    const uint32_t early_end = in_order() ? last_wait_end(p) : 0;
    const uint32_t work0 = part_work0(p);
    const SyncOp* pending[32];
    uint32_t pending_n = 0, index = 0;
    bool wrote_after_work = false;
    auto flush = [&] {
        if (!pending_n) {
            return;
        }
        bool items = false;
        for (uint32_t i = 0; i < pending_n; i++) {
            items |= pending[i]->kind != OP_FENCE_SIGNAL;
        }
        const uint64_t value = items ? queue_signal(q) : 0;
        if (items) {
            sync_counters.completions++;
        }
        for (uint32_t i = 0; i < pending_n; i++) {
            push_write(q, *pending[i], value);
        }
        if (items) {
            q->progress->SetEventOnCompletion(value, g_wake);
        }
        sync_counters.writes_early += pending_n;
        pending_n = 0;
    };
    for (SyncChunk* c = p.l->sync_first; c; c = c->next) {
        for (uint32_t k = 0; k < c->count; k++) {
            const SyncOp& op = c->ops[k];
            if (op.seg != p.seg) continue;
            index++;
            if (op.kind >= OP_WAIT_FENCE) {
                if (wrote_after_work) {
                    sync_counters.writes_need_split++;
                    static std::atomic<long> said;
                    if (said.fetch_add(1) < 4) {
                        // The whole list as the title recorded it: each op with the host work before it (README "The
                        // device removal while the world loads").
                        char ops[700];
                        int at = 0;
                        for (const SyncChunk* d = p.l->sync_first; d && at < 640; d = d->next) {
                            for (uint32_t j = 0; j < d->count && at < 640; j++) {
                                const SyncOp& o = d->ops[j];
                                at += sprintf_s(ops + at, sizeof ops - at, " %s(%#llx%s%#llx)@%u", op_name(o.kind),
                                                o.address, o.kind >= OP_WAIT_FENCE ? ">=" : "=", o.value, o.work);
                            }
                        }
                        xl::log("TODO d3d12_xs: a list writes a value after host work and then waits for %#llx: the write "
                                "is done at the list's end (not cut there: XL_SYNC_SPLIT=0 or the cut was refused, see "
                                "\"is NOT cut\"); queue %p (type %d), list %p, host work %u, ops:%s",
                                op.address, q, (int)q->desc.Type, p.l, p.l->host_work, ops);
                    }
                    wrote_after_work = false;
                }
                flush();
                apply_wait(q, op);
            } else if (done_early(op, index, early_end, work0)) {
                if (pending_n == 32) {
                    flush();
                }
                pending[pending_n++] = &op;
            } else if (op_writes(op.kind) && op.work != work0 && index < early_end) {
                wrote_after_work = true;
            }
        }
    }
    flush();   // (empty: every early write lies before the last wait)
}

// Waits after the last host work of their list (the game's compute queue as the world loads:
//     Wait(fe00 >= n)@0  [7 dispatches]  Write(fe08 = n)@7  Wait(fef8 >= n)@7  Write(ff00 = n)@7
// while its direct queue waits for fe08 and later writes fef8). Such a wait orders nothing of its own list on the
// console, only what follows the list; placed before the list (the general rule above) it held back the list's work
// and the write of fe08 behind fef8, the direct queue waited for fe08: both queues stood until the gates' timeout, at
// every frame of the world loading, and the device was lost within seconds (README "The device removal while the
// world loads"). Now such a list goes in three steps, all in its order: the waits recorded before its last work (and
// the writes at work 0 before them) before it; the list; then its remaining ops in order after it: writes (one signal
// of the queue's fence after the list, the CPU writes when it is reached), each tail wait, the writes after it. No cut
// of the host list is needed. Cost: one more fence signal per such list. XL_SYNC_TAIL=0: the old placement (control).
// The same per part of a cut list (its "list" is the part's host list, its work counted from the part's start).
static bool tail_waits() {
    static const bool on = [] {
        wchar_t value[8];
        return !(GetEnvironmentVariableW(L"XL_SYNC_TAIL", value, 8) && value[0] == L'0');
    }();
    return on;
}
static bool has_tail_wait(const Part& p) {
    const uint32_t end = part_end(p);
    if (end == part_work0(p) || !tail_waits() || !in_order()) {
        return false;
    }
    for (const SyncChunk* c = p.l->sync_first; c; c = c->next) {
        for (uint32_t k = 0; k < c->count; k++) {
            if (c->ops[k].seg == p.seg && c->ops[k].kind >= OP_WAIT_FENCE && c->ops[k].work == end) {
                return true;
            }
        }
    }
    return false;
}
static void execute_host(Queue* q, const Part* parts, UINT count, bool locked = true);
static void apply_around(Queue* q, const Part& p) {
    const uint32_t end = part_end(p), work0 = part_work0(p);
    // Before the part: its head (ops before its last work), in order: early writes (at its start, before a head wait)
    // are done before that wait; head waits.
    uint32_t head_end = 0, index = 0;   // one past the last head wait
    for (const SyncChunk* c = p.l->sync_first; c; c = c->next) {
        for (uint32_t k = 0; k < c->count; k++) {
            if (c->ops[k].seg != p.seg) continue;
            index++;
            if (c->ops[k].kind >= OP_WAIT_FENCE && c->ops[k].work < end) {
                head_end = index;
            }
        }
    }
    const SyncOp* pending[32];
    uint32_t pending_n = 0;
    auto flush = [&] {
        if (!pending_n) {
            return;
        }
        bool items = false;
        for (uint32_t i = 0; i < pending_n; i++) {
            items |= pending[i]->kind != OP_FENCE_SIGNAL;
        }
        const uint64_t value = items ? queue_signal(q) : 0;
        if (items) {
            sync_counters.completions++;
        }
        for (uint32_t i = 0; i < pending_n; i++) {
            push_write(q, *pending[i], value);
        }
        if (items) {
            q->progress->SetEventOnCompletion(value, g_wake);
        }
        pending_n = 0;
    };
    index = 0;
    bool wrote_after_work = false;
    for (const SyncChunk* c = p.l->sync_first; c && index < head_end; c = c->next) {
        for (uint32_t k = 0; k < c->count && index < head_end; k++) {
            const SyncOp& op = c->ops[k];
            if (op.seg != p.seg) continue;
            index++;
            if (op.kind >= OP_WAIT_FENCE) {
                if (wrote_after_work) {
                    sync_counters.writes_need_split++;   // a write after work before a HEAD wait: still needs a cut
                    wrote_after_work = false;
                }
                flush();
                apply_wait(q, op);
            } else if (op_writes(op.kind) && op.work == work0) {
                if (pending_n == 32) {
                    flush();
                }
                pending[pending_n++] = &op;
                sync_counters.writes_early++;
            } else if (op_writes(op.kind)) {
                wrote_after_work = true;
            }
        }
    }
    flush();
    // The part.
    execute_host(q, &p, 1);
    // After it, in order: every op not done above.
    index = 0;
    for (const SyncChunk* c = p.l->sync_first; c; c = c->next) {
        for (uint32_t k = 0; k < c->count; k++) {
            const SyncOp& op = c->ops[k];
            if (op.seg != p.seg) continue;
            index++;
            const bool done_before =
                index <= head_end && (op.kind >= OP_WAIT_FENCE || (op_writes(op.kind) && op.work == work0));
            if (done_before) {
                continue;
            }
            if (op.kind >= OP_WAIT_FENCE) {
                flush();
                apply_wait(q, op);
                sync_counters.waits_after_list++;
            } else if (op_writes(op.kind)) {
                if (pending_n == 32) {
                    flush();
                }
                pending[pending_n++] = &op;
            }
        }
    }
    flush();
}

// A list whose host list is not given: closed with nothing for the host's GPU (host_empty), or this execution's GPU
// work left out at submission (gpu_left_out, xs_queue.cpp execute). Its recorded values are applied all the same.
static inline bool no_host_list(const List* l) { return l->host_empty || l->gpu_left_out; }
// The host call, in pieces of 64 lists (the title's ExecuteCommandLists2X batch is one host call unless it is larger).
// What belongs to a title list as a whole is done once: DRED and the timing replay at its first part, the bind ring's
// and the timing's fence after its last part (a ring copy must outlive every part that reads it).
// `locked`: the caller holds q->submit_lock. Not held in the common case (a batch without recorded values, sync_execute):
// then the one value of the queue's fence taken here (the bind ring's and the timing's point) is taken AND signalled
// under the lock, as every other value of that fence is. Before (audit 2026-12-04), that pair ran without the lock:
// `++q->progress_value` raced the increments of queues_point / queues_drain / frame points on other threads (a plain
// uint64_t: lost updates), and two threads could signal their values in the wrong order, after which the fence's
// completed value went DOWN and a waiter for the higher value saw it unreached until the queue's next signal.
static void execute_host(Queue* q, const Part* parts, UINT count, bool locked) {
    host::ID3D12CommandList* h[64];
    SubmitCounters& s = submit_counters;
    while (count) {
        UINT n = 0;
        const Part* first = parts;
        for (; n < 64 && count; count--, parts++) {
            List* l = parts->l;
            if (!no_host_list(l)) {   // nothing for the host's GPU in it (xs_list.cpp list_close; or left out)
                if (g_dred_markers)
                    dred_submitting(l, q, parts->seg);
                if (parts->seg == 0 && g_gpu_timing && l->executions > 1) timing_replay(l);
                h[n++] = part_host(*parts);
            }
        }
        if (!n) {
            continue;
        }
        // The lists of this chunk that read the directory. Only parts WITH a host list (at most n <= 64, as h): a chunk
        // holds up to 64 host lists but any number of parts without one (host_empty, gpu_left_out) between them, which
        // begin skips anyway (audit S2: filled for every part, both arrays overflowed past 64 parts).
        List* raw_lists[64];
        uint8_t raw_parts[64];
        UINT raw_n = 0;
        for (auto p = first; p != parts; ++p) {
            if (!p->l->recorded_global || no_host_list(p->l)) continue;
            raw_parts[raw_n] = (p->seg ? 1 : 0) | (part_last(*p) ? 0 : 2);   // (a list cut at a wait: xs.h)
            raw_lists[raw_n++] = p->l;
        }
        const bool raw = raw_n != 0;
        if (raw) {
            raw_window::begin(q, raw_lists, raw_lists + raw_n, raw_parts, locked);
        }
        const uint32_t in_flight = probe::on ? probe::execute_begin(q, (uint32_t)q->desc.Type, (void* const*)h, n) : 0;
        q->h->ExecuteCommandLists(n, h);
        if (raw) {
            // The directory's readers: a fence of their own, its values in the order of these batches (raw_window's
            // lock is held from begin() to submitted()), signalled behind the batch on this queue.
            const uint64_t value = ++q->raw_value;
            const HRESULT signal = q->h->Signal(q->raw_fence, value);
            if (FAILED(signal)) host_device_lost("signalling a raw address directory reader",signal);
            raw_window::submitted(q,value);
        }
        if (g_dred_markers && q->mesh_key && !q->mesh_value) {
            q->mesh_value = ++q->progress_value;
            const HRESULT hr = q->h->Signal(q->progress, q->mesh_value);
            xl::log("d3d12_xs DRED mesh submitted %016llx pixel %016llx groups %u 1 1 recording %llu queue %u fence %llu signal %#lx",
                    q->mesh_key, q->mesh_pixel, q->mesh_groups, q->mesh_record, q->serial, q->mesh_value, hr);
            if (SUCCEEDED(hr)) {
                Item point{};
                point.kind = IT_MESH_POINT;
                point.when = q->progress;
                point.value = q->mesh_value;
                point.address = q->mesh_key;
                point.mask = q->mesh_groups;
                point.data = q->mesh_record;
                point.producer_serial = q->serial;
                item_push(point);
            }
        }
        probe::execute_end(in_flight);
        XS_PROBE("sync: ExecuteCommandLists (title queue)", q, n);
        s.host_executes.fetch_add(1, std::memory_order_relaxed);
        s.host_lists.fetch_add(n, std::memory_order_relaxed);
        q->host_executes.fetch_add(1, std::memory_order_relaxed);
        bool uses_ring = false, timed = false;
        for (auto p = first; p != parts; ++p) {
            uses_ring |= !no_host_list(p->l) && p->l->ring_recordings && part_last(*p);
            timed |= g_gpu_timing && part_last(*p);
        }
        if (uses_ring || timed) {
            if (!locked) AcquireSRWLockExclusive(&q->submit_lock);   // the value and its signal: one step of the queue's order
            const uint64_t point = ++q->progress_value;
            HRESULT hr = q->h->Signal(q->progress, point);
            if (!locked) ReleaseSRWLockExclusive(&q->submit_lock);
            if (FAILED(hr)) host_device_lost("signalling descriptor or timestamp readers", hr);
            for (auto p = first; p != parts; ++p) {
                if (no_host_list(p->l) || !part_last(*p)) continue;
                if (p->l->ring_recordings) ring_submitted(p->l, q, point);
                if (g_gpu_timing) timing_submitted(q, &p->l, 1, point);
            }
        }
    }
    q->executes_since_point.store(1, std::memory_order_release);   // after the host has the lists: see frame_point
}

// Whether a recorded wait still has to be waited for by the host queue at this submission (fence already there, or the
// memory already satisfies it: nothing to wait for, and no reason to split the title's batch).
static bool wait_needed(const SyncOp& op) {
    if (op.kind == OP_WAIT_FENCE &&
        (op.func == D3D12_COMPARISON_FUNC_GREATER_EQUAL || op.func == D3D12_COMPARISON_FUNC_GREATER)) {
        return op.fence->h->GetCompletedValue() < (op.func == D3D12_COMPARISON_FUNC_GREATER ? op.value + 1 : op.value);
    }
    Item it{};
    it.address = op.address;
    it.size = op.size;
    it.func = op.func;
    it.data = op.value;
    it.mask = op.mask;
    return !gate_open(it);
}

// One part of a cut list on its own, in the console's order: its waits (and its early writes) before it, the part, its
// writes after it (a tail wait between them in its order). The next part is given to the host only after this one's
// writes, so a write the title recorded before a wait of the same list is visible to other queues before that wait.
static void submit_part(Queue* q, const Part& p) {
    bool needed = false;
    for (SyncChunk* c = p.l->sync_first; c && !needed; c = c->next) {
        for (uint32_t k = 0; k < c->count && !needed; k++) {
            needed = c->ops[k].seg == p.seg && c->ops[k].kind >= OP_WAIT_FENCE && wait_needed(c->ops[k]);
        }
    }
    if (!needed) {
        for (SyncChunk* c = p.l->sync_first; c; c = c->next) {
            for (uint32_t k = 0; k < c->count; k++) {
                if (c->ops[k].seg == p.seg && c->ops[k].kind >= OP_WAIT_FENCE) {
                    sync_counters.gates_open_at_submit++;   // satisfied at submission
                }
            }
        }
        execute_host(q, &p, 1);
        apply_writes(q, &p, 1);
        return;
    }
    if (has_tail_wait(p)) {
        apply_around(q, p);
        return;
    }
    apply_in_order(q, p);
    execute_host(q, &p, 1);
    apply_writes(q, &p, 1, in_order());
}

// One title submission. The common case (no recorded memory values) is the host's call with the title's batch as it
// is. Lists with recorded waits: the waits that are not yet satisfied are put before their list, which splits the batch
// there (the host queue can only wait between submissions); waits already satisfied cost no split. Writes after. A
// list cut at a wait (xs_cut.cpp) goes part by part (submit_part).
void sync_execute(Queue* q, UINT count, ID3D12CommandList* const* in) {
    Part parts[256];
    SubmitCounters& s = submit_counters;
    s.title_executes.fetch_add(1, std::memory_order_relaxed);
    s.title_lists.fetch_add(count, std::memory_order_relaxed);
    q->title_executes.fetch_add(1, std::memory_order_relaxed);
    q->title_lists.fetch_add(count, std::memory_order_relaxed);
    uint64_t batch = q->max_batch.load(std::memory_order_relaxed);
    if (count > batch) {
        q->max_batch.store(count, std::memory_order_relaxed);
    }
    if (g_trace_hi) {
        for (UINT i = 0; i < count; i++) {
            const List* l = static_cast<List*>(static_cast<ID3D12GraphicsCommandList*>(in[i]));
            char text[600];
            int at = 0;
            bool traced = false;
            for (SyncChunk* c = l->sync_first; c; c = c->next) {
                for (uint32_t k = 0; k < c->count && at < 520; k++) {
                    const SyncOp& op = c->ops[k];
                    traced |= trace_in(op.address);
                    at += sprintf_s(text + at, sizeof text - at, " %s %#llx%s%#llx @%u/%u;", op_name(op.kind), op.address,
                                    op.kind >= OP_WAIT_FENCE ? (op.func == 7 ? ">=" : "?") : "=", op.value, op.work,
                                    (unsigned)op.seg);
                }
            }
            if (traced && g_trace_left.fetch_sub(1) > 0) {
                xl::log("d3d12_xs trace values: queue %p (type %d, pipe %u, queue %u) gets list %p (%u of %u, host work %u, "
                        "parts %u):%s",
                        q, (int)q->desc.Type, (unsigned)q->desc.EngineOrPipeIndex, (unsigned)q->desc.QueueIndex, l, i + 1,
                        count, l->host_work, parts_of(l), text);
            }
        }
    }
    bool any = false;
    UINT total = count;
    for (UINT done = 0; done < total;) {
        UINT n = 0;
        for (; n < 256 && done < total; n++, done++) {
            List* l = static_cast<List*>(static_cast<ID3D12GraphicsCommandList*>(in[done]));
            parts[n] = {l, 0};
            any |= l->sync_first != nullptr && l->sync_first->count != 0;
        }
        const bool locked = any || g_gpu_timing || g_dred_markers;
        List* raw[256];
        UINT raw_n = 0;
        if (locked) {
            // The raw directory's waits for earlier readers of these lists' table headers (a recording executed again
            // across a directory change while its earlier execution is in flight) happen here, before the submit lock,
            // with no lock held (site4 fix S1): a wait under the submit lock would hold this queue's points, drains and
            // submissions with it. Without the submit lock (the common case below) begin waits without any lock itself.
            for (UINT i = 0; i < n; i++) {
                if (parts[i].l->recorded_global) raw[raw_n++] = parts[i].l;
            }
            if (raw_n) raw_window::prepare(raw, raw_n);
        }
        if (!any && !g_gpu_timing) {
            // The common case: nothing but the host's call, without the submit lock (execute_host takes it for the one
            // value of the queue's fence it may signal). With XL_D3D_DRED the lock is held for the whole call: the
            // mesh marker's fields and its value are the queue's (xs.h).
            if (g_dred_markers) AcquireSRWLockExclusive(&q->submit_lock);
            execute_host(q, parts, n, g_dred_markers);
            if (g_dred_markers) ReleaseSRWLockExclusive(&q->submit_lock);
            continue;
        }
        // The submit lock is held across every part of a cut list (submit_part below): queues_point / queues_drain take
        // it, so a point taken by an owner that lets a buffer go lies behind the LAST part of a cut list in flight, and
        // raw_window::forget's "no wait" rests on that (README invariant 6 for cut lists; audit N3). Do not release it
        // between the parts.
        if (!TryAcquireSRWLockExclusive(&q->submit_lock)) {
            AcquireSRWLockExclusive(&q->submit_lock);   // a drain or a frame point of another thread
        }
        // The directory may have changed since prepare (re-audit S2): if begin would wait now, it would wait holding this
        // queue's submit lock (frame points, drains, own submissions of other threads stand still behind it). Nothing of
        // these lists was given to the host yet: let the lock go, wait in prepare without it, ask again. Bounded: after
        // 8 rounds of changes begin's counted queue-locked wait takes over.
        for (unsigned round = 0; raw_n && round < 8 && !raw_window::ready(raw, raw_n); ++round) {
            ReleaseSRWLockExclusive(&q->submit_lock);
            raw_window::prepare(raw, raw_n);
            AcquireSRWLockExclusive(&q->submit_lock);
        }
        UINT group = 0;   // parts[group..i) wait to be given to the host
        bool split = false;   // parts[group] was taken in order: its early writes are done
        for (UINT i = 0; i < n; i++) {
            List* l = parts[i].l;
            if (parts_of(l) > 1) {
                // A cut list: what waits before it goes first, then its parts one by one in order.
                if (i > group) {
                    s.splits.fetch_add(1, std::memory_order_relaxed);
                }
                execute_host(q, parts + group, i - group);
                apply_writes(q, parts + group, i - group, split);
                for (uint32_t seg = 0; seg < parts_of(l); ++seg) {
                    submit_part(q, Part{l, seg});
                }
                sync_counters.cut_lists_submitted++;
                group = i + 1;
                split = false;
                continue;
            }
            if (!l->sync_waits) {
                continue;
            }
            bool needed = false;
            for (SyncChunk* c = l->sync_first; c && !needed; c = c->next) {
                for (uint32_t k = 0; k < c->count && !needed; k++) {
                    needed = c->ops[k].kind >= OP_WAIT_FENCE && wait_needed(c->ops[k]);
                }
            }
            if (!needed) {
                for (SyncChunk* c = l->sync_first; c; c = c->next) {
                    for (uint32_t k = 0; k < c->count; k++) {
                        if (c->ops[k].kind >= OP_WAIT_FENCE) {
                            sync_counters.gates_open_at_submit++;   // satisfied at submission
                        }
                    }
                }
                if (i > group) {
                    s.splits_avoided.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }
            if (i > group) {
                s.splits.fetch_add(1, std::memory_order_relaxed);
            }
            execute_host(q, parts + group, i - group);
            apply_writes(q, parts + group, i - group, split);
            if (has_tail_wait(parts[i])) {
                apply_around(q, parts[i]);   // head waits before it, the list, its tail in order after it
                group = i + 1;
                split = false;
                continue;
            }
            group = i;
            apply_in_order(q, parts[i]);   // its waits, and the writes before them, in its order
            split = in_order();
        }
        execute_host(q, parts + group, n - group);
        apply_writes(q, parts + group, n - group, split);
        ReleaseSRWLockExclusive(&q->submit_lock);
        any = false;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// CPU waits of ours: bounded, counted by site.
// ---------------------------------------------------------------------------------------------------------------
// The thread's event is auto-reset and may carry the late signal of an earlier wait that timed out (its registration
// with the host fence stays): a wake is only a hint, the fence's value says whether the wait is over. A removed device
// reports every value as reached (UINT64_MAX): nothing more runs on the GPU then, so that counts as done.
bool cpu_wait_fence(host::ID3D12Fence* fence, uint64_t value, DWORD ms, CpuWaitSite site) {
    if (fence->GetCompletedValue() >= value) {
        return true;
    }
    static thread_local HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const uint64_t from = qpc(), until = from + (uint64_t)ms * (uint64_t)f.QuadPart / 1000;
    bool done = false;
    g_cpu_waiting[site].fetch_add(1, std::memory_order_relaxed);   // (a gate stall names who waits: invariant I6)
    for (;;) {
        fence->SetEventOnCompletion(value, event);
        const uint64_t now = qpc();
        const DWORD left = now >= until ? 0 : (DWORD)((until - now) * 1000 / (uint64_t)f.QuadPart) + 1;
        WaitForSingleObject(event, left);
        if (fence->GetCompletedValue() >= value) {
            done = true;
            break;
        }
        if (qpc() >= until) {
            break;
        }
    }
    g_cpu_waiting[site].fetch_sub(1, std::memory_order_relaxed);
    submit_counters.cpu_waits[site].fetch_add(1, std::memory_order_relaxed);
    submit_counters.cpu_wait_ticks[site].fetch_add(qpc() - from, std::memory_order_relaxed);
    if (!done) {
        submit_counters.cpu_wait_timeouts.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<long> said;
        if (said.fetch_add(1) < 8) {
            xl::log("d3d12_xs: a wait of ours (site %u) for a fence to reach %llu timed out after %lu ms (it is at %llu)",
                    (unsigned)site, value, ms, fence->GetCompletedValue());
            stall_report(fence, value, "a wait of ours");   // which queue, and the host Wait that parks it
        }
        host_device_check("a wait of ours");
        probe::stall("a wait of ours for a fence ran out");
    }
    return done;
}

// ---------------------------------------------------------------------------------------------------------------
// Own lists still on the GPU after a wait for them ran out of time: never reset or released early. They are parked
// with the fence value that ends them and released once the fence is there (checked at every frame point and when
// more are parked), at the end after a bounded wait, or left to the process (counted) when the GPU never got there.
// ---------------------------------------------------------------------------------------------------------------
struct Parked { host::ID3D12Fence* fence; uint64_t value; IUnknown* allocator; IUnknown* list; };
static const uint32_t kParked = 64;
static Parked g_parked[kParked];
static uint32_t g_parked_n;
static std::atomic<uint32_t> g_parked_any;
static SRWLOCK g_parked_lock = SRWLOCK_INIT;
static void own_reclaim_locked(bool final) {
    uint32_t kept = 0;
    for (uint32_t i = 0; i < g_parked_n; i++) {
        Parked& p = g_parked[i];
        bool done = p.fence->GetCompletedValue() >= p.value;
        if (!done && final) {
            done = cpu_wait_fence(p.fence, p.value, 2000, W_OWN);
        }
        if (done) {
            p.list->Release();
            p.allocator->Release();
            p.fence->Release();
            submit_counters.own_reclaimed.fetch_add(1, std::memory_order_relaxed);
        } else if (final) {
            submit_counters.own_leaked.fetch_add(1, std::memory_order_relaxed);   // the GPU never finished it
        } else {
            g_parked[kept++] = p;
        }
    }
    g_parked_n = kept;
    g_parked_any.store(kept, std::memory_order_relaxed);
}
void own_park(host::ID3D12Fence* fence, uint64_t value, IUnknown* allocator, IUnknown* list) {
    AcquireSRWLockExclusive(&g_parked_lock);
    if (g_parked_n == kParked) {
        own_reclaim_locked(false);
    }
    if (g_parked_n < kParked) {
        fence->AddRef();
        g_parked[g_parked_n++] = {fence, value, allocator, list};
        g_parked_any.store(g_parked_n, std::memory_order_relaxed);
        submit_counters.own_parked.fetch_add(1, std::memory_order_relaxed);
    } else {
        submit_counters.own_leaked.fetch_add(1, std::memory_order_relaxed);   // 64 parked: this one stays the process's
    }
    ReleaseSRWLockExclusive(&g_parked_lock);
}
void own_reclaim(bool final) {
    if (!final && !g_parked_any.load(std::memory_order_relaxed)) {
        return;
    }
    AcquireSRWLockExclusive(&g_parked_lock);
    own_reclaim_locked(final);
    ReleaseSRWLockExclusive(&g_parked_lock);
}

// ---------------------------------------------------------------------------------------------------------------
// Frame points and retirement by fence value.
//
// At each present every queue that got work since the last point signals its fence (one host Signal per queue with
// work, none for idle queues) and the values are kept as the frame's point. Point k is complete when every queue's
// fence has reached its value in it. frame_retired(f): everything recorded while counters.frames was f (i.e. between
// present f and present f+1) has completed; checked against point f+2, one frame of margin for a list submitted after
// the present of its frame (a title may submit compute work from another thread while the present runs). Retirement
// items run at a present when their frame is retired: nothing waits for the GPU.
// ---------------------------------------------------------------------------------------------------------------
static const uint32_t kPoints = 256, kPointQueues = 64;
static uint64_t g_point_value[kPoints][kPointQueues];
static uint32_t g_point_serial[kPoints][kPointQueues];   // which queue the value is of (a slot is used again)
static uint64_t g_point_frame[kPoints];
static std::atomic<uint64_t> g_retired_plus1;   // frame_retired(f) for every f < this
static SRWLOCK g_point_lock = SRWLOCK_INIT;

struct Retire { uint64_t frame; void (*fn)(void*); void* context; };
static const uint32_t kRetire = 4096;
static Retire g_retire[kRetire];
static uint32_t g_retire_first, g_retire_n;
static SRWLOCK g_retire_lock = SRWLOCK_INIT;

bool frame_retired(uint64_t frame) { return frame < g_retired_plus1.load(std::memory_order_acquire); }

// A queue that went away was waited for when it went (queue_forget): its values in older points say nothing about the
// queue that has its slot now (another fence, counting from 0), so they are skipped by the queue's serial.
static bool point_complete(uint32_t slot, uint64_t* completed_cache) {
    for (uint32_t i = 0; i < kPointQueues && i < queue_count(); i++) {
        const uint64_t want = g_point_value[slot][i];
        if (!want) {
            continue;
        }
        Queue* q = queue_at(i);
        if (!q || q->serial != g_point_serial[slot][i]) {
            continue;
        }
        if (completed_cache[i] == ~0ull) {
            completed_cache[i] = q->progress->GetCompletedValue();
        }
        if (completed_cache[i] < want) {
            return false;
        }
    }
    return true;
}

static void retire_run(bool all) {
    Retire due[64];
    for (;;) {
        uint32_t n = 0;
        AcquireSRWLockExclusive(&g_retire_lock);
        while (g_retire_n && n < 64 && (all || frame_retired(g_retire[g_retire_first].frame))) {
            due[n++] = g_retire[g_retire_first];
            g_retire_first = (g_retire_first + 1) % kRetire;
            g_retire_n--;
        }
        submit_counters.retire_backlog.store(g_retire_n, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_retire_lock);
        for (uint32_t i = 0; i < n; i++) {
            due[i].fn(due[i].context);
        }
        submit_counters.retire_done.fetch_add(n, std::memory_order_relaxed);
        if (n < 64) {
            return;
        }
    }
}

void retire_after(uint64_t frame, void (*fn)(void*), void* context) {
    if (frame_retired(frame)) {
        fn(context);
        submit_counters.retire_done.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint64_t n = 0;
    for (int attempt = 0;; attempt++) {
        AcquireSRWLockExclusive(&g_retire_lock);   // the room and the push in one hold (threads push at once)
        if (g_retire_n < kRetire) {
            g_retire[(g_retire_first + g_retire_n) % kRetire] = {frame, fn, context};
            n = ++g_retire_n;
            ReleaseSRWLockExclusive(&g_retire_lock);
            break;
        }
        ReleaseSRWLockExclusive(&g_retire_lock);
        if (attempt == 3) {
            // The GPU did not get through in three bounded drains: the item is not run (what it would free stays,
            // counted), rather than freeing memory the GPU may still use.
            submit_counters.retire_dropped.fetch_add(1, std::memory_order_relaxed);
            xl::log("d3d12_xs: the retirement queue stays full (the GPU does not get through): an item is left undone");
            return;
        }
        // Full: the GPU is far behind or nobody presents. After a drain every frame before this one is done on the GPU
        // (a frame's lists may still be recorded, so this frame and the next are not).
        if (queues_drain("the retirement queue is full")) {
            const uint64_t now = counters.frames.load(std::memory_order_relaxed);
            uint64_t have = g_retired_plus1.load(std::memory_order_relaxed);
            while (now > 1 && have < now - 1 && !g_retired_plus1.compare_exchange_weak(have, now - 1)) {
            }
        }
        retire_run(false);
    }
    submit_counters.retire_pushed.fetch_add(1, std::memory_order_relaxed);
    submit_counters.retire_backlog.store(n, std::memory_order_relaxed);
    if (n > submit_counters.retire_backlog_max.load(std::memory_order_relaxed)) {
        submit_counters.retire_backlog_max.store(n, std::memory_order_relaxed);
    }
}

void frame_point() {
    const uint64_t frame = counters.frames.load(std::memory_order_relaxed);   // this present's number
    AcquireSRWLockExclusive(&g_point_lock);
    const uint32_t slot = (uint32_t)(frame % kPoints);
    const uint32_t queues = queue_count() < kPointQueues ? queue_count() : kPointQueues;
    queues_shared(true);
    for (uint32_t i = 0; i < kPointQueues; i++) {
        g_point_value[slot][i] = 0;
        g_point_serial[slot][i] = 0;
    }
    for (uint32_t i = 0; i < queues; i++) {
        Queue* q = queue_at(i);
        if (!q) {
            continue;
        }
        if (q->executes_since_point.exchange(0, std::memory_order_acq_rel)) {
            AcquireSRWLockExclusive(&q->submit_lock);
            q->point_ticket = texture_sync_asked();   // (before the signal: every ticket a wait before it can name)
            q->pointed_value = queue_signal(q);
            ReleaseSRWLockExclusive(&q->submit_lock);
            submit_counters.frame_point_signals.fetch_add(1, std::memory_order_relaxed);
        }
        g_point_value[slot][i] = q->pointed_value;
        g_point_serial[slot][i] = q->serial;
    }
    queues_shared(false);
    g_point_frame[slot] = frame;
    submit_counters.frame_points.fetch_add(1, std::memory_order_relaxed);
    // Retire: frame f is done when point f + 2 is complete.
    uint64_t completed[kPointQueues];
    for (auto& c : completed) {
        c = ~0ull;
    }
    uint64_t next = g_retired_plus1.load(std::memory_order_relaxed);
    queues_shared(true);
    if (frame >= kPoints && next + 2 <= frame - kPoints) {
        // The point that would retire `next` is no longer in the ring (the GPU is more than the ring behind). A queue's
        // values only grow from point to point, so the oldest point still kept stands for all before it: once it is
        // complete, every frame it covers is retired. Until then nothing is (no jump without the GPU being there).
        const uint64_t oldest = frame - kPoints + 1;
        const uint32_t s = (uint32_t)(oldest % kPoints);
        if (g_point_frame[s] == oldest && point_complete(s, completed)) {
            next = oldest - 1;
        }
    }
    while (next + 2 <= frame) {
        const uint32_t s = (uint32_t)((next + 2) % kPoints);
        if (g_point_frame[s] != next + 2 || !point_complete(s, completed)) {
            break;
        }
        next++;
    }
    queues_shared(false);
    uint64_t have = g_retired_plus1.load(std::memory_order_relaxed);   // only grows (retire_after may raise it too)
    while (have < next && !g_retired_plus1.compare_exchange_weak(have, next, std::memory_order_release)) {
    }
    submit_counters.retired_frame.store(g_retired_plus1.load(std::memory_order_relaxed), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_point_lock);
    retire_run(false);
    own_reclaim(false);
    point_releases_run();   // releases behind a point after a drain that timed out (xs_queue.cpp; one load when none)
    raw_window::poll(false);   // the raw directory: what its readers have passed goes (three loads when nothing is held)
}

// ---------------------------------------------------------------------------------------------------------------
// The table functions.
// ---------------------------------------------------------------------------------------------------------------
static inline List* L(void* list) { return static_cast<List*>(static_cast<ID3D12GraphicsCommandList*>(list)); }

static uint8_t write64_kind(D3D12XBOX_WRITE_VALUE_BOP_FLAGS flags) {
    return (flags & D3D12XBOX_WRITE_VALUE_BOP_FLAG_GPU_TIMESTAMP)      ? OP_TIMESTAMP
           : (flags & D3D12XBOX_WRITE_VALUE_BOP_FLAG_SYSTEM_TIMESTAMP) ? OP_SYSTEM_TIME
                                                                        : OP_WRITE64;
}
static void say_write(const char* call, uint64_t address, uint64_t value, unsigned a, unsigned b) {
    static std::atomic<long> said;
    if (said.fetch_add(1) < 12) {
        xl::log("d3d12_xs: %s(%#llx, value %#llx, %#x, %#x): written by the CPU when the list has completed", call,
                address, value, a, b);
    }
}

static void D3DAPI write32_bop(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS at, UINT value,
                               D3D12XBOX_FLUSH flush, D3D12XBOX_WRITE_VALUE_BOP_FLAGS flags) {
    say_write("Write32BitValueBottomOfPipeX", at, value, (unsigned)flush, (unsigned)flags);
    record_write(L(list), at, value, OP_WRITE32, _ReturnAddress());
}
static void D3DAPI write64_bop(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS at, UINT64 value,
                               D3D12XBOX_FLUSH flush, D3D12XBOX_WRITE_VALUE_BOP_FLAGS flags) {
    say_write("Write64BitValueBottomOfPipeX", at, value, (unsigned)flush, (unsigned)flags);
    record_write(L(list), at, value, write64_kind(flags), _ReturnAddress());
}
static void D3DAPI write32_bop2(ID3D12GraphicsCommandList6* list, D3D12_GPU_VIRTUAL_ADDRESS at, UINT value,
                                D3D12XBOX_SYNC_FLAGS sync, D3D12XBOX_SYNC_CONTROL_FLAGS, D3D12XBOX_WRITE_VALUE_BOP_FLAGS flags) {
    say_write("Write32BitValueBottomOfPipe2X", at, value, (unsigned)sync, (unsigned)flags);
    record_write(L(list), at, value, OP_WRITE32, _ReturnAddress());
}
static void D3DAPI write64_bop2(ID3D12GraphicsCommandList6* list, D3D12_GPU_VIRTUAL_ADDRESS at, UINT64 value,
                                D3D12XBOX_SYNC_FLAGS sync, D3D12XBOX_SYNC_CONTROL_FLAGS, D3D12XBOX_WRITE_VALUE_BOP_FLAGS flags) {
    say_write("Write64BitValueBottomOfPipe2X", at, value, (unsigned)sync, (unsigned)flags);
    record_write(L(list), at, value, write64_kind(flags), _ReturnAddress());
}
// Top of pipe: on the console when the command processor reaches it, before the work ahead has finished. Here at the
// list's end like the others (later, never earlier, than the title asked).
static void D3DAPI write32_top(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS at, UINT value,
                               D3D12XBOX_WRITE_VALUE_TOP_FLAGS flags) {
    say_write("Write32BitValueTopOfPipeX", at, value, 0, (unsigned)flags);
    record_write(L(list), at, value, OP_WRITE32, _ReturnAddress());
}
static void D3DAPI write64_top(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS at, UINT64 value,
                               D3D12XBOX_WRITE_VALUE_TOP_FLAGS flags) {
    say_write("Write64BitValueTopOfPipeX", at, value, 0, (unsigned)flags);
    record_write(L(list), at, value,
                 (flags & D3D12XBOX_WRITE_VALUE_TOP_FLAG_GPU_TIMESTAMP)      ? OP_TIMESTAMP
                 : (flags & D3D12XBOX_WRITE_VALUE_TOP_FLAG_SYSTEM_TIMESTAMP) ? OP_SYSTEM_TIME
                                                                             : OP_WRITE64,
                 _ReturnAddress());
}
static void D3DAPI wait32(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS at, D3D12_COMPARISON_FUNC func,
                          UINT reference, UINT mask, D3D12XBOX_WAIT_FLAGS) {
    record_wait(L(list), at, (uint8_t)func, reference, mask, 4, _ReturnAddress());
}
static void D3DAPI wait64(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS at, D3D12_COMPARISON_FUNC func,
                          UINT64 reference, D3D12XBOX_WAIT_FLAGS) {
    record_wait(L(list), at, (uint8_t)func, reference, ~0ull, 8, _ReturnAddress());
}

void sync_list_table_init(void* table) {
    D3D12GraphicsCommandList8_Function_Table& list_table = *(D3D12GraphicsCommandList8_Function_Table*)table;
    D3D12GraphicsCommandList_Function_Table& t = *(D3D12GraphicsCommandList_Function_Table*)table;
    D3D12GraphicsCommandList6_Function_Table& t6 = *(D3D12GraphicsCommandList6_Function_Table*)table;
    XS_SET(5, list_table, t.Write32BitValueBottomOfPipeX, write32_bop);
    XS_SET(5, list_table, t.Write64BitValueBottomOfPipeX, write64_bop);
    XS_SET(5, list_table, t.Write32BitValueTopOfPipeX, write32_top);
    XS_SET(5, list_table, t.Write64BitValueTopOfPipeX, write64_top);
    XS_SET(5, list_table, t.Wait32BitValueX, wait32);
    XS_SET(5, list_table, t.Wait64BitValueX, wait64);
    XS_SET(5, list_table, t6.Write32BitValueBottomOfPipe2X, write32_bop2);
    XS_SET(5, list_table, t6.Write64BitValueBottomOfPipe2X, write64_bop2);
}

static D3D12_GPU_VIRTUAL_ADDRESS D3DAPI fence_gpu_address(ID3D12Fence1* fence) {
    return sync_fence_address(static_cast<Fence*>(fence));
}
void sync_fence_table_init(void* table) {
    D3D12Fence1_Function_Table& fence_table = *(D3D12Fence1_Function_Table*)table;
    XS_SET(6, fence_table, fence_table.GetGpuAddressX, fence_gpu_address);
}

// Per frame since the last report (and the totals): what the title submits and what reaches the host, every CPU wait
// of ours with its time, every GPU wait we insert, barriers in and out.
static void submit_log() {
    SubmitCounters& s = submit_counters;
    static uint64_t last[160];
    static uint64_t last_frames;
    const uint64_t frames = counters.frames.load();
    const double nf = frames > last_frames ? (double)(frames - last_frames) : 1.0;
    unsigned at = 0;
    auto per = [&](const std::atomic<uint64_t>& v) {
        const uint64_t now = v.load(std::memory_order_relaxed);
        const double d = (double)(now - last[at]) / nf;
        last[at++] = now;
        return d;
    };
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const double ms = 1000.0 / (double)f.QuadPart;
    xl::log("d3d12_xs submission per frame (frames %llu..%llu): title ExecuteCommandLists %.2f with %.2f lists -> host "
            "ExecuteCommandLists %.2f with %.2f lists (batches split at an unsatisfied wait %.2f, splits avoided %.2f); "
            "GPU waits inserted: on fences %.2f, gates %.2f, uploads %.2f; frame points %.2f (queue signals %.2f), "
            "retired frame %llu, retirement queued %.2f done %.2f backlog %llu (max %llu)",
            last_frames, frames, per(s.title_executes), per(s.title_lists), per(s.host_executes), per(s.host_lists),
            per(s.splits), per(s.splits_avoided), per(s.gpu_waits_fence), per(s.gpu_waits_gate), per(s.gpu_waits_texture),
            per(s.frame_points), per(s.frame_point_signals), s.retired_frame.load(), per(s.retire_pushed),
            per(s.retire_done), s.retire_backlog.load(), s.retire_backlog_max.load());
    static const char* const sites[W_COUNT] = {"present ring full", "title's blocking fence wait", "queue drain",
                                               "completion items full", "creation-time work", "raw directory"};
    char line[600];
    int n = _snprintf_s(line, sizeof line, _TRUNCATE, "d3d12_xs CPU waits of ours per frame:");
    for (unsigned w = 0; w < W_COUNT; w++) {
        const double count = per(s.cpu_waits[w]);
        const double ticks = per(s.cpu_wait_ticks[w]);
        n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " %s %.3f (%.3f ms)", sites[w], count, ticks * ms);
    }
    xl::log("%s; title events direct %.2f, through the completion thread %.2f; item lock contended %llu", line,
            per(s.event_direct), per(s.event_routed), g_item_lock_contended.load());
    xl::log("d3d12_xs barriers per frame: from the title %.2f in %.2f calls -> to the host %.2f in %.2f calls; cancelled "
            "(inverse pairs) %.2f, merged %.2f, no-ops %.2f, without a host object or state %.2f, pool reads to reads "
            "%.2f, pool transitions as buffer barriers %.2f; SyncTop/BottomOfPipeX %.2f: global barriers %.2f, cache "
            "only %.2f, no work since the last %.2f",
            per(s.barriers_in), per(s.barrier_calls_in), per(s.barriers_out), per(s.barrier_calls_out),
            per(s.barriers_cancelled), per(s.barriers_merged), per(s.barriers_noop), per(s.barriers_unbacked),
            per(s.barriers_read_read), per(s.barriers_enhanced_from_legacy), per(s.sync_pipes), per(s.sync_pipe_barriers),
            per(s.sync_pipe_cache_only), per(s.sync_pipe_no_work));
    xl::log("d3d12_xs lists per frame: resets %.2f, title allocator resets %.2f, our own allocator resets %.2f (own lists "
            "made %llu); threads that recorded lists %llu; lists executed again without a reset %llu, while open %llu, "
            "after a failed Close %llu (Close failures %llu); allocator resets under an open list %llu (calls after "
            "%llu, executions left out %llu); executions of a recording still in flight %llu; executions of empty "
            "recordings left out %llu",
            per(s.list_resets), per(s.title_allocator_resets), per(s.own_allocator_resets), s.own_lists_made.load(),
            s.recording_threads_seen.load(), s.lists_reexecuted.load(), s.lists_open_at_execute.load(),
            s.lists_failed_at_execute.load(), s.close_failed.load(), s.allocator_reset_under_list.load(),
            s.calls_after_forced_close.load(), s.lists_dropped_reset_under.load(), s.lists_reexecuted_in_flight.load(),
            s.lists_empty_left_out.load());
    xl::log("d3d12_xs lists the host would not take (left out; it removes the device for them): executed with the host "
            "list still open %llu, executed after their allocator was reset %llu; host Resets of a list that failed %llu",
            s.lists_host_open_left_out.load(), s.lists_allocator_reset_left_out.load(), s.list_reset_failed.load());
    xl::log("d3d12_xs lists left out at submission (host refusal, d16 or typed check) kept in their batch for their "
            "recorded values: %llu, of them with memory values or fence signals %llu (their GPU work is left out whole)",
            s.lists_left_out_kept.load(), s.lists_left_out_values.load());
    recordings_log();
    // Per queue: the time it stood at gates it had reached ("parked ms per frame", README "Gates that do not open"),
    // since the last report; by queue slot (a slot used again by another queue starts from its own totals).
    static uint64_t last_parked[64], last_parked_gates[64];
    static uint32_t last_serial[64];
    for (uint32_t i = 0; i < queue_count(); i++) {
        Queue* q = queue_at(i);
        if (!q || !q->title_executes.load()) {
            continue;
        }
        const uint32_t slot = i < 64 ? i : 63;
        if (last_serial[slot] != q->serial) {
            last_serial[slot] = q->serial;
            last_parked[slot] = last_parked_gates[slot] = 0;
        }
        const uint64_t parked = q->gate_parked_ticks.load(std::memory_order_relaxed),
                       parked_gates = q->gate_parked_gates.load(std::memory_order_relaxed);
        xl::log("d3d12_xs queue %u (type %d, pipe %u, queue %u): title submissions %llu with %llu lists (largest batch "
                "%llu), host submissions %llu, title signals %llu, title waits %llu, fence at %llu of %llu; parked at "
                "gates %.2f ms per frame (%.2f gates per frame; %.0f ms in all)",
                i, (int)q->desc.Type, q->desc.EngineOrPipeIndex, q->desc.QueueIndex, q->title_executes.load(),
                q->title_lists.load(), q->max_batch.load(), q->host_executes.load(), q->title_signals.load(),
                q->title_waits.load(), q->progress->GetCompletedValue(), q->progress_value,
                (double)(parked - last_parked[slot]) * ms / nf, (double)(parked_gates - last_parked_gates[slot]) / nf,
                (double)parked * ms);
        last_parked[slot] = parked;
        last_parked_gates[slot] = parked_gates;
    }
    last_frames = frames;
}

void sync_log() {
    SyncCounters& s = sync_counters;
    xl::log("d3d12_xs memory values: writes %llu (to fences %llu), timestamps %llu, waits %llu (on fences %llu, "
            "recorded after work %llu (tail waits included), dropped %llu, gates %llu, satisfied at submission %llu, opened late %llu; writes done before a later wait of their "
            "list %llu, writes after work before a wait %llu, waits after their list's last work done after it %llu), "
            "progress signals %llu, CPU writes done %llu, fence mirrors %llu, events %llu, gate polls %llu, faults %llu; fences with an "
            "address %llu, items held %llu",
            s.writes.load(), s.fence_writes.load(), s.timestamps.load(), s.waits.load(), s.waits_on_fences.load(),
            s.waits_hoisted.load(), s.waits_dropped.load(), s.gates.load(), s.gates_open_at_submit.load(),
            s.late_gates.load(), s.writes_early.load(), s.writes_need_split.load(), s.waits_after_list.load(), s.completions.load(), s.cpu_writes.load(), s.mirrors.load(), s.events.load(),
            s.gate_polls.load(), s.faults.load(), s.fence_slots.load(), s.items_alive.load());
    if (s.cut_lists_submitted.load()) {
        xl::log("d3d12_xs memory values: executions of lists cut at a wait %llu", s.cut_lists_submitted.load());
    }
    xl::log("d3d12_xs gates: parked (reached by their queue) %llu; stalls classified: SLOW %llu, STARVED %llu, CYCLE %llu "
            "(unsaid past the first 64: %llu); processes ended for a gate %llu; opened unsatisfied (XL_GATE_LEGACY_OPEN "
            "only) %llu; retired unsatisfied at the device's release %llu",
            s.gates_parked.load(), s.gate_stalls_slow.load(), s.gate_stalls_starved.load(), s.gate_stalls_cycle.load(),
            s.gate_stalls_unsaid.load(), s.gate_ends.load(), s.late_gates.load(), s.gates_abandoned.load());
    cut_log();
    submit_log();
}

// ---------------------------------------------------------------------------------------------------------------
// What the module's tests look at (xs_test.h). Host debug-layer messages are kept (the last 256, with their text) and
// counted; counters are read by name.
// ---------------------------------------------------------------------------------------------------------------
static SRWLOCK g_test_lock = SRWLOCK_INIT;
static uint32_t g_test_messages;
static int g_test_message_id[256];
static char g_test_message_text[256][200];
void test_message(int id, const char* description) {
    AcquireSRWLockExclusive(&g_test_lock);
    const uint32_t k = g_test_messages++ % 256;
    g_test_message_id[k] = id;
    strncpy_s(g_test_message_text[k], description ? description : "", _TRUNCATE);
    ReleaseSRWLockExclusive(&g_test_lock);
}

}  // namespace xs

using namespace xs;
extern "C" uint32_t XsTestMessageCount() {
    AcquireSRWLockShared(&g_test_lock);
    const uint32_t n = g_test_messages;
    ReleaseSRWLockShared(&g_test_lock);
    return n;
}
extern "C" int XsTestMessage(uint32_t index, char* text, uint32_t size) {
    AcquireSRWLockShared(&g_test_lock);
    int id = -1;
    if (index < g_test_messages && index + 256 >= g_test_messages) {
        id = g_test_message_id[index % 256];
        if (text && size) {
            strncpy_s(text, size, g_test_message_text[index % 256], _TRUNCATE);
        }
    }
    ReleaseSRWLockShared(&g_test_lock);
    return id;
}
// Tests (xstest --x4fix points): a frame point as a present takes it (the queues' points; the frame count goes up),
// without a screen.
extern "C" void XsTestFramePoint() {
    counters.frames.fetch_add(1, std::memory_order_relaxed);
    frame_point();
}
extern "C" uint64_t XsTestCounter(const char* name) {
    if (!strncmp(name, "taint_", 6) || !strncmp(name, "ei_", 3) || !strncmp(name, "queue_", 6)) return xs::ei_taint_test_counter(name);
    SubmitCounters& s = submit_counters;
    if (const uint64_t raw = raw_window::test_counter(name); raw != ~0ull) return raw;
    if (name && !strcmp(name, "cpu_waits_raw")) return s.cpu_waits[W_RAW].load();
    if (name && !strcmp(name, "cpu_waits_own")) return s.cpu_waits[W_OWN].load();
    struct Row { const char* name; const std::atomic<uint64_t>* value; };
    const Row rows[] = {
        {"frames", &counters.frames},
        {"real_pipelines", &counters.real_pipelines},
        {"retired_frame", &s.retired_frame},
        {"frame_points", &s.frame_points},
        {"retire_pushed", &s.retire_pushed},
        {"retire_done", &s.retire_done},
        {"retire_dropped", &s.retire_dropped},
        {"barriers_out", &s.barriers_out},
        {"barrier_calls_out", &s.barrier_calls_out},
        {"barriers_cancelled", &s.barriers_cancelled},
        {"barriers_merged", &s.barriers_merged},
        {"barriers_list_type", &s.barriers_list_type},
        {"barriers_dropped_list_type", &s.barriers_dropped_list_type},
        {"sync_pipe_barriers", &s.sync_pipe_barriers},
        {"sync_pipe_no_work", &s.sync_pipe_no_work},
        {"close_failed", &s.close_failed},
        {"lists_reexecuted", &s.lists_reexecuted},
        {"lists_open_at_execute", &s.lists_open_at_execute},
        {"lists_failed_at_execute", &s.lists_failed_at_execute},
        {"allocator_reset_under_list", &s.allocator_reset_under_list},
        {"calls_after_forced_close", &s.calls_after_forced_close},
        {"lists_dropped_reset_under", &s.lists_dropped_reset_under},
        {"lists_host_open_left_out", &s.lists_host_open_left_out},
        {"lists_allocator_reset_left_out", &s.lists_allocator_reset_left_out},
        {"list_reset_failed", &s.list_reset_failed},
        {"lists_reexecuted_in_flight", &s.lists_reexecuted_in_flight},
        {"lists_empty_left_out", &s.lists_empty_left_out},
        {"lists_left_out_kept", &s.lists_left_out_kept},
        {"lists_left_out_values", &s.lists_left_out_values},
        {"cpu_wait_timeouts", &s.cpu_wait_timeouts},
        {"own_lists_made", &s.own_lists_made},
        {"own_parked", &s.own_parked},
        {"own_reclaimed", &s.own_reclaimed},
        {"own_leaked", &s.own_leaked},
        {"title_waits_failed", &s.title_waits_failed},
        {"host_executes", &s.host_executes},
        {"window_buffers", &counters.window_buffers},
        {"mirrors", &sync_counters.mirrors},
        {"events", &sync_counters.events},
        {"late_gates", &sync_counters.late_gates},
        {"gates_parked", &sync_counters.gates_parked},
        {"gate_stalls_slow", &sync_counters.gate_stalls_slow},
        {"gate_stalls_starved", &sync_counters.gate_stalls_starved},
        {"gate_stalls_cycle", &sync_counters.gate_stalls_cycle},
        {"gate_ends", &sync_counters.gate_ends},
        {"gates_abandoned", &sync_counters.gates_abandoned},
        {"gates", &sync_counters.gates},
        {"writes_early", &sync_counters.writes_early},
        {"writes_need_split", &sync_counters.writes_need_split},
        {"waits_after_list", &sync_counters.waits_after_list},
        {"cut_lists_submitted", &sync_counters.cut_lists_submitted},
        {"d16s8_textures", &xs::d16s8_counters.textures},
        {"d16s8_stencil_clears", &xs::d16s8_counters.stencil_clears},
        {"d16s8_barriers_dropped", &xs::d16s8_counters.barriers_dropped},
        {"d16s8_stencil_views", &xs::d16s8_counters.stencil_views},
        {"d16s8_copies_refused", &xs::d16s8_counters.copies_refused},
    };
    for (const Row& r : rows) {
        if (name && !strcmp(name, r.name)) {
            return r.value->load();
        }
    }
    for (uint64_t (*fn)(const char*) : {release_test_counter, home::test_counter, mem::test_counter, paged::test_counter, texture_probe_counter, cut_test_counter}) {
        const uint64_t v = fn(name);   // drains, releases behind points, pools, targets, page homes
        if (v != ~0ull) {
            return v;
        }
    }
    const uint64_t job = job_group_test_counter(name);   // the job groups' (xs_pipeline.cpp)
    if (job != ~0ull) {
        return job;
    }
    const uint64_t spill = root_constants_test_counter(name);   // root constants past their parameter (xs_list.cpp)
    if (spill != ~0ull) {
        return spill;
    }
    const uint64_t twin = twin_test_counter(name);   // the depth twins' (xs_twin.cpp)
    if (twin != ~0ull) {
        return twin;
    }
    const uint64_t ring = ring_test_counter(name);   // the bind ring's (xs_list.cpp)
    return ring != ~0ull ? ring : texture_test_counter(name);   // else the texture path's (xs_texture.cpp)
}
