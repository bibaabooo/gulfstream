// gpuq_test: proves the GPU job gate (gpuslots.h, gpurun.cpp) without any GPU work. gpuq_test.cmd builds gpurun with
// its own slot namespace (XL_GPU_SLOT_NS=gulfstream-gpu-test, so the real queue is never touched) and runs
//   gpuq_test <test gpurun.exe> <work folder>
// The payloads are this program again (`--payload`): each registers itself in a shared occupancy table and, every
// 20 ms while it sleeps, counts the payloads alive (process handles, so a killed one counts as gone at once). A payload
// sees a violation when more than kGpuSlots run, when it is exclusive and another runs, or when an exclusive one runs
// beside it. Checks: at most 3 at once (and 3 reached), an exclusive job alone, backfill only when it fits (and never
// behind a job without a bound), a job killed at --max-seconds (whole tree), a killed holder or killed gate holder
// frees what it held, --status shows the bounds and the exclusive's expected start; since the audit fixes: a bounded job
// keeps its FIFO place at the gate (B1), a job's declared end is lowered when its tree has ended (B2b), an overrunning
// backfiller is killed, a wait for the game-run lock does not count against --max-seconds (B2a), and a failed slot wait
// or a missing gate means no run (test hooks, XL_GPU_TEST_FAIL). Needs no GPU: run it without gpurun.
#include <windows.h>
#include <cstdio>
#include <share.h>
#include <map>
#include <string>
#include <vector>

// Only for gpu_lockwait_begin/end (the payload that plays xlaunch); the test namespace, never the real queue.
#define XL_GPU_SLOT_NS L"gulfstream-gpu-test"
#include "gpuslots.h"

namespace {

constexpr int kSlots = 3, kEntries = 64;
struct Occupancy {
    LONG max_seen, violations;
    struct { DWORD pid, exclusive; ULONGLONG created; } e[kEntries];
};

ULONGLONG created_of(HANDLE p) {
    FILETIME c{}, x1, x2, x3;
    GetProcessTimes(p, &c, &x1, &x2, &x3);
    return (ULONGLONG(c.dwHighDateTime) << 32) | c.dwLowDateTime;
}

bool alive(DWORD pid, ULONGLONG created) {
    HANDLE p = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    bool a = WaitForSingleObject(p, 0) == WAIT_TIMEOUT && created_of(p) == created;
    CloseHandle(p);
    return a;
}

struct Shared {
    HANDLE lock = nullptr, map = nullptr;
    Occupancy* o = nullptr;
    bool open() {
        lock = CreateMutexW(nullptr, FALSE, L"Local\\gulfstream-gpu-test-occupancy-lock");
        map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Occupancy),
                                 L"Local\\gulfstream-gpu-test-occupancy");
        if (map) o = static_cast<Occupancy*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0));
        return lock && o;
    }
    void enter() { WaitForSingleObject(lock, INFINITE); }
    void leave() { ReleaseMutex(lock); }
};

void append(const std::wstring& log, const char* line) {
    HANDLE f = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 200 && f == INVALID_HANDLE_VALUE; ++i) {  // a reader may hold it a moment: retry, never drop
        f = CreateFileW(log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) Sleep(10);
    }
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w;
    WriteFile(f, line, (DWORD)strlen(line), &w, nullptr);
    CloseHandle(f);
}

// gpuq_test --payload <ms> <x|n|l> <name> <log>   (l: like xlaunch, first the test game-run lock, registered as a
// lock wait with the gpurun around it)
int payload(DWORD ms, bool exclusive, bool game_lock, const char* name, const std::wstring& log) {
    Shared sh;
    if (!sh.open()) return 2;
    if (game_lock) {
        HANDLE turn = CreateMutexW(nullptr, FALSE, L"Local\\gulfstream-gpu-test-game-run");
        if (!turn) return 2;
        if (WaitForSingleObject(turn, 0) == WAIT_TIMEOUT) {
            GpuLockWaitMark m = gpu_lockwait_begin();
            WaitForSingleObject(turn, INFINITE);
            gpu_lockwait_end(m);
        }  // held until this process ends
    }
    const DWORD me = GetCurrentProcessId();
    const ULONGLONG mine = created_of(GetCurrentProcess());
    char line[160];
    sprintf_s(line, "S %s %llu\n", name, GetTickCount64());
    append(log, line);
    sh.enter();
    for (auto& e : sh.o->e)
        if (!e.pid || !alive(e.pid, e.created)) {
            e.pid = me, e.exclusive = exclusive, e.created = mine;
            break;
        }
    sh.leave();
    int bad = 0;
    const ULONGLONG end = GetTickCount64() + ms;
    do {
        sh.enter();
        LONG count = 0, excl = 0;
        for (auto& e : sh.o->e)
            if (e.pid && alive(e.pid, e.created)) {
                ++count;
                if (e.exclusive && e.pid != me) ++excl;
            }
        if (count > sh.o->max_seen) sh.o->max_seen = count;
        if (count > kSlots || (exclusive && count > 1) || excl) {
            ++sh.o->violations;
            if (!bad++) {
                sprintf_s(line, "VIOLATION %s: %ld payloads alive, %ld other exclusive\n", name, count, excl);
                append(log, line);
            }
        }
        sh.leave();
        Sleep(20);
    } while (GetTickCount64() < end);
    sh.enter();
    for (auto& e : sh.o->e)
        if (e.pid == me) e.pid = 0;
    sh.leave();
    sprintf_s(line, "E %s %llu\n", name, GetTickCount64());
    append(log, line);
    return bad ? 3 : 0;
}

std::wstring g_gpurun, g_self, g_dir, g_log, g_out;
int g_failed = 0;
Shared g_sh;

void check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

// gpurun <opts> -- [cmd /c] gpuq_test --payload <ms> <x|n|l> <name> <log>
HANDLE start(const std::wstring& opts, DWORD ms, const char* name, bool via_cmd = false, bool game_lock = false) {
    const bool x = opts.find(L"--exclusive") != std::wstring::npos;
    std::wstring wname(name, name + strlen(name));
    std::wstring cmd = L"\"" + g_gpurun + L"\" --cooldown 0 --no-idle " + opts + L" -- " + (via_cmd ? L"cmd /c " : L"") + L"\"" +
                       g_self + L"\" --payload " + std::to_wstring(ms) + (x ? L" x " : game_lock ? L" l " : L" n ") + wname +
                       L" \"" + g_log + L"\"";
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out = CreateFileW(g_out.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = out;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        printf("cannot start gpurun: %lu\n", GetLastError());
        exit(2);
    }
    CloseHandle(out);
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

DWORD finish(HANDLE p) {
    WaitForSingleObject(p, 120000);
    DWORD code = 999;
    GetExitCodeProcess(p, &code);
    CloseHandle(p);
    return code;
}

struct Times { ULONGLONG s = 0, e = 0; };
std::map<std::string, Times> read_log() {
    std::map<std::string, Times> t;
    FILE* f = _wfsopen(g_log.c_str(), L"r", _SH_DENYNO);  // _wfopen_s would deny the payloads' appends
    if (!f) return t;
    char kind[16], name[64];
    unsigned long long at;
    while (fscanf_s(f, "%15s %63s %llu", kind, 16, name, 64, &at) == 3)
        (kind[0] == 'S' ? t[name].s : t[name].e) = at;
    fclose(f);
    return t;
}

// Waits until the payload `name` has started (its S line).
bool wait_started(const char* name, DWORD ms = 30000) {
    for (ULONGLONG end = GetTickCount64() + ms; GetTickCount64() < end; Sleep(50))
        if (read_log()[name].s) return true;
    return false;
}

// Waits until the payload `name` has ended (its E line), polling every 10 ms.
bool wait_ended(const char* name, DWORD ms = 30000) {
    for (ULONGLONG end = GetTickCount64() + ms; GetTickCount64() < end; Sleep(10))
        if (read_log()[name].e) return true;
    return false;
}

void print_status(const std::string& status) {
    for (size_t at = 0; at < status.size();) {
        size_t end = status.find('\n', at);
        if (end == std::string::npos) end = status.size();
        printf("      | %s\n", status.substr(at, end - at).c_str());
        at = end + 1;
    }
}

void scenario(const char* title) {
    printf("%s\n", title);
    DeleteFileW(g_log.c_str());
    g_sh.enter();
    g_sh.o->max_seen = g_sh.o->violations = 0;
    g_sh.leave();
}

void no_violation() {
    char what[96];
    sprintf_s(what, "no payload saw a violation (max %ld alive at once)", g_sh.o->max_seen);
    check(g_sh.o->violations == 0, what);
}

std::string run_status() {
    std::wstring cmd = L"\"" + g_gpurun + L"\" --status";
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE r, w;
    CreatePipe(&r, &w, &sa, 0);
    SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = w;
    PROCESS_INFORMATION pi{};
    std::string text;
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(w);
        char buf[4096];
        DWORD got;
        while (ReadFile(r, buf, sizeof buf, &got, nullptr) && got) text.append(buf, got);
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    } else {
        CloseHandle(w);
    }
    CloseHandle(r);
    return text;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 6 && !wcscmp(argv[1], L"--payload")) {
        char name[64];
        WideCharToMultiByte(CP_UTF8, 0, argv[4], -1, name, 64, nullptr, nullptr);
        return payload(wcstoul(argv[2], nullptr, 10), argv[3][0] == L'x', argv[3][0] == L'l', name, argv[5]);
    }
    if (argc != 3) {
        fwprintf(stderr, L"usage: gpuq_test <gpurun built with XL_GPU_SLOT_NS=gulfstream-gpu-test> <work folder>\n");
        return 2;
    }
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    g_self = self, g_gpurun = argv[1], g_dir = argv[2];
    CreateDirectoryW(g_dir.c_str(), nullptr);
    g_log = g_dir + L"\\payloads.log";
    g_out = g_dir + L"\\gpurun_output.txt";
    DeleteFileW(g_out.c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_GPU_SLOT_HELD", nullptr);  // the test gpuruns must take slots
    SetEnvironmentVariableW(L"XL_GPU_LEDGER", (g_dir + L"\\ledger").c_str());
    if (!g_sh.open()) return 2;

    {
        scenario("0. control: four payloads WITHOUT gpurun must trip the detector");
        std::vector<PROCESS_INFORMATION> p(4);
        for (int i = 0; i < 4; ++i) {
            std::wstring cmd = L"\"" + g_self + L"\" --payload 1000 n c" + std::to_wstring(i) + L" \"" + g_log + L"\"";
            STARTUPINFOW si{sizeof si};
            if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &p[i])) return 2;
        }
        for (auto& pi : p) finish(pi.hProcess), CloseHandle(pi.hThread);
        check(g_sh.o->violations > 0 && g_sh.o->max_seen == 4, "the detector saw 4 at once");
        scenario("0b. control: an exclusive payload beside another WITHOUT gpurun must trip the detector");
        std::vector<PROCESS_INFORMATION> q(2);
        for (int i = 0; i < 2; ++i) {
            std::wstring cmd = L"\"" + g_self + L"\" --payload 1000 " + (i ? L"n" : L"x") + L" e" + std::to_wstring(i) + L" \"" + g_log + L"\"";
            STARTUPINFOW si{sizeof si};
            if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &q[i])) return 2;
        }
        for (auto& pi : q) finish(pi.hProcess), CloseHandle(pi.hThread);
        check(g_sh.o->violations > 0, "the detector saw an exclusive payload beside another");
    }
    {
        scenario("1. seven jobs at once: at most 3 run, and 3 do");
        std::vector<HANDLE> p;
        for (int i = 0; i < 7; ++i) p.push_back(start(L"", 1500, ("j" + std::to_string(i)).c_str()));
        int bad = 0;
        for (HANDLE h : p) bad += finish(h) != 0;
        check(bad == 0, "every job exited 0");
        no_violation();
        check(g_sh.o->max_seen == kSlots, "3 ran at the same time");
    }
    {
        scenario("2. an exclusive job runs alone; jobs after it wait (no bound: no backfill)");
        HANDLE a = start(L"", 3000, "a"), b = start(L"", 3000, "b");
        wait_started("a"), wait_started("b");
        HANDLE x = start(L"--exclusive", 2000, "x");
        Sleep(500);
        HANDLE c = start(L"", 1000, "c"), d = start(L"", 1000, "d");
        int bad = (finish(a) != 0) + (finish(b) != 0) + (finish(x) != 0) + (finish(c) != 0) + (finish(d) != 0);
        auto t = read_log();
        check(bad == 0, "every job exited 0");
        no_violation();
        check(t["x"].s > t["a"].e && t["x"].s > t["b"].e, "the exclusive job started after the running ones ended");
        check(t["c"].s > t["x"].e && t["d"].s > t["x"].e, "jobs queued behind it started after it ended");
    }
    {
        scenario("3. backfill: only what ends before the running job's declared end");
        // A: bound 40 s (+0 cool-down +15 slack = releases by start+55 s), really runs 12 s.
        HANDLE a = start(L"--max-seconds 40", 12000, "A");
        wait_started("A");
        HANDLE x = start(L"--exclusive", 2000, "X");
        Sleep(1000);
        // B fits (5+15 = 20 s < ~53 s left), C does not (60+15 s), D has no bound.
        HANDLE b = start(L"--max-seconds 5", 3000, "B");
        HANDLE c = start(L"--max-seconds 60", 1000, "C");
        HANDLE d = start(L"", 1000, "D");
        wait_started("B", 10000);
        Sleep(1000);
        const std::string status = run_status();
        printf("    --status while X waits:\n");
        print_status(status);
        check(status.find("gulfstream-gpu-test") != std::string::npos, "the test gpurun uses the test namespace");
        check(status.find("exclusive start: by ") != std::string::npos, "--status shows the exclusive job's latest start");
        check(status.find("releases by") != std::string::npos && status.find("backfilled") != std::string::npos,
              "--status shows the bounds and the backfilled job");
        int bad = (finish(a) != 0) + (finish(x) != 0) + (finish(b) != 0) + (finish(c) != 0) + (finish(d) != 0);
        auto t = read_log();
        check(bad == 0, "every job exited 0");
        no_violation();
        check(t["B"].s && t["B"].s < t["X"].s && t["B"].s < t["A"].e, "B (fits) backfilled while A ran and X waited");
        check(t["X"].s > t["A"].e && t["X"].s > t["B"].e, "X started after A and B ended");
        check(t["X"].s - t["A"].e < 4000, "X started < 4 s after A ended (B ended long before A)");
        check(t["C"].s > t["X"].e, "C (bound too long) waited for X");
        check(t["D"].s > t["X"].e, "D (no bound) waited for X");
    }
    {
        scenario("4. nothing backfills behind a running job without a bound");
        HANDLE a = start(L"", 5000, "A");
        wait_started("A");
        HANDLE x = start(L"--exclusive", 1000, "X");
        Sleep(1000);
        HANDLE b = start(L"--max-seconds 2", 500, "B");
        int bad = (finish(a) != 0) + (finish(x) != 0) + (finish(b) != 0);
        auto t = read_log();
        check(bad == 0, "every job exited 0");
        no_violation();
        check(t["B"].s > t["X"].e, "B (bounded) waited for X because A declared no bound");
    }
    {
        scenario("5. --max-seconds ends the whole job tree");
        ULONGLONG t0 = GetTickCount64();
        HANDLE k = start(L"--max-seconds 2", 30000, "K", true);  // gpurun -> cmd -> payload
        DWORD code = finish(k);
        double s = (GetTickCount64() - t0) / 1000.0;
        auto t = read_log();
        LONG left = 0;
        g_sh.enter();
        for (auto& e : g_sh.o->e) left += e.pid && alive(e.pid, e.created);
        g_sh.leave();
        char what[96];
        sprintf_s(what, "gpurun exited 124 after %.1f s (bound 2 s)", s);
        check(code == 124 && s < 8, what);
        check(t["K"].s && !t["K"].e && left == 0, "the payload (a grandchild) was ended, not left running");
    }
    {
        scenario("6. a killed holder frees its slot; a killed gate holder frees the gate");
        HANDLE h[3];
        for (int i = 0; i < 3; ++i) h[i] = start(L"--max-seconds 60", 30000, ("H" + std::to_string(i)).c_str());
        for (int i = 0; i < 3; ++i) wait_started(("H" + std::to_string(i)).c_str());
        HANDLE w = start(L"", 1000, "W");
        Sleep(1500);
        check(!read_log()["W"].s, "W waits while 3 jobs hold the slots");
        ULONGLONG killed = GetTickCount64();
        TerminateProcess(h[0], 9);  // gpurun dies; its job object ends its payload
        bool started = wait_started("W", 10000);
        auto t = read_log();
        check(started && t["W"].s - killed < 2000, "W started < 2 s after a holder was killed");
        check(!t["H0"].e, "the killed holder's payload ended with it");
        // H1, H2 hold; an exclusive job takes the gate and waits; N (no bound) queues behind the gate.
        HANDLE x = start(L"--exclusive", 1000, "X");
        Sleep(1000);
        HANDLE n = start(L"", 1000, "N");
        Sleep(2500);
        check(!read_log()["N"].s, "N queued behind the waiting exclusive job");
        killed = GetTickCount64();
        TerminateProcess(x, 9);
        started = wait_started("N", 10000);
        t = read_log();
        check(started && t["N"].s - killed < 3500, "N started after the gate holder was killed");
        TerminateProcess(h[1], 9), TerminateProcess(h[2], 9);
        finish(w), finish(n), finish(x), finish(h[0]), finish(h[1]), finish(h[2]);
        no_violation();
    }
    {
        scenario("7. a bounded job keeps its place at the gate (audit B1: no later exclusive job overtakes it)");
        // H holds without a bound (nothing can backfill); X1 exclusive takes the gate; C (bounded) queues behind it,
        // then D (no bound), then X2 (exclusive). Before the fix C polled the gate and started after X2.
        HANDLE h = start(L"", 6000, "H");
        wait_started("H");
        HANDLE x1 = start(L"--exclusive", 1500, "X1");
        Sleep(1000);
        HANDLE c = start(L"--max-seconds 5", 1500, "C");
        Sleep(1000);
        HANDLE d = start(L"", 1500, "D");
        Sleep(1000);
        HANDLE x2 = start(L"--exclusive", 1000, "X2");
        int bad = (finish(h) != 0) + (finish(x1) != 0) + (finish(c) != 0) + (finish(d) != 0) + (finish(x2) != 0);
        auto t = read_log();
        printf("    starts after H: X1 %+lld ms, C %+lld ms, D %+lld ms, X2 %+lld ms\n", (long long)(t["X1"].s - t["H"].s),
               (long long)(t["C"].s - t["H"].s), (long long)(t["D"].s - t["H"].s), (long long)(t["X2"].s - t["H"].s));
        check(bad == 0, "every job exited 0");
        no_violation();
        check(t["C"].s > t["X1"].e, "C waited for X1 (H has no bound: no backfill)");
        check(t["C"].s && t["C"].s < t["X2"].s, "C started before X2 (it queued before X2)");
    }
    {
        scenario("8. the declared end is lowered when the job tree has ended (audit B2b)");
        // A declares 60+15 s but really runs 3 s. B (bound 5+15 s) arrives right after A's payload ended, while A's
        // gpurun is still in its teardown. Without the lowering B would backfill against A's moot bound and X would wait
        // for B; with it A's end is ~6 s away, B does not fit, and X starts as soon as A is gone.
        HANDLE a = start(L"--max-seconds 60", 3000, "A");
        wait_started("A");
        HANDLE x = start(L"--exclusive", 1000, "X");
        Sleep(500);
        wait_ended("A");
        HANDLE b = start(L"--max-seconds 5", 1000, "B");
        int bad = (finish(a) != 0) + (finish(x) != 0) + (finish(b) != 0);
        auto t = read_log();
        printf("    X started %lld ms after A ended\n", (long long)(t["X"].s - t["A"].e));
        check(bad == 0, "every job exited 0");
        no_violation();
        check(t["X"].s - t["A"].e < 4000, "X started < 4 s after A really ended");
        check(t["B"].s > t["X"].e, "B did not backfill against A's moot bound (it waited for X)");
    }
    {
        scenario("9. a backfiller that overruns its bound is killed; the exclusive job is not delayed by it");
        // A: bound 30+15 s, runs 6 s. B backfills (bound 2+15 s fits) but would run 20 s: killed after 2 s.
        HANDLE a = start(L"--max-seconds 30", 6000, "A");
        wait_started("A");
        HANDLE x = start(L"--exclusive", 1000, "X");
        Sleep(500);
        HANDLE b = start(L"--max-seconds 2", 20000, "B");
        DWORD bcode = finish(b);
        int bad = (finish(a) != 0) + (finish(x) != 0);
        auto t = read_log();
        check(bad == 0, "A and X exited 0");
        no_violation();
        check(bcode == 124 && t["B"].s && !t["B"].e, "B backfilled and was killed at its bound (exit 124)");
        check(t["B"].s < t["X"].s && t["X"].s > t["A"].e && t["X"].s - t["A"].e < 4000,
              "X started < 4 s after A ended");
    }
    {
        scenario("10. a wait for the game-run lock does not count against --max-seconds (audit B2a)");
        // Three bounded jobs (4 s each), one game at a time: G1 runs 3 s; G2 waits ~3 s, then runs 3 s (6 s in all:
        // killed before the fix); G3 waits ~6 s, then would run 8 s: killed 4 s after it got the lock.
        HANDLE g1 = start(L"--max-seconds 4", 3000, "G1", false, true);
        wait_started("G1");
        HANDLE g2 = start(L"--max-seconds 4", 3000, "G2", false, true);
        Sleep(500);
        HANDLE g3 = start(L"--max-seconds 4", 8000, "G3", false, true);
        Sleep(1000);
        const std::string status = run_status();
        printf("    --status while G2 and G3 wait for the game-run lock:\n");
        print_status(status);
        check(status.find("bound paused") != std::string::npos, "--status shows the paused bound");
        const DWORD c1 = finish(g1), c2 = finish(g2), c3 = finish(g3);
        const ULONGLONG g3_done = GetTickCount64();
        auto t = read_log();
        check(c1 == 0 && c2 == 0, "G1 and G2 exited 0 (G2 waited ~3 s for the lock and was not killed)");
        check(t["G2"].s >= t["G1"].e, "G2 started after G1 (one game at a time)");
        check(c3 == 124 && t["G3"].s && !t["G3"].e && g3_done - t["G3"].s >= 3500,
              "G3 was killed at its bound, counted from the moment it got the lock");
        no_violation();
    }
    {
        scenario("11. fail closed: a failed slot wait or a missing gate means no run");
        const wchar_t* modes[] = {L"wait", L"wait", L"gate"};
        const wchar_t* opts[] = {L"", L"--exclusive", L""};
        const char* names[] = {"F1", "F2", "F3"};
        for (int i = 0; i < 3; ++i) {
            SetEnvironmentVariableW(L"XL_GPU_TEST_FAIL", modes[i]);
            HANDLE f = start(opts[i], 500, names[i]);
            SetEnvironmentVariableW(L"XL_GPU_TEST_FAIL", nullptr);
            const DWORD code = finish(f);
            char what[96];
            sprintf_s(what, "%s (%ls%ls%ls): gpurun exited 125, the payload never ran", names[i], modes[i],
                      opts[i][0] ? L", " : L"", opts[i]);
            check(code == 125 && !read_log()[names[i]].s, what);
        }
        const ULONGLONG t0 = GetTickCount64();
        HANDLE n = start(L"--exclusive", 500, "N");
        check(finish(n) == 0 && read_log()["N"].s - t0 < 2000, "afterwards an exclusive job starts at once (nothing left held)");
    }
    printf(g_failed ? "gpuq_test: %d check(s) FAILED (gpurun output: %ls)\n" : "gpuq_test: all checks passed\n", g_failed,
           g_out.c_str());
    return g_failed ? 1 : 0;
}
