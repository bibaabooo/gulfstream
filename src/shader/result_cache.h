// result_cache.h: a verdict cache for the GPU benches (xshader_gputest, xshader_gfxtest), README.md "Incremental
// benches". XS_RESULT_CACHE=<folder>: before the bench creates a device, every input that can change its verdict is
// hashed; a run with the same key replays the recorded output and exit code instead of running on the GPU.
//
// The key (all of it, or no replay):
//   - the bench executable's bytes (its comparison, its input patterns, its views and root arguments are its code);
//   - every argument: an argument that names a file folds the file's BYTES (not its path, so a bench folder elsewhere
//     still hits), a comma-separated list of files folds each file's bytes, any other argument its text;
//   - every environment variable named XS_* or XL_* (except XS_RESULT_CACHE), sorted: switches the bench or the
//     translator's runtime contract read;
//   - the adapter the bench uses (the first by high-performance preference: vendor, device, subsystem, revision and the
//     user-mode driver version), and the identity (size, write time) of the D3D12 runtime files the process can load.
// Recorded: only runs that reached a verdict (exit 0 or 1, stdout ending in "<tool>: PASS" or "<tool>: FAIL"); a crash,
// a refusal of the device or a usage error is never recorded. stdout and stderr are replayed as recorded (each in order;
// their interleaving on a shared console is not kept). Entries are written atomically (temporary name, rename).
// The verdict is a function of these inputs when the GPU computation is deterministic, which every bench requires
// anyway (it compares bit for bit). Without XS_RESULT_CACHE the bench runs as before; a full run is that.
#pragma once
#include <windows.h>

#include <dxgi1_6.h>
#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "xl_content_key.h"

namespace xs_result_cache {

inline bool fold_file(xl::ContentKey& key, const char* path) {
    const DWORD attributes = GetFileAttributesA(path);
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    std::vector<uint8_t> bytes((size_t)size.QuadPart);
    DWORD got = 0;
    const bool ok = bytes.empty() || (ReadFile(f, bytes.data(), (DWORD)bytes.size(), &got, nullptr) && got == bytes.size());
    CloseHandle(f);
    if (!ok) return false;
    xl::fold_content(key, 0x46494c45ull);  // "FILE"
    xl::fold_content(key, bytes.data(), bytes.size());
    return true;
}

inline void fold_identity(xl::ContentKey& key, const wchar_t* path) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &d)) {
        xl::fold_content(key, 0x4e4f4e45ull);  // none
        return;
    }
    xl::fold_content(key, ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow);
    xl::fold_content(key, ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime);
}

inline bool fold_adapter(xl::ContentKey& key) {
    IDXGIFactory6* factory = nullptr;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
    IDXGIAdapter1* adapter = nullptr;
    bool ok = SUCCEEDED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)));
    if (ok) {
        DXGI_ADAPTER_DESC1 d{};
        LARGE_INTEGER umd{};
        ok = SUCCEEDED(adapter->GetDesc1(&d)) && SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd));
        for (uint64_t v : {(uint64_t)d.VendorId, (uint64_t)d.DeviceId, (uint64_t)d.SubSysId, (uint64_t)d.Revision,
                           (uint64_t)umd.QuadPart})
            xl::fold_content(key, v);
        adapter->Release();
    }
    factory->Release();
    return ok;
}

inline bool key_of(int argc, char** argv, const char* tool, xl::ContentKey& key) {
    key = {0x7872657375ull, 1};  // "xresu", format 1
    xl::fold_content(key, tool, strlen(tool));
    wchar_t self[MAX_PATH];
    char self_a[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, self, MAX_PATH) || !GetModuleFileNameA(nullptr, self_a, MAX_PATH) ||
        !fold_file(key, self_a))
        return false;
    for (int i = 1; i < argc; i++) {
        xl::fold_content(key, 0x415247ull + i);  // "ARG" and its position
        if (fold_file(key, argv[i])) continue;
        // a comma-separated list of files (gfxtest --imm a.hlsl,b.hlsl): each file's bytes
        std::string arg(argv[i]);
        bool files = arg.find(',') != std::string::npos;
        xl::ContentKey parts = key;
        for (size_t at = 0; files && at <= arg.size();) {
            size_t end = arg.find(',', at);
            if (end == std::string::npos) end = arg.size();
            files = fold_file(parts, arg.substr(at, end - at).c_str());
            at = end + 1;
        }
        if (files) key = parts;
        else xl::fold_content(key, arg.data(), arg.size());
    }
    std::vector<std::wstring> env;
    if (wchar_t* block = GetEnvironmentStringsW()) {
        for (const wchar_t* v = block; *v; v += wcslen(v) + 1) {
            if ((!_wcsnicmp(v, L"XS_", 3) || !_wcsnicmp(v, L"XL_", 3)) && _wcsnicmp(v, L"XS_RESULT_CACHE=", 16) != 0)
                env.emplace_back(v);
        }
        FreeEnvironmentStringsW(block);
    }
    std::sort(env.begin(), env.end());
    for (const auto& v : env) xl::fold_content(key, v.data(), v.size() * sizeof(wchar_t));
    if (!fold_adapter(key)) return false;
    wchar_t system[MAX_PATH];
    const UINT n = GetSystemDirectoryW(system, MAX_PATH);
    if (!n || n >= MAX_PATH - 20) return false;
    for (const wchar_t* dll : {L"\\d3d12.dll", L"\\D3D12Core.dll", L"\\dxgi.dll"})
        fold_identity(key, (std::wstring(system) + dll).c_str());
    std::wstring beside(self);
    beside.resize(beside.find_last_of(L"\\/") + 1);
    fold_identity(key, (beside + L"D3D12\\D3D12Core.dll").c_str());
    return true;
}

constexpr uint32_t kMagic = 0x32435258;  // XRC2: code, stdout size, stderr size, stdout, stderr

// One stream of the bench redirected into a temporary file, for the time of the run.
struct Capture {
    FILE* stream;
    int saved = -1;
    FILE* file = nullptr;
    std::string path;
    bool begin(FILE* s, const std::string& p) {
        stream = s;
        path = p;
        fflush(stream);
        saved = _dup(_fileno(stream));
        file = fopen(path.c_str(), "w+b");
        if (saved < 0 || !file || _dup2(_fileno(file), _fileno(stream)) != 0) {
            end();
            return false;
        }
        return true;
    }
    // Restores the stream and returns what was written to it (also passed on to the stream).
    std::string end() {
        std::string out;
        if (saved >= 0) {
            fflush(stream);
            _dup2(saved, _fileno(stream));
            _close(saved);
            saved = -1;
        }
        if (file) {
            fseek(file, 0, SEEK_END);
            out.resize((size_t)ftell(file));
            fseek(file, 0, SEEK_SET);
            if (!out.empty() && fread(out.data(), 1, out.size(), file) != out.size()) out.clear();
            fclose(file);
            file = nullptr;
            DeleteFileA(path.c_str());
        }
        fwrite(out.data(), 1, out.size(), stream);
        fflush(stream);
        return out;
    }
};

// Runs `body` unless XS_RESULT_CACHE holds this exact run's verdict. Returns the exit code.
inline int run(int argc, char** argv, const char* tool, int (*body)(int, char**)) {
    char dir[MAX_PATH];
    const DWORD len = GetEnvironmentVariableA("XS_RESULT_CACHE", dir, MAX_PATH);
    xl::ContentKey key{};
    if (!len || len >= MAX_PATH || !key_of(argc, argv, tool, key)) return body(argc, argv);
    char path[MAX_PATH + 64];
    CreateDirectoryA(dir, nullptr);
    snprintf(path, sizeof path, "%s\\%016llx%016llx.xrc", dir, (unsigned long long)key.a, (unsigned long long)key.b);
    if (FILE* f = fopen(path, "rb")) {
        uint32_t head[4] = {};
        std::string out, err;
        bool ok = fread(head, sizeof head, 1, f) == 1 && head[0] == kMagic && head[1] <= 1 && head[2] < (64u << 20) &&
                  head[3] < (64u << 20);
        if (ok) {
            out.resize(head[2]);
            err.resize(head[3]);
            ok = (out.empty() || fread(out.data(), 1, out.size(), f) == out.size()) &&
                 (err.empty() || fread(err.data(), 1, err.size(), f) == err.size());
        }
        fclose(f);
        if (ok) {
            fwrite(out.data(), 1, out.size(), stdout);
            fflush(stdout);
            fwrite(err.data(), 1, err.size(), stderr);
            fprintf(stderr, "%s: result cache: verdict replayed (%016llx%016llx)\n", tool, (unsigned long long)key.a,
                    (unsigned long long)key.b);
            return (int)head[1];
        }
    }
    // A miss: run with stdout and stderr captured in temporary files, then pass them on and record them.
    CreateDirectoryA(dir, nullptr);
    char base[MAX_PATH + 96];
    snprintf(base, sizeof base, "%s.%lu", path, GetCurrentProcessId());
    Capture out_capture, err_capture;
    if (!out_capture.begin(stdout, std::string(base) + ".out")) return body(argc, argv);
    if (!err_capture.begin(stderr, std::string(base) + ".err")) {
        out_capture.end();
        return body(argc, argv);
    }
    const int code = body(argc, argv);
    const std::string err = err_capture.end();
    const std::string out = out_capture.end();
    // the bench's last line is its verdict; anything else (a CHECK that failed, a lost device) is not recorded
    const std::string last = std::string(tool) + (code == 0 ? ": PASS" : ": FAIL");
    size_t end = out.size();
    while (end && (out[end - 1] == '\n' || out[end - 1] == '\r')) end--;
    const bool verdict = (code == 0 || code == 1) && end >= last.size() && end + 2 >= out.size() &&
                         out.compare(end - last.size(), last.size(), last) == 0;
    if (verdict && out.size() < (64u << 20) && err.size() < (64u << 20)) {
        const std::string tmp = std::string(base) + ".tmp";
        if (FILE* f = fopen(tmp.c_str(), "wb")) {
            const uint32_t head[4] = {kMagic, (uint32_t)code, (uint32_t)out.size(), (uint32_t)err.size()};
            const bool ok = fwrite(head, sizeof head, 1, f) == 1 &&
                            (out.empty() || fwrite(out.data(), 1, out.size(), f) == out.size()) &&
                            (err.empty() || fwrite(err.data(), 1, err.size(), f) == err.size());
            if (fclose(f) == 0 && ok && MoveFileExA(tmp.c_str(), path, MOVEFILE_REPLACE_EXISTING)) return code;
            DeleteFileA(tmp.c_str());
        }
    }
    return code;
}

}  // namespace xs_result_cache
