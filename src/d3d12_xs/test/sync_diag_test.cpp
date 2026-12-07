// sync_diag_test: the pure rules of xs_sync_diag.h on the CPU (no GPU, no D3D; build_d3d12_xs.cmd runs it at every
// build). 1. The DRED journal's per-host-part identity (Codex Sol's picture127 round 5, 5430621). 2. The gate policy of
// branch gatefix (README "Gates that do not open"): a gate is signalled only when its comparison holds; a gate its
// queue has not reached holds at any age; a parked gate whose producers move holds for ever; a stall is classified
// CYCLE / SLOW / STARVED by its wait-for graph; a gate behind another of its queue inherits no age; a clock that goes
// backwards gives no age; STARVED ends only when armed, CYCLE only when found twice 1 s apart (audit M1, S2); the
// fences' history and the closure walk (audit S4).
// `--unsafe`: the control. The decision runs on the old submission timer (the gate's age since it was submitted,
// XL_GATE_LEGACY_OPEN's rule) and the classifier ignores unknown producers: the gate checks must FAIL (build expects it).
#include "../xs_sync_diag.h"

#include <array>
#include <cstdio>
#include <cstring>

using namespace xs::sync_diag;
static unsigned checks, failures;
static void check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}
static bool g_unsafe;

// The decision under test: in the control, the old rule (time since submission) stands in for the stall clock.
static Act decide(Clock& c, bool blocked, bool satisfied, bool parked, uint64_t advanced_at, uint64_t now,
                  uint64_t since, Policy p) {
    if (g_unsafe) p.legacy = p.stall;
    return step(c, blocked, satisfied, parked, advanced_at, now, since, p);
}
static Class graph_class(Graph g, unsigned start) {
    if (g_unsafe) {   // the control: unknown producers and missing writes are taken for cycles
        for (unsigned i = 0; i < g.gates; ++i) {
            g.more[i] = false;
            for (unsigned e = 0; e < g.edges[i]; ++e)
                if (g.edge[i][e].dep == Dep::Unknown) g.edge[i][e] = {Dep::Gate, (uint8_t)i};
            if (!g.edges[i]) g.edge[i][g.edges[i]++] = {Dep::Gate, (uint8_t)i};
        }
    }
    return classify(g, start);
}
static void edge(Graph& g, unsigned from, Dep dep, unsigned to = 0) {
    if (g.gates <= from) g.gates = from + 1;
    g.edge[from][g.edges[from]++] = {dep, (uint8_t)to};
}

static void parts_tests() {
    const int a = 1, b = 2, c = 3;
    struct Op { unsigned segment, operation; };
    const std::array<Op, 4> ops{{{0, 6}, {0, 6}, {2, 5}, {2, 6}}};
    Part parts[3]{};
    uint32_t first = 0;
    for (unsigned i = 0; i < 3; ++i) range(parts[i], first, i, ops);
    parts[0].host = &a; parts[1].host = &b; parts[2].host = &c;
    parts[0].submitted = 1; parts[2].submitted = 3;
    check(first == ops.size(), "DRED: all operations partitioned exactly once");
    check(parts[0].first == 0 && parts[0].count == 2, "DRED: first part");
    check(parts[1].first == 2 && parts[1].count == 0, "DRED: empty middle part");
    check(parts[2].first == 2 && parts[2].count == 2, "DRED: last part");
    unsigned h0[] = {46, 0, 6, 18, 0, 6, 18};
    unsigned h2[] = {46, 0, 5, 18, 0, 6, 18};
    unsigned too_many[] = {0, 6, 0, 6, 0, 6};
    unsigned too_few[] = {0, 6};
    unsigned trailing[] = {0, 6, 0};
    Part legacy = parts[2];   // the old identity: the whole title recording under its last host list
    legacy.first = 0;
    legacy.count = unsigned(ops.size());
    check(matches(parts[0], &a, 2, ops, 7, h0, 0), "DRED: actual first host part, as in c8 DRED");
    check(matches(parts[2], &c, 2, ops, 7, h2, 0), "DRED: last host part");
    check(!matches(legacy, &a, 2, ops, 7, h0, 0), "DRED: whole-list identity cannot identify the first part");
    check(!matches(parts[2], &c, 2, ops, 7, h0, 0), "DRED: same marker count but wrong order");
    check(!matches(parts[0], &a, 2, ops, 6, too_many, 0), "DRED: excess markers rejected without indexing past the end");
    check(!matches(parts[0], &a, 2, ops, 2, too_few, 0), "DRED: missing marker rejected");
    check(!matches(parts[0], &a, 2, ops, 3, trailing, 0), "DRED: terminal marker rejected");
    check(!matches(parts[1], &b, 0, ops, 0, h0, 0), "DRED: unsubmitted empty part rejected");
    parts[1].submitted = 2;
    check(matches(parts[1], &b, 0, ops, 0, h0, 0), "DRED: submitted empty part");
    Part bad = parts[2];
    bad.first = 3;
    check(!matches(bad, &c, 2, ops, 7, h2, 0), "DRED: range overflow rejected");
    check(!matches(parts[0], &b, 2, ops, 7, h0, 0), "DRED: wrong host identity rejected");
    check(before_write(5, 924, 5, 937), "earlier producer-side gate precedes the write point");
    check(!before_write(1, 924, 5, 937), "an unrelated queue is not producer-side");
    check(!before_write(5, 937, 5, 937) && !before_write(5, 938, 5, 937), "a gate at or after the write point");
}

static void gate_tests() {
    // Ticks are milliseconds here.
    Policy p;
    p.stall = 3000;
    p.starved = 0;   // the default (audit M1): STARVED never ends the process
    p.say = 5000;
    p.confirm = 1000;
    const uint64_t T = 1000000;   // a start far from 0

    // Satisfied opens at any age, blocked holds at any age, and neither keeps a clock.
    {
        Clock c;
        check(decide(c, false, true, false, 0, T, T, p) == Act::Open, "a satisfied gate opens");
        check(decide(c, false, true, true, 0, T + 50000, T, p) == Act::Open, "a satisfied parked gate opens at any age");
        c.parked_at = c.stall_since = T;
        check(decide(c, true, false, false, 0, T + 50000, T, p) == Act::Hold && !c.parked_at,
              "a gate behind another closed gate of its queue holds and keeps no clock");
    }
    // The c8 case: a gate its queue has not reached (the queue is behind it, executing) holds at ANY age.
    {
        Clock c;
        bool held = true;
        for (uint64_t age : {0ull, 499ull, 501ull, 2999ull, 3001ull, 9999ull, 10001ull, 600000ull})
            held &= decide(c, false, false, false, 0, T + age, T, p) == Act::Hold && !c.parked_at;
        check(held, "an unparked gate of any age holds (no decision before its queue reached it; the c8 case)");
    }
    // Parked with an advancing producer closure: holds for ever (one simulated minute, the producer moves every 2.9 s).
    {
        Clock c;
        bool held = true;
        uint64_t moved = 0;
        for (uint64_t t = T; t < T + 60000; t += 10) {
            if ((t - T) % 2900 == 0) moved = t;
            held &= decide(c, false, false, true, moved, t, T - 100000, p) == Act::Hold;
        }
        check(held, "a parked gate whose producers keep moving holds indefinitely (SLOW, never ended)");
    }
    // Parked, nothing moves: no decision before the stall bound, then a classification; again only after `say`.
    {
        Clock c;
        check(decide(c, false, false, true, 0, T, T, p) == Act::Hold && c.parked_at == T && c.stall_since == T,
              "the stall clock starts when the gate is first seen parked (not at submission)");
        check(decide(c, false, false, true, 0, T + 2999, T, p) == Act::Hold, "no classification before XL_GATE_STALL_MS");
        check(decide(c, false, false, true, 0, T + 3000, T, p) == Act::Classify, "classified at XL_GATE_STALL_MS");
        check(!settle(c, Class::Slow, T + 3000, p), "SLOW does not end the process");
        check(decide(c, false, false, true, 0, T + 3001, T, p) == Act::Hold, "a SLOW stall is not classified every round");
        check(decide(c, false, false, true, 0, T + 8000, T, p) == Act::Classify, "a SLOW stall is looked at again after 5 s");
        check(!settle(c, Class::Slow, T + 8000, p) && !settle(c, Class::Slow, T + 600000, p),
              "SLOW never ends the process (TDR and DRED name a hung program)");
    }
    // A move of the closure restarts the clock (and a new classification is a new stall).
    {
        Clock c;
        decide(c, false, false, true, 0, T, T, p);
        decide(c, false, false, true, 0, T + 2500, T, p);
        check(decide(c, false, false, true, T + 2600, T + 2700, T, p) == Act::Hold && c.stall_since == T + 2600,
              "a producer that moved restarts the stall clock");
        check(decide(c, false, false, true, T + 2600, T + 5599, T, p) == Act::Hold &&
                  decide(c, false, false, true, T + 2600, T + 5600, T, p) == Act::Classify,
              "the restarted clock runs its full bound");
        check(decide(c, false, false, true, T + 900000, T + 5601, T, p) == Act::Hold && c.stall_since == T + 5601,
              "a move reported in the future is taken as now");
    }
    // STARVED by default (audit M1): said every 5 s, never ends the process, at any stall (a writer we cannot see, a
    // title thread that pauses for minutes).
    {
        Clock c;
        decide(c, false, false, true, 0, T, T, p);
        bool kept = decide(c, false, false, true, 0, T + 3000, T, p) == Act::Classify &&
                    !settle(c, Class::Starved, T + 3000, p);
        check(decide(c, false, false, true, 0, T + 7999, T, p) == Act::Hold, "STARVED is not said every round");
        for (uint64_t t = T + 8000; t <= T + 3600000; t += 5000)
            kept &= decide(c, false, false, true, 0, t, T, p) == Act::Classify && !settle(c, Class::Starved, t, p);
        check(kept, "STARVED (XL_GATE_STARVED_MS unset) is said every 5 s and never ends the process (an hour)");
    }
    // STARVED armed (XL_GATE_STARVED_MS=10000): kept at 3 s and 8 s, looked at again and ended at 10 s.
    {
        Policy armed = p;
        armed.starved = 10000;
        Clock c;
        decide(c, false, false, true, 0, T, T, armed);
        check(decide(c, false, false, true, 0, T + 3000, T, armed) == Act::Classify &&
                  !settle(c, Class::Starved, T + 3000, armed),
              "armed STARVED at 3 s does not end the process yet");
        check(decide(c, false, false, true, 0, T + 8000, T, armed) == Act::Classify &&
                  !settle(c, Class::Starved, T + 8000, armed),
              "armed STARVED is said again after 5 s and still kept at 8 s");
        check(decide(c, false, false, true, 0, T + 9999, T, armed) == Act::Hold, "armed STARVED: no look before 10 s");
        const Act at10 = decide(c, false, false, true, 0, T + 10000, T, armed);
        check(at10 == Act::Classify && settle(c, Class::Starved, T + 10000, armed), "armed STARVED ends at 10 s");
    }
    // CYCLE (audit S2): the first verdict does not end; a second look at least 1 s later that finds it again does.
    {
        Clock d;
        decide(d, false, false, true, 0, T, T, p);
        check(decide(d, false, false, true, 0, T + 3000, T, p) == Act::Classify && !settle(d, Class::Cycle, T + 3000, p),
              "a first CYCLE verdict does not end the process");
        check(decide(d, false, false, true, 0, T + 3999, T, p) == Act::Hold, "no second look before 1 s");
        check(decide(d, false, false, true, 0, T + 4000, T, p) == Act::Classify && settle(d, Class::Cycle, T + 4000, p),
              "CYCLE found again 1 s later ends the process");
        Clock e;   // the second look finds a way out: no end; a later CYCLE needs two looks again
        decide(e, false, false, true, 0, T, T, p);
        decide(e, false, false, true, 0, T + 3000, T, p);
        settle(e, Class::Cycle, T + 3000, p);
        const bool out = decide(e, false, false, true, 0, T + 4000, T, p) == Act::Classify &&
                         !settle(e, Class::Starved, T + 4000, p);
        const bool again = decide(e, false, false, true, 0, T + 9000, T, p) == Act::Classify &&
                           !settle(e, Class::Cycle, T + 9000, p);
        check(out && again, "a CYCLE not confirmed by the second look does not end; the next needs two looks again");
        Clock f;   // a move between the two looks: a new stall, the first verdict forgotten
        decide(f, false, false, true, 0, T, T, p);
        decide(f, false, false, true, 0, T + 3000, T, p);
        settle(f, Class::Cycle, T + 3000, p);
        check(decide(f, false, false, true, T + 3500, T + 3600, T, p) == Act::Hold && !f.cycle_at,
              "a move after a first CYCLE verdict forgets it");
    }
    // A second gate of the same queue inherits no age: it waits behind the first for 20 s, then is reached.
    {
        Clock first, second;
        decide(first, false, false, true, T, T, T, p);
        bool held = true;
        for (uint64_t t = T; t < T + 20000; t += 100) {
            decide(first, false, false, true, t, t, T, p);   // (its producer keeps moving)
            held &= decide(second, true, false, false, 0, t, T, p) == Act::Hold;
        }
        check(decide(first, false, true, true, 0, T + 20000, T, p) == Act::Open, "the first gate opens when satisfied");
        check(held && decide(second, false, false, false, 0, T + 20001, T, p) == Act::Hold,
              "the second gate held while blocked and until reached");
        check(decide(second, false, false, true, 0, T + 20050, T, p) == Act::Hold && second.stall_since == T + 20050,
              "a second gate of a queue starts its own clock when reached (no inherited age)");
        check(decide(second, false, false, true, 0, T + 23049, T, p) == Act::Hold, "and is not classified early");
    }
    // A clock that goes backwards gives no age.
    {
        Clock c;
        decide(c, false, false, true, 0, T + 5000, T, p);
        bool held = true;
        for (uint64_t now : {T + 4999, T, T - 10, 1ull, 0ull}) held &= decide(c, false, false, true, 0, now, T, p) == Act::Hold;
        check(held, "a clock that goes backwards gives no age (and no wrap-around)");
    }
    // The legacy control keeps the old rule exactly (its own behaviour is the negative control of xstest --sync).
    {
        Policy legacy = p;
        legacy.legacy = 500;
        Clock c;
        const bool old_rule = step(c, false, false, false, 0, T + 501, T, legacy) == Act::LateOpen &&
                              step(c, false, false, false, 0, T + 500, T, legacy) == Act::Hold &&
                              step(c, false, false, false, 0, T - 1, T, legacy) == Act::Hold &&
                              step(c, true, false, false, 0, T + 9999, T, legacy) == Act::Hold &&
                              step(c, false, true, false, 0, T + 9999, T, legacy) == Act::Open;
        check(old_rule, "XL_GATE_LEGACY_OPEN keeps the old open-after-timeout-since-submission rule (the control)");
    }

    // The wait-for graph.
    {
        Graph g;   // 2 queues: gate 0 (direct) waits for compute's write behind gate 1; gate 1 waits for direct's write
        edge(g, 0, Dep::Gate, 1);
        edge(g, 1, Dep::Gate, 0);
        check(graph_class(g, 0) == Class::Cycle && graph_class(g, 1) == Class::Cycle, "a 2-queue cycle is a CYCLE");
    }
    {
        Graph g;   // 3 queues
        edge(g, 0, Dep::Gate, 1);
        edge(g, 1, Dep::Gate, 2);
        edge(g, 2, Dep::Gate, 0);
        check(graph_class(g, 0) == Class::Cycle && graph_class(g, 2) == Class::Cycle, "a 3-queue cycle is a CYCLE");
        Graph h = g;   // the same, but one of them also has a producer that executes
        edge(h, 1, Dep::Executing);
        check(graph_class(h, 0) == Class::Slow, "a cycle with a running way out is SLOW");
        Graph d = g;
        edge(d, 2, Dep::Due);
        check(graph_class(d, 0) == Class::Slow, "a due write is progress (SLOW)");
    }
    {
        Graph g;   // a queue waiting for its own later write (writes after its gate): a self-cycle
        edge(g, 0, Dep::Gate, 0);
        check(graph_class(g, 0) == Class::Cycle, "a gate waiting for its own queue's later write is a CYCLE");
    }
    {
        Graph g;   // an unknown fence in the chain: 0 -> 1 -> (producer parked at a title fence)
        edge(g, 0, Dep::Gate, 1);
        edge(g, 1, Dep::Unknown);
        check(graph_class(g, 0) == Class::Starved, "an unknown fence in the chain is never a CYCLE");
        Graph h;   // a cycle plus an unknown producer of the start gate
        edge(h, 0, Dep::Gate, 1);
        edge(h, 0, Dep::Unknown);
        edge(h, 1, Dep::Gate, 0);
        check(graph_class(h, 0) == Class::Starved, "a cycle with an unknown way out is not a CYCLE");
        Graph m;   // more producers than kept: never a CYCLE
        edge(m, 0, Dep::Gate, 1);
        edge(m, 1, Dep::Gate, 0);
        m.more[1] = true;
        check(graph_class(m, 0) == Class::Starved, "a gate with producers beyond the kept ones is never a CYCLE");
    }
    {
        Graph g;   // no matching write at all
        g.gates = 1;
        check(graph_class(g, 0) == Class::Starved, "a gate nobody known writes is STARVED");
        Graph h;   // waits on a gate that waits on nothing known
        edge(h, 0, Dep::Gate, 1);
        h.gates = 2;
        check(graph_class(h, 0) == Class::Starved, "a gate behind a starved gate is STARVED");
        Graph x;
        edge(x, 0, Dep::Executing);
        check(graph_class(x, 0) == Class::Slow, "a producer that executes: SLOW");
        Graph bad;
        edge(bad, 0, Dep::Gate, 7);   // an index past the graph
        check(graph_class(bad, 0) == Class::Starved && classify(bad, 5) == Class::Starved,
              "indexes past the graph are unknown, never a CYCLE");
    }

    // The fences' history (I5, audit S4/N1).
    {
        History h;
        int f1, f2;
        h.begin();
        const bool fresh = h.track(&f1, 5, T) == T;   // new to the history: moved now
        h.commit();
        h.begin();
        const bool same = h.track(&f1, 5, T + 100) == T && h.track(&f1, 5, T + 100) == T;
        const bool other = h.track(&f2, 1, T + 100) == T + 100;
        h.commit();
        h.begin();
        const bool moved = h.track(&f1, 6, T + 200) == T + 200;
        h.commit();
        check(fresh && same && other && moved, "History: a fence moves when new or when its value changed, else keeps its time");
        h.begin();
        check(h.track(&f1, 6, T + 300) == T + 200 && !h.moved_since(T + 250) && h.moved_since(T + 200),
              "History: moved_since");
        h.reset();
        h.begin();
        check(h.track(&f1, 6, T + 400) == T + 400, "History: after a reset every fence is new");
        h.commit();
        History big;
        static int many[History::kFences + 3];
        big.begin();
        for (unsigned k = 0; k < History::kFences; ++k) big.track(&many[k], 0, T);
        big.commit();
        big.begin();
        bool still = true;
        for (unsigned k = 0; k < History::kFences; ++k) still &= big.track(&many[k], 0, T + 50) == T;
        const uint64_t past = big.track(&many[History::kFences], 0, T + 50);
        check(still && past == T + 50 && big.overflowed,
              "History: past 64 fences a fence counts as moving now (no stall proven from it, N1)");
    }
    // The closure walk (I5): the latest move over the gates reachable through producers parked at their gates.
    {
        // 0 -> 1 -> 2, 3 unreachable from 0; 2 -> 0 (a cycle back).
        const uint64_t own[4] = {10, 20, 30, 99};
        const unsigned succ_of[4][2] = {{1, 9}, {2, 9}, {0, 9}, {0, 9}};
        unsigned visits = 0;
        auto node = [&](unsigned i, uint8_t* succ, unsigned& n) -> uint64_t {
            ++visits;
            if (succ_of[i][0] != 9) succ[n++] = (uint8_t)succ_of[i][0];
            return own[i];
        };
        const uint64_t latest = closure_latest(0, 4, node);
        check(latest == 30 && visits == 3, "closure: the latest move over the reachable gates, each visited once");
        visits = 0;
        check(closure_latest(3, 4, node) == 99 && visits == 4, "closure: from 3 everything is reachable");
        visits = 0;
        check(closure_latest(7, 4, node) == 0 && visits == 0, "closure: a start past the nodes walks nothing");
        auto wild = [&](unsigned i, uint8_t* succ, unsigned& n) -> uint64_t {
            succ[n++] = 200;   // an index past the nodes is ignored
            return i;
        };
        check(closure_latest(1, 4, wild) == 1, "closure: successors past the nodes are ignored");
    }

    // Where a queue sits among its noted host Waits.
    {
        const WaitNote w[] = {{10, 4, 10, 0}, {20, 7, 15, 1}, {30, 9, 5, 2}};
        unsigned behind = 0;
        check(parked_at(w, 3, 5, &behind) == 1 && behind == 2, "the oldest unsatisfied Wait behind the completed point");
        check(parked_at(w, 3, 10, &behind) == -1 && behind == 0, "past every noted Wait: executing");
        check(parked_at(w, 3, 9) == 2, "a Wait whose progress equals the completed point is reached");
        check(parked_at(w, 0, 0) == -1, "nothing noted");
    }
}

int main(int argc, char** argv) {
    g_unsafe = argc == 2 && !std::strcmp(argv[1], "--unsafe");
    parts_tests();
    gate_tests();
    std::printf("sync_diag_test: %u checks, %u failures%s\n", checks, failures,
                g_unsafe ? " (unsafe control: the submission timer; failures expected)" : "");
    return failures ? 1 : 0;
}
