// memguard_test: the memory guard's decisions (memguard.h) with given numbers. CPU only: no title, no GPU, no reading of
// the machine's memory. Exit code 0: passed.
//   mem_verdict: the start decision (commit headroom, GPU local budget, unknown values, checks turned off).
//   MemCritical: the run-time rule (headroom below 2 GiB for 10 s in a row; repeated every minute; recovery).
//   mem_limits_from_env: defaults and the switches.
#include "memguard.h"
#include <cmath>
#include <cstdio>
#include <limits>

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) failures++;
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
}

static MemReading reading(double headroom, double budget) {
    MemReading r;
    r.commit_known = true;
    r.commit_headroom_gib = headroom;
    r.vram_known = true;
    r.vram_budget_gib = budget;
    return r;
}

int main() {
    printf("memguard_test: start decision\n");
    const MemLimits d;  // defaults
    check(d.min_commit_headroom_gib == 14.0 && d.min_vram_budget_gib == 12.0 && d.wait_seconds == 900 && !d.abort_on_critical,
          "defaults: 14 GiB commit headroom, 12 GiB GPU budget, 900 s wait, no abort");
    check(mem_verdict(reading(40.0, 15.0), d).ok, "an idle machine (40 GiB headroom, 15 GiB budget) starts");
    check(mem_verdict(reading(14.0, 12.0), d).ok, "exactly at both limits starts");
    MemVerdict v = mem_verdict(reading(13.9, 15.0), d);
    check(!v.ok && v.why.find(L"commit headroom 13.9") != std::wstring::npos && v.why.find(L"GPU") == std::wstring::npos,
          "13.9 GiB headroom: short, the reason names commit only");
    v = mem_verdict(reading(40.0, 11.9), d);
    check(!v.ok && v.why.find(L"GPU local budget 11.9") != std::wstring::npos && v.why.find(L"commit") == std::wstring::npos,
          "11.9 GiB GPU budget: short, the reason names the GPU only");
    v = mem_verdict(reading(66.7 - 65.8, 6.0), d);
    check(!v.ok && v.why.find(L"commit") != std::wstring::npos && v.why.find(L"GPU") != std::wstring::npos,
          "the 22:50 incident (commit 65.8 of 66.7 GiB, budget 6 GiB): short, both reasons");
    MemReading unknown = reading(40.0, 15.0);
    unknown.commit_known = false;
    check(!mem_verdict(unknown, d).ok, "commit unreadable: short (fail closed)");
    unknown = reading(40.0, 15.0);
    unknown.vram_known = false;
    check(!mem_verdict(unknown, d).ok, "GPU budget unreadable: short (fail closed)");
    check(!mem_verdict(reading(std::numeric_limits<double>::quiet_NaN(), 15.0), d).ok, "NaN headroom: short");
    MemLimits off = d;
    off.min_commit_headroom_gib = 0;
    off.min_vram_budget_gib = 0;
    MemReading none;
    check(mem_verdict(none, off).ok && mem_verdict(reading(0.1, 0.1), off).ok, "both limits 0: no check, starts even unread");
    MemLimits commit_only = d;
    commit_only.min_vram_budget_gib = 0;
    unknown = reading(40.0, 0.0);
    unknown.vram_known = false;
    check(mem_verdict(unknown, commit_only).ok && !mem_verdict(reading(5.0, 15.0), commit_only).ok,
          "XL_MIN_VRAM_BUDGET_GB=0: the GPU budget is not read into the decision, commit still is");

    printf("memguard_test: during the run (below %.0f GiB for %llu s)\n", kMemCriticalGiB, kMemCriticalMs / 1000);
    {
        MemCritical c;
        check(c.update(true, 3.0, 0) == MemCritical::None, "3 GiB: nothing");
        check(c.update(true, 1.5, 1000) == MemCritical::None, "below 2 GiB: a stretch starts, nothing said yet");
        check(c.update(true, 1.5, 10999) == MemCritical::None, "9.999 s below: still nothing");
        check(c.update(true, 1.5, 11000) == MemCritical::Critical, "10 s below: CRITICAL");
        check(c.update(true, 1.0, 20000) == MemCritical::None, "said once, not every second");
        check(c.update(false, 0.0, 40000) == MemCritical::None, "an unreadable reading changes nothing");
        check(c.update(true, 1.0, 70999) == MemCritical::None, "59.999 s after: not yet repeated");
        check(c.update(true, 1.0, 71000) == MemCritical::StillCritical, "a minute after: said again");
        check(c.update(true, 2.0, 72000) == MemCritical::Recovered, "2 GiB again: recovered");
        check(c.update(true, 2.5, 73000) == MemCritical::None, "recovery said once");
    }
    {
        MemCritical c;  // dips shorter than 10 s, broken by one good reading, never add up
        c.update(true, 1.0, 0);
        c.update(true, 1.0, 9000);
        check(c.update(true, 2.1, 9500) == MemCritical::None, "a 9.5 s dip that recovers: nothing said (no recovery either)");
        check(c.update(true, 1.0, 10000) == MemCritical::None && c.update(true, 1.0, 19999) == MemCritical::None,
              "the next dip counts from its own start");
        check(c.update(true, 1.0, 20000) == MemCritical::Critical, "... and is critical 10 s after it");
    }
    {
        MemCritical c;  // an unreadable reading neither starts a stretch nor ends one
        check(c.update(false, 0.0, 0) == MemCritical::None && !c.below, "unreadable first: no stretch");
        c.update(true, 1.0, 1000);
        c.update(false, 5.0, 6000);
        check(c.update(true, 1.0, 11000) == MemCritical::Critical, "a stretch with an unreadable reading in it still counts");
    }

    printf("memguard_test: switches\n");
    for (const wchar_t* name : {L"XL_MIN_COMMIT_HEADROOM_GB", L"XL_MIN_VRAM_BUDGET_GB", L"XL_MEM_WAIT_SECONDS", L"XL_MEM_ABORT"})
        SetEnvironmentVariableW(name, nullptr);
    MemLimits e = mem_limits_from_env();
    check(e.min_commit_headroom_gib == 14.0 && e.min_vram_budget_gib == 12.0 && e.wait_seconds == 900 && !e.abort_on_critical,
          "unset: the defaults");
    SetEnvironmentVariableW(L"XL_MIN_COMMIT_HEADROOM_GB", L"7.5");
    SetEnvironmentVariableW(L"XL_MIN_VRAM_BUDGET_GB", L"0");
    SetEnvironmentVariableW(L"XL_MEM_WAIT_SECONDS", L"60");
    SetEnvironmentVariableW(L"XL_MEM_ABORT", L"1");
    e = mem_limits_from_env();
    check(e.min_commit_headroom_gib == 7.5 && e.min_vram_budget_gib == 0 && e.wait_seconds == 60 && e.abort_on_critical,
          "7.5 / 0 / 60 / XL_MEM_ABORT=1 are taken");
    SetEnvironmentVariableW(L"XL_MIN_COMMIT_HEADROOM_GB", L"-3");
    SetEnvironmentVariableW(L"XL_MIN_VRAM_BUDGET_GB", L"lots");
    SetEnvironmentVariableW(L"XL_MEM_WAIT_SECONDS", L"1e12");
    SetEnvironmentVariableW(L"XL_MEM_ABORT", L"yes");
    e = mem_limits_from_env();
    check(e.min_commit_headroom_gib == 14.0 && e.min_vram_budget_gib == 12.0 && e.wait_seconds == 86400 && !e.abort_on_critical,
          "negative or not a number: the default; the wait at most a day; only XL_MEM_ABORT=1 aborts");

    printf(failures ? "memguard_test: %d FAILED\n" : "memguard_test: passed\n", failures);
    return failures ? 1 : 0;
}
