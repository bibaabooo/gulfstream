// gpurun: run one GPU job (a test, bench, probe, census, warm-up or a script that starts the game) in one of the
// PC's GPU job slots (gpuslots.h: at most kGpuSlots (three) GPU jobs at once, game runs included), whichever worktree or agent
// starts it.
//
// Why (2026-12-01, 20:49): four agents ran GPU work at once (a hang reproduction bench, a deliberately heavy hardware
// test that hit the 2 s timeout, a cold shader census, a heap probe). The driver reset the GPU ~130 times in 5 s and
// the system stopped with bugcheck 0x119 (VIDEO_SCHEDULER_INTERNAL_ERROR); the user's PC went black and rebooted.
// The old rule ("check Get-Process for known names") missed new executables and raced between check and start.
//
//   gpurun [--exclusive] [--max-seconds <s>] [--cooldown <s>] [--no-idle] [--label <text>] [--] <program> [arguments...]
//   gpurun --status      who holds and who waits for the slots (the ledger, gpuslots.h); takes no slot, exits 0
//   gpurun --help
//
// - Waits for a free GPU slot (--exclusive: for all of them; use it for runs that deliberately reproduce a GPU hang).
//   Inside another gpurun (GULFSTREAM_GPU_SLOT_HELD=1) it takes no slot of its own.
// - Runs the program at Idle priority (--no-idle: Normal) in a job object that ends every process of the job when
//   gpurun ends, however it ends: a killed gpurun never leaves a GPU job running without its slot.
// - An xlaunch started inside the job takes no slot (the job holds it) but still waits for the game-run lock: one
//   game at a time.
// - Waits until every process of the job has ended (not only the first; a leftover vctip.exe telemetry helper is
//   ended instead), then counts NVIDIA driver resets
//   (System log, nvlddmkm event 153) during the job and prints them. After a reset the slot is kept for a cool-down
//   (default 20 s) so the driver recovers before the next job starts.
// - --label <text>: shown by --status instead of the command line (e.g. "night7 world run, arm B").
// - --max-seconds <s>: the job's bound. When it runs longer (counted from the moment the slot was taken, WITHOUT the
//   time an xlaunch in the job waits for the game-run lock, see below), gpurun ends the whole job tree, says so and
//   exits 124. The slot is then released at most <s> + cool-down + kGpuHoldSlackS seconds after it was taken (plus
//   those lock waits); that is the bound gpurun declares, and with it the job may BACKFILL a free slot while an
//   exclusive job waits, if it ends before the running jobs declared they end (gpuslots.h, "Backfill"). Without it a
//   job queues behind a waiting exclusive job as before, and nothing backfills while it holds a slot. As soon as the
//   job tree has ended, the declared end is lowered to the teardown (gpuslots.h, kGpuTeardownMs) plus cool-down.
//   Game-run lock (audit B2a): a world run in two slots at once waits in xlaunch for the other game; xlaunch registers
//   that wait (GULFSTREAM_GPU_LOCKWAIT, gpuslots.h). Meanwhile the kill clock stands still and the declared end is
//   withdrawn (the job looks unbounded: nothing backfills against it, --status says "bound paused"); afterwards the
//   remaining bound is declared again. So --max-seconds is the job's own time, not the queue for the game.
// - Limits of the enforcement: a process the job starts OUTSIDE its job object (WMI, a scheduled task, a service,
//   `Start-Process -Verb RunAs`, out-of-process COM) is neither waited for nor ended (nothing in this tree does that);
//   a job process stuck in a kernel call (driver hang) cannot be ended: gpurun then keeps the slot past its declared
//   end (readers see "overdue" and stop backfilling) and retries TerminateJobObject every 250 ms, reporting a failure.
//   The job object must have KILL_ON_JOB_CLOSE (a killed gpurun must never leave its job running without the slot):
//   when it cannot be created or set up, gpurun does not start the program (125).
// - Options are parsed before any slot is touched: --status, --help and a wrong option never wait for a slot.
// - Exit code: the program's exit code; 124 when --max-seconds ended it; 125 when gpurun itself could not start it.
#include <windows.h>
#include <winevt.h>
#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#include "gpuslots.h"

#pragma comment(lib, "wevtapi.lib")

static std::wstring quote(const wchar_t* a) {
    std::wstring s = a;
    if (!s.empty() && s.find_first_of(L" \t\"") == std::wstring::npos) return s;
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : s) {
        if (c == L'\\') { ++slashes; continue; }
        if (c == L'"') out.append(slashes * 2 + 1, L'\\');
        else out.append(slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    out += L'"';
    return out;
}

// nvlddmkm event 153 records written at or after `since` (UTC). -1 when the log cannot be read.
// Ends every vctip.exe (the compiler's telemetry helper) still in the job. Nothing else is touched.
static void end_telemetry_leftovers(HANDLE job) {
    struct { JOBOBJECT_BASIC_PROCESS_ID_LIST list; ULONG_PTR more[255]; } ids{};
    ids.list.NumberOfAssignedProcesses = 256;
    if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, &ids, sizeof ids, nullptr)) return;
    for (DWORD i = 0; i < ids.list.NumberOfProcessIdsInList; ++i) {
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE,
                               static_cast<DWORD>(ids.list.ProcessIdList[i]));
        if (!p) continue;
        wchar_t path[MAX_PATH];
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(p, 0, path, &n)) {
            const wchar_t* base = wcsrchr(path, L'\\');
            if (!_wcsicmp(base ? base + 1 : path, L"vctip.exe")) TerminateProcess(p, 0);
        }
        CloseHandle(p);
    }
}

static int driver_resets_since(const SYSTEMTIME& since) {
    wchar_t query[320];
    swprintf_s(query,
               L"*[System[Provider[@Name='nvlddmkm'] and (EventID=153) and "
               L"TimeCreated[@SystemTime>='%04u-%02u-%02uT%02u:%02u:%02u.000Z']]]",
               since.wYear, since.wMonth, since.wDay, since.wHour, since.wMinute, since.wSecond);
    EVT_HANDLE result = EvtQuery(nullptr, L"System", query, EvtQueryChannelPath | EvtQueryForwardDirection);
    if (!result) return -1;
    int count = 0;
    EVT_HANDLE events[64];
    DWORD returned = 0;
    while (EvtNext(result, 64, events, 1000, 0, &returned)) {
        count += (int)returned;
        for (DWORD i = 0; i < returned; ++i) EvtClose(events[i]);
    }
    EvtClose(result);
    return count;
}

// --status: reads the ledger files (gpuslots.h): the machine-wide folder and the old per-user one. Touches no slot mutex,
// no gate and no GPU; files of processes that have ended (or whose pid now belongs to another process) are ignored and
// deleted.
struct LedgerEntry {
    DWORD pid = 0;
    bool exclusive = false;
    bool unverified = false;  // the process belongs to another user and cannot be opened: maybe a stale file
    ULONGLONG wait_since = 0, taken_at = 0, release_by = 0, hold_ms = 0;
    std::wstring tool, user, state, cwd, label, command;
};

static std::wstring from_utf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring out(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
}

// 1: the process lives and is the one that wrote the file; 0: gone or another process; -1: cannot tell (no access).
static int ledger_owner_alive(DWORD pid, ULONGLONG created) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED ? -1 : 0;
    DWORD code = 0;
    FILETIME c{}, x1, x2, x3;
    int alive = GetExitCodeProcess(p, &code) && code == STILL_ACTIVE ? 1 : 0;
    if (alive && GetProcessTimes(p, &c, &x1, &x2, &x3) &&
        ((ULONGLONG(c.dwHighDateTime) << 32) | c.dwLowDateTime) != created)
        alive = 0;  // pid reused by another process
    CloseHandle(p);
    return alive;
}

static void read_ledger(const std::wstring& dir, std::vector<LedgerEntry>& entries) {
    WIN32_FIND_DATAW fd;
    HANDLE find = dir.empty() ? INVALID_HANDLE_VALUE : FindFirstFileW((dir + L"\\*.txt").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring path = dir + L"\\" + fd.cFileName;
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) continue;  // renamed over or deleted just now
        std::string text(8192, '\0');
        DWORD got = 0;
        ReadFile(f, text.data(), (DWORD)text.size(), &got, nullptr);
        CloseHandle(f);
        text.resize(got);
        LedgerEntry e;
        ULONGLONG created = 0;
        for (size_t at = 0; at < text.size();) {
            size_t end = text.find('\n', at);
            if (end == std::string::npos) end = text.size();
            std::string line = text.substr(at, end - at);
            at = end + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = line.substr(0, eq);
            const std::string value = line.substr(eq + 1);
            if (key == "pid") e.pid = strtoul(value.c_str(), nullptr, 10);
            else if (key == "created") created = _strtoui64(value.c_str(), nullptr, 10);
            else if (key == "exclusive") e.exclusive = value == "1";
            else if (key == "wait_since") e.wait_since = _strtoui64(value.c_str(), nullptr, 10);
            else if (key == "taken_at") e.taken_at = _strtoui64(value.c_str(), nullptr, 10);
            else if (key == "release_by") e.release_by = _strtoui64(value.c_str(), nullptr, 10);
            else if (key == "hold_ms") e.hold_ms = _strtoui64(value.c_str(), nullptr, 10);
            else if (key == "tool") e.tool = from_utf8(value);
            else if (key == "user") e.user = from_utf8(value);
            else if (key == "state") e.state = from_utf8(value);
            else if (key == "cwd") e.cwd = from_utf8(value);
            else if (key == "label") e.label = from_utf8(value);
            else if (key == "command") e.command = from_utf8(value);
        }
        if (!e.pid) continue;
        const int alive = ledger_owner_alive(e.pid, created);
        if (alive == 0) {
            DeleteFileW(path.c_str());  // left by a killed process
            continue;
        }
        e.unverified = alive < 0;
        entries.push_back(std::move(e));
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

// Local wall-clock time of a FILETIME (UTC), "hh:mm:ss".
static std::wstring clock_text(ULONGLONG ft) {
    FILETIME f{(DWORD)ft, (DWORD)(ft >> 32)};
    SYSTEMTIME utc{}, local{};
    wchar_t out[16] = L"?";
    if (FileTimeToSystemTime(&f, &utc) && SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
        swprintf_s(out, L"%02u:%02u:%02u", local.wHour, local.wMinute, local.wSecond);
    return out;
}

static int print_status() {
    const std::wstring shared = gpu_ledger_dir_shared(), local = gpu_ledger_dir_local();
    std::vector<LedgerEntry> entries;
    if (gpu_ledger_dir_plain(shared)) read_ledger(shared, entries);  // never through a junction (it deletes stale files)
    if (_wcsicmp(shared.c_str(), local.c_str())) read_ledger(local, entries);  // the old place (transition)
    // Holders first (longest held first), then waiters (longest waiting first).
    std::sort(entries.begin(), entries.end(), [](const LedgerEntry& a, const LedgerEntry& b) {
        if ((a.taken_at != 0) != (b.taken_at != 0)) return a.taken_at != 0;
        return a.taken_at ? a.taken_at < b.taken_at : a.wait_since < b.wait_since;
    });
    int held = 0, waiting = 0;
    DWORD gate = 0;
    bool unbounded = false;
    ULONGLONG latest_release = 0;
    for (const LedgerEntry& e : entries) {
        if (e.taken_at) {
            held += e.exclusive ? kGpuSlots : 1;
            if (!e.release_by) unbounded = true;
            else if (e.release_by > latest_release) latest_release = e.release_by;
        } else {
            ++waiting;
            if (e.exclusive && !gate && e.state.find(L"holds the gate") != std::wstring::npos) gate = e.pid;
        }
    }
    const ULONGLONG now = gpu_filetime_now();
    auto minutes = [&](ULONGLONG from) { return from && now > from ? (now - from) / 600000000.0 : 0.0; };
    wprintf(L"GPU slots: %d of %d held, %d waiting%ls\n  (ledger %ls, old per-user ledger %ls)\n",
            held < kGpuSlots ? held : kGpuSlots, kGpuSlots, waiting,
            gate ? (L"; exclusive job pid " + std::to_wstring(gate) + L" holds the gate").c_str() : L"", shared.c_str(),
            local.c_str());
    if (gate) {
        // The exclusive job starts when every slot is free: at the latest when the last running job reaches its
        // declared bound (--max-seconds + cool-down + slack). Jobs started by binaries without a ledger are not seen.
        if (unbounded)
            wprintf(L"  exclusive start: unknown (a running job has no --max-seconds; nothing backfills meanwhile)\n");
        else if (!latest_release)
            wprintf(L"  exclusive start: as soon as the slots it waits for are free\n");
        else
            wprintf(L"  exclusive start: by %ls at the latest (%.1f min; the running jobs' declared bounds); bounded jobs "
                    L"that end before then backfill free slots\n",
                    clock_text(latest_release).c_str(), latest_release > now ? (latest_release - now) / 600000000.0 : 0.0);
    }
    for (const LedgerEntry& e : entries) {
        wchar_t times[160], bound[96] = L"no bound";
        if (e.hold_ms)
            swprintf_s(bound, L"bound %.1f min%ls%ls", e.hold_ms / 60000.0, e.release_by ? L", releases by " : L"",
                       e.release_by ? clock_text(e.release_by).c_str() : L"");
        if (e.taken_at) swprintf_s(times, L"held %5.1f min (waited %.1f), %ls", minutes(e.taken_at), (e.taken_at - e.wait_since) / 600000000.0, bound);
        else swprintf_s(times, L"waiting %5.1f min, %ls", minutes(e.wait_since), bound);
        wprintf(L"  pid %-6lu %-8ls %ls%ls%ls\n    %ls%ls%ls\n    %ls\n    in %ls\n", e.pid, e.tool.c_str(), e.state.c_str(),
                e.exclusive ? L" [exclusive]" : L"", e.unverified ? L" [other user, not verifiable]" : L"", times,
                e.user.empty() ? L"" : L", user ", e.user.c_str(),
                e.label.empty() ? e.command.c_str() : (L"[" + e.label + L"] " + e.command).c_str(), e.cwd.c_str());
    }
    if (entries.empty()) wprintf(L"  no GPU job holds or waits for a slot\n");
    return 0;
}

static const wchar_t kUsage[] =
    L"usage: gpurun [--exclusive] [--max-seconds <s>] [--cooldown <s>] [--no-idle] [--label <text>] [--] <program> [arguments...]\n"
    L"       gpurun --status    who holds and who waits for the GPU slots (takes no slot)\n";

int wmain(int argc, wchar_t** argv) {
    int first = 1;
    DWORD cooldown_s = 20;
    bool idle = true;
    bool exclusive = false;
    const wchar_t* label = nullptr;
    DWORD max_seconds = 0;  // 0: no bound
    // Every option is recognised here, before any slot is touched: --status/--help return at once even when the
    // queue is full, and an unknown option is an error instead of a program name that waits for a slot.
    while (first < argc) {
        const wchar_t* a = argv[first];
        if (!wcscmp(a, L"--")) { ++first; break; }
        if (!wcscmp(a, L"--status")) return print_status();
        if (!wcscmp(a, L"--help") || !wcscmp(a, L"-h") || !wcscmp(a, L"/?")) { wprintf(L"%ls", kUsage); return 0; }
        if (!wcscmp(a, L"--cooldown") && first + 1 < argc) {
            cooldown_s = wcstoul(argv[first + 1], nullptr, 10);
            if (cooldown_s > 3600) {
                fwprintf(stderr, L"gpurun: --cooldown needs 0..3600, got %ls\n", argv[first + 1]);
                return 125;
            }
            first += 2;
            continue;
        }
        if (!wcscmp(a, L"--label") && first + 1 < argc) { label = argv[first + 1]; first += 2; continue; }
        if (!wcscmp(a, L"--max-seconds") && first + 1 < argc) {
            max_seconds = wcstoul(argv[first + 1], nullptr, 10);
            if (!max_seconds || max_seconds > 7 * 24 * 3600) {
                fwprintf(stderr, L"gpurun: --max-seconds needs 1..604800, got %ls\n", argv[first + 1]);
                return 125;
            }
            first += 2;
            continue;
        }
        if (!wcscmp(a, L"--no-idle")) { idle = false; ++first; continue; }
        if (!wcscmp(a, L"--exclusive")) { exclusive = true; ++first; continue; }
        if (a[0] == L'-' && a[1] == L'-') {
            fwprintf(stderr, L"gpurun: unknown option (or missing value) %ls\n%ls", a, kUsage);
            return 125;
        }
        break;
    }
    if (first >= argc) {
        fwprintf(stderr, L"%ls", kUsage);
        return 125;
    }
    std::wstring command;
    for (int i = first; i < argc; ++i) {
        if (i > first) command += L' ';
        command += quote(argv[i]);
    }

    // The declared hold bound (gpuslots.h, "Backfill"): the job is ended max_seconds after the slot was taken; the
    // slot is released after the teardown (kGpuHoldSlackS) and a possible cool-down.
    const ULONGLONG tail_ms = (ULONGLONG(cooldown_s) + kGpuHoldSlackS) * 1000;
    const ULONGLONG hold_ms = max_seconds ? ULONGLONG(max_seconds) * 1000 + tail_ms : 0;
    GpuSlots slots;
    if (!gpu_slot_inherited() && !gpu_slots_acquire(slots, exclusive, L"gpurun", label, hold_ms)) return 125;
    // Moved later by the time the job waits for the game-run lock (see the top). Used when max_seconds != 0.
    ULONGLONG kill_at = GetTickCount64() + ULONGLONG(max_seconds) * 1000;

    // KILL_ON_JOB_CLOSE is what ties the job's processes to this gpurun (and so to its slot): without it, no start.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (idle) {
            limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PRIORITY_CLASS;
            limits.BasicLimitInformation.PriorityClass = IDLE_PRIORITY_CLASS;
        }
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) {
            fwprintf(stderr, L"gpurun: SetInformationJobObject failed (%lu)\n", GetLastError());
            CloseHandle(job);
            job = nullptr;
        }
    }
    if (!job) {  // a killed gpurun would leave the job running without its slot, and no bound could be enforced
        fwprintf(stderr, L"gpurun: no job object (%lu): not started\n", GetLastError());
        gpu_slots_release(slots);
        return 125;
    }

    // Game-run lock waits (see the top): our own table for the job's processes; a wait in it is forwarded to the table
    // of a gpurun around us (nested gpurun), whose clock must stand still too.
    wchar_t outer_lockwait[128] = L"";
    {
        const DWORD n = GetEnvironmentVariableW(L"GULFSTREAM_GPU_LOCKWAIT", outer_lockwait, 128);
        if (!n || n >= 128) outer_lockwait[0] = 0;
    }
    GpuLockWaitHost lockwait;
    if (max_seconds && lockwait.create()) SetEnvironmentVariableW(L"GULFSTREAM_GPU_LOCKWAIT", lockwait.name.c_str());

    SetEnvironmentVariableW(L"VSCMD_SKIP_SENDTELEMETRY", L"1");
    SYSTEMTIME started;
    GetSystemTime(&started);
    ULONGLONG t0 = GetTickCount64();
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_SUSPENDED | (idle ? IDLE_PRIORITY_CLASS : 0);
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si, &pi)) {
        fwprintf(stderr, L"gpurun: cannot start %ls: %lu\n", command.c_str(), GetLastError());
        gpu_slots_release(slots);
        return 125;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        fwprintf(stderr, L"gpurun: job assignment failed (%lu): the job's children are not tracked\n", GetLastError());
        if (max_seconds) {  // still suspended: nothing ran
            fwprintf(stderr, L"gpurun: cannot enforce --max-seconds: not started\n");
            TerminateProcess(pi.hProcess, 125);
            WaitForSingleObject(pi.hProcess, INFINITE);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            gpu_slots_release(slots);
            return 125;
        }
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    // --max-seconds: every 250 ms (here and in the wait for the whole tree below): is a process of the job waiting for
    // the game-run lock (clock stands still, declared end withdrawn), and past kill_at the whole job tree is ended
    // (TerminateJobObject; retried every 250 ms if it fails, the slot stays held meanwhile).
    bool killed = false, overran = false, paused = false;
    DWORD kill_error = 0;
    ULONGLONG paused_since = 0;
    GpuLockWaitMark outer;
    auto tick = [&]() {
        if (!max_seconds) return;
        const ULONGLONG now = GetTickCount64();
        const bool waiting = !killed && lockwait.any(job);
        if (waiting && !paused) {
            paused = true;
            paused_since = now;
            if (outer_lockwait[0]) outer = gpu_lockwait_begin(outer_lockwait);
            gpu_bound_withdraw(slots);
            wprintf(L"gpurun: the job waits for the game-run lock or for memory (xlaunch): --max-seconds paused, declared end withdrawn\n");
            fflush(stdout);
            gpu_ledger_state(gpu_holding(slots, L"bound paused: the job waits for the game-run lock or for memory").c_str());
        } else if (!waiting && paused) {
            paused = false;
            kill_at += now - paused_since;
            gpu_lockwait_end(outer);
            // A backfiller re-declares nothing (AUDIT2-fable F1): its lock wait already pushed its end past the horizon it
            // was admitted against; a new declared end would admit the next backfiller against a later horizon (a chain).
            if (!slots.backfilled) gpu_bound_declare(slots, kill_at + tail_ms);
            wprintf(L"gpurun: the job's wait (game-run lock / memory) ended after %.0f s: --max-seconds runs again (%.0f s left)\n",
                    (now - paused_since) / 1000.0, kill_at > now ? (kill_at - now) / 1000.0 : 0.0);
            fflush(stdout);
            gpu_ledger_state(gpu_holding(slots).c_str());
        }
        if (paused || killed || now < kill_at) return;
        overran = true;
        if (TerminateJobObject(job, 124)) {
            killed = true;
        } else if (!kill_error) {
            kill_error = GetLastError();
            fwprintf(stderr, L"gpurun: TerminateJobObject failed (%lu): retrying every 250 ms; the slot stays held\n",
                     kill_error);
        }
    };
    while (WaitForSingleObject(pi.hProcess, max_seconds ? 250 : INFINITE) == WAIT_TIMEOUT) tick();
    DWORD code = 125;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);

    // Processes the program left behind (a script's background children) still use the GPU: wait for all of them.
    // Exception: the compiler's telemetry helper vctip.exe can linger for hours with a hidden window and never
    // touches the GPU; it is ended instead of holding the slot (VSCMD_SKIP_SENDTELEMETRY above usually stops it).
    if (job) {
        for (;;) {
            JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acct{};
            if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &acct, sizeof acct, nullptr) ||
                acct.ActiveProcesses == 0)
                break;
            end_telemetry_leftovers(job);
            tick();
            Sleep(250);
        }
    }
    if (paused) gpu_lockwait_end(outer);  // nothing of the job runs any more
    // The job tree has ended: the slot is released after the teardown (and a cool-down after a driver reset); lower the
    // declared end to that, so nothing is admitted against a bound that is already moot (audit B2b).
    gpu_bound_lower(slots, GetTickCount64() + kGpuTeardownMs + ULONGLONG(cooldown_s) * 1000);

    double seconds = (GetTickCount64() - t0) / 1000.0;
    if (killed) {
        wprintf(L"gpurun: KILLED: the job exceeded --max-seconds %lu; its whole process tree was ended (exit 124)\n",
                max_seconds);
        fflush(stdout);
        code = 124;
    } else if (overran) {
        wprintf(L"gpurun: the job exceeded --max-seconds %lu and could NOT be ended (TerminateJobObject error %lu); it "
                L"ended by itself (exit 124)\n", max_seconds, kill_error);
        fflush(stdout);
        code = 124;
    }
    Sleep(1500);  // the driver writes its event records shortly after a reset
    int resets = driver_resets_since(started);
    if (resets > 0) {
        wprintf(L"gpurun: WARNING: %d NVIDIA driver reset event(s) (nvlddmkm 153) during this job (%.1f s, exit %lu); "
                L"keeping the GPU slot %lu s for the driver to recover. Analyse offline before the next repro.\n",
                resets, seconds, code, cooldown_s);
        fflush(stdout);
        gpu_ledger_state(gpu_holding(slots, L"cool-down after a driver reset").c_str());
        Sleep(cooldown_s * 1000);
    } else {
        wprintf(L"gpurun: done in %.1f s, exit %lu, driver resets: %ls\n", seconds, code, resets == 0 ? L"0" : L"unknown");
    }
    gpu_slots_release(slots);
    return (int)code;
}
