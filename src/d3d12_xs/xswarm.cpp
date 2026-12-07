// xswarm.exe: builds every pipeline the title has made (the journal d3d12_xs keeps beside its caches) into the title's
// pipeline cache file BEFORE the game starts, so that a start creates its host pipelines from the file instead of
// compiling them (README "Persistent caches", the warm-up).
//
//   xswarm [--title <exe>] [--threads <n>] [--changed-only]
//
// It runs as a background job of the user's PC: the process at IDLE priority on at most 8 logical processors (the
// upper half, like the project's other heavy jobs), with XL_PIPELINE_THREADS builder threads (default 8, at most 8).
// The title's identity (cache file and journal names) comes from its executable, default game_scarlett_master.exe
// beside this tool (xlaunch copies it there). The shader cache folder is XL_SHADER_CACHE, as for the game. The log
// goes to GULFSTREAM_LOG, default xswarm.log beside the tool.
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>

// The report XsWarmPipelines fills (xs.h, XsWarmReport: the same layout).
struct WarmReport {
    uint64_t records, pipelines, ready, standin, missing, milliseconds;
    uint32_t saved, reused;
};
using WarmFn = HRESULT(WINAPI*)(const wchar_t* title_exe, WarmReport* report);

int wmain(int argc, wchar_t** argv) {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring dir = self;
    dir.resize(dir.find_last_of(L'\\'));
    SetCurrentDirectoryW(dir.c_str());   // the Agility runtime is loaded from .\D3D12\ beside the modules
    std::wstring title = dir + L"\\game_scarlett_master.exe";
    unsigned threads = 8;
    bool changed_only = false;
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--title") && i + 1 < argc) {
            title = argv[++i];
        } else if (!wcscmp(argv[i], L"--threads") && i + 1 < argc) {
            threads = (unsigned)_wtoi(argv[++i]);
        } else if (!wcscmp(argv[i], L"--changed-only")) {
            changed_only = true;
        } else {
            wprintf(L"xswarm [--title <exe>] [--threads <n, at most 8>] [--changed-only]\n");
            return 2;
        }
    }
    if (threads < 1) threads = 1;
    if (threads > 8) threads = 8;
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    if (si.dwNumberOfProcessors >= 16) {
        SetProcessAffinityMask(GetCurrentProcess(), (DWORD_PTR)0xFF00);   // 8 of the 16 logical processors
    }
    wchar_t value[16];
    swprintf_s(value, L"%u", threads);
    SetEnvironmentVariableW(L"XL_PIPELINE_THREADS", value);
    wchar_t log[MAX_PATH];
    if (!GetEnvironmentVariableW(L"GULFSTREAM_LOG", log, MAX_PATH)) {
        SetEnvironmentVariableW(L"GULFSTREAM_LOG", (dir + L"\\xswarm.log").c_str());
    }
    HMODULE xs = LoadLibraryW((dir + L"\\d3d12_xs.dll").c_str());
    const char* entry = changed_only ? "XsWarmPipelinesIncremental" : "XsWarmPipelines";
    WarmFn warm = xs ? (WarmFn)GetProcAddress(xs, entry) : nullptr;
    if (!warm) {
        wprintf(L"xswarm: d3d12_xs.dll with %hs not found beside the tool (error %lu)\n", entry, GetLastError());
        return 3;
    }
    wprintf(L"xswarm: warming the pipelines of %ls with %u builder threads at idle priority\n", title.c_str(), threads);
    WarmReport r{};
    const HRESULT hr = warm(title.c_str(), &r);
    wprintf(L"xswarm: %#lx: %llu journal records, %llu pipelines processed (%llu built, %llu stand-ins, %u reused), %llu not usable, "
            L"%.1f s, cache file %ls\n",
            hr, r.records, r.pipelines, r.ready, r.standin, r.reused, r.missing, r.milliseconds / 1000.0,
            r.saved ? L"written" : L"NOT written");
    // The module's own threads (pool, saver) are still there: end the process without running their shutdown.
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), SUCCEEDED(hr) && hr != S_FALSE ? 0 : 1);
    return 0;
}
