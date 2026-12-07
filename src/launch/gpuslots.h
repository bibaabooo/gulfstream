// GPU job slots shared by gpurun and xlaunch: at most kGpuSlots GPU jobs (game runs, tests, benches, probes, censuses,
// warm-ups) at once on this PC, whichever worktree or agent starts them.
//
// Why: on 2026-12-01 at 20:49 four agents ran GPU work at once; the driver reset the GPU ~130 times in 5 s and Windows
// stopped with bugcheck 0x119 (VIDEO_SCHEDULER_INTERNAL_ERROR). The user allowed two jobs at once (same evening) and
// three on 2026-12-02 (one bluescreen in three days; build.cmd now holds a slot only for its test phase).
//
// Each slot is a named mutex, so a process that dies frees its slot (abandoned mutex; a semaphore would leak it).
// Order everywhere: slot first, then xlaunch's game-run lock (`Local\gulfstream-game-run`), so the two never deadlock.
// GULFSTREAM_GPU_SLOT_HELD=1: a parent (gpurun) holds the slot for this whole process tree; children take none.
// The two safety invariants (at most kGpuSlots jobs; an exclusive job alone) rest on the slot mutexes ONLY: a job runs
// only while it owns one slot mutex (an exclusive job: all of them). Nothing below (gate, helper thread, backfill,
// bounds table, game-run lock waits, ledger) ever lets a process run without owning its slot; those parts only decide
// WHEN a process tries for a slot. Fail closed: a slot object or the gate that cannot be created, or a wait on them that
// fails (WAIT_FAILED), means no slot and no run (gpurun 125, xlaunch 2).
//
// Ledger (2026-12-03): the mutexes cannot say who holds or waits for them, so every process that takes slots here keeps
// a small text file <ledger>\<pid>.txt (state, exclusive, wait start, slot taken, declared hold bound, working
// directory, command line, label), rewritten on each state change (write <pid>.tmp, then rename over) and deleted on
// exit (gpu_slots_release, atexit, console Ctrl+C/close). A killed process leaves its file behind: readers (gpurun
// --status) check that the pid is alive AND has the recorded creation time (pid reuse) and ignore/delete it otherwise.
// <ledger> is machine-wide (since gpuq2, 2026-12-03): XL_GPU_LEDGER, else %ProgramData%\gulfstream-gpu, created with an
// ACL that lets every local user create/change/delete FILES in it but not delete or replace the folder itself, so jobs
// of other Windows users (Codex runs as CodexSandboxOffline) are listed too. A folder that is a reparse point
// (junction) is never used. When it cannot be created or written: the old %LOCALAPPDATA%\gulfstream-gpu, which gpurun
// --status still reads as well. The ledger is information only: no slot decision ever reads it.
//
// Backfill (gpuq2, 2026-12-03). Before: once an exclusive job held the gate, every new job queued behind it, so one
// long running job left two slots idle for 30+ min. Now, like an HPC scheduler's backfill: a job that declares how
// long it holds its slot at most (hold_ms; gpurun --max-seconds, enforced by killing the job tree) may take a FREE slot
// while an exclusive job waits, if it releases it no later than the running holders of the other slots declared they
// release theirs. Rule, decided under the table lock (taken FIRST: no slot is held while waiting for it), while the
// candidate owns the free slot it then took (timeout 0):
//   T = max(now, declared release time of every OTHER slot's holder); the candidate keeps its slot iff every other
//   slot is free or has a VALID declared release time > now, and now + hold_ms <= T. Otherwise it gives the slot
//   back at once and keeps waiting behind the gate. A holder without a declared bound (xlaunch alone, gpurun without
//   --max-seconds, binaries older than gpuq2) or past its declared time makes backfill impossible.
// What the exclusive job is promised: it starts no later than the latest release time DECLARED by the holders running
// when it arrived, NOT "without delay": backfillers may keep a slot busy up to that horizon even when the declared job
// has really ended much earlier. The horizon does not grow through admissions (an admission must end before the other
// slots' latest declared end; a backfiller that later waits for the game-run lock runs past its own bound and therefore
// re-declares no end, so nothing is admitted against it: AUDIT2-fable F1), and gpurun lowers its own declared end as soon as its job tree has ended (gpu_bound_lower), so nothing is
// admitted against a bound that is already moot.
// The memory wait (memguard, xlaunch's start check; train103 audit M4): it pauses the bound exactly like the game-run
// lock wait (one off-clock registration covers both), so a backfilled world run that waits for commit headroom or VRAM
// budget can overrun its admission horizon by up to XL_MEM_WAIT_SECONDS (default 900 s, at most 86,400 s), and the
// exclusive job's start can slip by that much. A waiting xlaunch also holds the game-run lock meanwhile, so game runs
// queued behind it wait for its memory wait first.
// Queue position (audit B1): a bounded waiter does not poll the gate. A helper thread waits for the gate INFINITE (FIFO
// with every other waiter, like an unbounded job) and gives it back at once; meanwhile the main thread tries to
// backfill on arrival and every 2 s until the helper has passed. A bounded job never falls behind later arrivals.
// Declared release times live in a small shared table (one record per slot) with one "bound" mutex per slot. A holder
// of slot i that declares a bound writes record i AND takes bound mutex i in one step under the table lock, keeps
// bound mutex i at most while it holds slot i, and releases it before the slot. So record i is valid exactly while
// bound mutex i is owned by a live process, and that process owns slot i: a reader (under the table lock) that can take
// bound mutex i at once knows record i is stale (holder ended, was killed: abandoned, or withdrew it) and then probes
// slot i itself (timeout 0; given back at once): free, or held by a job without a bound. The holder may change its
// record while it holds slot i, always under the table lock: lower it (job tree ended), withdraw it (release bound
// mutex i: from then on it looks unbounded; gpurun does this while its job waits for xlaunch's game-run lock) and
// declare it again (the wait is over). Every probe and every table step waits with timeout 0 (table lock: 5 s), so no
// step can deadlock with the slot/gate waits. Exclusive jobs never backfill and stay FIFO among themselves on the gate
// as before. Errors in the bounds table only ever mean "no backfill" or "this holder looks unbounded"; never more jobs.
//
// Game-run lock waits (audit B2a). A world run under `gpurun --max-seconds` holds its slot (gpurun's) while xlaunch
// waits for `Local\gulfstream-game-run` behind another game. That wait is not GPU work and can last a whole other run, so
// it must neither count against the bound nor leave a declared end that is no longer true. gpurun (with a bound)
// creates a small table `Local\<ns>-lockwait-<pid>` and names it in GULFSTREAM_GPU_LOCKWAIT; an xlaunch with an inherited
// slot registers there (pid + creation time) while it waits for the lock (gpu_lockwait_begin/end). gpurun polls the
// table every 250 ms (only processes alive and in its job count): while one waits, its kill clock stands still and its
// declared end is withdrawn; when the wait is over, the clock goes on and the remaining bound is declared again.
// A nested gpurun forwards the wait to the outer one's table. The slot is held throughout; nothing changes for slots.
// xlaunch's memory guard (memguard.h) registers its wait for memory the same way: also not GPU work.
#pragma once
#include <windows.h>
#include <sddl.h>
#include <cstdio>
#include <cstdlib>
#include <string>

#pragma comment(lib, "advapi32.lib")

constexpr int kGpuSlots = 3;
// gpurun adds this to --max-seconds plus its cool-down to get the hold bound (killing the job tree, the 1.5 s wait for
// the driver's event records, the event query).
constexpr ULONGLONG kGpuHoldSlackS = 15;
// After the job tree has ended, gpurun releases the slot within this (1.5 s wait for the driver's records + the event
// query) plus a possible cool-down: its declared end is lowered to that (gpu_bound_lower).
constexpr ULONGLONG kGpuTeardownMs = 6000;

// Name of the slot mutexes, the gate, the bounds table and the ledger folder. Only a TEST build (gpuq_test.cmd builds
// gpurun into a scratch folder to exercise the queue without touching the real one) defines another value; shipped
// binaries never do.
#ifndef XL_GPU_SLOT_NS
#define XL_GPU_SLOT_NS L"gulfstream-gpu"
#endif

// Test builds only (gpuq_test.cmd defines XL_GPU_SLOT_TEST_HOOKS): XL_GPU_TEST_FAIL=wait makes the slot wait fail
// (WAIT_FAILED), =gate makes the gate object missing. Both must end in "no slot, no run".
#ifdef XL_GPU_SLOT_TEST_HOOKS
inline bool gpu_test_fail(const wchar_t* what) {
    wchar_t v[16] = L"";
    return GetEnvironmentVariableW(L"XL_GPU_TEST_FAIL", v, 16) && !wcscmp(v, what);
}
#else
inline bool gpu_test_fail(const wchar_t*) { return false; }
#endif

// The slot index a wait returned (signalled or abandoned), -1 for anything else (timeout, WAIT_FAILED).
inline int gpu_wait_index(DWORD r) {
    if (r - WAIT_OBJECT_0 < DWORD(kGpuSlots)) return int(r - WAIT_OBJECT_0);
    if (r >= WAIT_ABANDONED_0 && r < WAIT_ABANDONED_0 + kGpuSlots) return int(r - WAIT_ABANDONED_0);
    return -1;
}

struct GpuBoundRecord {
    ULONGLONG release_ms;  // GetTickCount64() by which the holder of this slot releases it (valid only, see above)
    DWORD pid;             // information
    DWORD reserved;
};

// The bounds table and its mutexes (see "Backfill" at the top).
struct GpuBounds {
    HANDLE lock = nullptr, map = nullptr, bound[kGpuSlots]{};
    GpuBoundRecord* rec = nullptr;
    bool open() {
        lock = CreateMutexW(nullptr, FALSE, L"Local\\" XL_GPU_SLOT_NS L"-bounds-lock");
        map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(GpuBoundRecord) * kGpuSlots,
                                 L"Local\\" XL_GPU_SLOT_NS L"-bounds");
        if (map) rec = static_cast<GpuBoundRecord*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0));
        bool ok = lock && rec;
        for (int i = 0; i < kGpuSlots; ++i) {
            wchar_t name[64];
            swprintf_s(name, L"Local\\" XL_GPU_SLOT_NS L"-bound-%d", i);
            bound[i] = CreateMutexW(nullptr, FALSE, name);
            ok = ok && bound[i];
        }
        if (!ok) close();
        return ok;
    }
    bool is_open() const { return rec != nullptr; }
    void close() {
        if (rec) UnmapViewOfFile(rec);
        if (map) CloseHandle(map);
        if (lock) CloseHandle(lock);
        for (HANDLE& b : bound)
            if (b) CloseHandle(b);
        *this = {};
    }
    bool enter() {
        DWORD r = WaitForSingleObject(lock, 5000);
        return r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;  // abandoned: the records' validity never needs the lock's owner
    }
    void leave() { ReleaseMutex(lock); }
    // Owned at once (free, or abandoned by a holder that died): true, and the caller owns it now.
    static bool take_now(HANDLE h, DWORD ms = 0) {
        DWORD r = WaitForSingleObject(h, ms);
        return r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
    }
    // Under the lock, while owning slot i: declare that this process releases slot i by release_ms. False: the bound
    // mutex could not be taken (its previous owner is still dying): then this holder simply looks unbounded.
    bool declare(int i, ULONGLONG release_ms) {
        if (i < 0 || i >= kGpuSlots) return false;
        rec[i] = {release_ms, GetCurrentProcessId(), 0};
        return take_now(bound[i], 200);
    }
    // Under the lock, while owning slot `mine` (just taken): the latest declared release time of the other slots'
    // holders, at least now; 0 when one of them is held without a valid bound (or past it): nothing may backfill.
    ULONGLONG others_release(const HANDLE* slot, int mine, ULONGLONG now) {
        ULONGLONG t = now;
        for (int j = 0; j < kGpuSlots; ++j) {
            if (j == mine) continue;
            DWORD r = WaitForSingleObject(bound[j], 0);
            if (r == WAIT_TIMEOUT) {  // a live holder of slot j declared its release time
                if (rec[j].release_ms <= now) return 0;  // overdue: unknown
                if (rec[j].release_ms > t) t = rec[j].release_ms;
                continue;
            }
            if (r != WAIT_OBJECT_0 && r != WAIT_ABANDONED) return 0;
            ReleaseMutex(bound[j]);  // no valid record: is slot j free?
            if (!take_now(slot[j])) return 0;  // held by a job without a bound
            ReleaseMutex(slot[j]);  // free (owned for a moment: the count of owned slots never exceeds kGpuSlots)
        }
        return t;
    }
};

struct GpuSlots {
    HANDLE held[kGpuSlots]{};
    int count = 0;
    int slot = -1;  // the slot held when count == 1 (for the ledger); -1 with every slot (exclusive) or none
    bool backfilled = false;  // took a free slot while an exclusive job waited (see "Backfill" at the top)
    bool bound_owned = false;  // owns bounds.bound[slot]: its declared release time is valid
    GpuBounds bounds;  // open while this process holds one slot with a bound (it may declare, lower, withdraw)
};

inline ULONGLONG gpu_filetime_now() {
    FILETIME f;
    GetSystemTimeAsFileTime(&f);
    return (ULONGLONG(f.dwHighDateTime) << 32) | f.dwLowDateTime;
}

inline std::wstring gpu_env_path(const wchar_t* var) {
    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(var, base, MAX_PATH);
    return n && n < MAX_PATH ? std::wstring(base) : std::wstring();
}

// The ledger folder of the old, per-user place (still read by gpurun --status, and the fallback for writing).
inline std::wstring gpu_ledger_dir_local() {
    std::wstring base = gpu_env_path(L"LOCALAPPDATA");
    return base.empty() ? base : base + L"\\" XL_GPU_SLOT_NS;
}

// The machine-wide ledger folder: XL_GPU_LEDGER, else %ProgramData%\gulfstream-gpu.
inline std::wstring gpu_ledger_dir_shared() {
    std::wstring dir = gpu_env_path(L"XL_GPU_LEDGER");
    if (!dir.empty()) return dir;
    std::wstring base = gpu_env_path(L"ProgramData");
    return base.empty() ? base : base + L"\\" XL_GPU_SLOT_NS;
}

// A real folder, not a junction or other reparse point (another user could swap an empty shared folder for one; files
// would then be written, and --status would delete stale ones, wherever it points).
inline bool gpu_ledger_dir_plain(const std::wstring& dir) {
    const DWORD a = GetFileAttributesW(dir.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
}

// Creates the shared folder (if it is missing) so that every local user may create, change and delete FILES in it but
// not delete the folder itself (the inherited ACEs of %ProgramData% give Users no DELETE on it either):
// SYSTEM and Administrators full; Users and Authenticated Users on the folder: list, add files, read (no DELETE, no
// DELETE_CHILD); on files (inherit-only): modify incl. DELETE, so stale records stay removable; the creator of a file full.
// A folder created by an older gpurun keeps its old ACL (it granted DELETE on the folder too).
inline bool gpu_ledger_dir_create_shared(const std::wstring& dir) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, FALSE};
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;0x1201bf;;;BU)(A;;0x1201bf;;;AU)(A;OIIO;0x1301bf;;;BU)"
            L"(A;OIIO;0x1301bf;;;AU)(A;OIIO;FA;;;CO)",
            SDDL_REVISION_1, &sd, nullptr))
        sa.lpSecurityDescriptor = sd;
    bool ok = CreateDirectoryW(dir.c_str(), &sa) || GetLastError() == ERROR_ALREADY_EXISTS;
    if (sd) LocalFree(sd);
    return ok && gpu_ledger_dir_plain(dir);
}

inline std::string gpu_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), out.data(), n, nullptr, nullptr);
    return out;
}

// One line, at most `max` characters (a ledger line must not break the key=value format).
inline std::wstring gpu_one_line(std::wstring s, size_t max) {
    for (wchar_t& c : s)
        if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
    if (s.size() > max) s.resize(max);
    return s;
}

struct GpuLedger {
    SRWLOCK lock = SRWLOCK_INIT;
    bool active = false;
    bool hooks = false;
    std::wstring path, tmp;
    std::string fixed;  // the lines that never change
    ULONGLONG wait_since = 0, taken_at = 0;  // FILETIME (UTC, 100 ns)
    ULONGLONG release_by = 0;  // FILETIME of the VALID declared release time; 0: none (no bound, or withdrawn)
};
inline GpuLedger g_gpu_ledger;

// Writes the ledger file with a new state (no-op when no ledger is open or it was already ended).
inline void gpu_ledger_state(const wchar_t* state) {
    GpuLedger& l = g_gpu_ledger;
    AcquireSRWLockExclusive(&l.lock);
    if (l.active) {
        char times[160];
        // release_by: FILETIME by which the slot is given back (the valid declared bound); 0: none.
        sprintf_s(times, "wait_since=%llu\r\ntaken_at=%llu\r\nrelease_by=%llu\r\n", l.wait_since, l.taken_at,
                  l.taken_at ? l.release_by : 0ull);
        std::string text = l.fixed + times + "state=" + gpu_utf8(state) + "\r\n";
        HANDLE f = CreateFileW(l.tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD wrote = 0;
            bool ok = WriteFile(f, text.data(), (DWORD)text.size(), &wrote, nullptr) && wrote == text.size();
            CloseHandle(f);
            if (!ok || !MoveFileExW(l.tmp.c_str(), l.path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(l.tmp.c_str());
        }
    }
    ReleaseSRWLockExclusive(&l.lock);
}

// The declared release time for the ledger (GetTickCount64 value; 0: none). Written with the next state.
inline void gpu_ledger_release_at(ULONGLONG tick) {
    ULONGLONG ft = 0;
    if (tick) {
        const ULONGLONG now = GetTickCount64();
        ft = gpu_filetime_now() + (tick > now ? (tick - now) * 10000 : 0);
    }
    AcquireSRWLockExclusive(&g_gpu_ledger.lock);
    g_gpu_ledger.release_by = ft;
    ReleaseSRWLockExclusive(&g_gpu_ledger.lock);
}

inline void gpu_ledger_end() {
    GpuLedger& l = g_gpu_ledger;
    AcquireSRWLockExclusive(&l.lock);
    if (l.active) {
        DeleteFileW(l.path.c_str());
        DeleteFileW(l.tmp.c_str());
        l.active = false;
    }
    ReleaseSRWLockExclusive(&l.lock);
}

inline void gpu_ledger_at_exit() { gpu_ledger_end(); }
// Ctrl+C, Ctrl+Break, console closed, logoff, shutdown: remove the file, then let the default handling (ExitProcess)
// go on exactly as before.
inline BOOL WINAPI gpu_ledger_on_ctrl(DWORD) {
    gpu_ledger_end();
    return FALSE;
}

// A file can be created in dir (the shared folder may exist with an ACL that does not let this user write).
inline bool gpu_ledger_dir_writable(const std::wstring& tmp) {
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    CloseHandle(f);
    DeleteFileW(tmp.c_str());
    return true;
}

inline void gpu_ledger_begin(const wchar_t* who, bool exclusive, const wchar_t* label, ULONGLONG hold_ms) {
    GpuLedger& l = g_gpu_ledger;
    const DWORD pid = GetCurrentProcessId();
    const std::wstring name = L"\\" + std::to_wstring(pid);
    std::wstring dir = gpu_ledger_dir_shared();
    if (dir.empty() || !gpu_ledger_dir_create_shared(dir) || !gpu_ledger_dir_writable(dir + name + L".tmp")) {
        dir = gpu_ledger_dir_local();
        if (dir.empty()) return;
        CreateDirectoryW(dir.c_str(), nullptr);  // exists already: fine
    }
    FILETIME created{}, x1, x2, x3;
    GetProcessTimes(GetCurrentProcess(), &created, &x1, &x2, &x3);
    wchar_t cwd[MAX_PATH * 2] = L"";
    GetCurrentDirectoryW(MAX_PATH * 2, cwd);
    wchar_t user[128] = L"";
    DWORD user_n = 128;
    GetUserNameW(user, &user_n);
    char head[160];
    sprintf_s(head, "pid=%lu\r\ncreated=%llu\r\nexclusive=%d\r\nhold_ms=%llu\r\n", pid,
              (ULONGLONG(created.dwHighDateTime) << 32) | created.dwLowDateTime, exclusive ? 1 : 0, hold_ms);
    AcquireSRWLockExclusive(&l.lock);
    l.path = dir + name + L".txt";
    l.tmp = dir + name + L".tmp";
    l.fixed = std::string(head) + "tool=" + gpu_utf8(who) + "\r\nuser=" + gpu_utf8(gpu_one_line(user, 100)) +
              "\r\ncwd=" + gpu_utf8(gpu_one_line(cwd, 400)) +
              "\r\nlabel=" + gpu_utf8(gpu_one_line(label ? label : L"", 200)) +
              "\r\ncommand=" + gpu_utf8(gpu_one_line(GetCommandLineW(), 400)) + "\r\n";
    l.wait_since = gpu_filetime_now();
    l.taken_at = 0;
    l.release_by = 0;
    l.active = true;
    const bool hook = !l.hooks;
    l.hooks = true;
    ReleaseSRWLockExclusive(&l.lock);
    if (hook) {
        atexit(gpu_ledger_at_exit);
        SetConsoleCtrlHandler(gpu_ledger_on_ctrl, TRUE);
    }
}

// "holding slot N" / "holding every slot (exclusive)", optionally with a note.
inline std::wstring gpu_holding(const GpuSlots& s, const wchar_t* note = nullptr) {
    std::wstring t = s.slot >= 0 ? L"holding slot " + std::to_wstring(s.slot) : std::wstring(L"holding every slot (exclusive)");
    if (s.backfilled) t += L" (backfilled while an exclusive job waits)";
    if (note) t += std::wstring(L", ") + note;
    return t;
}

inline bool gpu_slot_inherited() {
    wchar_t v[4] = L"";
    return GetEnvironmentVariableW(L"GULFSTREAM_GPU_SLOT_HELD", v, 4) && v[0] == L'1';
}

// The slot wait (test builds can make it fail: XL_GPU_TEST_FAIL=wait).
inline DWORD gpu_wait_slots(const HANDLE* h, bool all, DWORD ms) {
    if (gpu_test_fail(L"wait")) {
        HANDLE bad[kGpuSlots];
        for (int i = 0; i < kGpuSlots; ++i) bad[i] = i == 1 ? nullptr : h[i];  // null: ERROR_INVALID_HANDLE
        return WaitForMultipleObjects(kGpuSlots, bad, all, ms);
    }
    return WaitForMultipleObjects(kGpuSlots, h, all, ms);
}

// Backfill attempt (see the top): under the table lock (taken first), takes a free slot (timeout 0) and keeps it only
// if hold_ms fits before the other slots' declared release times; then its own release time is declared in the same
// step. Returns the slot or -1.
inline int gpu_try_backfill(GpuSlots& s, const HANDLE* h, ULONGLONG hold_ms) {
    if (!s.bounds.enter()) return -1;
    const int i = gpu_wait_index(gpu_wait_slots(h, false, 0));
    bool keep = false;
    if (i >= 0) {
        const ULONGLONG now = GetTickCount64(), t = s.bounds.others_release(h, i, now);
        keep = t && now + hold_ms <= t;
        if (keep) s.bound_owned = s.bounds.declare(i, now + hold_ms);
        if (keep && s.bound_owned) gpu_ledger_release_at(now + hold_ms);
        if (!keep) ReleaseMutex(h[i]);  // before the lock is given up
    }
    s.bounds.leave();
    return keep ? i : -1;
}

// The gate pass of a bounded waiter (audit B1): a helper thread waits for the gate INFINITE, so this process keeps its
// FIFO place among the gate's waiters, and gives it back at once. Shared by the helper and the caller (refs).
struct GpuGatePass {
    HANDLE gate = nullptr, passed = nullptr;  // the helper's own handles
    volatile LONG refs = 2, ok = 0;
    void unref() {
        if (InterlockedDecrement(&refs)) return;
        if (gate) CloseHandle(gate);
        if (passed) CloseHandle(passed);
        delete this;
    }
};

inline DWORD WINAPI gpu_gate_pass_thread(void* p) {
    auto* g = static_cast<GpuGatePass*>(p);
    const DWORD r = WaitForSingleObject(g->gate, INFINITE);
    if (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED) {
        ReleaseMutex(g->gate);  // passed: exactly what a non-exclusive job does
        InterlockedExchange(&g->ok, 1);
    }
    SetEvent(g->passed);
    g->unref();
    return 0;
}

// A bounded non-exclusive job queued behind the gate: >= 0 the slot it backfilled; -1 the gate was passed (not owned by
// this thread now: wait for a slot as usual); -2 a wait failed (no slot: do not run). After a backfill the helper stays
// blocked on the gate and passes it later harmlessly (or ends with the process).
inline int gpu_gate_pass_or_backfill(GpuSlots& s, HANDLE gate, const HANDLE* h, ULONGLONG hold_ms) {
    auto* g = new GpuGatePass;
    HANDLE me = GetCurrentProcess();
    HANDLE passed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE thread = nullptr;
    if (passed && DuplicateHandle(me, gate, me, &g->gate, 0, FALSE, DUPLICATE_SAME_ACCESS) &&
        DuplicateHandle(me, passed, me, &g->passed, 0, FALSE, DUPLICATE_SAME_ACCESS))
        thread = CreateThread(nullptr, 64 * 1024, gpu_gate_pass_thread, g, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread) {  // no helper: wait for the gate here (keeps the FIFO place, no backfill)
        g->unref(), g->unref();
        if (passed) CloseHandle(passed);
        const DWORD r = WaitForSingleObject(gate, INFINITE);
        if (r != WAIT_OBJECT_0 && r != WAIT_ABANDONED) return -2;
        ReleaseMutex(gate);
        return -1;
    }
    CloseHandle(thread);
    int result = -2;
    for (;;) {
        const int slot = gpu_try_backfill(s, h, hold_ms);  // on arrival, then every 2 s
        if (slot >= 0) { result = slot; break; }
        const DWORD w = WaitForSingleObject(passed, 2000);
        if (w == WAIT_TIMEOUT) continue;
        result = w == WAIT_OBJECT_0 && g->ok ? -1 : -2;
        break;
    }
    CloseHandle(passed);
    g->unref();
    return result;
}

// exclusive: take every slot (for runs that deliberately reproduce GPU hangs). Returns false when the slot objects or
// the gate cannot be created or a wait fails: then this process holds no slot and must not run its job.
// Sets GULFSTREAM_GPU_SLOT_HELD=1 for the processes this one starts afterwards.
// label: shown by gpurun --status (may be null). Opens this process's ledger entry (see the top of this file).
// hold_ms: the longest this process holds the slot after taking it, ENFORCED by the caller (gpurun --max-seconds kills
// the job tree); 0: no bound. A bound lets a non-exclusive job backfill and lets later jobs backfill behind it.
inline bool gpu_slots_acquire(GpuSlots& s, bool exclusive, const wchar_t* who, const wchar_t* label = nullptr,
                              ULONGLONG hold_ms = 0) {
    s = {};
    gpu_ledger_begin(who, exclusive, label, hold_ms);
    HANDLE h[kGpuSlots]{};
    HANDLE gate = nullptr;
    bool gate_owned = false;
    auto fail = [&](const wchar_t* what, DWORD err) {
        fwprintf(stderr, L"%ls: %ls failed (%lu): no GPU slot\n", who, what, err);
        if (gate_owned) ReleaseMutex(gate);
        if (gate) CloseHandle(gate);
        for (HANDLE& x : h)
            if (x) CloseHandle(x);
        s.bounds.close();
        s = {};
        gpu_ledger_end();
        return false;
    };
    for (int i = 0; i < kGpuSlots; ++i) {
        wchar_t name[64];
        swprintf_s(name, L"Local\\" XL_GPU_SLOT_NS L"-slot-%d", i);
        h[i] = CreateMutexW(nullptr, FALSE, name);
        if (!h[i]) return fail(L"CreateMutex(slot)", GetLastError());
    }
    // Right of way for exclusive jobs: an exclusive job holds the gate while it waits for every slot; others pass
    // the gate (take and give back at once) before they wait for a slot, so they queue behind it instead of taking
    // each slot the moment it frees (an exclusive job starved for 13+ minutes on 2026-12-01 without this).
    // A bounded job queued behind the gate passes it through a helper thread and tries to backfill meanwhile.
    gate = gpu_test_fail(L"gate") ? nullptr : CreateMutexW(nullptr, FALSE, L"Local\\" XL_GPU_SLOT_NS L"-gate");
    if (!gate) return fail(L"CreateMutex(gate)", GetLastError());
    const bool bounded = hold_ms && !exclusive && s.bounds.open();  // not openable: behaves as without a bound
    int backfill = -1;
    DWORD g = WaitForSingleObject(gate, 0);
    bool through = false;  // the helper passed the gate for us, or a backfill made it moot
    if (g == WAIT_TIMEOUT) {
        gpu_ledger_state(bounded ? L"queued behind an exclusive job (gate); backfills when a slot is free and its bound fits"
                                 : L"queued behind an exclusive job (gate)");
        wprintf(L"%ls: an exclusive GPU job is waiting for the slots: queued behind it%ls\n", who,
                bounded ? L" (backfills if its --max-seconds fits)" : L"");
        fflush(stdout);
        if (bounded) {
            backfill = gpu_gate_pass_or_backfill(s, gate, h, hold_ms);
            if (backfill == -2) return fail(L"waiting for the gate", GetLastError());
            through = true;
        } else {
            g = WaitForSingleObject(gate, INFINITE);
        }
    }
    if (!through) {
        if (g != WAIT_OBJECT_0 && g != WAIT_ABANDONED) return fail(L"waiting for the gate", GetLastError());
        gate_owned = true;
        if (!exclusive) {  // passed: queued behind every exclusive job ahead of us
            ReleaseMutex(gate);
            gate_owned = false;
        }
    }
    DWORD r = backfill >= 0 ? WAIT_OBJECT_0 + backfill : gpu_wait_slots(h, exclusive, 0);
    if (r == WAIT_TIMEOUT) {
        gpu_ledger_state(exclusive ? L"waiting for every slot (exclusive, holds the gate)" : L"waiting for a slot");
        wprintf(L"%ls: %ls: waiting\n", who, exclusive ? L"needs every GPU slot" : L"all GPU slots are taken");
        fflush(stdout);
        ULONGLONG t0 = GetTickCount64();
        r = gpu_wait_slots(h, exclusive, INFINITE);
        if (gpu_wait_index(r) >= 0) {
            wprintf(L"%ls: GPU slot taken after %.0f s\n", who, (GetTickCount64() - t0) / 1000.0);
            fflush(stdout);
        }
    }
    // Wait-all: WAIT_OBJECT_0..+n-1 or WAIT_ABANDONED_0..+n-1 mean every slot is ours; anything else (WAIT_FAILED)
    // means none is (a failed wait takes nothing).
    const int index = gpu_wait_index(r);
    if (index < 0) return fail(L"waiting for the GPU slots", GetLastError());
    if (gate_owned) {  // exclusive: every slot is ours now, the others may queue for slots again
        ReleaseMutex(gate);
        gate_owned = false;
    }
    CloseHandle(gate);
    if (exclusive) {
        for (int i = 0; i < kGpuSlots; ++i) s.held[s.count++] = h[i];
    } else {
        for (int i = 0; i < kGpuSlots; ++i) {
            if (i == index) s.held[s.count++] = h[i];
            else CloseHandle(h[i]);
        }
        s.slot = index;
        s.backfilled = backfill >= 0;
        if (bounded && !s.backfilled && s.bounds.enter()) {  // declare the release time for later backfill decisions
            const ULONGLONG release = GetTickCount64() + hold_ms;
            s.bound_owned = s.bounds.declare(s.slot, release);
            s.bounds.leave();
            if (s.bound_owned) gpu_ledger_release_at(release);
        }
    }
    SetEnvironmentVariableW(L"GULFSTREAM_GPU_SLOT_HELD", L"1");
    AcquireSRWLockExclusive(&g_gpu_ledger.lock);
    g_gpu_ledger.taken_at = gpu_filetime_now();
    ReleaseSRWLockExclusive(&g_gpu_ledger.lock);
    gpu_ledger_state(gpu_holding(s).c_str());
    return true;
}

// The holder's own declared release time (see "Backfill" at the top); each a no-op without one slot and a bounds table.
// Withdraw: from now on this holder looks unbounded (nothing backfills against it).
inline void gpu_bound_withdraw(GpuSlots& s) {
    if (!s.bound_owned) return;
    const bool locked = s.bounds.enter();  // without the lock too: giving up the record only makes readers stricter
    ReleaseMutex(s.bounds.bound[s.slot]);
    s.bound_owned = false;
    if (locked) s.bounds.leave();
    gpu_ledger_release_at(0);
}
// Declare (again) after a withdrawal: releases slot s.slot by release_ms.
inline void gpu_bound_declare(GpuSlots& s, ULONGLONG release_ms) {
    if (s.bound_owned || !s.bounds.is_open() || s.slot < 0 || !s.bounds.enter()) return;
    s.bound_owned = s.bounds.declare(s.slot, release_ms);
    s.bounds.leave();
    if (s.bound_owned) gpu_ledger_release_at(release_ms);
}
// Lower (never raise) the valid declared release time, e.g. when the job tree has ended.
inline void gpu_bound_lower(GpuSlots& s, ULONGLONG release_ms) {
    if (!s.bound_owned || !s.bounds.enter()) return;
    GpuBoundRecord& rec = s.bounds.rec[s.slot];
    const bool lower = release_ms < rec.release_ms;
    if (lower) rec.release_ms = release_ms;
    s.bounds.leave();
    if (lower) gpu_ledger_release_at(release_ms);
}

inline void gpu_slots_release(GpuSlots& s) {
    gpu_ledger_end();  // first: the file never names a slot this process no longer holds
    if (s.bound_owned) ReleaseMutex(s.bounds.bound[s.slot]);  // before the slot: the record is invalid from here on
    s.bounds.close();
    for (int i = 0; i < s.count; ++i) {
        ReleaseMutex(s.held[i]);
        CloseHandle(s.held[i]);
    }
    s = {};
}

// Game-run lock waits inside a bounded gpurun job (see the top). One entry per waiting process.
struct GpuLockWaitTable {
    struct Entry {
        volatile LONG pid;
        LONG reserved;
        volatile LONG64 created;  // FILETIME of the process's creation; 0 while the entry is being filled or cleared
    } e[8];
};

inline LONG64 gpu_process_created(HANDLE p) {
    FILETIME c{}, x1, x2, x3;
    if (!GetProcessTimes(p, &c, &x1, &x2, &x3)) return 0;
    return LONG64((ULONGLONG(c.dwHighDateTime) << 32) | c.dwLowDateTime);
}

// The waiting side (xlaunch with an inherited slot, a nested gpurun): registers this process while it waits.
struct GpuLockWaitMark {
    HANDLE map = nullptr;
    GpuLockWaitTable* t = nullptr;
    int i = -1;
};

// name: the table (null: GULFSTREAM_GPU_LOCKWAIT). Without a table (no bounded gpurun around us) it does nothing.
inline GpuLockWaitMark gpu_lockwait_begin(const wchar_t* name = nullptr) {
    GpuLockWaitMark m;
    wchar_t env[128];
    if (!name) {
        const DWORD n = GetEnvironmentVariableW(L"GULFSTREAM_GPU_LOCKWAIT", env, 128);
        if (!n || n >= 128) return m;
        name = env;
    }
    if (!name[0] || !(m.map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name))) return m;
    m.t = static_cast<GpuLockWaitTable*>(MapViewOfFile(m.map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(GpuLockWaitTable)));
    if (!m.t) {
        CloseHandle(m.map);
        m.map = nullptr;
        return m;
    }
    const LONG me = LONG(GetCurrentProcessId());
    for (int i = 0; i < 8; ++i)
        if (InterlockedCompareExchange(&m.t->e[i].pid, me, 0) == 0) {
            InterlockedExchange64(&m.t->e[i].created, gpu_process_created(GetCurrentProcess()));
            m.i = i;
            break;
        }
    return m;
}

inline void gpu_lockwait_end(GpuLockWaitMark& m) {
    if (m.t && m.i >= 0) {
        InterlockedExchange64(&m.t->e[m.i].created, 0);
        InterlockedExchange(&m.t->e[m.i].pid, 0);
    }
    if (m.t) UnmapViewOfFile(m.t);
    if (m.map) CloseHandle(m.map);
    m = {};
}

// The gpurun side: owns the table; any() is true while a live process of `job` waits for the game-run lock.
struct GpuLockWaitHost {
    HANDLE map = nullptr;
    GpuLockWaitTable* t = nullptr;
    std::wstring name;
    bool create() {
        name = L"Local\\" XL_GPU_SLOT_NS L"-lockwait-" + std::to_wstring(GetCurrentProcessId());
        map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(GpuLockWaitTable), name.c_str());
        if (map) t = static_cast<GpuLockWaitTable*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0));
        if (!t && map) CloseHandle(map), map = nullptr;
        return t != nullptr;
    }
    bool any(HANDLE job) {
        if (!t) return false;
        bool waiting = false;
        for (auto& e : t->e) {
            const LONG pid = e.pid;
            const LONG64 created = e.created;
            if (!pid || !created) continue;
            HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, DWORD(pid));
            BOOL in_job = FALSE;
            const bool live = p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT && gpu_process_created(p) == created &&
                              IsProcessInJob(p, job, &in_job) && in_job;
            if (p) CloseHandle(p);
            if (live) waiting = true;
            else if (InterlockedCompareExchange64(&e.created, 0, created) == created)
                InterlockedCompareExchange(&e.pid, 0, pid);  // left by a process that ended (or was never ours)
        }
        return waiting;
    }
};
