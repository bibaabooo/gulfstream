// gulfstream: shared pieces of the replacement modules (logging, placeholders for calls not written yet).
#pragma once
#include <windows.h>
#include <intrin.h>
#include <cstdarg>
#include <cstdio>

namespace xl {

// One line into the log file GULFSTREAM_LOG names (default: gulfstream.log beside the modules), flushed at once:
// a title that dies in the next instruction still leaves its last call behind.
inline HANDLE log_file() {
    static HANDLE file = [] {
        wchar_t path[MAX_PATH];
        if (!GetEnvironmentVariableW(L"GULFSTREAM_LOG", path, MAX_PATH)) {
            lstrcpyW(path, L"gulfstream.log");
        }
        return CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    }();
    return file;
}
// A line written as it is (ending in a line feed), with no formatting and almost no stack: for a thread whose stack
// has overflowed (xlrt.cpp fatal_unhandled).
inline void log_raw(const char* text, DWORD length) {
    DWORD written;
    HANDLE file = log_file();
    if (file != INVALID_HANDLE_VALUE) WriteFile(file, text, length, &written, nullptr);
}
inline void log(const char* format, ...) {
    HANDLE file = log_file();
    char line[1024];
    int n = _snprintf_s(line, sizeof line, _TRUNCATE, "[%6lu] ", GetCurrentThreadId());
    va_list args;
    va_start(args, format);
    int m = _vsnprintf_s(line + n, sizeof line - n - 2, _TRUNCATE, format, args);
    va_end(args);
    n += m < 0 ? (int)strlen(line + n) : m;
    line[n++] = '\n';
    DWORD written;
    if (file != INVALID_HANDLE_VALUE) {
        WriteFile(file, line, n, &written, nullptr);
    }
}

}  // namespace xl

// A call the title imports that is not written yet: says so the first three times (with its first four
// arguments and the caller) and answers 0. Every one of these is to be replaced by the real thing.
#define XL_STUB(module, name)                                                                              \
    extern "C" __declspec(noinline) unsigned long long name(unsigned long long a, unsigned long long b,   \
                                                             unsigned long long c, unsigned long long d) { \
        static volatile long calls;                                                                        \
        if (_InterlockedIncrement(&calls) <= 3) {                                                          \
            xl::log("STUB %s!%s(%#llx, %#llx, %#llx, %#llx) called from %p", module, #name, a, b, c, d,    \
                    _ReturnAddress());                                                                     \
        }                                                                                                  \
        return 0;                                                                                          \
    }
