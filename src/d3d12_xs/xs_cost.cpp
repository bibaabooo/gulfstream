// d3d12_xs: the per-call cost table (see xs_cost.h).
#include "xs_cost.h"
#include "xs_todo.h"

namespace xs {

bool g_timing = true;
bool g_world_profile;
static ThreadCost* g_threads;
static SRWLOCK g_threads_lock = SRWLOCK_INIT;
static uint64_t g_tsc_start, g_qpc_start, g_qpc_frequency, g_frames_reported;

static uint64_t qpc() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)now.QuadPart;
}

void cost_init() {
    wchar_t value[8];
    // XL_WORLD_PROFILE=1 selects per-thread cycle accounting and per-program GPU timestamps.
    g_world_profile = GetEnvironmentVariableW(L"XL_WORLD_PROFILE", value, 8) && value[0] == L'1';
    if (GetEnvironmentVariableW(L"XL_D3D_TIMING", value, 8) && value[0] == L'0') {
        g_timing = false;
    }
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    g_qpc_frequency = (uint64_t)frequency.QuadPart;
    g_tsc_start = __rdtsc();
    g_qpc_start = qpc();
}

// One record per thread that ever called a table function: 82 KiB, from the system, kept for the process (threads
// of a title's job system live as long as it does; the records of ended threads keep their totals for the report).
ThreadCost* thread_cost_new() {
    ThreadCost* cost = (ThreadCost*)VirtualAlloc(nullptr, sizeof(ThreadCost), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    cost->thread = GetCurrentThreadId();
    AcquireSRWLockExclusive(&g_threads_lock);
    cost->next = g_threads;
    g_threads = cost;
    ReleaseSRWLockExclusive(&g_threads_lock);
    return cost;
}

double tsc_ms(uint64_t ticks) {
    uint64_t all = __rdtsc() - g_tsc_start, elapsed = qpc() - g_qpc_start;
    if (!all || !elapsed || !g_qpc_frequency) {
        return ticks / 3.0e6;
    }
    return (double)ticks * ((double)elapsed * 1e3 / (double)g_qpc_frequency / (double)all);
}

void log_costs(const char* why) {
    if (!g_timing) {
        return;
    }
    // Ticks to nanoseconds: the counter's rate over the time since start (no calibration loop at start-up).
    uint64_t ticks = __rdtsc() - g_tsc_start, elapsed = qpc() - g_qpc_start;
    if (!elapsed || !ticks) {
        return;
    }
    double ns_per_tick = (double)elapsed * 1e9 / (double)g_qpc_frequency / (double)ticks;
    uint64_t frames_now = counters.frames.load();
    uint64_t frames = frames_now - g_frames_reported;
    g_frames_reported = frames_now;
    AcquireSRWLockShared(&g_threads_lock);
    for (ThreadCost* cost = g_threads; cost; cost = cost->next) {
        struct Row { int table, slot; uint64_t ticks, calls; };
        Row top[8]{};
        uint64_t all_ticks = 0, all_calls = 0;
        for (int t = 0; t < kCostTables; t++) {
            for (int s = 0; s < kCostSlots; s++) {
                ThreadCost::Slot now = cost->slot[t][s];   // the owner may be adding: a slightly old value is fine
                uint64_t d_ticks = now.ticks - cost->reported[t][s].ticks;
                uint64_t d_calls = now.calls - cost->reported[t][s].calls;
                cost->reported[t][s] = now;
                if (!d_calls) {
                    continue;
                }
                all_ticks += d_ticks;
                all_calls += d_calls;
                Row row{t, s, d_ticks, d_calls};
                for (Row& r : top) {   // insertion into the eight costliest
                    if (row.ticks > r.ticks) {
                        std::swap(row, r);
                    }
                }
            }
        }
        if (!all_calls) {
            continue;
        }
        char line[1000];
        int n = _snprintf_s(line, sizeof line, _TRUNCATE,
                            "d3d12_xs cost (%s) thread %lu: %llu calls, %.3f ms in our functions over %llu frames", why,
                            cost->thread, all_calls, all_ticks * ns_per_tick / 1e6, frames);
        if (frames) {
            n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " = %.1f us and %.0f calls per frame",
                             all_ticks * ns_per_tick / 1e3 / frames, (double)all_calls / frames);
        }
        n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, "; costliest:");
        for (const Row& r : top) {
            if (r.calls) {
                const TodoTable& names = todo_tables[r.table];
                n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " %s %llu x %.0f ns",
                                 names.names && (size_t)r.slot < names.count ? names.names[r.slot] : "?", r.calls,
                                 r.ticks * ns_per_tick / r.calls);
            }
        }
        xl::log("%s", line);
    }
    ReleaseSRWLockShared(&g_threads_lock);
}

}  // namespace xs
