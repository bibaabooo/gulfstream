// d3d12_xs: the compile gate (host pipeline compiles bounded by count and by memory). Its own file because
// xs_pcache.cpp, which calls it, is also linked into pcache_test.
#include "xs.h"
#include "xs_cost.h"
#include "xs_meter.h"
#include "xs_pcache.h"

#include <psapi.h>

#include <algorithm>
#include <cstring>

namespace xs {

// ---- the compile gate ---------------------------------------------------------------------------------------------
// The driver's shader compiler (nvgpucomp64.dll on NVIDIA) runs on the thread that calls CreatePipelineState and takes
// working memory per compile from the process heap. Measured in the game (2026-11-30, README "Process commit,
// measured"): with four compiles in flight it held 10.5 GiB (9.1 heap + 1.4 VirtualAlloc) of the process's 30.2 GiB,
// the system's commit reached 64.4 of 65.6 GiB and the title stopped drawing; the memory goes back when the compiles
// end (0.13 GiB between them). Host pipelines themselves are cheap (8,367 alive: the user-mode driver holds 0.5 GiB).
// Ordinary compiles take 12-51 MiB; a few programs take 3.3 GiB each for minutes (two compute programs of 200 KB DXIL,
// two offline vertex pipelines with a 74 KB pixel stage ran for 194-236 s and did not end). So the gate budgets the
// COMPILER's memory, which the meter measures (xs_meter.cpp):
// - compiles run on XL_PIPELINE_COMPILES (default 4) at once, on twice as many compile threads (pipeline_host_async):
//   a compile held by the heavy lane does not count, so ordinary compiles go on beside it;
// - the heavy lane (xs_meter.cpp): one compile at a time may take more than XL_PIPELINE_COMPILE_LIGHT_MB (512) of
//   working memory; another one that would waits at its next allocation inside the compiler until the heavy one
//   ends (a watchdog lets it go if the heavy one makes no progress or frames stop). 0: no lane (the control);
// - a runaway: a compile whose working memory would pass XL_PIPELINE_COMPILE_HARD_MB (1024; 0: none) is parked for
//   good (xs_meter.cpp) and put on the cache's runaway list (xs_pcache.h): no later start compiles it, its pipeline
//   is a stand-in. Ordinary compiles take 12-51 MiB (measured), so the limit is 20x the largest of them;
// - one compile always runs; another starts only while (the working memory of the compiles in flight, or their
//   expectations if larger) + the new compile's expectation <= XL_PIPELINE_COMPILER_MB (default 4096). A compile's
//   expectation is the largest working memory measured so far for its kind (container graphics, compute, offline
//   vertex, offline mesh), XL_PIPELINE_COMPILE_GUESS_MB (512) before the first of its kind ends, never more than the
//   light limit (the lane holds every compile but one there);
// - and while the system's free commit minus that expectation stays over XL_PIPELINE_COMPILE_RESERVE_MB (8192), xmem
//   reports no commit pressure, and the process's commit that no ledger explains (process commit - graphics heaps -
//   xmem's title memory - the compiler's memory) has grown less than XL_PIPELINE_COMPILE_GROWTH_MB (4096) since the
//   first compile. The process's whole commit is not gated on: the title's own part grows past any such budget.
// - after a compile that took >= 256 MiB, when no compile runs, the process heap is compacted (the compiler's freed
//   blocks leave committed free space behind); XL_PIPELINE_HEAP_COMPACT=0 turns it off. Measured and logged.
// A pipeline a list binds while its compile is queued moves to the head of the queue (xs_pipeline.cpp).
namespace {
SRWLOCK g_gate_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_gate_cv = CONDITION_VARIABLE_INIT;
bool g_gate_ready;
uint32_t g_gate_in, g_gate_max_in, g_gate_limit, g_in_kind[4];
uint64_t g_compiler_budget, g_reserve, g_guess, g_first_commit, g_peak_commit, g_wait_ticks, g_compiles,
    g_waits[kGateVerdicts], g_peak_kind[4], g_seen_kind[4], g_compacts, g_compact_returned, g_compact_ticks,
    g_compile_heavy_since_compact, g_big_logged;
int64_t g_growth_limit, g_unexplained_first;
bool g_compact_on = true;
uint64_t (*g_known_commit)();
uint32_t (*g_pressure)();
const std::atomic<uint64_t>* g_frames;
uint64_t g_light, g_hard;
void (*g_replace_thread)();
thread_local pcache::Name t_name;
thread_local CompileNote t_note;
thread_local uint64_t t_gate_commit;
thread_local uint8_t t_kind;
struct Slow {
    uint64_t ticks;
    CompileNote note;
    uint64_t commit_before, commit_after;
    int64_t peak;
};
Slow g_slow[12];   // the slowest compiles, under g_gate_lock

uint64_t system_free_commit() {
    PERFORMANCE_INFORMATION pi{};
    pi.cb = sizeof pi;
    if (!GetPerformanceInfo(&pi, sizeof pi)) {
        return ~0ull;
    }
    return (uint64_t)(pi.CommitLimit - pi.CommitTotal) * pi.PageSize;
}

uint64_t private_commit() {
    PROCESS_MEMORY_COUNTERS_EX m{};
    m.cb = sizeof m;
    return GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&m, sizeof m) ? m.PrivateUsage : 0;
}

uint64_t env_mb(const wchar_t* name, uint64_t mb) {
    wchar_t value[24];
    return (GetEnvironmentVariableW(name, value, 24) ? (uint64_t)_wtoi64(value) : mb) << 20;
}

uint64_t expected(uint8_t kind) {
    const uint64_t e = g_seen_kind[kind & 3] ? g_peak_kind[kind & 3] : g_guess;
    return g_light ? (std::min)(e, g_light) : e;
}

int64_t unexplained(uint64_t commit) {
    const int64_t compiler = meter::compiler_metered() ? meter::compiler_bytes() : 0;
    return (int64_t)commit - (int64_t)(g_known_commit ? g_known_commit() : 0) - compiler;
}

// On the thread of a compile the meter parks (it never returns from there).
void on_park(int64_t bytes) {
    static const char* const kinds[4] = {"container graphics", "compute", "offline vertex", "offline mesh"};
    char what[300];
    _snprintf_s(what, sizeof what, _TRUNCATE, "%s, program key %016llx, DXIL %u + %u + %u bytes: over %.0f MiB of the "
                "host compiler's working memory", kinds[t_kind & 3], t_note.key, t_note.dxil[0], t_note.dxil[1],
                t_note.dxil[2], g_hard / 1048576.0);
    xl::log("d3d12_xs runaway host compile parked (%.0f MiB taken): %s; its pipeline stays a stand-in and no later start "
            "compiles it", bytes / 1048576.0, what);
    pcache::runaway_add(t_name, what);
    WakeAllConditionVariable(&g_gate_cv);   // it no longer counts at the gate
    if (g_replace_thread) g_replace_thread();
}

void init_locked() {
    if (g_gate_ready) return;
    g_gate_ready = true;
    wchar_t value[24];
    g_gate_limit = GetEnvironmentVariableW(L"XL_PIPELINE_COMPILES", value, 24) ? (uint32_t)_wtoi(value) : 4;
    g_gate_limit = g_gate_limit < 1 ? 1 : g_gate_limit > 32 ? 32 : g_gate_limit;
    g_compiler_budget = env_mb(L"XL_PIPELINE_COMPILER_MB", 4096);
    g_reserve = env_mb(L"XL_PIPELINE_COMPILE_RESERVE_MB", 8192);
    g_guess = env_mb(L"XL_PIPELINE_COMPILE_GUESS_MB", 512);
    g_growth_limit = (int64_t)env_mb(L"XL_PIPELINE_COMPILE_GROWTH_MB", 4096);
    g_compact_on = !(GetEnvironmentVariableW(L"XL_PIPELINE_HEAP_COMPACT", value, 24) && value[0] == L'0');
    g_light = env_mb(L"XL_PIPELINE_COMPILE_LIGHT_MB", 512);
    g_hard = env_mb(L"XL_PIPELINE_COMPILE_HARD_MB", 1024);
    meter::start(false);   // the compiler module (the module starts it at device creation; tests may not)
    meter::set_heavy_lane((int64_t)g_light, g_frames, (int64_t)g_hard, on_park);
    g_first_commit = private_commit();
    g_unexplained_first = unexplained(g_first_commit);
    xl::log("d3d12_xs compile gate: at most %u host pipeline compiles at once; more than one only while the shader "
            "compiler's memory (%s) and the expectations stay under %.2f GiB (a compile's expectation: the largest "
            "measured for its kind, %.2f GiB before the first), the system's free commit stays over %.2f GiB (now %.2f), "
            "the unexplained process commit grows less than %.2f GiB and xmem reports no pressure; one compile at a time "
            "may take more than %.0f MiB (0: no heavy lane); process commit %.2f GiB",
            g_gate_limit, meter::compiler_metered() ? "metered" : "NOT metered: no known compiler module",
            g_compiler_budget / 1073741824.0, g_guess / 1073741824.0, g_reserve / 1073741824.0,
            system_free_commit() / 1073741824.0, g_growth_limit / 1073741824.0, g_light / 1048576.0,
            g_first_commit / 1073741824.0);
}
}  // namespace

GateVerdict compile_gate_decide(const GateInputs& g) {
    if (g.in >= g.limit) return kGateCount;
    if (g.in == 0) return kGateAdmit;   // one compile always runs: the pool never stops
    if (g.pressure) return kGatePressure;
    if (g.metered && (std::max)(g.compiler_now, g.expected_in_flight) + g.expected_new > g.compiler_budget) return kGateCompiler;
    if (g.system_free < g.reserve + g.expected_new) return kGateCommit;
    if (g.growth > g.growth_limit) return kGateGrowth;
    return kGateAdmit;
}

void compile_gate_sources(uint64_t (*known_commit)(), uint32_t (*pressure)(), const std::atomic<uint64_t>* frames) {
    g_known_commit = known_commit;
    g_pressure = pressure;
    g_frames = frames;
}

void compile_note(const CompileNote& note) { t_note = note; }
void compile_gate_name(const pcache::Name& name) { t_name = name; }
void compile_gate_on_park(void (*replace_thread)()) { g_replace_thread = replace_thread; }

void compile_gate_enter() {
    const uint64_t from = __rdtsc();
    const uint8_t kind = t_note.kind & 3;
    AcquireSRWLockExclusive(&g_gate_lock);
    init_locked();
    uint8_t why = kGateAdmit;
    for (;;) {
        GateInputs g{};
        const uint32_t held = meter::waiting_now() + meter::parked_now();   // held or parked compiles do not count
        g.in = g_gate_in > held ? g_gate_in - held : 0;
        g.limit = g_gate_limit;
        if (g.in && g.in < g.limit) {   // the costly inputs only when they decide something
            g.metered = meter::compiler_metered();
            g.compiler_now = (uint64_t)(std::max)((int64_t)0, meter::working_bytes());
            for (unsigned k = 0; k < 4; k++) g.expected_in_flight += g_in_kind[k] * expected((uint8_t)k);
            g.expected_new = expected(kind);
            g.compiler_budget = g_compiler_budget;
            g.system_free = system_free_commit();
            g.reserve = g_reserve;
            g.growth = unexplained(private_commit()) - g_unexplained_first;
            g.growth_limit = g_growth_limit;
            g.pressure = g_pressure ? g_pressure() : 0;
        }
        const GateVerdict v = compile_gate_decide(g);
        if (v == kGateAdmit) break;
        if (why == kGateAdmit) why = v;   // the first reason this compile waited
        // Woken by a compile's end; memory falls and the lane holds compiles as they proceed: look every 50 ms.
        SleepConditionVariableSRW(&g_gate_cv, &g_gate_lock, 50, 0);
    }
    g_gate_in++;
    g_in_kind[kind]++;
    g_gate_max_in = (std::max)(g_gate_max_in, g_gate_in);
    if (why != kGateAdmit) {
        g_waits[why]++;
        g_wait_ticks += __rdtsc() - from;
    }
    ReleaseSRWLockExclusive(&g_gate_lock);
    t_kind = kind;
    meter::compile_begin(t_note.key, kind);
    t_gate_commit = private_commit();
}

void compile_gate_leave(uint64_t ticks, bool ok) {
    const uint64_t after = private_commit();
    const int64_t peak = meter::thread_peak();
    meter::compile_end();
    bool compact = false;
    AcquireSRWLockExclusive(&g_gate_lock);
    g_gate_in--;
    g_in_kind[t_kind]--;
    g_compiles++;
    g_peak_commit = (std::max)(g_peak_commit, (std::max)(after, t_gate_commit));
    if (meter::compiler_metered()) {
        // the kind's expectation: the largest working memory measured (a first measurement replaces the guess)
        g_peak_kind[t_kind] = g_seen_kind[t_kind] ? (std::max)(g_peak_kind[t_kind], (uint64_t)(std::max)(peak, (int64_t)0))
                                                  : (uint64_t)(std::max)(peak, (int64_t)0);
        g_seen_kind[t_kind]++;
    }
    if (peak >= (256ll << 20)) g_compile_heavy_since_compact++;
    if (g_compact_on && g_gate_in == 0 && g_compile_heavy_since_compact) {
        g_compile_heavy_since_compact = 0;
        compact = true;
    }
    if (ok) {
        Slow* least = &g_slow[0];
        for (Slow& s : g_slow) {
            if (s.ticks < least->ticks) least = &s;
        }
        if (ticks > least->ticks) *least = Slow{ticks, t_note, t_gate_commit, after, peak};
    }
    const bool log_big = peak >= (1ll << 30) && g_big_logged < 64 && ++g_big_logged;
    ReleaseSRWLockExclusive(&g_gate_lock);
    WakeAllConditionVariable(&g_gate_cv);
    if (log_big) {
        static const char* const kinds[4] = {"container graphics", "compute", "offline vertex", "offline mesh"};
        xl::log("d3d12_xs large host compile: %.2f GiB of the shader compiler's memory, %.1f ms, %s, key %016llx, DXIL "
                "%u + %u + %u bytes (native code %u + %u bytes)", peak / 1073741824.0, tsc_ms(ticks), kinds[t_kind],
                t_note.key, t_note.dxil[0], t_note.dxil[1], t_note.dxil[2], t_note.native[0], t_note.native[1]);
    }
    if (compact) {
        // The compiler's freed blocks stay committed in the process heap; this hands them back. On the compile thread,
        // with no compile running; the heap's lock is held for its duration (measured below).
        const uint64_t before = private_commit(), from = __rdtsc();
        HeapCompact(GetProcessHeap(), 0);
        const uint64_t took = __rdtsc() - from, now = private_commit();
        AcquireSRWLockExclusive(&g_gate_lock);
        g_compacts++;
        g_compact_ticks += took;
        g_compact_returned += before > now ? before - now : 0;
        ReleaseSRWLockExclusive(&g_gate_lock);
    }
    t_note = CompileNote{};
}

void compile_gate_counters(GateCounters* out) {
    AcquireSRWLockShared(&g_gate_lock);
    out->compiles = g_compiles;
    memcpy(out->waits, g_waits, sizeof g_waits);
    for (unsigned k = 0; k < 4; k++) {
        out->expected[k] = g_gate_ready ? expected((uint8_t)k) : 0;
        out->peak_seen[k] = g_peak_kind[k];
    }
    out->compacts = g_compacts;
    out->compact_returned = g_compact_returned;
    out->max_in = g_gate_max_in;
    out->metered = meter::compiler_metered();
    ReleaseSRWLockShared(&g_gate_lock);
    meter::LaneCounters lane{};
    meter::lane_counters(&lane);
    out->heavy_compiles = lane.heavy_compiles;
    out->lane_waits = lane.waits;
}

void compile_gate_log() {
    AcquireSRWLockShared(&g_gate_lock);
    xl::log("d3d12_xs compile gate: %llu host compiles, at most %u at once (limit %u); compiles that waited for the "
            "count %llu, the compiler's memory %llu, the system's commit %llu, unexplained growth %llu, pressure %llu "
            "(%.0f ms in all); largest compiler memory per compile by kind (container graphics / compute / offline "
            "vertex / offline mesh): %.0f / %.0f / %.0f / %.0f MiB (%llu / %llu / %llu / %llu compiles); compiler holds "
            "%.0f MiB now; heap compactions %llu returned %.0f MiB in %.1f ms; system free commit %.2f GiB; process "
            "commit %.2f GiB at the first compile, peak seen %.2f, now %.2f GiB",
            g_compiles, g_gate_max_in, g_gate_limit, g_waits[kGateCount], g_waits[kGateCompiler], g_waits[kGateCommit],
            g_waits[kGateGrowth], g_waits[kGatePressure], tsc_ms(g_wait_ticks), g_peak_kind[0] / 1048576.0,
            g_peak_kind[1] / 1048576.0, g_peak_kind[2] / 1048576.0, g_peak_kind[3] / 1048576.0, g_seen_kind[0],
            g_seen_kind[1], g_seen_kind[2], g_seen_kind[3], meter::compiler_bytes() / 1048576.0, g_compacts,
            g_compact_returned / 1048576.0, tsc_ms(g_compact_ticks), system_free_commit() / 1073741824.0,
            g_first_commit / 1073741824.0, g_peak_commit / 1073741824.0, private_commit() / 1073741824.0);
    Slow sorted[12];
    memcpy(sorted, g_slow, sizeof sorted);
    ReleaseSRWLockShared(&g_gate_lock);
    meter::LaneCounters lane{};
    meter::lane_counters(&lane);
    xl::log("d3d12_xs heavy lane: %llu compiles took more than %.0f MiB (one at a time), %llu waits for the heavy one "
            "(%.1f s in all, %u waiting now), let go by the watchdog: %llu (the heavy one made no progress), %llu "
            "(frames stopped); runaway compiles parked at %.0f MiB: %llu (%u now, %.2f GiB held)",
            lane.heavy_compiles, g_light / 1048576.0, lane.waits, lane.wait_ms / 1000.0, lane.waiting_now,
            lane.watchdog_owner, lane.watchdog_frames, g_hard / 1048576.0, lane.parked, meter::parked_now(),
            meter::parked_bytes() / 1073741824.0);
    std::sort(sorted, sorted + 12, [](const Slow& a, const Slow& b) { return a.ticks > b.ticks; });
    static const char* const kinds[4] = {"container graphics", "compute", "offline vertex", "offline mesh"};
    for (const Slow& s : sorted) {
        if (!s.ticks) continue;
        xl::log("d3d12_xs slow host compile: %.1f ms, %s, key %016llx, DXIL %u + %u + %u bytes (native code %u + %u "
                "bytes), the compiler's memory %.0f MiB, process commit %.2f -> %.2f GiB",
                tsc_ms(s.ticks), kinds[s.note.kind & 3], s.note.key, s.note.dxil[0], s.note.dxil[1], s.note.dxil[2],
                s.note.native[0], s.note.native[1], s.peak / 1048576.0, s.commit_before / 1073741824.0,
                s.commit_after / 1073741824.0);
    }
}

}  // namespace xs
