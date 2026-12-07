#pragma once
// Pure CPU rules of the synchronisation (no D3D, no locks), shared by the layer and its offline fixture
// (test\sync_diag_test.cpp, run by build_d3d12_xs.cmd on every build; CPU only).
//
// 1. The DRED journal's per-host-part identity: which host list of a title recording a breadcrumb node is.
//    Ported from Codex Sol's picture127 round 5 (5430621, this project's own code; range/matches/before_write).
// 2. The gate policy (FABLE-REVIEW 2026-12-06, branch gatefix; README "Gates that do not open"): a gate on a value in
//    title memory is signalled ONLY when its comparison holds (I1). A gate gets no decision while its queue has not
//    reached it (I4: the queue's progress fence has reached `reach`, a value signalled immediately before the gate's
//    Wait). A reached ("parked") gate runs a stall clock that starts when it is first seen parked and starts again when
//    any queue of its producer closure advances or a new matching write is pushed (I5). Only when that clock passes
//    XL_GATE_STALL_MS is the wait-for graph classified: CYCLE (the process ends with a named reason once a second
//    classification at least 1 s later finds the same; audit S2), SLOW (someone executes: keep waiting), STARVED
//    (nobody known can write the value: said every 5 s; it ends the process only when XL_GATE_STARVED_MS is set,
//    audit M1). XL_GATE_LEGACY_OPEN=1 keeps the old open-after-500-ms-since-submission as the negative control.
// 3. The fences' history (when each fence last moved) and the walk over a gate's producer closure (I5), audit S4.
#include <cstdint>

namespace xs::sync_diag {

// ---------------------------------------------------------------------------------------------------------------
// 1. DRED: one host part of a title recording (a list cut at a wait has several).
// ---------------------------------------------------------------------------------------------------------------
struct Part {
    const void* host = nullptr;
    uint32_t first = 0, count = 0;
    uint32_t queue = 0, executions = 0;
    uint64_t submitted = 0, progress = 0, progress_done = 0, gate = 0, gate_done = 0;
};

template <class Ops>
void range(Part& part, uint32_t& first, unsigned seg, const Ops& ops) {
    part.first = first;
    while (first < ops.size() && ops[first].segment == seg) ++first;
    part.count = first - part.first;
}

// The marker count and operation order belong to ONE host part, not the title list.
template <class Ops, class History>
bool matches(const Part& part, const void* host, uint32_t markers, const Ops& ops, uint32_t commands,
             const History* history, unsigned setmarker) {
    if (part.host != host || !part.submitted || part.count != markers || part.first > ops.size() ||
        part.count > ops.size() - part.first)
        return false;
    if (!history) return true;
    uint32_t i = 0;
    for (uint32_t j = 0; j < commands; ++j) {
        if (history[j] != setmarker) continue;
        if (i == part.count || ++j == commands || ops[part.first + i++].operation != history[j]) return false;
    }
    return i == part.count;
}

// Under the same queue's submit lock, a gate whose reach was issued before a write's point lies before that write.
constexpr bool before_write(uint32_t consumer, uint64_t reach, uint32_t producer, uint64_t write) {
    return consumer == producer && reach < write;
}

// ---------------------------------------------------------------------------------------------------------------
// 2. Gates.
// ---------------------------------------------------------------------------------------------------------------
enum class Class : uint8_t { None, Slow, Starved, Cycle };
inline const char* class_name(Class c) {
    return c == Class::Slow ? "SLOW" : c == Class::Starved ? "STARVED" : c == Class::Cycle ? "CYCLE" : "none";
}

struct Policy {
    uint64_t stall = 0;     // ticks a parked gate may stand still before it is classified (XL_GATE_STALL_MS)
    uint64_t starved = 0;   // ticks of stall after which a STARVED gate ends the process (XL_GATE_STARVED_MS); 0: never
    uint64_t say = 0;       // ticks between two classifications of the same stall (5 s)
    uint64_t confirm = 0;   // ticks between a first CYCLE verdict and the second that ends the process (1 s)
    uint64_t legacy = 0;    // XL_GATE_LEGACY_OPEN=1: the old timeout since SUBMISSION (XL_GATE_TIMEOUT_MS); 0 = off
};

// The stall clock of one gate (kept in its item; only the completion thread touches it).
struct Clock {
    uint64_t parked_at = 0;     // first seen parked (0: not parked); for "parked ms" and the diagnostics
    uint64_t stall_since = 0;   // the stall clock: since the last advance of the producer closure
    uint64_t said_at = 0;       // the last classification of this stall
    uint64_t cycle_at = 0;      // the first CYCLE verdict of this stall (0: none); the end needs a second
    bool said = false;
    Class cls = Class::None;    // its result
};

enum class Act : uint8_t { Hold, Open, LateOpen, Classify };

// One round for one gate. `blocked`: an earlier gate of the same queue is still closed (FIFO: it cannot be reached).
// `satisfied`: the comparison holds now. `parked`: the queue's progress has reached the gate's reach. `advanced_at`:
// the latest time (ticks) any queue of the gate's producer closure advanced or a matching write was pushed (0: none).
// `since`: the gate's submission (only the legacy control uses it). A gate that is not parked holds and keeps no age:
// a gate behind another of its queue starts its clock only once it is reached (no inherited age).
inline Act step(Clock& c, bool blocked, bool satisfied, bool parked, uint64_t advanced_at, uint64_t now, uint64_t since,
                const Policy& p) {
    if (blocked) {
        c = Clock{};
        return Act::Hold;
    }
    if (satisfied) return Act::Open;
    if (p.legacy) {   // the negative control: exactly the old rule (the time since submission)
        return now > since && now - since > p.legacy ? Act::LateOpen : Act::Hold;
    }
    if (!parked) {
        c = Clock{};
        return Act::Hold;
    }
    if (!c.parked_at) {
        c.parked_at = now ? now : 1;
        c.stall_since = now;
    }
    if (advanced_at > c.stall_since) {   // the closure moved: a new stall, if any, starts here
        c.stall_since = advanced_at < now ? advanced_at : now;
        c.said = false;
        c.cls = Class::None;
        c.cycle_at = 0;
    }
    if (now < c.stall_since) return Act::Hold;   // a clock that went backwards: no age
    const uint64_t age = now - c.stall_since;
    if (age < p.stall) return Act::Hold;
    if (!c.said || now - c.said_at >= p.say) return Act::Classify;
    if (c.cls == Class::Cycle && now - c.said_at >= p.confirm) return Act::Classify;   // the confirming look (S2)
    if (p.starved && c.cls == Class::Starved && age >= p.starved) return Act::Classify;   // armed only (M1)
    return Act::Hold;
}

// After a classification: whether the process ends. CYCLE: only when a first CYCLE verdict of the same stall lies at
// least p.confirm back (a fresh look at the producers found the same; audit S2). STARVED: only when armed
// (p.starved != 0, XL_GATE_STARVED_MS set) and the stall reached it (audit M1: a writer outside what we can see is
// normal, a pause of the title's thread is not a hang). SLOW never.
inline bool settle(Clock& c, Class cls, uint64_t now, const Policy& p) {
    c.said = true;
    c.said_at = now;
    c.cls = cls;
    if (cls != Class::Cycle) {
        c.cycle_at = 0;
        return p.starved && cls == Class::Starved && now >= c.stall_since && now - c.stall_since >= p.starved;
    }
    if (!c.cycle_at) {
        c.cycle_at = now ? now : 1;
        return false;
    }
    return now >= c.cycle_at && now - c.cycle_at >= p.confirm;
}

// The wait-for graph at a stall: nodes are the closed gates; a gate depends on each of its matching pending writes.
enum class Dep : uint8_t {
    Due,         // the producer's progress has reached the write's point: it is written this round (advancing)
    Executing,   // the producer has work outstanding and is not parked at any Wait we know: it runs
    Unknown,     // the producer is parked at a host Wait on a fence we cannot follow (title fence, upload, ticket...),
                 // or the write is a fence mirror (whoever signals that fence), or the producer could not be looked at
    Gate         // the producer is parked at its own closed gate `gate`: every not-yet-due write of it lies behind
};
struct Edge {
    Dep dep;
    uint8_t gate;   // Dep::Gate: the gate index
};
struct Graph {
    static const unsigned kGates = 32, kEdges = 8;
    unsigned gates = 0;
    uint8_t edges[kGates] = {};
    Edge edge[kGates][kEdges] = {};
    bool more[kGates] = {};   // more matching writes than kEdges: the rest unknown (never CYCLE)
};

// SLOW when some path reaches a running producer; else STARVED when some path reaches nothing known (no matching
// write at all, or an unknown producer); else CYCLE: every path from the gate stays among parked gates forever.
inline Class classify(const Graph& g, unsigned start) {
    if (start >= g.gates) return Class::Starved;
    bool slow[Graph::kGates] = {}, unknown[Graph::kGates] = {};
    for (unsigned i = 0; i < g.gates; ++i) {
        if (!g.edges[i] || g.more[i]) unknown[i] = true;
        for (unsigned e = 0; e < g.edges[i] && e < Graph::kEdges; ++e) {
            const Edge& x = g.edge[i][e];
            if (x.dep == Dep::Due || x.dep == Dep::Executing) slow[i] = true;
            if (x.dep == Dep::Unknown || (x.dep == Dep::Gate && x.gate >= g.gates)) unknown[i] = true;
        }
    }
    for (bool grew = true; grew;) {   // reachability through gate edges (at most 32 rounds)
        grew = false;
        for (unsigned i = 0; i < g.gates; ++i) {
            for (unsigned e = 0; e < g.edges[i] && e < Graph::kEdges; ++e) {
                const Edge& x = g.edge[i][e];
                if (x.dep != Dep::Gate || x.gate >= g.gates) continue;
                if (slow[x.gate] && !slow[i]) slow[i] = grew = true;
                if (unknown[x.gate] && !unknown[i]) unknown[i] = grew = true;
            }
        }
    }
    return slow[start] ? Class::Slow : unknown[start] ? Class::Starved : Class::Cycle;
}

// Where a queue sits among the host Waits noted for it (xs_queue.cpp host_wait_note, the latest 16): the oldest Wait
// noted when the queue's last signalled progress was at or past its completed point (so the GPU has not passed it)
// whose fence has not reached its value. -1: none (it executes lists, or it is idle, or it waits at a Wait older than
// the ones noted). `at[k]`: that Wait's fence's completed value now.
struct WaitNote {
    uint64_t value, progress, at;
    uint32_t kind;
};
inline int parked_at(const WaitNote* w, unsigned kept, uint64_t completed, unsigned* behind = nullptr) {
    int first = -1;
    unsigned n = 0;
    for (unsigned k = 0; k < kept; ++k) {
        if (w[k].progress < completed) continue;   // before the completed point: the GPU is past it
        ++n;
        if (first < 0 && w[k].at < w[k].value) first = (int)k;
    }
    if (behind) *behind = n;
    return first;
}

// ---------------------------------------------------------------------------------------------------------------
// 3. When each fence last moved (I5), kept from round to round while any gate is parked. A round: begin(), track()
//    for every fence it looks at, commit(). A fence new to the history, or whose completed value differs from the
//    last round's, moved now. Past kFences fences in one round: `now` (a move: no stall is ever proven from a fence
//    we cannot follow; audit N1) and `overflowed` is set.
// ---------------------------------------------------------------------------------------------------------------
struct History {
    static const unsigned kFences = 64;
    struct T {
        const void* fence;
        uint64_t completed, changed_at;
    };
    T cur[kFences] = {}, next[kFences] = {};
    unsigned n = 0, next_n = 0;
    bool overflowed = false;
    void begin() { next_n = 0; }
    uint64_t track(const void* fence, uint64_t completed, uint64_t now) {
        for (unsigned k = 0; k < next_n; ++k) {
            if (next[k].fence == fence) return next[k].changed_at;
        }
        uint64_t changed = now;
        for (unsigned k = 0; k < n; ++k) {
            if (cur[k].fence == fence && cur[k].completed == completed) {
                changed = cur[k].changed_at;
                break;
            }
        }
        if (next_n == kFences) {
            overflowed = true;
            return now;
        }
        next[next_n++] = {fence, completed, changed};
        return changed;
    }
    // Whether any fence of this round moved at or after `since`.
    bool moved_since(uint64_t since) const {
        for (unsigned k = 0; k < next_n; ++k) {
            if (next[k].changed_at >= since) return true;
        }
        return false;
    }
    void commit() {
        for (unsigned k = 0; k < next_n; ++k) cur[k] = next[k];
        n = next_n;
    }
    void reset() { n = next_n = 0; }
};

// The latest move of a gate's producer closure: the gates reachable from `start` through producers parked at their own
// gates. `node(i, succ, succ_n)` returns the latest move of node i's own producers (their fences, their pushes, the
// writers of the same address) and fills the gates its producers are parked at (at most kGates).
template <class Node>
uint64_t closure_latest(unsigned start, unsigned count, Node&& node) {
    if (start >= count || count > Graph::kGates) return 0;
    bool seen[Graph::kGates] = {};
    uint8_t stack[Graph::kGates];
    unsigned top = 0;
    stack[top++] = (uint8_t)start;
    seen[start] = true;
    uint64_t latest = 0;
    while (top) {
        const unsigned i = stack[--top];
        uint8_t succ[Graph::kGates];
        unsigned succ_n = 0;
        const uint64_t own = node(i, succ, succ_n);
        latest = own > latest ? own : latest;
        for (unsigned k = 0; k < succ_n && k < Graph::kGates; ++k) {
            if (succ[k] < count && !seen[succ[k]]) {
                seen[succ[k]] = true;
                stack[top++] = succ[k];
            }
        }
    }
    return latest;
}

}  // namespace xs::sync_diag
