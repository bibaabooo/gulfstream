// xlrt.dll: the pieces of the console's system that are neither memory, graphics, storage nor audio.
// What it offers to the other modules of the layer (it is loaded because acphal.dll, which the title imports,
// imports it).
#pragma once

#ifdef XLRT_BUILD
#define XLRT_API extern "C" __declspec(dllexport)
#else
#define XLRT_API extern "C" __declspec(dllimport)
#endif

// Called once from a module the title imports, while the process is still loading: places our functions in the
// title's import table (paths; see drives.cpp). Safe to call more than once.
XLRT_API void XlrtStart();

// The folders of this run: 0 the game folder (never written), 1 the data folder (what the title writes: drives,
// saves, local storage), 2 the folder of the executable and our modules. No trailing backslash.
XLRT_API const wchar_t* XlrtFolder(int which);

// A path as the title names it (console drives: G:\ is its package, T:\ its temporary space ...) -> the host
// path. Returns `in` when nothing changes, else `buffer`; nullptr when the result does not fit.
// *read_only is set when the path lies in the game folder, which nothing may write.
XLRT_API const wchar_t* XlrtHostPath(const wchar_t* in, wchar_t* buffer, unsigned capacity, int* read_only);

// Writes what the sound recording holds so far to its files and logs the counters (xlrt_audio.cpp). For tests.
XLRT_API void XlrtSoundFlush();
