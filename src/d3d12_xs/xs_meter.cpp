// d3d12_xs: bytes held by other modules, counted at their import tables (xs_meter.h).
#include "xs_meter.h"

#include <psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <utility>

#include "xl.h"

namespace xs {
namespace meter {
namespace {

constexpr int kSlots = 16;
struct Slot {
    HMODULE module;
    char name[40];
    bool compiler;
    std::atomic<int64_t> heap_bytes, va_bytes, crt_bytes;
    // what the import table held before (forwarders already resolved by the loader)
    decltype(&HeapAlloc) heap_alloc;
    decltype(&HeapReAlloc) heap_realloc;
    decltype(&HeapFree) heap_free;
    decltype(&VirtualAlloc) virtual_alloc;
    decltype(&VirtualFree) virtual_free;
    void*(__cdecl* crt_malloc)(size_t);
    void(__cdecl* crt_free)(void*);
    void*(__cdecl* crt_calloc)(size_t, size_t);
    void*(__cdecl* crt_realloc)(void*, size_t);
};
Slot g_slots[kSlots];
std::atomic<int> g_slot_count;
std::atomic<bool> g_compiler_metered;
size_t(__cdecl* g_msize)(void*);
SRWLOCK g_patch_lock = SRWLOCK_INIT;
thread_local int64_t t_bytes, t_peak;   // the compiler's bytes allocated by this thread (net), and their peak

// ---- compiles in flight and the heavy lane ----------------------------------------------------------------------
// A compile registers its thread (compile_begin/compile_end). Only ONE compile at a time may hold more than the light
// limit of the compiler's memory (the "heavy" one); another compile that would pass the limit waits at its next
// allocation, inside the compiler's call to HeapAlloc / HeapReAlloc / VirtualAlloc and BEFORE the original is called
// (so no heap lock is held), until the heavy one has ended. Measured in the game (2026-11-30): ordinary compiles take
// 12-51 MiB, a few programs take 3.3 GiB each for minutes; four of them at once held 13 GiB.
// Hard limit: a compile whose working memory would pass it is a runaway (measured: one compute program grew to 8.7 GiB
// in 200 s and did not end; nothing the gate admits can bound that). It is PARKED at that allocation (before the
// original call: no heap lock held) and never goes on: its memory stays at the limit instead of growing, its heavy
// slot is given up, the gate stops counting it, on_park (the gate) records the pipeline so that no later start
// compiles it and has the pool start another compile thread. A driver compile cannot be cancelled in the process.
// Watchdog: a waiting compile goes on (and is not held again) when the heavy compile has made no allocation for 2 s
// or no frame was presented for 500 ms while it waits: it may hold a lock of the driver that the others need.
constexpr int kActive = 32;
struct Active {
    std::atomic<DWORD> tid;
    std::atomic<int64_t> bytes;
    uint64_t key, since;
    uint8_t kind;
    std::atomic<uint8_t> waiting, parked;
};
Active g_active[kActive];
thread_local int t_active = -1;          // this thread's entry while it compiles
thread_local bool t_unthrottled;         // the watchdog let this compile go: not held again
std::atomic<DWORD> g_heavy;              // the thread of the heavy compile (0: none)
std::atomic<uint64_t> g_heavy_allocs, g_throttle_waits, g_throttle_ticks, g_watchdog_owner, g_watchdog_frames,
    g_heavy_compiles;
std::atomic<uint32_t> g_waiting_now;
int64_t g_light_limit;                   // 0: no lane
int64_t g_hard_limit;                    // 0: none
void (*g_on_park)(int64_t);
HANDLE g_unpark = CreateEventW(nullptr, TRUE, FALSE, nullptr);
std::atomic<uint32_t> g_parked_now;
std::atomic<uint64_t> g_parked_total;
thread_local bool t_parked_once;
const std::atomic<uint64_t>* g_frames;

void throttle_wait() {
    const DWORD me = GetCurrentThreadId();
    g_throttle_waits++;
    g_waiting_now++;
    if (t_active >= 0) g_active[t_active].waiting = 1;
    const ULONGLONG from = GetTickCount64();
    uint64_t owner_seen = g_heavy_allocs.load(), frames_seen = g_frames ? g_frames->load() : 0;
    ULONGLONG owner_at = from, frames_at = from;
    for (;;) {
        DWORD none = 0;
        if (g_heavy.compare_exchange_strong(none, me)) {
            g_heavy_compiles++;
            break;
        }
        DWORD owner = none;
        WaitOnAddress(&g_heavy, &owner, sizeof owner, 50);
        const ULONGLONG now = GetTickCount64();
        const uint64_t o = g_heavy_allocs.load(), f = g_frames ? g_frames->load() : 0;
        if (o != owner_seen) owner_seen = o, owner_at = now;
        if (f != frames_seen) frames_seen = f, frames_at = now;
        if (now - owner_at >= 2000) {
            g_watchdog_owner++;
            t_unthrottled = true;
            break;
        }
        if (g_frames && now - frames_at >= 500) {
            g_watchdog_frames++;
            t_unthrottled = true;
            break;
        }
    }
    g_throttle_ticks += GetTickCount64() - from;
    if (t_active >= 0) g_active[t_active].waiting = 0;
    g_waiting_now--;
}

void park() {
    t_parked_once = true;
    const DWORD me = GetCurrentThreadId();
    DWORD owner = me;
    if (g_heavy.compare_exchange_strong(owner, 0)) WakeByAddressAll(&g_heavy);
    if (t_active >= 0) g_active[t_active].parked = 1;
    g_parked_now++;
    g_parked_total++;
    if (g_on_park) g_on_park(t_bytes);
    WaitForSingleObject(g_unpark, INFINITE);
    g_parked_now--;
    if (t_active >= 0) g_active[t_active].parked = 0;
    t_unthrottled = true;
}

// Before the compiler takes `n` more bytes on this thread.
inline void before_grow(int64_t n) {
    if (t_active < 0 || n <= 0) return;
    if (g_hard_limit && !t_parked_once && t_bytes + n > g_hard_limit) {
        park();
        return;
    }
    if (!g_light_limit || t_unthrottled) return;
    const DWORD me = GetCurrentThreadId(), owner = g_heavy.load(std::memory_order_relaxed);
    if (owner == me) {
        g_heavy_allocs.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (t_bytes + n <= g_light_limit) return;
    DWORD none = 0;
    if (owner == 0 && g_heavy.compare_exchange_strong(none, me)) {
        g_heavy_compiles++;
        return;
    }
    throttle_wait();
}

uint64_t page_round(uint64_t n) { return (n + 4095) & ~4095ull; }

// Committed bytes in [a, a + n) of a's allocation (n == 0: to the end of the allocation).
int64_t committed_in(const void* a, size_t n) {
    uintptr_t at = (uintptr_t)a & ~4095ull;
    const uintptr_t end = n ? page_round((uintptr_t)a + n) : ~0ull;
    MEMORY_BASIC_INFORMATION m;
    void* alloc = nullptr;
    int64_t sum = 0;
    while (at < end && VirtualQuery((void*)at, &m, sizeof m)) {
        if (!alloc) alloc = m.AllocationBase;
        if (m.AllocationBase != alloc || m.State == MEM_FREE) break;
        const uintptr_t top = (std::min)((uintptr_t)m.BaseAddress + m.RegionSize, end);
        if (m.State == MEM_COMMIT) sum += (int64_t)(top - at);
        at = top;
    }
    return sum;
}

inline void add(Slot& s, std::atomic<int64_t>& to, int64_t d) {
    to.fetch_add(d, std::memory_order_relaxed);
    if (s.compiler) {
        t_bytes += d;
        if (t_bytes > t_peak) t_peak = t_bytes;
        if (t_active >= 0) g_active[t_active].bytes.store(t_bytes, std::memory_order_relaxed);
    }
}

template <int M> LPVOID WINAPI hk_heap_alloc(HANDLE h, DWORD f, SIZE_T n) {
    Slot& s = g_slots[M];
    if (s.compiler) before_grow((int64_t)n);
    LPVOID r = s.heap_alloc(h, f, n);
    if (r) add(s, s.heap_bytes, (int64_t)n);
    return r;
}
template <int M> LPVOID WINAPI hk_heap_realloc(HANDLE h, DWORD f, LPVOID p, SIZE_T n) {
    Slot& s = g_slots[M];
    const SIZE_T old = p ? HeapSize(h, 0, p) : 0;
    if (s.compiler) before_grow((int64_t)n - (old == (SIZE_T)-1 ? 0 : (int64_t)old));
    LPVOID r = s.heap_realloc(h, f, p, n);
    if (r) add(s, s.heap_bytes, (int64_t)n - (old == (SIZE_T)-1 ? 0 : (int64_t)old));
    return r;
}
template <int M> BOOL WINAPI hk_heap_free(HANDLE h, DWORD f, LPVOID p) {
    Slot& s = g_slots[M];
    const SIZE_T old = p ? HeapSize(h, 0, p) : 0;
    const BOOL ok = s.heap_free(h, f, p);
    if (ok && p && old != (SIZE_T)-1) add(s, s.heap_bytes, -(int64_t)old);
    return ok;
}
template <int M> LPVOID WINAPI hk_virtual_alloc(LPVOID a, SIZE_T n, DWORD type, DWORD protect) {
    Slot& s = g_slots[M];
    const int64_t before = a && (type & MEM_COMMIT) ? committed_in(a, n) : 0;
    if (s.compiler && (type & MEM_COMMIT)) before_grow((int64_t)page_round(n) - before);
    LPVOID r = s.virtual_alloc(a, n, type, protect);
    if (r && (type & MEM_COMMIT)) {
        const uintptr_t lo = (uintptr_t)r & ~4095ull, hi = page_round((uintptr_t)r + n);
        add(s, s.va_bytes, (int64_t)(hi - lo) - before);
    }
    return r;
}
template <int M> BOOL WINAPI hk_virtual_free(LPVOID a, SIZE_T n, DWORD type) {
    Slot& s = g_slots[M];
    const int64_t gone = (type & MEM_RELEASE) ? committed_in(a, 0) : (type & MEM_DECOMMIT) ? committed_in(a, n) : 0;
    const BOOL ok = s.virtual_free(a, n, type);
    if (ok && gone) add(s, s.va_bytes, -gone);
    return ok;
}
template <int M> void* __cdecl hk_malloc(size_t n) {
    void* r = g_slots[M].crt_malloc(n);
    if (r) g_slots[M].crt_bytes.fetch_add((int64_t)n, std::memory_order_relaxed);
    return r;
}
template <int M> void* __cdecl hk_calloc(size_t c, size_t n) {
    void* r = g_slots[M].crt_calloc(c, n);
    if (r) g_slots[M].crt_bytes.fetch_add((int64_t)(c * n), std::memory_order_relaxed);
    return r;
}
template <int M> void* __cdecl hk_realloc(void* p, size_t n) {
    const size_t old = p && g_msize ? g_msize(p) : 0;
    void* r = g_slots[M].crt_realloc(p, n);
    if (r || !n) g_slots[M].crt_bytes.fetch_add((int64_t)(r ? n : 0) - (int64_t)old, std::memory_order_relaxed);
    return r;
}
template <int M> void __cdecl hk_free(void* p) {
    if (p && g_msize) g_slots[M].crt_bytes.fetch_sub((int64_t)g_msize(p), std::memory_order_relaxed);
    g_slots[M].crt_free(p);
}

struct Hooks {
    void* f[9];
};
template <int M> constexpr Hooks hooks_of() {
    return Hooks{{(void*)&hk_heap_alloc<M>, (void*)&hk_heap_realloc<M>, (void*)&hk_heap_free<M>,
                  (void*)&hk_virtual_alloc<M>, (void*)&hk_virtual_free<M>, (void*)&hk_malloc<M>, (void*)&hk_free<M>,
                  (void*)&hk_calloc<M>, (void*)&hk_realloc<M>}};
}
template <int... I> constexpr auto hook_table(std::integer_sequence<int, I...>) {
    return std::array<Hooks, sizeof...(I)>{hooks_of<I>()...};
}
const auto g_hooks = hook_table(std::make_integer_sequence<int, kSlots>{});
const char* const kNames[9] = {"HeapAlloc", "HeapReAlloc", "HeapFree", "VirtualAlloc", "VirtualFree",
                               "malloc", "free", "calloc", "realloc"};

// Points one module's import entries at slot `slot`'s counters; how many entries. Under g_patch_lock.
int patch(HMODULE module, int slot) {
    auto* base = (uint8_t*)module;
    auto* nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    Slot& s = g_slots[slot];
    int n = 0;
    for (auto* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        auto* names = (IMAGE_THUNK_DATA64*)(base + d->OriginalFirstThunk);
        auto* iat = (IMAGE_THUNK_DATA64*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const char* fn = ((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name;
            for (int k = 0; k < 9; k++) {
                if (strcmp(fn, kNames[k])) continue;
                void* old = (void*)iat->u1.Function;
                switch (k) {
                case 0: s.heap_alloc = (decltype(s.heap_alloc))old; break;
                case 1: s.heap_realloc = (decltype(s.heap_realloc))old; break;
                case 2: s.heap_free = (decltype(s.heap_free))old; break;
                case 3: s.virtual_alloc = (decltype(s.virtual_alloc))old; break;
                case 4: s.virtual_free = (decltype(s.virtual_free))old; break;
                case 5: s.crt_malloc = (decltype(s.crt_malloc))old; break;
                case 6: s.crt_free = (decltype(s.crt_free))old; break;
                case 7: s.crt_calloc = (decltype(s.crt_calloc))old; break;
                case 8: s.crt_realloc = (decltype(s.crt_realloc))old; break;
                }
                DWORD was;
                if (VirtualProtect(&iat->u1.Function, 8, PAGE_READWRITE, &was)) {
                    InterlockedExchangePointer((void**)&iat->u1.Function, g_hooks[slot].f[k]);
                    VirtualProtect(&iat->u1.Function, 8, was, &was);
                    n++;
                }
                break;
            }
        }
    }
    return n;
}

// The hosts' shader compilers: NVIDIA, AMD, Intel.
bool is_compiler(const char* name) {
    return !_stricmp(name, "nvgpucomp64.dll") || !_stricmp(name, "amdxc64.dll") || !_stricmp(name, "igc64.dll");
}
bool census_wants(const char* name) {
    return !_strnicmp(name, "nv", 2) || !_stricmp(name, "D3D12Core.dll") || !_stricmp(name, "dxcompiler.dll") ||
           !_stricmp(name, "dxil.dll") || !_stricmp(name, "d3d12_xs.dll") || !_stricmp(name, "d3d12.dll");
}

bool watch_locked(HMODULE module, const char* name, bool compiler) {
    const int count = g_slot_count.load();
    for (int s = 0; s < count; s++) {
        if (g_slots[s].module == module) return false;
    }
    if (count >= kSlots) return false;
    if (!g_msize) {
        if (HMODULE crt = GetModuleHandleW(L"ucrtbase.dll")) g_msize = (size_t(__cdecl*)(void*))GetProcAddress(crt, "_msize");
    }
    Slot& s = g_slots[count];
    s.module = module;
    s.compiler = compiler;
    lstrcpynA(s.name, name, sizeof s.name);
    g_slot_count.store(count + 1);   // visible before the first entry points at it
    const int n = patch(module, count);
    if (compiler && n) g_compiler_metered = true;
    xl::log("d3d12_xs meter: %s: %d import entries counted%s", name, n, compiler ? " (the shader compiler)" : "");
    return n != 0;
}

}  // namespace

void start(bool all) {
    HMODULE mods[1024];
    DWORD bytes = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) return;
    AcquireSRWLockExclusive(&g_patch_lock);
    for (DWORD i = 0; i < bytes / sizeof(HMODULE); i++) {
        char name[MAX_PATH];
        if (!GetModuleBaseNameA(GetCurrentProcess(), mods[i], name, MAX_PATH)) continue;
        const bool compiler = is_compiler(name);
        if (compiler || (all && census_wants(name))) watch_locked(mods[i], name, compiler);
    }
    ReleaseSRWLockExclusive(&g_patch_lock);
}

bool watch(HMODULE module, const char* name, bool compiler) {
    AcquireSRWLockExclusive(&g_patch_lock);
    const bool ok = watch_locked(module, name, compiler);
    ReleaseSRWLockExclusive(&g_patch_lock);
    return ok;
}

bool compiler_metered() { return g_compiler_metered.load(std::memory_order_relaxed); }

int64_t compiler_bytes() {
    int64_t sum = 0;
    const int count = g_slot_count.load();
    for (int s = 0; s < count; s++) {
        if (g_slots[s].compiler) sum += g_slots[s].heap_bytes.load(std::memory_order_relaxed) + g_slots[s].va_bytes.load(std::memory_order_relaxed);
    }
    return sum;
}

void thread_reset() { t_bytes = t_peak = 0; }

void compile_begin(uint64_t key, uint8_t kind) {
    t_bytes = t_peak = 0;
    t_unthrottled = false;
    t_parked_once = false;
    const DWORD me = GetCurrentThreadId();
    for (int i = 0; i < kActive; i++) {
        DWORD none = 0;
        if (g_active[i].tid.compare_exchange_strong(none, me)) {
            g_active[i].bytes = 0;
            g_active[i].key = key;
            g_active[i].kind = kind;
            g_active[i].since = GetTickCount64();
            t_active = i;
            return;
        }
    }
}

void compile_end() {
    const DWORD me = GetCurrentThreadId();
    DWORD owner = me;
    if (g_heavy.compare_exchange_strong(owner, 0)) WakeByAddressAll(&g_heavy);
    if (t_active >= 0) {
        g_active[t_active].bytes = 0;
        g_active[t_active].tid = 0;
        t_active = -1;
    }
}

int64_t working_bytes() {
    int64_t sum = 0;
    for (Active& a : g_active) {
        if (a.tid.load(std::memory_order_relaxed) && !a.parked.load(std::memory_order_relaxed)) sum += a.bytes.load(std::memory_order_relaxed);
    }
    return sum;
}

int64_t parked_bytes() {
    int64_t sum = 0;
    for (Active& a : g_active) {
        if (a.tid.load(std::memory_order_relaxed) && a.parked.load(std::memory_order_relaxed)) sum += a.bytes.load(std::memory_order_relaxed);
    }
    return sum;
}

uint32_t parked_now() { return g_parked_now.load(); }
void unpark_all() { SetEvent(g_unpark); }

uint32_t waiting_now() { return g_waiting_now.load(); }

void set_heavy_lane(int64_t light_limit, const std::atomic<uint64_t>* frames, int64_t hard_limit,
                    void (*on_park)(int64_t bytes)) {
    g_light_limit = light_limit;
    g_frames = frames;
    g_hard_limit = hard_limit;
    g_on_park = on_park;
}

void lane_counters(LaneCounters* out) {
    out->heavy_compiles = g_heavy_compiles.load();
    out->waits = g_throttle_waits.load();
    out->wait_ms = g_throttle_ticks.load();
    out->watchdog_owner = g_watchdog_owner.load();
    out->watchdog_frames = g_watchdog_frames.load();
    out->waiting_now = g_waiting_now.load();
    out->parked = g_parked_total.load();
}

int active(ActiveCompile* out, int max) {
    int n = 0;
    const ULONGLONG now = GetTickCount64();
    const DWORD heavy = g_heavy.load();
    for (Active& a : g_active) {
        const DWORD tid = a.tid.load();
        if (!tid || n >= max) continue;
        out[n++] = ActiveCompile{a.key, a.bytes.load(), (now - a.since) / 1000.0, a.kind, a.waiting.load() != 0,
                                 tid == heavy, a.parked.load() != 0};
    }
    return n;
}
int64_t thread_bytes() { return t_bytes; }
int64_t thread_peak() { return t_peak; }

int held(Held* out, int max) {
    const int count = g_slot_count.load();
    for (int s = 0; s < count && s < max; s++) {
        out[s] = Held{g_slots[s].name, g_slots[s].heap_bytes.load(), g_slots[s].va_bytes.load(), g_slots[s].crt_bytes.load()};
    }
    return count;
}

}  // namespace meter
}  // namespace xs
