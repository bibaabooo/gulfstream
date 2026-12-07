// Memory guard of xlaunch (2026-12-03, after a world run started on a full machine).
//
// Why: at 22:50 on 2026-12-03 a world run (xlaunch, ~8 GiB of commit itself) started while the user was playing a game
// and other jobs ran. System commit reached 65.8 of 66.7 GiB, the GPU paged, and the driver reset 17 times (TDR), which
// also ended the user's game. The GPU slots (gpuslots.h) bound how many jobs run, not how much memory is left.
//
// So xlaunch (the game run only; gpurun's other jobs are not checked) starts the title only when
//   commit headroom (CommitLimit - CommitTotal)      >= XL_MIN_COMMIT_HEADROOM_GB (default 14: the run's ~8 GiB + margin)
//   local video memory budget (DXGI, LOCAL segment)  >= XL_MIN_VRAM_BUDGET_GB     (default 12; the RTX 5080 has 16 GB)
// and otherwise waits (one reading every 10 s, each one printed with its reason) up to XL_MEM_WAIT_SECONDS (default 900),
// then exits with kMemExitShort without starting the title. A limit of 0 turns that check off. Fail closed: a value
// that cannot be read counts as short (unless its check is off). Available physical memory is printed, not checked.
// The check comes after the GPU slot and the game-run lock (a game run before this one has given its memory back by
// then); the slot and the lock are held while it waits. Under `gpurun --max-seconds` the wait is registered like a
// game-run lock wait (gpuslots.h, "Game-run lock waits"): gpurun's kill clock stands still meanwhile.
// `xlaunch --mem-check` prints the reading and the decision and exits (0 or kMemExitShort) without a slot or a title.
// During the run (a thread of xlaunch, one reading of system commit a second; nothing in the title's process):
// commit headroom below kMemCriticalGiB for kMemCriticalMs in a row is logged loudly (and again every minute while it
// lasts); XL_MEM_ABORT=1 then ends the run the way the --seconds limit does (exit reports, then the end of the
// process), with exit code kMemExitAborted.
// The decisions (mem_verdict, MemCritical) are pure functions of their numbers: memguard_test.cpp feeds them.
#pragma once
#include <windows.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <cwchar>
#include <string>

constexpr int kMemExitShort = 5;     // xlaunch: not started, memory short for XL_MEM_WAIT_SECONDS
constexpr int kMemExitAborted = 6;   // xlaunch: run ended because commit stayed critical (XL_MEM_ABORT=1)
constexpr double kMemCriticalGiB = 2.0;
constexpr ULONGLONG kMemCriticalMs = 10000;
constexpr ULONGLONG kMemCriticalRepeatMs = 60000;

struct MemReading {
    bool commit_known = false;
    double commit_total_gib = 0, commit_limit_gib = 0, commit_headroom_gib = 0;
    bool phys_known = false;
    double phys_avail_gib = 0;
    bool vram_known = false;
    double vram_budget_gib = 0, vram_usage_gib = 0, vram_dedicated_gib = 0;
    std::wstring adapter;
};

struct MemLimits {
    double min_commit_headroom_gib = 14.0;  // 0: no commit check
    double min_vram_budget_gib = 12.0;      // 0: no video memory check
    DWORD wait_seconds = 900;
    bool abort_on_critical = false;
};

struct MemVerdict {
    bool ok = false;
    std::wstring why;  // empty when ok
};

// The start decision. Pure: only the numbers given.
inline MemVerdict mem_verdict(const MemReading& r, const MemLimits& l) {
    MemVerdict v;
    wchar_t part[160];
    if (l.min_commit_headroom_gib > 0) {
        if (!r.commit_known) {
            v.why += L"system commit could not be read; ";
        } else if (!(r.commit_headroom_gib >= l.min_commit_headroom_gib)) {
            swprintf_s(part, L"commit headroom %.1f GiB < %.1f GiB (XL_MIN_COMMIT_HEADROOM_GB); ", r.commit_headroom_gib,
                       l.min_commit_headroom_gib);
            v.why += part;
        }
    }
    if (l.min_vram_budget_gib > 0) {
        if (!r.vram_known) {
            v.why += L"the GPU's local memory budget could not be read; ";
        } else if (!(r.vram_budget_gib >= l.min_vram_budget_gib)) {
            swprintf_s(part, L"GPU local budget %.1f GiB < %.1f GiB (XL_MIN_VRAM_BUDGET_GB); ", r.vram_budget_gib,
                       l.min_vram_budget_gib);
            v.why += part;
        }
    }
    if (v.why.size() >= 2) v.why.resize(v.why.size() - 2);
    v.ok = v.why.empty();
    return v;
}

// During the run: commit headroom below kMemCriticalGiB for kMemCriticalMs in a row. Pure: readings and times are given.
// update() says what to do with this reading.
struct MemCritical {
    enum Event { None, Critical, StillCritical, Recovered };
    bool below = false, reported = false;
    ULONGLONG since = 0, last_report = 0;
    Event update(bool known, double headroom_gib, ULONGLONG now_ms) {
        // An unreadable reading changes nothing (neither starts nor ends a critical stretch).
        if (!known) return None;
        if (headroom_gib >= kMemCriticalGiB) {
            const bool was = reported;
            below = reported = false;
            return was ? Recovered : None;
        }
        if (!below) {
            below = true;
            since = now_ms;
        }
        if (now_ms - since < kMemCriticalMs) return None;
        if (!reported) {
            reported = true;
            last_report = now_ms;
            return Critical;
        }
        if (now_ms - last_report >= kMemCriticalRepeatMs) {
            last_report = now_ms;
            return StillCritical;
        }
        return None;
    }
};

// A number from the environment (decimal, e.g. 14 or 7.5); `fallback` when unset or not a number >= 0.
inline double mem_env_number(const wchar_t* name, double fallback) {
    wchar_t text[32];
    const DWORD n = GetEnvironmentVariableW(name, text, 32);
    if (!n || n >= 32) return fallback;
    wchar_t* end = nullptr;
    const double v = wcstod(text, &end);
    return (end != text && v >= 0) ? v : fallback;
}

inline MemLimits mem_limits_from_env() {
    MemLimits l;
    // XL_MIN_COMMIT_HEADROOM_GB: commit headroom (CommitLimit - CommitTotal) xlaunch needs to start the title (default 14);
    // 0: no check.
    l.min_commit_headroom_gib = mem_env_number(L"XL_MIN_COMMIT_HEADROOM_GB", l.min_commit_headroom_gib);
    // XL_MIN_VRAM_BUDGET_GB: DXGI local-segment budget of the high-performance adapter xlaunch needs (default 12); 0: no check.
    l.min_vram_budget_gib = mem_env_number(L"XL_MIN_VRAM_BUDGET_GB", l.min_vram_budget_gib);
    // XL_MEM_WAIT_SECONDS: how long xlaunch waits for memory before it gives up (default 900, at most 86400; exit 5,
    // title not started). 0: no wait, a short reading ends xlaunch at once.
    const double wait = mem_env_number(L"XL_MEM_WAIT_SECONDS", l.wait_seconds);
    l.wait_seconds = DWORD(wait < 86400 ? wait : 86400);
    // XL_MEM_ABORT=1: a run whose commit headroom stays below 2 GiB for 10 s is ended (exit 6); default: only logged.
    wchar_t abort[4] = L"";
    l.abort_on_critical = GetEnvironmentVariableW(L"XL_MEM_ABORT", abort, 4) == 1 && abort[0] == L'1';
    return l;
}

constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;

// Commit and physical memory only (cheap: for the polls during the run).
inline void mem_read_system(MemReading& r) {
    MEMORYSTATUSEX m{sizeof m};
    if (GlobalMemoryStatusEx(&m)) {
        // ullTotalPageFile is the commit limit, ullAvailPageFile what is left of it (CommitLimit - CommitTotal).
        r.commit_known = true;
        r.commit_limit_gib = m.ullTotalPageFile / kGiB;
        r.commit_headroom_gib = m.ullAvailPageFile / kGiB;
        r.commit_total_gib = (m.ullTotalPageFile - m.ullAvailPageFile) / kGiB;
        r.phys_known = true;
        r.phys_avail_gib = m.ullAvailPhys / kGiB;
    }
}

// The local (dedicated) video memory budget DXGI gives this process on the adapter the graphics module uses
// (DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, as d3d12_xs). dxgi.dll is loaded from System32 on the first reading and stays
// loaded in xlaunch's own process (never unloaded: a wait may read every 10 s, and unloading DXGI is not something to
// rely on); the factory and adapter are released after each reading: no device, no GPU work.
inline void mem_read_vram(MemReading& r) {
    static HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dxgi) return;
    using Create = HRESULT(WINAPI*)(REFIID, void**);
    auto create = reinterpret_cast<Create>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    IDXGIFactory6* factory = nullptr;
    if (create && SUCCEEDED(create(__uuidof(IDXGIFactory6), reinterpret_cast<void**>(&factory)))) {
        IDXGIAdapter3* adapter = nullptr;
        if (SUCCEEDED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter3),
                                                          reinterpret_cast<void**>(&adapter)))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                r.adapter = desc.Description;
                r.vram_dedicated_gib = desc.DedicatedVideoMemory / kGiB;
            }
            if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                r.vram_known = true;
                r.vram_budget_gib = info.Budget / kGiB;
                r.vram_usage_gib = info.CurrentUsage / kGiB;
            }
            adapter->Release();
        }
        factory->Release();
    }
}

inline MemReading mem_read() {
    MemReading r;
    mem_read_system(r);
    mem_read_vram(r);
    return r;
}

// One line: commit, physical, video memory and the limits.
inline std::wstring mem_line(const MemReading& r, const MemLimits& l) {
    wchar_t line[512];
    wchar_t commit[128] = L"commit unknown", phys[64] = L"available physical unknown", vram[192] = L"GPU local budget unknown";
    if (r.commit_known)
        swprintf_s(commit, L"commit %.1f of %.1f GiB (headroom %.1f, needs %.1f)", r.commit_total_gib, r.commit_limit_gib,
                   r.commit_headroom_gib, l.min_commit_headroom_gib);
    if (r.phys_known) swprintf_s(phys, L"available physical %.1f GiB", r.phys_avail_gib);
    if (r.vram_known)
        swprintf_s(vram, L"GPU local budget %.1f GiB of %.1f (needs %.1f; %s)", r.vram_budget_gib, r.vram_dedicated_gib,
                   l.min_vram_budget_gib, r.adapter.c_str());
    swprintf_s(line, L"memory: %s, %s, %s", commit, phys, vram);
    return line;
}

// xlaunch's watch during the run: a thread of xlaunch's own (the title's process is not touched: no per-frame work, no
// code in the title) that wakes once a second, reads system commit (GlobalMemoryStatusEx, a few microseconds), says a
// critical stretch loudly on stdout (xlaunch's output is the run's record) and, with XL_MEM_ABORT=1, sets `ended`, on
// which xlaunch's run wait wakes. start() before the run, stop() after it; ended_run() says whether the guard ended it.
struct MemWatch {
    MemLimits limits;
    MemCritical critical;
    HANDLE ended = nullptr;  // manual reset: the run is to end (XL_MEM_ABORT=1 and a critical stretch)
    HANDLE quit = nullptr;   // manual reset: stop() asks the thread to return
    HANDLE thread = nullptr;

    void tick(ULONGLONG now) {
        MemReading r;
        mem_read_system(r);
        const MemCritical::Event e = critical.update(r.commit_known, r.commit_headroom_gib, now);
        if (e == MemCritical::Critical || e == MemCritical::StillCritical) {
            wprintf(L"!!! MEMORY CRITICAL: commit headroom %.2f GiB has stayed below %.0f GiB for %llu s (commit %.1f of %.1f GiB, "
                    L"available physical %.1f GiB): the GPU pages and the driver may reset. %s\n",
                    r.commit_headroom_gib, kMemCriticalGiB, (now - critical.since) / 1000, r.commit_total_gib,
                    r.commit_limit_gib, r.phys_avail_gib,
                    limits.abort_on_critical ? L"XL_MEM_ABORT=1: ending the run" : L"Not ended (XL_MEM_ABORT=1 would end it)");
            fflush(stdout);
            if (limits.abort_on_critical) SetEvent(ended);
        } else if (e == MemCritical::Recovered) {
            wprintf(L"memory: commit headroom back at %.1f GiB\n", r.commit_headroom_gib);
            fflush(stdout);
        }
    }
    static DWORD WINAPI loop(void* self) {
        MemWatch& w = *static_cast<MemWatch*>(self);
        while (WaitForSingleObject(w.quit, 1000) == WAIT_TIMEOUT) {
            w.tick(GetTickCount64());
            if (WaitForSingleObject(w.ended, 0) == WAIT_OBJECT_0) break;  // asked once; nothing more to watch
        }
        return 0;
    }
    // False when the watch could not be set up (then the run is not watched; said on stdout). Called once.
    bool start() {
        ended = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (ended && quit) thread = CreateThread(nullptr, 0, loop, this, 0, nullptr);   // default stack: it formats with wprintf (audit M3)
        if (!thread) {
            wprintf(L"!!! memory guard: the in-run watch could not start (%lu): commit is NOT watched during this run\n",
                    GetLastError());
            fflush(stdout);
        }
        return thread != nullptr;
    }
    void stop() {
        if (thread) {
            SetEvent(quit);
            WaitForSingleObject(thread, INFINITE);
            CloseHandle(thread);
            thread = nullptr;
        }
    }
    bool ended_run() const { return ended && WaitForSingleObject(ended, 0) == WAIT_OBJECT_0; }

    MemWatch() = default;
    MemWatch(const MemWatch&) = delete;  // the thread holds `this`
    MemWatch& operator=(const MemWatch&) = delete;
    ~MemWatch() {
        stop();
        if (ended) CloseHandle(ended);
        if (quit) CloseHandle(quit);
    }
};
