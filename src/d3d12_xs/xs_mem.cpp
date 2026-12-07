// d3d12_xs: the graphics module's half of unified memory (docs\unified-memory-design.md), steps 0 and 2.
//
// Step 2: the title's committed graphics pools (classes SHARED_CACHED and SHARED_WC) are one page-file section each in
// xmem (its change X1). Here each is opened as a host heap (from the ADDRESS of its view) with ONE host buffer over
// all of it: a region of the address map, host GPU address = title address + delta. Every bind by address, every
// buffer view and every placed buffer inside a pool then IS the title's memory on the GPU: no copy, no watch, no scan.
// The heaps are opened on a worker of ours (80-190 us per MiB, F9: 0.4-0.9 s for the title's 4.6 GiB), never on a
// title thread; a creation call that names an address in a pool still being opened waits for it (start-up only,
// counted), and so does a root view bound there (bind_wait, branch rootview: before, it got the zero buffer and a
// root UAV's writes ran past its end; other binds do not wait: counted as unresolved).
//
// The release order (invariant I3): xmem announces RELEASING before the memory goes; the region leaves the address
// map, every queue of the title is drained (bounded wait on a fence of ours), then buffer and heap are closed. A
// pool still being opened is waited for first (the opening holds the open lock).
//
// Step 0: the ledger of this module (rows by kind, xl_ledger.h), the audit (identities between the tables of this
// module and the counters) and the hand-shake with xmem: the adapter, range events, the ledger baseline, commit
// reports of our heaps, pressure.
//
// Different from the archived layer (which watched title memory and copied what changed every frame into host
// buffers): here the GPU reads the title's own pages through the host's heap, so the cost is the bus, not a copy,
// and nothing runs per frame.
#include "xs.h"
#include "xl_mem.h"

namespace xs {
namespace mem {

xl::LedgerKind rows[R_COUNT];
static const char* const row_names[R_COUNT] = {
    "pool.pinned.SHARED_CACHED", "pool.pinned.SHARED_WC", "buffer.range_of_pool", "buffer.host_vram", "texture.host_target",
    "texture.uploaded", "texture.upload_bytes", "staging", "vram.block.gpu", "vram.block.upload", "vram.block.readback",
    "vram.block.msaa", "records", "tables (layer)", "vram.spare_blocks",
    // page-mapped title memory (xs_paged.cpp)
    "paged.homes_as_heaps", "paged.regions",
    // homes in video memory (xs_home.cpp)
    "pool.vram.SHARED_WC", "targets.tiles", "vram.block.targets", "vram.SPILL (beyond the OS budget)",
    "zero_buffers (layer)", "textures.page_nodes", "sync.staging (layer)", "paged.run_heaps"};
static const bool row_title[R_COUNT] = {true, true, true, true, true, true, false, false, true, true, true, true, true,
                                        false, false,
                                        true, true,
                                        true, true, false, false,
                                        false, true, false, true};

// ---------------------------------------------------------------------------------------------------------------
// Pins
// ---------------------------------------------------------------------------------------------------------------
enum : uint8_t { kFree = 0, kPending, kOpen, kFailed, kClosing };
struct Pin {
    uint64_t base, size;
    HANDLE section;                 // xmem's: valid while the range lives
    host::ID3D12Heap* heap;
    host::ID3D12Resource* buffer;
    uint32_t region, range_id, cls;
    uint8_t state;
    // A wait on this pool, or on any pool pending with it, ran out (5 s) while it was still pending: later waits return
    // at once (counted), so that a stuck open costs one bounded wait, not one per bind (audit rootview SHOULD-FIX 2) nor
    // one per queued pool (audit 2 SHOULD A). Cleared at the queue.
    bool late;
    double open_ms;
};
static const uint32_t kMaxPins = 1024;
static Pin g_pins[kMaxPins];
static SRWLOCK g_state_lock = SRWLOCK_INIT;   // the table's states: short
static SRWLOCK g_open_lock = SRWLOCK_INIT;    // held while a heap is opened or closed (I3: RELEASING waits on it)
static CONDITION_VARIABLE g_work = CONDITION_VARIABLE_INIT, g_done = CONDITION_VARIABLE_INIT;
static HANDLE g_worker;
static std::atomic<uint64_t> g_pins_opened, g_pins_failed, g_pins_closed, g_pin_waits, g_pin_wait_ns, g_pin_open_ns,
    g_pins_cancelled;
static std::atomic<uint64_t> g_unresolved[XL_MEM_CLASS_COUNT + 2];   // by class; +0 not title memory, +1 pool pending
static std::atomic<uint64_t> g_baseline_taken;
static std::atomic<long> g_pins_pending;   // pools queued or being opened
static std::atomic<uint64_t> g_bind_waits, g_bind_wait_ns, g_bind_wait_timeouts;   // root views that waited (bind_wait)
static std::atomic<uint64_t> g_bind_wait_late;     // root views at a pool whose wait already ran out: returned at once
static std::atomic<uint64_t> g_pin_wait_late;      // creation calls likewise
static std::atomic<long> g_bind_waiters;   // root views waiting now (xmem_vram_test --root-view)
// Test runs only (GULFSTREAM_XMEM_TEST=1 at start): while XL_POOL_TEST_HOLD=1 is in the environment the opener takes no
// pool, so that a fixture can bind into a pool that is still being opened (xmem_vram_test --root-view).
static bool g_test_hold_switch;
static xl_ledger_row g_baseline[R_COUNT];

static bool pinnable(const xl_mem_range* r) {
    return r->range_section && (r->cls == XL_MEM_CLASS_SHARED_CACHED || r->cls == XL_MEM_CLASS_SHARED_WC) &&
           !(r->kind & XL_MEM_PROVIDED);
}

static uint64_t ticks() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}
static double ms_since(uint64_t from) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return double(ticks() - from) * 1e3 / double(f.QuadPart);
}

// On the worker, under the open lock: heap, buffer, region, pinned.
static void open_pin(Pin& p) {
    const uint64_t from = ticks();
    host::ID3D12Heap* heap = nullptr;
    // From the ADDRESS of the pool's one view, not from its section: a heap opened from a file mapping keeps the
    // section's whole commit alive in the system AFTER the process has ended, even when heap, buffer, device and
    // section were all released in order (measured 2026-11-29 with gpumem_probe leak: 16 x 256 MiB left +4,173 and
    // +4,176 MiB of system commit behind, from the address -8 MiB; this is where the PC's ~50 GiB of commit held by no
    // process came from). Price: the host refuses VirtualProtect inside the pinned view (error 87, measured), so the
    // title's protection changes there must become book-keeping in xmem as its decommits are (reported).
    // Never from the file mapping (no switch for it either).
    xl_mem_note_busy(1);   // audit X4C #8 (e)
    HRESULT hr = g_host.device->OpenExistingHeapFromAddress((void*)(uintptr_t)p.base, __uuidof(host::ID3D12Heap), (void**)&heap);
    xl_mem_note_busy(-1);
    XS_PROBE("mem: OpenExistingHeapFromAddress (pinned pool)", p.base, hr);
    host::ID3D12Resource* buffer = nullptr;
    uint64_t heap_size = 0;
    if (SUCCEEDED(hr)) {
        heap_size = heap->GetDesc().SizeInBytes;
        host::D3D12_RESOURCE_DESC d{};
        d.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = heap_size;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        // Unordered access: measured (M7, gpumem_probe): accepted, and a compute shader's writes reach the CPU view.
        d.Flags = host::D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        hr = g_host.device->CreatePlacedResource(heap, 0, &d, host::D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 __uuidof(host::ID3D12Resource), (void**)&buffer);
    }
    p.open_ms = ms_since(from);
    CloseHandle(p.section);   // the heap keeps the section itself
    p.section = nullptr;
    if (FAILED(hr)) {
        if (heap) {
            heap->Release();
        }
        g_pins_failed++;
        xl::log("d3d12_xs mem: pool %#llx (%.1f MiB, %s) NOT opened as a host heap: %#lx; binds into it stay unresolved",
                p.base, p.size / 1048576.0, xl_mem_class_name(p.cls), hr);
        AcquireSRWLockExclusive(&g_state_lock);
        p.state = kFailed;
        g_pins_pending--;
        ReleaseSRWLockExclusive(&g_state_lock);
        WakeAllConditionVariable(&g_done);
        return;
    }
    Region region;
    region.base = p.base;
    region.size = p.size < heap_size ? p.size : heap_size;
    region.host_gpu = buffer->GetGPUVirtualAddress();
    region.buffer = buffer;
    region.range_id = p.range_id;
    region.kind = kRegionPinned;
    p.heap = heap;
    p.buffer = buffer;
    p.region = region_add(region);
    const bool pinned = xl_mem_set_pinned((void*)(uintptr_t)p.base, (size_t)p.size, true);
    rows[p.cls == XL_MEM_CLASS_SHARED_WC ? R_POOL_WC : R_POOL_CACHED].make((int64_t)p.size);
    g_pins_opened++;
    g_pin_open_ns += (uint64_t)(p.open_ms * 1e6);
    static std::atomic<long> said;
    if (said.fetch_add(1) < 40 || p.size >= (64ull << 20)) {
        xl::log("d3d12_xs mem: pool %#llx..%#llx (%.1f MiB, %s, range %u) is region %u: host buffer at GPU %#llx (delta "
                "%+lld), opened in %.1f ms (%.0f us/MiB)%s",
                p.base, p.base + p.size, p.size / 1048576.0, xl_mem_class_name(p.cls), p.range_id, p.region,
                region.host_gpu, (long long)(region.host_gpu - p.base), p.open_ms, p.open_ms * 1e3 / (p.size / 1048576.0),
                pinned ? "" : " (xmem refused to mark it pinned)");
    }
    AcquireSRWLockExclusive(&g_state_lock);
    p.state = kOpen;
    g_pins_pending--;
    ReleaseSRWLockExclusive(&g_state_lock);
    WakeAllConditionVariable(&g_done);
}

static DWORD WINAPI worker(void*) {
    for (;;) {
        AcquireSRWLockExclusive(&g_state_lock);
        Pin* next = nullptr;
        for (;;) {
            wchar_t hold[4];
            const bool held = g_test_hold_switch && GetEnvironmentVariableW(L"XL_POOL_TEST_HOLD", hold, 4) == 1 && hold[0] == L'1';
            for (uint32_t i = 0; i < kMaxPins && !next && !held; i++) {
                if (g_pins[i].state == kPending) {
                    next = &g_pins[i];
                }
            }
            if (next) {
                break;
            }
            SleepConditionVariableSRW(&g_work, &g_state_lock, held ? 5 : INFINITE, 0);
        }
        ReleaseSRWLockExclusive(&g_state_lock);
        AcquireSRWLockExclusive(&g_open_lock);
        // Still pending? (RELEASING may have cancelled it between the two locks.)
        AcquireSRWLockShared(&g_state_lock);
        const bool still = next->state == kPending;
        ReleaseSRWLockShared(&g_state_lock);
        if (still) {
            open_pin(*next);
        }
        ReleaseSRWLockExclusive(&g_open_lock);
    }
}

// Audit gpumem #11: the de-duplication is here, under the same lock as the slot is taken (a pool made while start()
// lists the ranges arrives both as an event and in the list: queued once); a slot is taken only when it is kFree.
static std::atomic<uint64_t> g_pins_duplicate;
static void queue_pin(const xl_mem_range* r) {
    AcquireSRWLockExclusive(&g_state_lock);
    uint32_t at = kMaxPins;
    for (uint32_t i = 0; i < kMaxPins; i++) {
        const uint8_t st = g_pins[i].state;
        if ((st == kPending || st == kOpen || st == kFailed) && g_pins[i].range_id == r->range_id &&
            g_pins[i].base == (uint64_t)(uintptr_t)r->base) {
            ReleaseSRWLockExclusive(&g_state_lock);
            g_pins_duplicate++;
            return;
        }
        if (at == kMaxPins && st == kFree) {
            at = i;
        }
    }
    if (at < kMaxPins) {
        Pin& p = g_pins[at];
        p = {};
        p.base = (uint64_t)(uintptr_t)r->base;
        p.size = r->size;
        // The worker uses a handle of its own (xmem's may be closed by a RELEASING that cancels the job).
        if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)r->range_section, GetCurrentProcess(), &p.section, 0, FALSE,
                             DUPLICATE_SAME_ACCESS)) {
            p.section = nullptr;
        }
        p.range_id = r->range_id;
        p.cls = r->cls;
        p.state = kPending;
        g_pins_pending++;
    }
    ReleaseSRWLockExclusive(&g_state_lock);
    if (at == kMaxPins) {
        xl::log("d3d12_xs mem: more than %u pools: %p (%.1f MiB) is not opened", kMaxPins, r->base, r->size / 1048576.0);
        return;
    }
    WakeConditionVariable(&g_work);
}

// I3: nothing of the range is held when this returns. Audit gpumem #11: a record that is not open is set FREE in the
// same critical section that finds it (before, it was set "cancelled" there, which queue_pin could take, and freed in a
// second one: a pin queued in between was lost with its section handle and g_pins_pending stayed above 0); every
// record of the range goes (not only the first); at process shutdown the locks are only tried (contract: no waits).
typedef BOOLEAN(NTAPI* ShutdownFn)();
static bool shutting_down() {
    static ShutdownFn fn = (ShutdownFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress");
    return fn && fn();
}
// A kClosing record's heap and buffer go; the record is free after that.
static std::atomic<uint64_t> g_pins_deferred;   // closed behind a point: the drain before it timed out
static void pin_close(void* context) {
    Pin* p = (Pin*)context;
    p->buffer->Release();
    p->heap->Release();
    XS_PROBE("mem: pinned pool's heap released", p->base, p->size);
    g_pins_closed++;
    static std::atomic<long> said;
    if (said.fetch_add(1) < 40 || p->size >= (64ull << 20)) {
        xl::log("d3d12_xs mem: pool %#llx (%.1f MiB) released by the title: region %u dropped, heap closed", p->base,
                p->size / 1048576.0, p->region);
    }
    AcquireSRWLockExclusive(&g_state_lock);
    rows[p->cls == XL_MEM_CLASS_SHARED_WC ? R_POOL_WC : R_POOL_CACHED].drop((int64_t)p->size);   // with the state: audit_pins
    p->state = kFree;
    ReleaseSRWLockExclusive(&g_state_lock);
}
static void release_pin(const xl_mem_range* r) {
    const uint64_t base = (uint64_t)(uintptr_t)r->base;
    const bool shutdown = shutting_down();
    if (shutdown) {
        if (!TryAcquireSRWLockExclusive(&g_open_lock)) {
            return;   // the opener died with it at exit: the process takes everything with it
        }
    } else {
        AcquireSRWLockExclusive(&g_open_lock);   // an opening in progress finishes first
    }
    for (;;) {
        if (shutdown) {
            if (!TryAcquireSRWLockExclusive(&g_state_lock)) {
                break;
            }
        } else {
            AcquireSRWLockExclusive(&g_state_lock);
        }
        Pin* p = nullptr;
        for (uint32_t i = 0; i < kMaxPins && !p; i++) {
            const uint8_t st = g_pins[i].state;
            if ((st == kPending || st == kOpen || st == kFailed) && g_pins[i].base == base) {
                p = &g_pins[i];
            }
        }
        if (!p) {
            ReleaseSRWLockExclusive(&g_state_lock);
            break;
        }
        const uint8_t was = p->state;
        if (was != kOpen) {
            if (was == kPending) {
                g_pins_pending--;
                g_pins_cancelled++;
            }
            if (p->section) {
                CloseHandle(p->section);
                p->section = nullptr;
            }
            p->state = kFree;   // here, in the critical section that found it
            ReleaseSRWLockExclusive(&g_state_lock);
            continue;
        }
        p->state = kClosing;    // not free yet: nobody takes it while it is being closed
        ReleaseSRWLockExclusive(&g_state_lock);
        region_remove(p->region);
        // The GPU may still read the buffer: every queue's work so far ends (bounded). Not at process shutdown (the
        // contract: no waiting there; the heap keeps the section's pages alive by itself anyway).
        // When the drain times out (a queue parked at a gate) the heap goes only once a point of every queue has
        // completed (release_after_point); the record stays kClosing until then. xmem's unmap of the view is refused
        // while the heap lives: it keeps the view as a zombie and retries it (xmem.cpp, audit gpumem #4).
        if (!shutdown) {
            raw_window::forget(p->buffer);
            if (!queues_drain("a pinned pool is released") && !drain_timeout_free()) {
                g_pins_deferred++;
                release_after_point(pin_close, p, "a pinned pool");
                continue;
            }
        }
        pin_close(p);
    }
    ReleaseSRWLockExclusive(&g_open_lock);
}

uint64_t test_counter(const char* name) {
    if (!name) return ~0ull;
    if (!strcmp(name, "mem_pins_closed")) return g_pins_closed.load();
    if (!strcmp(name, "mem_pins_deferred")) return g_pins_deferred.load();
    if (!strcmp(name, "mem_pins_opened")) return g_pins_opened.load();
    if (!strcmp(name, "mem_pins_pending")) return (uint64_t)g_pins_pending.load();
    if (!strcmp(name, "mem_bind_waits")) return g_bind_waits.load();
    if (!strcmp(name, "mem_bind_waiters")) return (uint64_t)g_bind_waiters.load();
    if (!strcmp(name, "mem_bind_wait_timeouts")) return g_bind_wait_timeouts.load();
    if (!strcmp(name, "mem_bind_wait_late")) return g_bind_wait_late.load();
    return ~0ull;
}

static bool g_pools_on = true;
static void on_range(void*, uint32_t what, const xl_mem_range* r) {
    if (r && ((r->kind & (XL_MEM_GPU_READ | XL_MEM_GPU_WRITE)) || r->cls == XL_MEM_CLASS_ALIAS))
        raw_window::changed((uintptr_t)r->base, r->size);
    if (r && what == XL_MEM_RANGE_RELEASING) {
        texture_range_released((uint64_t)(uintptr_t)r->base, r->size);   // synchronously (contract 4)
    }
    paged::on_range(what, r);   // page-mapped ranges: their regions leave the map (synchronously)
    if (!r || !g_pools_on || !pinnable(r)) {
        return;
    }
    if (what == XL_MEM_RANGE_CREATED) {
        queue_pin(r);
    } else if (what == XL_MEM_RANGE_RELEASING) {
        release_pin(r);
    }
}

static void on_pressure(void*, uint32_t level, uint64_t want_bytes) {
    xl::log("d3d12_xs mem: xmem reports commit pressure level %u (wants %.0f MiB back): empty blocks go back", level,
            want_bytes / 1048576.0);
    if (level >= 1) {
        vram::trim();
    }
}

void start() {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            const LUID luid = g_host.device->GetAdapterLuid();
            xl_mem_set_adapter(luid.LowPart, luid.HighPart);
            xl_mem_on_pressure(on_pressure, nullptr);
            wchar_t value[8];
            g_test_hold_switch = GetEnvironmentVariableW(L"GULFSTREAM_XMEM_TEST", value, 8) == 1 && value[0] == L'1';
            paged::start();   // home and mapping events, homes made before the device
            zero_buffer_address(false);   // made now, not at the first unbacked bind: part of the device's own cost
            zero_buffer_address(true);    // (counted in zero_buffers, layer-owned; audit pagemap #5)
            if (GetEnvironmentVariableW(L"XL_POOLS", value, 8) && value[0] == L'0') {
                xl::log("d3d12_xs mem: XL_POOLS=0: the title's pools are not opened (binds into them stay unresolved)");
                g_pools_on = false;
                xl_mem_on_range(on_range, nullptr);   // (range events still reach the textures and the paged regions)
                return TRUE;
            }
            g_worker = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
            SetThreadDescription(g_worker, L"xs pool opener");
            // Pools allocated before the device (D4.5) are found in the list; later ones come as events. A range made
            // between the two calls can be seen twice: queue_pin de-duplicates by range id and base (audit #11).
            // The open lock is held across the list and the recording (contract 7): a RELEASING meanwhile waits and
            // then finds the record to cancel.
            static xl_mem_range all[4096];
            xl_mem_on_range(on_range, nullptr);
            AcquireSRWLockExclusive(&g_open_lock);
            size_t n = xl_mem_ranges(all, 4096);
            n = n < 4096 ? n : 4096;
            uint32_t pools = 0;
            uint64_t bytes = 0;
            for (size_t i = 0; i < n; i++) {
                if (pinnable(&all[i])) {
                    queue_pin(&all[i]);
                    pools++;
                    bytes += all[i].size;
                }
            }
            ReleaseSRWLockExclusive(&g_open_lock);
            xl_mem_budget budget{};
            xl_mem_get_budget(&budget);   // the pressure callback fires on changes only: the level now
            if (budget.pressure) {
                on_pressure(nullptr, budget.pressure, 0);
            }
            xl::log("d3d12_xs mem: adapter named to xmem, range events on; %u pools (%.1f MiB) existed before the device and "
                    "are being opened as host heaps on a worker",
                    pools, bytes / 1048576.0);
            return TRUE;
        },
        nullptr, nullptr);
}

// While a pool that covers `address` is still pending (queued or being opened): wait on the worker's completion
// (bounded, 5 s; the caller holds no lock of this module). The bound is the STALL's, not the call's or the pool's: one
// worker opens the pools in turn, so when a wait runs out every pool still pending sits behind the same stuck open; the
// first wait that runs out marks every pending pin late (one pass over the table under the lock already held), and
// every later wait on any of them (or one still waiting) returns at once (kWaitLate). Before (audit rootview SHOULD-FIX
// 2) every bind into a pin stuck pending waited its own 5 s; after it (audit 2 SHOULD A) only the pin waited for was
// marked, so a frame binding into N pools queued behind one stuck open waited N x 5 s. A pool queued after the timeout
// starts unmarked (queue_pin clears the record) and gets a wait of its own.
// XL_POOL_WAIT_PER_CALL=1 (control only): every call waits its own bound again. XL_POOL_WAIT_PER_POOL=1 (control only):
// only the pin waited for is marked (a bound per pool). Test runs (GULFSTREAM_XMEM_TEST=1): XL_POOL_TEST_WAIT_MS shortens
// the bound (xmem_vram_test --root-view).
enum WaitResult { kWaitNone, kWaitOpened, kWaitTimedOut, kWaitLate };
static const bool g_wait_per_call = [] {
    wchar_t v[4];
    // XL_POOL_WAIT_PER_CALL=1 (control only): the bound per call, as before the audit (a stuck pool stalls every bind)
    return GetEnvironmentVariableW(L"XL_POOL_WAIT_PER_CALL", v, 4) == 1 && v[0] == L'1';
}();
static const bool g_wait_per_pool = [] {
    wchar_t v[4];
    // XL_POOL_WAIT_PER_POOL=1 (control only): a wait that runs out marks only its own pool late, as before audit 2 (a
    // frame binding into N pools queued behind one stuck open waits N bounds)
    return GetEnvironmentVariableW(L"XL_POOL_WAIT_PER_POOL", v, 4) == 1 && v[0] == L'1';
}();
static WaitResult wait_pending_pin(uint64_t address) {
    double bound_ms = 5000;
    if (g_test_hold_switch) {
        wchar_t v[16];
        // XL_POOL_TEST_WAIT_MS=<ms> (test runs only, GULFSTREAM_XMEM_TEST=1): the wait's bound instead of 5 s
        if (GetEnvironmentVariableW(L"XL_POOL_TEST_WAIT_MS", v, 16) && _wtoi(v) > 0) bound_ms = _wtoi(v);
    }
    const uint64_t from = ticks();
    AcquireSRWLockExclusive(&g_state_lock);
    WaitResult result = kWaitNone;
    for (;;) {
        Pin* pending = nullptr;
        for (uint32_t i = 0; i < kMaxPins; i++) {
            if (g_pins[i].state == kPending && address - g_pins[i].base < g_pins[i].size) {
                pending = &g_pins[i];
                break;
            }
        }
        if (!pending) {
            if (result != kWaitNone) result = kWaitOpened;
            break;
        }
        if (pending->late && !g_wait_per_call) {
            result = result == kWaitNone ? kWaitLate : kWaitTimedOut;   // (another wait ran out meanwhile)
            break;
        }
        if (ms_since(from) > bound_ms) {
            pending->late = true;
            if (!g_wait_per_pool) {   // the stall's bound: everything still pending is behind the same open
                for (uint32_t i = 0; i < kMaxPins; i++) {
                    if (g_pins[i].state == kPending) g_pins[i].late = true;
                }
            }
            result = kWaitTimedOut;
            break;
        }
        result = kWaitOpened;   // (waiting)
        SleepConditionVariableSRW(&g_done, &g_state_lock, bound_ms < 100 ? (DWORD)bound_ms : 100, 0);
    }
    ReleaseSRWLockExclusive(&g_state_lock);
    return result;
}

const Region* bind_wait(uint64_t address) {
    if (!g_worker || !g_pins_pending.load(std::memory_order_acquire)) {
        return nullptr;   // nothing is being opened: one load
    }
    const uint64_t from = ticks();
    g_bind_waiters++;
    const WaitResult w = wait_pending_pin(address);
    g_bind_waiters--;
    if (w == kWaitNone) {
        return nullptr;
    }
    static std::atomic<long> said;
    if (w == kWaitLate) {
        g_bind_wait_late++;
        if (said.fetch_add(1) < 8) {
            xl::log("d3d12_xs mem: a root view at %#llx is in a pool whose heap did not open within an earlier wait: not "
                    "waited for again (refused by name at the draw or dispatch)", address);
        }
        return nullptr;
    }
    g_bind_waits++;
    g_bind_wait_ns += (uint64_t)(ms_since(from) * 1e6);
    g_bind_wait_timeouts += w == kWaitTimedOut;
    if (said.fetch_add(1) < 8) {
        xl::log("d3d12_xs mem: a root view at %#llx waited %.1f ms for its pool's heap to open%s", address,
                ms_since(from), w == kWaitTimedOut ? " and it is still not open (refused by name at the draw or dispatch)" : "");
    }
    if (w == kWaitTimedOut) {
        return nullptr;
    }
    const Region* r = region_find(address);
    return r && (r->kind == kRegionPinned || r->kind == kRegionBar) && address - r->base < region_size(r) ? r : nullptr;
}

const Region* pinned_region(uint64_t address, uint64_t bytes, bool wait, bool hold) {
    const Region* r = region_find(address);
    if (r && (r->kind == kRegionPinned || r->kind == kRegionBar)) {
        return address + bytes <= r->base + region_size(r) ? r : nullptr;
    }
    if (r && r->kind == kRegionPaged && !hold && address + bytes <= r->base + region_size(r)) {
        return r;
    }
    if (r && r->kind == kRegionPaged) {   // a hold, or the bytes go past the region: under xs_paged's lock
        return paged::wait(address, bytes, hold);
    }
    if (r || !wait) {
        return nullptr;   // r: a block or a buffer of ours, not title memory
    }
    if (g_worker && g_pins_pending.load(std::memory_order_acquire)) {   // no lock when nothing is opening
        // A pool that is still being opened: wait for it (bounded).
        const uint64_t from = ticks();
        const WaitResult w = wait_pending_pin(address);
        g_pin_wait_late += w == kWaitLate;
        if (w == kWaitOpened || w == kWaitTimedOut) {
            g_pin_waits++;
            g_pin_wait_ns += (uint64_t)(ms_since(from) * 1e6);
            r = region_find(address);
            if (r && (r->kind == kRegionPinned || r->kind == kRegionBar)) {
                return address + bytes <= r->base + region_size(r) ? r : nullptr;
            }
        }
    }
    // Page-mapped memory: the region of its run, made now (its home opened first, waited for while it opens).
    return paged::wait(address, bytes, hold);
}

// By use and xmem range (range ids are small; the last slot takes the rest): where the unresolved uses go.
static const unsigned kRangeSlots = 128;
static std::atomic<uint64_t> g_unresolved_use[U_COUNT][XL_MEM_CLASS_COUNT + 2];
static std::atomic<uint64_t> g_unresolved_range[kRangeSlots][U_COUNT];
static std::atomic<uint64_t> g_unresolved_range_base[kRangeSlots];
static const char* const kUseNames[U_COUNT] = {"binds", "CBVs", "raw buffer SRVs", "placed buffers"};

const Region* bind_miss(uint64_t address) {
    xl_mem_info info;
    if (xl_mem_query((const void*)(uintptr_t)address, &info) &&
        (info.cls == XL_MEM_CLASS_PAGED_SHARED || info.cls == XL_MEM_CLASS_PAGED_MIRRORED || info.cls == XL_MEM_CLASS_ALIAS)) {
        if (const Region* r = paged::want(address)) {
            return r;   // made (or found) under xs_paged's lock: this bind uses it, nothing is unresolved
        }
    }
    unresolved(address, U_BIND);   // (asks for the home again: once it is open, the next use makes the region)
    return nullptr;
}

void unresolved(uint64_t address, unsigned use) {
    xl_mem_info info;
    unsigned slot = 0;
    if (xl_mem_query((const void*)(uintptr_t)address, &info)) {
        slot = info.cls < XL_MEM_CLASS_COUNT ? 2 + info.cls : 0;
        if (info.cls == XL_MEM_CLASS_PAGED_SHARED || info.cls == XL_MEM_CLASS_PAGED_MIRRORED || info.cls == XL_MEM_CLASS_ALIAS) {
            paged::want(address);   // its home is opened, or the region of its run made, for the next use
        }
        if (info.cls == XL_MEM_CLASS_SHARED_CACHED || info.cls == XL_MEM_CLASS_SHARED_WC) {
            slot = 1;   // a pool whose heap is not open (yet)
        }
        const unsigned id = info.range_id < kRangeSlots ? info.range_id : kRangeSlots - 1;
        g_unresolved_range[id][use < U_COUNT ? use : 0].fetch_add(1, std::memory_order_relaxed);
        g_unresolved_range_base[id].store((uint64_t)(uintptr_t)info.range_base, std::memory_order_relaxed);
    }
    if (use == U_BIND) {
        g_unresolved[slot].fetch_add(1, std::memory_order_relaxed);
    }
    if (use != U_PLACED) {   // (the census of unbacked placed buffers: which kinds of use found none there)
        placed_census_view(address, use == U_BIND ? kCensusBind : use == U_CBV ? kCensusCbv : kCensusRaw);
    }
    g_unresolved_use[use < U_COUNT ? use : 0][slot].fetch_add(1, std::memory_order_relaxed);
    static std::atomic<long> said;
    if (said.load(std::memory_order_relaxed) < 24 && said.fetch_add(1) < 24) {
        xl::log("d3d12_xs mem: %s at %#llx found no host buffer: %s", kUseNames[use < U_COUNT ? use : 0], address,
                slot == 0 ? "not title memory" : slot == 1 ? "a pool whose heap is not open" : xl_mem_class_name(slot - 2));
    }
}

static void log_unresolved() {
    for (unsigned u = 0; u < U_COUNT; u++) {
        char line[600];
        int n = _snprintf_s(line, sizeof line, _TRUNCATE, "d3d12_xs mem: unresolved %s by class:", kUseNames[u]);
        bool any = false;
        for (unsigned i = 0; i < XL_MEM_CLASS_COUNT + 2; i++) {
            if (uint64_t v = g_unresolved_use[u][i].load()) {
                any = true;
                n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " %s %llu",
                                 i == 0 ? "not-title-memory" : i == 1 ? "pool-not-open" : xl_mem_class_name(i - 2), v);
            }
        }
        if (!any) {
            continue;
        }
        n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, "; by range:");
        for (unsigned id = 0; id < kRangeSlots; id++) {
            if (uint64_t v = g_unresolved_range[id][u].load()) {
                n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " %#llx %llu", g_unresolved_range_base[id].load(), v);
            }
        }
        xl::log("%s", line);
    }
}

static void ledger_rows(xl_ledger_row* out) {
    for (unsigned i = 0; i < R_COUNT; i++) {
        rows[i].row(&out[i], row_names[i], row_title[i]);
    }
}

void first_present() {
    if (g_baseline_taken.exchange(1)) {
        return;
    }
    ledger_rows(g_baseline);
    xl_mem_ledger_baseline();
    xl::log("d3d12_xs mem: the title's set-up is done (first present): ledger baselines taken here and in xmem");
}

void log() {
    uint64_t total = 0;
    for (auto& u : g_unresolved) {
        total += u.load();
    }
    char line[900];
    int n = _snprintf_s(line, sizeof line, _TRUNCATE,
                        "d3d12_xs mem: pools opened %llu (%.0f ms in all), failed %llu, closed %llu, cancelled before "
                        "the open %llu, seen twice %llu, pending now %ld; creation calls that waited for a pool %llu "
                        "(%.1f ms, %llu more at a pool whose wait had run out); root views that waited for a pool %llu (%.1f ms, %llu "
                        "still not open, %llu more at a pool whose wait had run out); binds without a host buffer %llu:",
                        g_pins_opened.load(), g_pin_open_ns.load() / 1e6, g_pins_failed.load(), g_pins_closed.load(),
                        g_pins_cancelled.load(), g_pins_duplicate.load(), g_pins_pending.load(), g_pin_waits.load(),
                        g_pin_wait_ns.load() / 1e6, g_pin_wait_late.load(), g_bind_waits.load(),
                        g_bind_wait_ns.load() / 1e6, g_bind_wait_timeouts.load(), g_bind_wait_late.load(), total);
    for (unsigned i = 0; i < XL_MEM_CLASS_COUNT + 2; i++) {
        if (uint64_t v = g_unresolved[i].load()) {
            n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " %s %llu",
                             i == 0 ? "not-title-memory" : i == 1 ? "pool-not-open" : xl_mem_class_name(i - 2), v);
        }
    }
    xl::log("%s", line);
    log_unresolved();
    paged::log();
    xl_ledger_row now[R_COUNT];
    ledger_rows(now);
    home::log();
    xl::ledger_log("d3d12_xs", "now", now, R_COUNT, nullptr);
    if (g_baseline_taken.load()) {
        xl::ledger_log("d3d12_xs", "now", now, R_COUNT, g_baseline);
    }
}

size_t audit_pins() {
    size_t bad = 0;
    int64_t bytes[2] = {0, 0}, count[2] = {0, 0}, pending = 0;
    AcquireSRWLockShared(&g_state_lock);
    for (uint32_t i = 0; i < kMaxPins; i++) {
        const Pin& p = g_pins[i];
        pending += p.state == kPending;
        if (p.state != kOpen && p.state != kClosing) {
            continue;
        }
        // A kClosing pool (its release deferred behind a point, or being closed) is still in the ledger: its row is
        // dropped with the state (pin_close; drainfix audit N2). Its region has left the address map already.
        const int k = p.cls == XL_MEM_CLASS_SHARED_WC;
        bytes[k] += (int64_t)p.size;
        count[k]++;
        if (p.state == kClosing) {
            continue;
        }
        const Region* r = region_find(p.base);
        if (!r || region_index(r) != p.region || r->buffer != p.buffer) {
            xl::log("d3d12_xs AUDIT: pool %#llx is open but the address map does not show its region %u there", p.base, p.region);
            bad++;
        }
    }
    const long pending_count = g_pins_pending.load();
    ReleaseSRWLockShared(&g_state_lock);
    // (the count changes under g_state_lock with the record's state: pending records = the count)
    if (pending != pending_count) {
        xl::log("d3d12_xs AUDIT: pools pending: %lld records, the count says %ld", (long long)pending, pending_count);
        bad++;
    }
    for (int k = 0; k < 2; k++) {
        const xl::LedgerKind& row = rows[k ? R_POOL_WC : R_POOL_CACHED];
        if (row.bytes.load() != bytes[k] || row.objects.load() != count[k]) {
            xl::log("d3d12_xs AUDIT: %s: the ledger says %lld pools / %lld bytes, the pin table %lld / %lld", row_names[k],
                    (long long)row.objects.load(), (long long)row.bytes.load(), (long long)count[k], (long long)bytes[k]);
            bad++;
        }
    }
    return bad;
}

size_t ledger_copy(xl_ledger_row* out, size_t max) {
    xl_ledger_row now[R_COUNT];
    ledger_rows(now);
    for (size_t i = 0; i < R_COUNT && i < max; i++) {
        out[i] = now[i];
    }
    return R_COUNT;
}

}  // namespace mem
}  // namespace xs

extern "C" {
// The ledger of this module (design D16), as xmem's xl_mem_ledger: copies at most `max` rows, returns how many exist.
size_t XsMemLedger(xl_ledger_row* out, size_t max) { return xs::mem::ledger_copy(out, max); }
// The audit: identities between this module's tables and its counters. Returns the number of mismatches (logged).
size_t XsMemAudit() { return xs::mem::audit(); }
// Every deferred release now (the title's queues drained first): for the harness before it compares ledgers.
void XsMemSettle() { xs::home::settle(); }
// For the harness: a read of title memory as the texture worker makes it (home::bar_read; false: not a video-memory pool).
bool XsHomeRead(const void* address, size_t bytes, void* to) { return xs::home::bar_read(address, bytes, to); }
// For a clean end (the harness): "LEAK d3d12_xs <kind> ..." for each title-driven row that is not 0.
size_t XsMemLeaks() {
    xl_ledger_row rows[xs::mem::R_COUNT];
    xs::mem::ledger_copy(rows, xs::mem::R_COUNT);
    return xl::ledger_leaks("d3d12_xs", rows, xs::mem::R_COUNT);
}
// For the harness: the address map's slots (live, retired and waiting for their frame, reused, reaped, peak live).
size_t XsAddressMapStats(uint64_t* out, size_t max) {
    const xs::RegionStats s = xs::region_stats();
    const uint64_t v[5] = {s.live, s.retired, s.reused, s.reaped, s.peak};
    for (size_t i = 0; i < 5 && i < max; i++) {
        out[i] = v[i];
    }
    return 5;
}
}
