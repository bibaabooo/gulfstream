// xlrt.dll, part 5: the title's Sleep(ms), with the console's precision.
//
// Found 2026-11-29 (branch sound): the title's audio mixer thread paces itself with Sleep: mix one block, Sleep(n ms)
// (title+0x43AE2A8; the spatial render thread sleeps a computed time too, title+0x43ADDE6). On the console Sleep(n)
// returns after about n ms. On this PC a process that did not ask for a finer timer gets the host's default timer
// resolution of 15.6 ms: every Sleep(1..15) takes 15.6 ms (or 31.2), the mixer produces a third of the blocks the
// device takes, and the render thread fills the other passes with silence: the sound is chopped into 10 ms pieces
// with 20 ms holes. Measured with the sleep trace below and the recording (xlrt_audio.cpp): README "Audio".
//
// What is done: the title's Sleep import is replaced. Sleep(0) and Sleep(INFINITE) are passed on as they are; any
// other Sleep(n) waits on a high-resolution waitable timer of the calling thread (CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
// one per thread that sleeps, closed when the thread ends) for n ms. That gives the console's semantics to this
// process only, without raising the timer interrupt rate of the whole system as timeBeginPeriod(1) would, and with
// sub-millisecond rather than 1-2 ms precision.
//
//   GULFSTREAM_SLEEP=host       the host's Sleep unchanged (for A/B measurements)
//   GULFSTREAM_SLEEP_TRACE=1    every 10 s, per calling site in the title: calls, mean asked, mean and longest slept
// Cost: one timer set and one wait per Sleep(n), the same kernel transitions as the host's Sleep.
#define XLRT_BUILD
#include "xlrt.h"
#include "xl.h"
#include <atomic>

namespace {

bool g_precise = true;
bool g_trace = false;
LARGE_INTEGER g_freq{};
ULONG_PTR g_title = 0;
std::atomic<long long> g_next_report{0};
std::atomic<unsigned long long> g_precise_calls{0}, g_timer_failures{0};

struct Site {
    std::atomic<ULONG_PTR> at{0};
    std::atomic<unsigned long long> calls{0}, asked_us{0}, slept_us{0}, longest_us{0};
};
constexpr int kSites = 64;
Site g_sites[kSites];

long long now_ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

Site* site(ULONG_PTR at) {
    for (Site& s : g_sites) {
        ULONG_PTR seen = s.at.load(std::memory_order_acquire);
        if (seen == at) return &s;
        if (seen == 0) {
            ULONG_PTR empty = 0;
            if (s.at.compare_exchange_strong(empty, at) || empty == at) return &s;
        }
    }
    return nullptr;
}

void report() {
    for (Site& s : g_sites) {
        ULONG_PTR at = s.at.load();
        unsigned long long n = s.calls.load();
        if (!at || !n) continue;
        xl::log("sleep trace: title+%#llx: %llu calls, asked %.2f ms, slept %.2f ms on average, longest %.2f ms (%s)",
                (unsigned long long)(at - g_title), n, s.asked_us.load() / 1000.0 / n, s.slept_us.load() / 1000.0 / n,
                s.longest_us.load() / 1000.0, g_precise ? "precise" : "host's Sleep");
    }
}

struct ThreadTimer {
    HANDLE timer = nullptr;
    ~ThreadTimer() {
        if (timer) CloseHandle(timer);
    }
};
thread_local ThreadTimer t_timer;

void precise_sleep(DWORD ms) {
    if (!t_timer.timer) {
        t_timer.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    LARGE_INTEGER due;
    due.QuadPart = -LONGLONG(ms) * 10000;  // relative, 100 ns
    if (t_timer.timer && SetWaitableTimer(t_timer.timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(t_timer.timer, INFINITE);
        g_precise_calls++;
        return;
    }
    if (++g_timer_failures <= 4) xl::log("sleep: no high-resolution timer (error %lu): the host's Sleep", GetLastError());
    Sleep(ms);
}

void WINAPI hook_Sleep(DWORD ms) {
    if (!g_trace) {
        if (g_precise && ms != 0 && ms != INFINITE) precise_sleep(ms);
        else Sleep(ms);
        return;
    }
    ULONG_PTR caller = ULONG_PTR(_ReturnAddress());
    long long t0 = now_ticks();
    if (g_precise && ms != 0 && ms != INFINITE) precise_sleep(ms);
    else Sleep(ms);
    long long t1 = now_ticks();
    unsigned long long us = (unsigned long long)((t1 - t0) * 1000000 / g_freq.QuadPart);
    if (Site* s = site(caller)) {
        s->calls++;
        s->asked_us += ms == INFINITE ? 0 : ms * 1000ull;
        s->slept_us += us;
        unsigned long long longest = s->longest_us.load();
        while (us > longest && !s->longest_us.compare_exchange_weak(longest, us)) {}
    }
    long long next = g_next_report.load();
    if (t1 >= next && g_next_report.compare_exchange_strong(next, t1 + 10 * g_freq.QuadPart)) report();
}

}  // namespace

// Called by XlrtStart: reads the switches; returns the replacement of the title's Sleep.
void* xlrt_sleep_start() {
    QueryPerformanceFrequency(&g_freq);
    g_title = ULONG_PTR(GetModuleHandleW(nullptr));
    g_next_report = now_ticks() + 10 * g_freq.QuadPart;
    wchar_t value[16] = L"";
    if (GetEnvironmentVariableW(L"GULFSTREAM_SLEEP", value, 16) && !_wcsicmp(value, L"host")) g_precise = false;
    value[0] = 0;
    if (GetEnvironmentVariableW(L"GULFSTREAM_SLEEP_TRACE", value, 16) && value[0] == L'1') g_trace = true;
    xl::log("sleep: the title's Sleep(n) %s%s", g_precise ? "waits n ms on a high-resolution timer (the console's precision)" : "is the host's (GULFSTREAM_SLEEP=host)",
            g_trace ? "; traced per call site every 10 s" : "");
    return reinterpret_cast<void*>(hook_Sleep);
}

void xlrt_sleep_report() {
    xl::log("sleep: %llu precise sleeps, %llu without a timer", g_precise_calls.load(), g_timer_failures.load());
    if (g_trace) report();
}
