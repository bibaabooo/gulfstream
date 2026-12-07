// d3d12_xs: host pipelines named by their complete description, interned in the process and kept across processes in
// ONE file per title, adapter and driver (README "Persistent caches"; the levels are listed in xs_pcache.h), and the
// journal of what the title created (for the warm-up, xswarm.exe).
//
// The file <cache>\xl_pipelines.<title>.<vendor><device>.<driver>.pcache (format 2):
//   header (identity: title, adapter, user-mode driver version, D3D12 runtime; how many starts used it; a generation
//   that every write increments; hashes of itself, the index and the payload), an index of entries (name, the start
//   that last used it, flags, where its blob lies), then the payload at a 4 KiB boundary: every entry's cached
//   pipeline blob (ID3D12PipelineState::GetCachedBlob; created again with a CACHED_PSO sub-object), 16-byte aligned.
// Why blobs and not an ID3D12PipelineLibrary (the format until 2026-11-29): an entry is its own bytes, so
// - compaction drops entries no start used for XL_PIPELINE_CACHE_KEEP starts (default 8) without loading anything:
//   the kept entries' bytes are copied from the mapped old file (a library can only be rebuilt from live pipeline
//   objects, so it only ever grew: audit finding 13);
// - two processes of the same title that save are MERGED: the second takes every entry the first wrote that it has
//   not (a library cannot be merged without both processes' pipeline descriptions);
// - creation from a blob was 19 times cheaper than a library load in pcache_probe (0.04 ms against 0.78 ms each,
//   RTX 5080, driver 621.14).
// - Title identity: the executable's file name and its PE header (link time stamp, image size, checksum), so that
//   xstest, the game and other executables do not churn one shared file, and the warm-up (another executable) fills
//   the game's file (set_title). Another driver version is another file name (a driver update starts a new file and
//   the title's old ones are deleted at the next save: never fed to the new driver); another runtime or adapter
//   revision in the header starts the file anew.
// - Cross-process: every write happens under a named mutex (Local\xl_pcache_<hash of the path>): read the file on
//   disk, merge what another process added since this one read it, write <file>.<pid>.tmp, flush, rename over.
//   Windows keeps a replaced file's data alive for a view that still maps it (pcache_probe fs). A half-written file
//   is never under the real name.
// - The saver never holds the module's locks while it writes: it takes a snapshot of the index (references on the
//   mapped views and the new blobs, which are immutable) in microseconds, writes outside every lock, and repoints the
//   entries to the new file afterwards (audit finding 4: it held g_lock through Serialize, flush and rename, and the
//   builders and the title's pipeline calls waited for a thread of the lowest priority).
// - A save that fails backs off (5 s, 10 s, 20 s ... 10 min) instead of rewriting the temporary file every 6 s.
// - Loaded from a mapped view (no copy into the process's memory); the header, the index and the payload are
//   hash-checked and every entry's range is bounds-checked before anything is used. If the new file cannot be mapped
//   after a save, the entries keep their old sources (old view, blobs in memory).
// - Static samplers (finding of 2026-11-29, pcache_probe sampler, RTX 5080, driver 621.14): a pipeline loaded from a
//   library OR created from a cached blob samples with the static samplers at the slots they had in the process that
//   compiled it; the driver hands out those slots in the order root signatures with static samplers are created. A
//   second process that creates them in another order (or creates others first) draws with the wrong samplers.
//   Compiling is right in every case. So the name of every pipeline whose root signature has static samplers
//   includes the hash of the sequence of static-sampler root signatures created before it (xs_resource.cpp): a load
//   can only find an entry made under the same slots. And the journal's root signatures are created first, in the
//   journal's order, in the game and in the warm-up (journal_prime_roots), so that the sequences agree and the
//   entries are found.
// What the old layers did (read, not copied): an earlier layer read its library into memory and later mapped it, and lost
// its device once when the file was replaced while mapped (it wrote in place); it kept pipelines with static
// samplers out of the library on NVIDIA altogether, so 1,300-1,800 pipelines were compiled at every start. Here the
// file is renamed, never rewritten in place, and pipelines with static samplers stay in the file under a key that
// makes a wrong load impossible.
#include "xs.h"
#include "xs_cost.h"
#include "xs_pcache.h"
#include "xs_translate.h"
#include "xl_content_key.h"

#include <memory>
#include <mutex>
#include <unordered_map>
#include <algorithm>
#include <vector>

namespace xs {
namespace pcache {

// ---- names --------------------------------------------------------------------------------------------------------
using xl::content_mix;

uint64_t hash64(const void* data, size_t size, uint64_t seed) {
    const uint8_t* p = (const uint8_t*)data;
    uint64_t h0 = seed ^ 0x9E3779B97F4A7C15ull, h1 = seed + size, h2 = ~seed, h3 = seed * 0xbf58476d1ce4e5b9ull;
    size_t i = 0;
    for (; i + 32 <= size; i += 32) {   // four lanes: about 8 GB/s
        uint64_t w[4];
        memcpy(w, p + i, 32);
        h0 = (h0 ^ (w[0] * 0x87c37b91114253d5ull)) * 0x4cf5ad432745937full;
        h1 = (h1 ^ (w[1] * 0x87c37b91114253d5ull)) * 0x4cf5ad432745937full;
        h2 = (h2 ^ (w[2] * 0x87c37b91114253d5ull)) * 0x4cf5ad432745937full;
        h3 = (h3 ^ (w[3] * 0x87c37b91114253d5ull)) * 0x4cf5ad432745937full;
        h0 = _rotl64(h0, 31);
        h1 = _rotl64(h1, 29);
        h2 = _rotl64(h2, 27);
        h3 = _rotl64(h3, 25);
    }
    uint64_t h = content_mix(h0) ^ _rotl64(content_mix(h1), 17) ^ _rotl64(content_mix(h2), 34) ^ _rotl64(content_mix(h3), 51);
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = content_mix(h ^ w);
    }
    uint64_t tail = 0;
    memcpy(&tail, p + i, size - i);
    return content_mix(h ^ tail ^ ((uint64_t)size << 56));
}
void fold(Name& n, uint64_t value) {
    n.a = content_mix(n.a ^ value) + 0x9E3779B97F4A7C15ull;
    n.b = content_mix(n.b + value * 0xc2b2ae3d27d4eb4full) ^ n.a;
}
void fold_bytes(Name& n, const void* data, size_t size) {
    fold(n, hash64(data, size, n.a));
    fold(n, hash64(data, size, n.b ^ 0x5bd1e995ull));
}
// The persistent PSO is keyed by the host bytecode actually passed to D3D12.
void fold_shader(Name& n, const void* code, size_t size) {
    fold_shader(n, blob_key(code, size), size);
}
void fold_shader(Name& n, const Name& key, size_t size) {
    fold(n, size);
    fold(n, key.a);
    fold(n, key.b);
}

Name blob_key(const void* data, size_t size) {
    const auto key = xl::content_key(data, size);
    return {key.a, key.b};
}

namespace {

struct NameHash {
    size_t operator()(const Name& n) const { return (size_t)(n.a ^ (n.b * 0x9E3779B97F4A7C15ull)); }
};

uint32_t env_number(const wchar_t* name, uint32_t fallback) {
    wchar_t value[24];
    return GetEnvironmentVariableW(name, value, 24) ? (uint32_t)_wtoi(value) : fallback;
}

void atomic_max(std::atomic<uint64_t>& m, uint64_t v) {
    uint64_t old = m.load(std::memory_order_relaxed);
    while (v > old && !m.compare_exchange_weak(old, v)) {
    }
}

// A read-only view of a file. Shared: entries, snapshots and loads in progress hold references; the last one unmaps.
struct View {
    HANDLE mapping = nullptr;
    const uint8_t* base = nullptr;
    uint64_t bytes = 0;
    ~View() {
        if (base) UnmapViewOfFile(base);
        if (mapping) CloseHandle(mapping);
    }
};
using ViewRef = std::shared_ptr<View>;
using Bytes = std::shared_ptr<const std::vector<uint8_t>>;
std::atomic<long> g_views_live;

ViewRef map_view(const wchar_t* path) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    if (size.QuadPart <= 0) {
        CloseHandle(f);
        return nullptr;
    }
    auto v = std::shared_ptr<View>(new View(), [](View* p) {
        g_views_live--;
        delete p;
    });
    g_views_live++;
    v->mapping = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(f);   // the mapping keeps the file
    v->base = v->mapping ? (const uint8_t*)MapViewOfFile(v->mapping, FILE_MAP_READ, 0, 0, 0) : nullptr;
    if (!v->base) return nullptr;
    v->bytes = (uint64_t)size.QuadPart;
    return v;
}

// Readers of a mapped file that someone else may have damaged: a page that cannot be read is an error, not a crash.
bool copy_guarded(void* to, const void* from, size_t size) {
    __try {
        memcpy(to, from, size);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
bool hash_guarded(const void* data, size_t size, uint64_t seed, uint64_t* out) {
    __try {
        *out = hash64(data, size, seed);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

// ---- the title ----------------------------------------------------------------------------------------------------
uint64_t g_title;
wchar_t g_title_name[MAX_PATH];
bool g_title_set;

uint64_t identity_of(const wchar_t* name, const IMAGE_NT_HEADERS64* nt) {
    wchar_t lower[MAX_PATH];
    lstrcpynW(lower, name, MAX_PATH);
    for (wchar_t* c = lower; *c; c++) *c = towlower(*c);
    Name n{0x7469746c65ull, 1};   // "title"
    fold_bytes(n, lower, wcslen(lower) * sizeof(wchar_t));
    fold(n, nt->FileHeader.TimeDateStamp);
    fold(n, nt->OptionalHeader.SizeOfImage);
    fold(n, nt->OptionalHeader.CheckSum);
    return n.a ^ n.b;
}
const wchar_t* file_part(const wchar_t* path) {
    const wchar_t* s = wcsrchr(path, L'\\');
    const wchar_t* t = wcsrchr(path, L'/');
    if (t > s) s = t;
    return s ? s + 1 : path;
}
void title_from_main_module() {
    if (g_title_set) return;
    HMODULE main = GetModuleHandleW(nullptr);
    wchar_t path[MAX_PATH] = L"";
    GetModuleFileNameW(main, path, MAX_PATH);
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)main;
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)((const uint8_t*)main + dos->e_lfanew);
    lstrcpynW(g_title_name, file_part(path), MAX_PATH);
    g_title = identity_of(g_title_name, nt);
    g_title_set = true;
}

// ---- the cache file -------------------------------------------------------------------------------------------------
constexpr uint32_t kFormat = 2;
struct FileHeader {
    char magic[8];          // "XLPCACH2"
    uint32_t format, header_bytes;
    uint64_t title;
    uint32_t vendor, device, subsys, revision;
    uint64_t driver;        // user-mode driver version (IDXGIAdapter::CheckInterfaceSupport)
    uint32_t runtime;       // D3D12 SDK version of the runtime (Agility), 0 for the system's
    uint32_t translator;    // xs::kTranslatorVersion when written (for the log; entries are named by content)
    uint32_t starts;        // starts that used the file
    uint32_t entries;
    uint64_t generation;    // +1 at every write: another process's write is seen as a change
    uint64_t payload_offset, payload_bytes, payload_hash, index_hash;
    uint64_t header_hash;   // of this header with header_hash = 0
    uint64_t reserved[3];
};
static_assert(sizeof(FileHeader) == 136);
struct FileEntry {
    uint64_t a, b;
    uint32_t last_start;
    uint32_t flags;
    uint64_t offset;        // in the payload (bytes), and how many
    uint64_t size;
};
static_assert(sizeof(FileEntry) == 40);

struct Entry {              // what the index knows of a name
    uint32_t last_start = 0;
    uint32_t flags = 0;     // kStaticSamplers, kCompute; bits 8-15: the origin of its blob (kOriginShift)
    bool mismatch = false;  // the blob did not match the description: dropped at the next write
    ViewRef view;           // the blob in a mapped file, or
    uint64_t offset = 0, size = 0;
    Bytes blob;             // a new blob not yet written (immutable once made)
};

struct PsoImpl {
    HRESULT failure = E_FAIL;
    Name name;
    host::ID3D12PipelineState* h = nullptr;
    long users = 0;         // under g_lock (audit finding 6: a 1 -> 0 outside it raced an acquire)
    uint8_t flags = 0;
    bool building = true;
    uint32_t code = 0;      // bytes of its cached blob (the driver's machine code and what goes with it)
};
// The cached-blob bytes of the host pipelines alive in the process: a measure of what the driver holds for them. The
// NVIDIA driver keeps the code of a device's pipelines in a heap of bounded size; when a list needs code that is not
// in it while another queue still has work, its ExecuteCommandLists fails and the device is reported removed (README
// "The device removal while the world loads"). XL_PIPELINE_CODE_MB=<n>: no further host pipeline is made once the sum
// has reached n MiB (they stay stand-ins, counted): the test of that cause, and a stopgap until the code is smaller.
std::atomic<uint64_t> g_code_bytes, g_code_peak, g_code_refused, g_code_largest;
uint64_t g_code_cap;
void code_add(PsoImpl* p, size_t bytes) {
    p->code = (uint32_t)bytes;
    const uint64_t now = g_code_bytes.fetch_add(bytes) + bytes;
    uint64_t peak = g_code_peak.load();
    while (now > peak && !g_code_peak.compare_exchange_weak(peak, now)) {
    }
    uint64_t most = g_code_largest.load();
    while (bytes > most && !g_code_largest.compare_exchange_weak(most, bytes)) {
    }
}

SRWLOCK g_lock = SRWLOCK_INIT;            // the tables and the current view; never held across a host call or file I/O
CONDITION_VARIABLE g_built = CONDITION_VARIABLE_INIT;
SRWLOCK g_save_lock = SRWLOCK_INIT;       // one save at a time in the process (the saver thread, a forced save)
std::once_flag g_open_once;
bool g_on = false;
wchar_t g_path[MAX_PATH + 160], g_pattern[MAX_PATH + 160], g_mutex_name[96];
FileHeader g_identity{};                  // what a file must say to be ours
uint32_t g_start = 1;                     // this start's number
uint32_t g_keep = 8;
uint64_t g_base_generation;               // the generation of the file this process read or wrote last
std::unordered_map<Name, PsoImpl*, NameHash>* g_interned;
std::unordered_map<Name, Entry, NameHash>* g_index;
bool g_dirty;
ULONGLONG g_saved_at, g_retry_at;
uint32_t g_save_fails;
uint32_t g_save_base_ms = 5000;
// README "#887": where an entry's blob was made, kept in bits 8-15 of its file flags (older readers take the low byte
// only): bits 0-5 a hash of the making process's executable name, bit 6 XL_D3D_DRED on, bit 7 the host debug layer on.
// Only for the log: loads and refusals are counted by whether the entry came from a process of the same kind.
constexpr uint32_t kOriginShift = 8;
uint8_t g_origin;
// [same origin][static samplers]: loads from the file, and refusals of the driver/runtime (#887)
std::atomic<uint64_t> g_loads_by[2][2], g_refusals_by[2][2];
std::atomic<uint64_t> g_refusal_hr[4];   // E_INVALIDARG, D3D12_ERROR_DRIVER_VERSION_MISMATCH, ADAPTER_NOT_FOUND, other

// counters
std::atomic<uint64_t> g_distinct, g_acquired, g_from_file, g_from_process, g_compiled, g_waited, g_mismatches,
    g_store_failed, g_sampler_pipelines, g_sampler_from_file, g_load_ticks, g_load_max_ticks, g_compile_ticks,
    g_compile_max_ticks, g_save_attempts, g_saves, g_save_failures, g_merged, g_dropped, g_save_ticks, g_created,
    g_destroyed, g_rejected_entries;
double g_open_ms[3];   // map, check, all
uint64_t g_file_bytes;
uint32_t g_file_entries, g_file_starts;

// The runaway list (xs_pcache.h): loaded once, appended when a compile is parked.
SRWLOCK g_runaway_lock = SRWLOCK_INIT;
std::once_flag g_runaway_once;
std::unordered_map<Name, uint8_t, NameHash>* g_runaway;
wchar_t g_runaway_path[MAX_PATH + 180];
std::atomic<uint64_t> g_runaway_skipped, g_runaway_added;

// Tests: pause between the caller's release and the table (XL_PCACHE_TEST_RELEASE_PAUSE_MS), a failing re-map.
uint32_t g_test_release_pause_ms, g_test_fail_remap;

// Checks a mapped file is ours and whole: header (hash, identity, sizes), index and payload (hashes), every entry's
// range. The entries that are out of bounds are left out (counted) instead of refusing the file.
const char* check_file(const View& v, std::vector<FileEntry>* entries_out, FileHeader* header_out) {
    if (v.bytes < sizeof(FileHeader)) return "too short";
    FileHeader h;
    if (!copy_guarded(&h, v.base, sizeof h)) return "unreadable";
    if (memcmp(h.magic, "XLPCACH2", 8) || h.format != kFormat || h.header_bytes != sizeof(FileHeader)) {
        return "not a file of this format";
    }
    const uint64_t said = h.header_hash;
    h.header_hash = 0;
    if (hash64(&h, sizeof h, 3) != said) return "damaged (header hash)";
    h.header_hash = said;
    if (h.title != g_identity.title || h.vendor != g_identity.vendor || h.device != g_identity.device ||
        h.subsys != g_identity.subsys || h.revision != g_identity.revision || h.driver != g_identity.driver ||
        h.runtime != g_identity.runtime) {
        return "written for another title, adapter, driver or runtime";
    }
    if (h.entries > (v.bytes - sizeof(FileHeader)) / sizeof(FileEntry) ||
        sizeof(FileHeader) + (uint64_t)h.entries * sizeof(FileEntry) > h.payload_offset ||
        h.payload_offset > v.bytes || h.payload_bytes > v.bytes - h.payload_offset) {
        return "cut short";
    }
    uint64_t index_hash = 0, payload_hash = 0;
    if (!hash_guarded(v.base + sizeof(FileHeader), (size_t)h.entries * sizeof(FileEntry), 1, &index_hash) ||
        !hash_guarded(v.base + h.payload_offset, (size_t)h.payload_bytes, 2, &payload_hash)) {
        return "unreadable";
    }
    if (index_hash != h.index_hash || payload_hash != h.payload_hash) return "damaged (hash)";
    if (entries_out) {
        entries_out->resize(h.entries);
        if (!copy_guarded(entries_out->data(), v.base + sizeof(FileHeader), (size_t)h.entries * sizeof(FileEntry))) {
            entries_out->clear();
            return "unreadable";
        }
        size_t kept = 0;
        for (size_t i = 0; i < entries_out->size(); i++) {
            const FileEntry& e = (*entries_out)[i];
            if (e.size == 0 || e.offset > h.payload_bytes || e.size > h.payload_bytes - e.offset) {
                g_rejected_entries++;
                continue;
            }
            (*entries_out)[kept++] = e;
        }
        entries_out->resize(kept);
    }
    if (header_out) *header_out = h;
    return nullptr;
}

DWORD WINAPI saver(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);   // holds no lock anyone else waits for
    SetThreadDescription(GetCurrentThread(), L"xl pipeline cache saver");
    for (;;) {
        Sleep(g_save_base_ms < 2000 ? g_save_base_ms / 2 + 1 : 1000);
        save(false);
        journal_flush();
    }
}

void open_now() {
    title_from_main_module();
    xsb::start();
    g_keep = env_number(L"XL_PIPELINE_CACHE_KEEP", 8);
    if (g_keep < 1) g_keep = 1;
    g_save_base_ms = env_number(L"XL_PIPELINE_CACHE_SAVE_MS", 5000);   // tests shorten it
    if (g_save_base_ms < 10) g_save_base_ms = 10;
    g_test_release_pause_ms = env_number(L"XL_PCACHE_TEST_RELEASE_PAUSE_MS", 0);
    g_test_fail_remap = env_number(L"XL_PCACHE_TEST_FAIL_REMAP", 0);
    {
        wchar_t exe[MAX_PATH] = L"", dred[4] = L"";
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const wchar_t* file = wcsrchr(exe, L'\\');
        file = file ? file + 1 : exe;
        const bool dred_on = GetEnvironmentVariableW(L"XL_D3D_DRED", dred, 4) && dred[0] == L'1';
        g_origin = (uint8_t)((hash64(file, wcslen(file) * sizeof(wchar_t), 0x6f726967) & 0x3f) | (dred_on ? 0x40 : 0) |
                             (g_host.debug_layer ? 0x80 : 0));
    }
    AcquireSRWLockExclusive(&g_lock);
    g_interned = new std::unordered_map<Name, PsoImpl*, NameHash>();
    g_index = new std::unordered_map<Name, Entry, NameHash>();
    g_interned->reserve(4096);
    host::D3D12_FEATURE_DATA_SHADER_CACHE support{};
    g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_SHADER_CACHE, &support, sizeof support);
    g_on = (support.SupportFlags & host::D3D12_SHADER_CACHE_SUPPORT_SINGLE_PSO) != 0;
    wchar_t want[16] = L"";
    GetEnvironmentVariableW(L"XL_PIPELINE_CACHE", want, 16);
    if (!_wcsicmp(want, L"off") || (GetEnvironmentVariableW(L"XL_PIPELINE_LIBRARY", want, 16) && want[0] == L'0')) {
        g_on = false;
    }
    host::DXGI_ADAPTER_DESC1 adapter{};
    g_host.adapter->GetDesc1(&adapter);
    LARGE_INTEGER umd{};
    g_host.adapter->CheckInterfaceSupport(__uuidof(host::IDXGIDevice), &umd);
    memcpy(g_identity.magic, "XLPCACH2", 8);
    g_identity.format = kFormat;
    g_identity.header_bytes = sizeof(FileHeader);
    g_identity.title = g_title;
    g_identity.vendor = adapter.VendorId;
    g_identity.device = adapter.DeviceId;
    g_identity.subsys = adapter.SubSysId;
    g_identity.revision = adapter.Revision;
    g_identity.driver = (uint64_t)umd.QuadPart;
    g_identity.runtime = g_host.agility ? (uint32_t)host::SDK_VERSION : 0;
    g_identity.translator = xsb::translator_version();
    swprintf_s(g_path, L"%s\\xl_pipelines.%016llx.%04x%04x.%016llx.pcache", xsb::cache_dir(), (unsigned long long)g_title,
               adapter.VendorId, adapter.DeviceId, (unsigned long long)umd.QuadPart);
    swprintf_s(g_pattern, L"%s\\xl_pipelines.%016llx.%04x%04x.*.pcache", xsb::cache_dir(), (unsigned long long)g_title,
               adapter.VendorId, adapter.DeviceId);
    swprintf_s(g_mutex_name, L"Local\\xl_pcache_%016llx", (unsigned long long)hash64(g_path, wcslen(g_path) * 2, 7));
    if (!g_on) {
        ReleaseSRWLockExclusive(&g_lock);
        xl::log("d3d12_xs pipeline cache: off (driver support %#x): every start compiles its pipelines",
                (unsigned)support.SupportFlags);
        return;
    }
    const uint64_t t0 = __rdtsc();
    ViewRef v = map_view(g_path);
    const uint64_t t1 = __rdtsc();
    std::vector<FileEntry> entries;
    FileHeader h{};
    const char* why = v ? check_file(*v, &entries, &h) : "none yet";
    g_open_ms[0] = tsc_ms(t1 - t0);
    g_open_ms[1] = tsc_ms(__rdtsc() - t1);
    if (!why) {
        g_start = h.starts + 1;
        g_base_generation = h.generation;
        g_file_bytes = v->bytes;
        g_file_entries = (uint32_t)entries.size();
        g_file_starts = h.starts;
        g_index->reserve(entries.size() + 1024);
        for (const FileEntry& f : entries) {
            Entry& x = (*g_index)[Name{f.a, f.b}];
            x.last_start = f.last_start;
            x.flags = f.flags;
            x.view = v;
            x.offset = h.payload_offset + f.offset;
            x.size = f.size;
        }
    } else if (v) {
        xl::log("d3d12_xs pipeline cache %ls: %s; a new one", g_path, why);
    }
    g_open_ms[2] = tsc_ms(__rdtsc() - t0);
    xl::log("d3d12_xs pipeline cache %ls (cached blobs, title %ls): %s; %.1f MiB, %u entries (%llu out of bounds), "
            "start %u; mapped in %.2f ms, checked in %.2f ms; entries unused for %u starts are dropped",
            g_path, g_title_name, why ? why : "read", v ? v->bytes / 1048576.0 : 0.0, g_file_entries,
            (unsigned long long)g_rejected_entries.load(), g_start, g_open_ms[0], g_open_ms[1], g_keep);
    ReleaseSRWLockExclusive(&g_lock);
    CloseHandle(CreateThread(nullptr, 64 << 10, saver, nullptr, 0, nullptr));
}

void open() { std::call_once(g_open_once, open_now); }

void runaway_open() {
    std::call_once(g_runaway_once, [] {
        open();
        g_runaway = new std::unordered_map<Name, uint8_t, NameHash>();
        swprintf_s(g_runaway_path, L"%s.runaway.txt", g_path);
        HANDLE f = CreateFileW(g_runaway_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER size{};
        GetFileSizeEx(f, &size);
        std::string text((size_t)(size.QuadPart < (1 << 20) ? size.QuadPart : (1 << 20)), '\0');
        DWORD got = 0;
        ReadFile(f, text.data(), (DWORD)text.size(), &got, nullptr);
        CloseHandle(f);
        text.resize(got);
        for (size_t at = 0; at < text.size();) {
            size_t end = text.find('\n', at);
            if (end == std::string::npos) end = text.size();
            unsigned long long a = 0, b = 0;
            if (end - at >= 33 && sscanf_s(text.c_str() + at, "%16llx%16llx", &a, &b) == 2) (*g_runaway)[Name{a, b}] = 1;
            at = end + 1;
        }
        xl::log("d3d12_xs pipeline cache: %zu pipelines whose compile ran away in an earlier start are not compiled (%ls)",
                g_runaway->size(), g_runaway_path);
    });
}

// A mapped page someone damaged or truncated under the view: a miss, not a crash.
HRESULT create_guarded(const host::D3D12_PIPELINE_STATE_STREAM_DESC* with, host::ID3D12PipelineState** h) {
    __try {
        return g_host.device->CreatePipelineState(with, __uuidof(host::ID3D12PipelineState), (void**)h);
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        *h = nullptr;
        return E_FAIL;
    }
}

// The pipeline from the file: the stream again with a CACHED_PSO sub-object pointing at the entry's blob. Null when
// the file has none. The lock is held only to take a reference on the blob's source.
host::ID3D12PipelineState* from_file(const host::D3D12_PIPELINE_STATE_STREAM_DESC* stream, const Name& name, bool* mismatch,
                                     size_t* blob_bytes, uint32_t* entry_flags, HRESULT* refusal,
                                     std::vector<uint8_t>* refused_copy = nullptr) {
    *mismatch = false;
    *blob_bytes = 0;
    *entry_flags = 0;
    *refusal = S_OK;
    ViewRef view;
    Bytes blob;
    const uint8_t* data = nullptr;
    size_t size = 0;
    AcquireSRWLockShared(&g_lock);
    auto it = g_index->find(name);
    if (it != g_index->end() && !it->second.mismatch) {
        *entry_flags = it->second.flags;
        if (it->second.blob) {
            blob = it->second.blob;
            data = blob->data();
            size = blob->size();
        } else if (it->second.view) {
            view = it->second.view;
            data = view->base + it->second.offset;
            size = (size_t)it->second.size;
        }
    }
    ReleaseSRWLockShared(&g_lock);
    *blob_bytes = data ? size : 0;
    if (!data || stream->SizeInBytes + 32 > 1024) {
        return nullptr;
    }
    alignas(8) uint8_t bytes[1024];
    memcpy(bytes, stream->pPipelineStateSubobjectStream, stream->SizeInBytes);
    struct alignas(void*) Cached {
        UINT kind;
        host::D3D12_CACHED_PIPELINE_STATE value;
    } cached{host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO, {data, size}};
    memcpy(bytes + stream->SizeInBytes, &cached, sizeof cached);
    host::D3D12_PIPELINE_STATE_STREAM_DESC with{stream->SizeInBytes + sizeof cached, bytes};
    host::ID3D12PipelineState* h = nullptr;
    const HRESULT hr = create_guarded(&with, &h);
    if (FAILED(hr)) {
        h = nullptr;
        *mismatch = true;
        *refusal = hr;
        if (refused_copy) refused_copy->assign(data, data + size);
    }
    return h;
}

// Remembers a compiled pipeline for the file. Under nothing.
void store(PsoImpl* p) {
    host::ID3DBlob* blob = nullptr;
    if (FAILED(p->h->GetCachedBlob(&blob)) || !blob) {
        g_store_failed++;
        return;
    }
    code_add(p, blob->GetBufferSize());
    Bytes bytes = std::make_shared<const std::vector<uint8_t>>((const uint8_t*)blob->GetBufferPointer(),
                                                               (const uint8_t*)blob->GetBufferPointer() + blob->GetBufferSize());
    blob->Release();
    AcquireSRWLockExclusive(&g_lock);
    Entry& e = (*g_index)[p->name];
    e.blob = std::move(bytes);
    e.view.reset();
    e.offset = e.size = 0;
    e.mismatch = false;
    e.last_start = g_start;
    e.flags = p->flags | (uint32_t)g_origin << kOriginShift;
    g_dirty = true;
    ReleaseSRWLockExclusive(&g_lock);
}

void destroy(PsoImpl* p) {
    if (p->h) p->h->Release();
    g_code_bytes.fetch_sub(p->code);
    delete p;
    g_destroyed++;
}

}  // namespace

bool set_title(const wchar_t* exe_path) {
    HANDLE f = CreateFileW(exe_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    alignas(8) uint8_t head[4096];
    DWORD got = 0;
    const bool read = ReadFile(f, head, sizeof head, &got, nullptr) != 0;
    CloseHandle(f);
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)head;
    if (!read || got < sizeof(IMAGE_DOS_HEADER) || dos->e_magic != IMAGE_DOS_SIGNATURE ||
        (DWORD)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > got) {
        return false;
    }
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(head + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    lstrcpynW(g_title_name, file_part(exe_path), MAX_PATH);
    g_title = identity_of(g_title_name, nt);
    g_title_set = true;
    return true;
}
uint64_t title_identity() {
    title_from_main_module();
    return g_title;
}

bool runaway_known(const Name& name) {
    runaway_open();
    AcquireSRWLockShared(&g_runaway_lock);
    const bool known = g_runaway->count(name) != 0;
    ReleaseSRWLockShared(&g_runaway_lock);
    return known;
}

void runaway_add(const Name& name, const char* what) {
    runaway_open();
    AcquireSRWLockExclusive(&g_runaway_lock);
    const bool fresh = g_runaway->emplace(name, 1).second;
    ReleaseSRWLockExclusive(&g_runaway_lock);
    if (!fresh) return;
    char line[400];
    const int n = _snprintf_s(line, sizeof line, _TRUNCATE, "%016llx%016llx %s\r\n", (unsigned long long)name.a,
                              (unsigned long long)name.b, what);
    HANDLE f = CreateFileW(g_runaway_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    if (f != INVALID_HANDLE_VALUE) {
        WriteFile(f, line, (DWORD)(n > 0 ? n : 0), &written, nullptr);
        CloseHandle(f);
    }
    if (!written || written != (DWORD)n)
        xl::log("d3d12_xs pipeline cache: could not persist the runaway verdict in %ls", g_runaway_path);
    g_runaway_added++;  // xswarm may terminate the process after observing this count
}

uint64_t runaways_this_start() { return g_runaway_added.load(); }

Pso* pso_acquire(const host::D3D12_PIPELINE_STATE_STREAM_DESC* stream, const Name& name, uint8_t flags, HRESULT* hr,
                 uint8_t* how) {
    open();
    g_acquired++;
    g_sampler_pipelines += (flags & kStaticSamplers) != 0;
    AcquireSRWLockExclusive(&g_lock);
    auto [it, made] = g_interned->try_emplace(name, nullptr);
    if (!made) {
        PsoImpl* p = it->second;
        p->users++;
        bool waited = false;
        while (p->building) {
            waited = true;
            SleepConditionVariableSRW(&g_built, &g_lock, INFINITE, 0);
        }
        ReleaseSRWLockExclusive(&g_lock);
        g_waited += waited;
        if (!p->h) {   // the builder that made it failed
            *hr = p->failure;
            pso_release((Pso*)p);
            return nullptr;
        }
        g_from_process++;
        *hr = S_OK;
        *how = 2;
        return (Pso*)p;
    }
    PsoImpl* p = new PsoImpl();
    g_created++;
    g_distinct++;
    p->name = name;
    p->flags = flags;
    p->users = 1;
    it->second = p;
    auto used = g_index->find(name);
    if (used != g_index->end() && used->second.last_start < g_start) {
        // Used by this start: kept. When the start that last wrote the file did not use it, the file is written again
        // (else an entry used only by every other start, e.g. two branches taking turns, would age out).
        g_dirty |= used->second.last_start + 1 < g_start;
        used->second.last_start = g_start;
    }
    ReleaseSRWLockExclusive(&g_lock);

    host::ID3D12PipelineState* h = nullptr;
    bool mismatch = false;
    size_t blob_bytes = 0;
    uint32_t entry_flags = 0;
    HRESULT refusal = S_OK;
    uint64_t from = __rdtsc();
    static const uint64_t cap = [] {
        wchar_t v[16];
        const uint64_t mb = GetEnvironmentVariableW(L"XL_PIPELINE_CODE_MB", v, 16) ? (uint64_t)_wtoi64(v) : 0;
        if (mb) {
            xl::log("d3d12_xs pipeline cache: XL_PIPELINE_CODE_MB=%llu: no host pipeline is made beyond that sum of cached "
                    "blobs (the rest stay stand-ins)", (unsigned long long)mb);
        }
        return g_code_cap = mb << 20;
    }();
    if (cap && g_code_bytes.load(std::memory_order_relaxed) >= cap) {
        g_code_refused++;
        AcquireSRWLockExclusive(&g_lock);
        p->h = nullptr;
        p->failure = E_OUTOFMEMORY;
        p->building = false;
        ReleaseSRWLockExclusive(&g_lock);
        WakeAllConditionVariable(&g_built);
        pso_release((Pso*)p);
        *how = 0;
        *hr = E_OUTOFMEMORY;
        return nullptr;
    }
    // the first refused blobs are kept to compare with the blob compiled now (README "#887": which bytes differ)
    static std::atomic<int> sampled_refusals;
    std::vector<uint8_t> refused;
    if (g_on) {
        h = from_file(stream, name, &mismatch, &blob_bytes, &entry_flags, &refusal,
                      sampled_refusals.load(std::memory_order_relaxed) < 8 ? &refused : nullptr);
    }
    const bool same_origin = (uint8_t)(entry_flags >> kOriginShift) == g_origin;
    const bool sampled = (flags & kStaticSamplers) != 0;
    if (h) {
        code_add(p, blob_bytes);
        const uint64_t ticks = __rdtsc() - from;
        g_load_ticks += ticks;
        atomic_max(g_load_max_ticks, ticks);
        g_from_file++;
        g_sampler_from_file += (flags & kStaticSamplers) != 0;
        g_loads_by[same_origin][sampled]++;
        *how = 1;
        *hr = S_OK;
    } else {
        if (mismatch) {
            g_refusals_by[same_origin][sampled]++;
            g_refusal_hr[refusal == E_INVALIDARG ? 0 : refusal == (HRESULT)0x887E0002 ? 1 : refusal == (HRESULT)0x887E0001 ? 2 : 3]++;
            if (g_mismatches++ < 8) {   // what kind of pipeline the file's blob did not fit (README "#887")
                xl::log("d3d12_xs pipeline cache: the entry %016llx%016llx did not fit its description (flags %#x%s, "
                        "%#lx, made by %s process: origin %#x, ours %#x): compiled again", (unsigned long long)name.a,
                        (unsigned long long)name.b, (unsigned)flags, (flags & kStaticSamplers) ? ", static samplers" : "",
                        refusal, same_origin ? "a process of the same kind" : "ANOTHER kind of",
                        (unsigned)(uint8_t)(entry_flags >> kOriginShift), (unsigned)g_origin);
            }
            AcquireSRWLockExclusive(&g_lock);
            (*g_index)[name].mismatch = true;
            g_dirty = true;
            ReleaseSRWLockExclusive(&g_lock);
        }
        *how = 0;
        if (runaway_known(name)) {   // ran away before: not again (the pipeline is a stand-in)
            g_runaway_skipped++;
            *hr = kKnownCompilerOverBudget;
        } else {
            compile_gate_name(name);
            compile_gate_enter();   // bounded by count and memory (xs_compile.cpp)
            from = __rdtsc();
            *hr = g_host.device->CreatePipelineState(stream, __uuidof(host::ID3D12PipelineState), (void**)&h);
            const uint64_t ticks = __rdtsc() - from;
            if (g_world_profile) profile_compile(ticks);
            compile_gate_leave(ticks, SUCCEEDED(*hr));
            g_compile_ticks += ticks;
            atomic_max(g_compile_max_ticks, ticks);
        }
        if (FAILED(*hr)) {
            h = nullptr;
        } else {
            g_compiled++;
            host::ID3DBlob* now = nullptr;
            if (!refused.empty() && sampled_refusals.fetch_add(1) < 8 && SUCCEEDED(h->GetCachedBlob(&now)) && now) {
                const uint8_t* a = refused.data();
                const uint8_t* b = (const uint8_t*)now->GetBufferPointer();
                const size_t n = (std::min)(refused.size(), (size_t)now->GetBufferSize());
                size_t differ = 0, first = n, last = 0;
                for (size_t i = 0; i < n; i++) {
                    if (a[i] != b[i]) {
                        differ++;
                        if (first == n) first = i;
                        last = i;
                    }
                }
                char old_hex[49] = "", new_hex[49] = "";
                for (size_t i = 0; first < n && i < 24 && first + i < n; i++) {
                    snprintf(old_hex + 2 * i, 3, "%02x", a[first + i]);
                    snprintf(new_hex + 2 * i, 3, "%02x", b[first + i]);
                }
                xl::log("d3d12_xs pipeline cache: refused entry %016llx%016llx against the blob compiled now: %zu vs %zu "
                        "bytes, %zu of the first %zu differ (offsets %zu..%zu; at the first: %s vs %s)",
                        (unsigned long long)name.a, (unsigned long long)name.b, refused.size(),
                        (size_t)now->GetBufferSize(), differ, n, first, last, old_hex, new_hex);
            }
            if (now) now->Release();
        }
    }
    AcquireSRWLockExclusive(&g_lock);
    p->h = h;
    p->failure = *hr;
    p->building = false;
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_built);
    if (!h) {
        pso_release((Pso*)p);
        return nullptr;
    }
    if (*how == 0 && g_on) {
        store(p);
    }
    return (Pso*)p;
}

bool pso_known(const Name& name) {
    open();
    AcquireSRWLockShared(&g_lock);
    bool known = false;
    auto it = g_interned->find(name);
    if (it != g_interned->end()) {
        known = !it->second->building;
    } else if (g_on) {
        auto e = g_index->find(name);
        known = e != g_index->end() && !e->second.mismatch;
    }
    ReleaseSRWLockShared(&g_lock);
    return known;
}

bool pso_keep_cached(const Name& name) {
    open();
    if (!g_on) return false;
    AcquireSRWLockExclusive(&g_lock);
    const auto it = g_index->find(name);
    const bool found = it != g_index->end() && !it->second.mismatch && it->second.view;
    if (found && it->second.last_start < g_start) {
        g_dirty |= it->second.last_start + 1 < g_start;
        it->second.last_start = g_start;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return found;
}

host::ID3D12PipelineState* pso_host(const Pso* pso) { return pso ? ((const PsoImpl*)pso)->h : nullptr; }

// The count goes down under g_lock, where pso_acquire takes its references: a release that takes the count to 0 and
// an acquire of the same name can no longer interleave (audit finding 6: the 1 -> 0 decrement happened before the
// lock, an acquire + release in between freed the object, and the first release then used it).
void pso_release(Pso* pso) {
    PsoImpl* p = (PsoImpl*)pso;
    if (!p) {
        return;
    }
    static std::atomic<bool> paused;   // tests: widen the window the fix closed, in the first release only
    if (g_test_release_pause_ms && !paused.exchange(true)) Sleep(g_test_release_pause_ms);
    PsoImpl* gone = nullptr;
    AcquireSRWLockExclusive(&g_lock);
    if (--p->users == 0 && !p->building) {
        auto it = g_interned->find(p->name);
        if (it != g_interned->end() && it->second == p) {
            g_interned->erase(it);
        }
        gone = p;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (gone) destroy(gone);   // the host object's release outside the lock
}

// ---- writing the file --------------------------------------------------------------------------------------------
namespace {

bool expired(const Entry& e, uint32_t start) {
    return e.mismatch || (e.last_start < start && start - e.last_start >= g_keep);
}

// What a save writes: taken under g_lock in O(entries) pointer copies, written outside every lock.
struct Snap {
    Name name;
    uint32_t last_start;
    uint32_t flags;
    bool merged;            // from another process's file
    ViewRef view;
    uint64_t offset, size;  // in the view
    Bytes blob;
    uint64_t out = 0;       // where it lands in the new payload
};

// The named mutex serialises writers of the file across processes. A holder that died leaves it abandoned: ours then.
struct FileMutex {
    HANDLE h = nullptr;
    bool held = false;
    explicit FileMutex(const wchar_t* name) {
        h = CreateMutexW(nullptr, FALSE, name);
        if (h) {
            const DWORD w = WaitForSingleObject(h, 15000);
            held = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
        }
    }
    ~FileMutex() {
        if (held) ReleaseMutex(h);
        if (h) CloseHandle(h);
    }
};

// Writes header + index + payload into a mapped temporary file (no copy in the process's memory), flushes it and
// renames it over the file. Outside every lock of the module.
bool write_file(std::vector<Snap>& snaps, uint32_t starts, uint64_t generation, const char** why) {
    wchar_t temporary[MAX_PATH + 192];
    swprintf_s(temporary, L"%s.%lu.tmp", g_path, GetCurrentProcessId());
    uint64_t payload = 0;
    for (Snap& s : snaps) {
        s.out = payload;
        payload += (s.size + 15) & ~15ull;
    }
    const uint64_t offset = (sizeof(FileHeader) + snaps.size() * sizeof(FileEntry) + 4095) & ~4095ull;
    const uint64_t total = offset + (payload ? payload : 16);
    HANDLE f = CreateFileW(temporary, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        *why = "the temporary file cannot be made";
        return false;
    }
    HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READWRITE, (DWORD)(total >> 32), (DWORD)total, nullptr);
    uint8_t* view = m ? (uint8_t*)MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0) : nullptr;
    bool ok = view != nullptr;
    if (!ok) *why = "the temporary file cannot be mapped";
    if (ok) {
        FileHeader* h = (FileHeader*)view;
        *h = g_identity;
        h->starts = starts;
        h->entries = (uint32_t)snaps.size();
        h->generation = generation;
        h->payload_offset = offset;
        h->payload_bytes = payload;
        FileEntry* e = (FileEntry*)(h + 1);
        for (size_t i = 0; i < snaps.size(); i++) {
            const Snap& s = snaps[i];
            e[i] = {s.name.a, s.name.b, s.last_start, s.flags, s.out, s.size};
            const uint8_t* from = s.blob ? s.blob->data() : s.view->base + s.offset;
            if (!copy_guarded(view + offset + s.out, from, (size_t)s.size)) {
                ok = false;
                *why = "a page of the old file could not be read";
                break;
            }
        }
        h->index_hash = hash64(h + 1, snaps.size() * sizeof(FileEntry), 1);
        h->payload_hash = hash64(view + offset, (size_t)payload, 2);
        h->header_hash = 0;
        h->header_hash = hash64(h, sizeof *h, 3);
        if (ok && !FlushViewOfFile(view, 0)) {
            ok = false;
            *why = "flush";
        }
        UnmapViewOfFile(view);
    }
    if (m) CloseHandle(m);
    if (ok && !FlushFileBuffers(f)) {
        ok = false;
        *why = "flush to the drive";
    }
    CloseHandle(f);
    if (ok && !MoveFileExW(temporary, g_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ok = false;
        *why = "rename over the file";
    }
    if (!ok) {
        DeleteFileW(temporary);
        return false;
    }
    // Files of other driver versions of this title and adapter are invalid now (a driver update): delete them.
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW(g_pattern, &fd);
    if (find != INVALID_HANDLE_VALUE) {
        const wchar_t* ours = wcsrchr(g_path, L'\\') + 1;
        do {
            if (_wcsicmp(fd.cFileName, ours) && !wcsstr(fd.cFileName, L".tmp")) {
                wchar_t old[MAX_PATH + 160];
                swprintf_s(old, L"%s\\%s", xsb::cache_dir(), fd.cFileName);
                if (DeleteFileW(old)) xl::log("d3d12_xs pipeline cache: %ls (another driver) deleted", fd.cFileName);
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    return true;
}

}  // namespace

bool save(bool force) {
    open();
    if (!g_on) return false;
    AcquireSRWLockExclusive(&g_save_lock);
    const ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_lock);
    const bool idle = xsb::jobs_waiting() == 0;
    const bool due = g_dirty && now >= g_retry_at &&
                     ((idle && now - g_saved_at >= g_save_base_ms) || now - g_saved_at >= 6ull * g_save_base_ms);
    if (!force && !due) {
        ReleaseSRWLockExclusive(&g_lock);
        ReleaseSRWLockExclusive(&g_save_lock);
        return !g_dirty;
    }
    g_save_attempts++;
    const uint64_t from = __rdtsc();
    // 1. The snapshot (references only).
    std::vector<Snap> snaps;
    snaps.reserve(g_index->size());
    uint64_t dropped = 0;
    for (auto& [name, e] : *g_index) {
        const bool have = e.blob || e.view;
        if (!have) continue;
        if (expired(e, g_start)) {
            dropped++;
            continue;
        }
        Snap s{name, e.last_start, e.flags, false, e.view, e.offset, e.blob ? e.blob->size() : e.size, e.blob};
        snaps.push_back(std::move(s));
    }
    const uint64_t base_generation = g_base_generation;
    uint32_t start = g_start;
    g_dirty = false;   // a store during the write sets it again
    ReleaseSRWLockExclusive(&g_lock);

    // 2. Under the file's mutex: merge what another process wrote since this one read the file, write, rename.
    const char* why = nullptr;
    bool ok = false;
    uint64_t merged = 0, generation = 0;
    ViewRef fresh;
    FileHeader fresh_header{};
    {
        FileMutex lock(g_mutex_name);
        if (!lock.held) {
            why = "another process holds the file's mutex";
        } else {
            ViewRef disk = map_view(g_path);
            std::vector<FileEntry> theirs;
            FileHeader dh{};
            if (disk && !check_file(*disk, &theirs, &dh) && dh.generation != base_generation) {
                // Another process wrote the file after this one read it: take its entries this one has not.
                std::unordered_map<Name, size_t, NameHash> ours;
                ours.reserve(snaps.size());
                for (size_t i = 0; i < snaps.size(); i++) ours[snaps[i].name] = i;
                if (dh.starts > start) start = dh.starts;
                for (const FileEntry& f : theirs) {
                    const Name n{f.a, f.b};
                    auto o = ours.find(n);
                    if (o != ours.end()) {
                        if (f.last_start > snaps[o->second].last_start) snaps[o->second].last_start = f.last_start;
                        continue;
                    }
                    Entry probe;
                    probe.last_start = f.last_start;
                    if (expired(probe, start)) continue;
                    snaps.push_back(Snap{n, f.last_start, f.flags, true, disk, dh.payload_offset + f.offset, f.size, nullptr});
                    merged++;
                }
                generation = dh.generation;
            } else if (disk && !check_file(*disk, nullptr, &dh)) {
                generation = dh.generation;
            }
            generation = (generation > base_generation ? generation : base_generation) + 1;
            ok = write_file(snaps, start, generation, &why);
            if (ok && !g_test_fail_remap) {
                fresh = map_view(g_path);
                if (fresh && check_file(*fresh, nullptr, &fresh_header)) fresh.reset();
            }
        }
    }

    // 3. The entries now come from the new file (when it could be mapped); the snapshot's references go.
    AcquireSRWLockExclusive(&g_lock);
    if (ok) {
        g_base_generation = generation;
        if (start > g_start) {
            // another process counted more starts: ours keeps its number for last_start (it only ages entries)
        }
        if (fresh) {
            for (const Snap& s : snaps) {
                auto it = g_index->find(s.name);
                if (it == g_index->end()) {
                    if (!s.merged) continue;   // dropped meanwhile
                    it = g_index->emplace(s.name, Entry{}).first;
                    it->second.flags = s.flags;
                } else {
                    Entry& e = it->second;
                    const bool same = s.blob ? e.blob == s.blob : (!e.blob && e.view == s.view && e.offset == s.offset);
                    if (!same && !s.merged) continue;   // stored again during the write: the newer one stays
                    if (s.merged && (e.blob || e.view) && !same) continue;
                }
                Entry& e = it->second;
                if (s.last_start > e.last_start) e.last_start = s.last_start;
                e.blob.reset();
                e.view = fresh;
                e.offset = fresh_header.payload_offset + s.out;
                e.size = s.size;
            }
        }
        // entries left out as expired go (unless used or stored again since)
        for (auto it = g_index->begin(); it != g_index->end();) {
            if ((it->second.blob || it->second.view) && expired(it->second, g_start) &&
                (!it->second.view || it->second.view != fresh)) {
                it = g_index->erase(it);
            } else {
                ++it;
            }
        }
        g_saved_at = GetTickCount64();
        g_retry_at = 0;
        g_save_fails = 0;
        g_file_entries = (uint32_t)snaps.size();
        if (fresh) g_file_bytes = fresh->bytes;
    } else {
        g_dirty = true;
        g_save_fails++;
        const uint32_t shift = g_save_fails < 7 ? g_save_fails : 7;
        uint64_t wait = (uint64_t)g_save_base_ms << shift;
        if (wait > 600000) wait = 600000;
        g_saved_at = GetTickCount64();
        g_retry_at = g_saved_at + wait;
    }
    ReleaseSRWLockExclusive(&g_lock);
    snaps.clear();   // the old views go with their last reference
    const uint64_t ticks = __rdtsc() - from;
    g_save_ticks += ticks;
    (ok ? g_saves : g_save_failures)++;
    g_merged += merged;
    if (ok) g_dropped += dropped;
    ReleaseSRWLockExclusive(&g_save_lock);
    static std::atomic<long> said;
    if (ok || said.fetch_add(1) < 8) {
        xl::log("d3d12_xs pipeline cache written: %s%s%s, %u entries (%llu merged from another process's file, %llu "
                "dropped: unused for %u starts), generation %llu, %.1f ms%s",
                ok ? "ok" : "FAILED (", ok ? "" : why, ok ? "" : ")", g_file_entries, (unsigned long long)merged,
                (unsigned long long)dropped, g_keep, (unsigned long long)generation, tsc_ms(ticks),
                ok && !fresh ? "; the new file could not be mapped: the entries keep their old sources" : "");
    }
    return ok;
}

void log() {
    if (!g_index) {
        return;
    }
    AcquireSRWLockShared(&g_lock);
    const size_t indexed = g_index->size();
    ReleaseSRWLockShared(&g_lock);
    const uint64_t loaded = g_from_file.load(), compiled = g_compiled.load();
    xl::log("d3d12_xs pipeline cache (cached blobs): %llu host pipelines asked for, %llu distinct in the process (the rest "
            "shared: %llu, %llu of them waited for another builder); from the file %llu (%.1f ms, %.3f ms each, longest "
            "%.1f ms), compiled %llu (%.1f ms, %.2f ms each, longest %.1f ms); with static samplers %llu (from the file "
            "%llu); entries that did not match %llu, not stored %llu; index %zu entries, file %u entries; %llu saves "
            "(%.1f ms), %llu failed, %llu entries merged from other processes, %llu dropped; views mapped %ld",
            g_acquired.load(), g_distinct.load(), g_from_process.load(), g_waited.load(), loaded, tsc_ms(g_load_ticks),
            loaded ? tsc_ms(g_load_ticks) / loaded : 0.0, tsc_ms(g_load_max_ticks), compiled, tsc_ms(g_compile_ticks),
            compiled ? tsc_ms(g_compile_ticks) / compiled : 0.0, tsc_ms(g_compile_max_ticks), g_sampler_pipelines.load(),
            g_sampler_from_file.load(), g_mismatches.load(), g_store_failed.load(), indexed, g_file_entries,
            g_saves.load(), tsc_ms(g_save_ticks), g_save_failures.load(), g_merged.load(), g_dropped.load(),
            g_views_live.load());
    xl::log("d3d12_xs pipeline cache origins (README \"#887\"; ours %#x): loaded from entries of the same kind of process "
            "%llu (with static samplers %llu), of another kind %llu (%llu); refused (compiled again) same kind %llu (%llu), "
            "another kind %llu (%llu); refusals E_INVALIDARG %llu, driver version %llu, adapter %llu, other %llu",
            (unsigned)g_origin, g_loads_by[1][0].load() + g_loads_by[1][1].load(), g_loads_by[1][1].load(),
            g_loads_by[0][0].load() + g_loads_by[0][1].load(), g_loads_by[0][1].load(),
            g_refusals_by[1][0].load() + g_refusals_by[1][1].load(), g_refusals_by[1][1].load(),
            g_refusals_by[0][0].load() + g_refusals_by[0][1].load(), g_refusals_by[0][1].load(), g_refusal_hr[0].load(),
            g_refusal_hr[1].load(), g_refusal_hr[2].load(), g_refusal_hr[3].load());
    xl::log("d3d12_xs pipeline code: cached blobs of the host pipelines alive %.1f MiB (most %.1f MiB, the largest one "
            "%.2f MiB); host pipelines not made for XL_PIPELINE_CODE_MB (%llu MiB): %llu",
            g_code_bytes.load() / 1048576.0, g_code_peak.load() / 1048576.0, g_code_largest.load() / 1048576.0,
            (unsigned long long)(g_code_cap >> 20), g_code_refused.load());
    if (g_runaway) {
        xl::log("d3d12_xs pipeline cache: runaway compiles: %llu parked in this start, %llu not compiled because they ran "
                "away before, %zu on the list", g_runaway_added.load(), g_runaway_skipped.load(), g_runaway->size());
    }
    journal_log();
}

void test_counters(TestCounters* out) {
    open();
    out->save_attempts = g_save_attempts;
    out->saves = g_saves;
    out->save_failures = g_save_failures;
    out->merged_from_disk = g_merged;
    out->dropped = g_dropped;
    out->created = g_created;
    out->destroyed = g_destroyed;
    AcquireSRWLockShared(&g_lock);
    out->file_entries = g_file_entries;
    const ULONGLONG now = GetTickCount64();
    out->next_save_in_ms = g_retry_at > now ? g_retry_at - now : 0;
    lstrcpynW(out->path, g_path, 400);
    ReleaseSRWLockShared(&g_lock);
}

}  // namespace pcache
// The commit census (xs_census.cpp): host pipeline objects alive now and where they came from.
void pcache_counts(uint64_t* alive, uint64_t* made, uint64_t* compiled, uint64_t* loaded) {
    *made = pcache::g_created.load();
    *alive = *made - pcache::g_destroyed.load();
    *compiled = pcache::g_compiled.load();
    *loaded = pcache::g_from_file.load();
}
namespace pcache {

// ---- the journal ----------------------------------------------------------------------------------------------------
// <cache>\xl_journal.<title>.bin: a header, then records { tag, type, size, check, key, payload, padding to 8 }.
// The game reads it once (a mapped view: the keys it has, the root signatures in order), appends new records from
// the saver thread (under the file's mutex, after the last valid record: a torn tail is cut off) and keeps the view
// for the warm-up's walk. OFF by default (recording cost on the title thread not yet measured in the game); XL_PIPELINE_JOURNAL=1 records.
namespace {
constexpr uint32_t kJournalTag = 0x524a4c58;   // "XLJR"
struct JournalHeader {
    char magic[8];       // "XLJOURN1"
    uint32_t format, header_bytes;
    uint64_t title;
    uint64_t reserved[3];
};
static_assert(sizeof(JournalHeader) == 48);
struct RecordHead {
    uint32_t tag;
    uint16_t type, reserved;
    uint32_t size;
    uint32_t check;      // low half of hash64(key + payload)
    Name key;
};
static_assert(sizeof(RecordHead) == 32);

struct JRef {
    uint64_t offset;     // payload in the view, or UINT64_MAX: pending (not in the view)
    uint32_t size;
    uint16_t type;
    uint32_t check;      // the record's check word: verified when the payload is used (journal_find)
};

SRWLOCK g_jlock = SRWLOCK_INIT;
std::once_flag g_jopen_once;
bool g_jon;
wchar_t g_jpath[MAX_PATH + 96], g_jmutex[96];
ViewRef g_jview;
uint64_t g_jvalid;                           // bytes of valid records in the file when it was read
std::unordered_map<Name, JRef, NameHash>* g_jseen;
std::vector<Name>* g_jroots;                 // ROOT records in file order
std::vector<std::vector<uint8_t>>* g_jpending;   // records not yet appended, in chunks of 4 MiB (never moved)
size_t g_jpending_bytes;
std::atomic<uint64_t> g_jrecords_read, g_jrecords_added, g_jbytes_added, g_jappends, g_jdropped, g_jtorn;
constexpr size_t kPendingBound = 512u << 20;

uint32_t record_check(const RecordHead& r, const uint8_t* payload) {
    uint64_t h = hash64(&r.key, sizeof r.key, r.type);
    return (uint32_t)hash64(payload, r.size, h);
}

// Walks the records of a view from `from`: calls `each` for every valid one; returns where the valid ones end.
// `all`: every payload's check word is verified; else only the headers and ROOT payloads (the start reads a file of
// hundreds of MiB in a few ms; blobs are verified when the warm-up uses them).
template <class Each> uint64_t walk_records(const View& v, uint64_t from, Each each, bool all = true) {
    uint64_t at = from;
    __try {
        while (at + sizeof(RecordHead) <= v.bytes) {
            RecordHead r;
            memcpy(&r, v.base + at, sizeof r);
            if (r.tag != kJournalTag || r.size > v.bytes - at - sizeof r || r.type == 0) break;
            const uint8_t* payload = v.base + at + sizeof r;
            if ((all || r.type == kRecordRoot) && record_check(r, payload) != r.check) break;
            each(r, at + sizeof r);
            at += (sizeof r + r.size + 7) & ~7ull;
        }
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
    }
    return at > v.bytes ? v.bytes : at;
}

void journal_open_now() {
    title_from_main_module();
    xsb::start();
    g_jseen = new std::unordered_map<Name, JRef, NameHash>();
    g_jroots = new std::vector<Name>();
    g_jpending = new std::vector<std::vector<uint8_t>>();
    g_jon = env_number(L"XL_PIPELINE_JOURNAL", 0) != 0;
    swprintf_s(g_jpath, L"%s\\xl_journal.%016llx.bin", xsb::cache_dir(), (unsigned long long)g_title);
    swprintf_s(g_jmutex, L"Local\\xl_journal_%016llx", (unsigned long long)hash64(g_jpath, wcslen(g_jpath) * 2, 7));
    if (!g_jon) return;
    g_jview = map_view(g_jpath);
    JournalHeader h{};
    if (g_jview && g_jview->bytes >= sizeof h && copy_guarded(&h, g_jview->base, sizeof h) &&
        !memcmp(h.magic, "XLJOURN1", 8) && h.format == 1 && h.header_bytes == sizeof h && h.title == g_title) {
        g_jseen->reserve(65536);
        g_jvalid = walk_records(*g_jview, sizeof h, [](const RecordHead& r, uint64_t payload) {
            auto [it, made] = g_jseen->try_emplace(r.key, JRef{payload, r.size, r.type, r.check});
            if (made && r.type == kRecordRoot) g_jroots->push_back(r.key);
            g_jrecords_read++;
        }, false);
        if (g_jvalid < g_jview->bytes) {
            // A record cut short (a process ended while appending): cut it off now, before anything is appended
            // after it. The view goes first (a mapped file cannot be shortened); the records before stay where they
            // were, so the offsets just read stay right in the view made again.
            g_jtorn++;
            g_jview.reset();
            {
                FileMutex lock(g_jmutex);
                HANDLE f = lock.held ? CreateFileW(g_jpath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)
                                     : INVALID_HANDLE_VALUE;
                if (f != INVALID_HANDLE_VALUE) {
                    LARGE_INTEGER at;
                    at.QuadPart = (LONGLONG)g_jvalid;
                    SetFilePointerEx(f, at, nullptr, FILE_BEGIN);
                    SetEndOfFile(f);
                    CloseHandle(f);
                }
            }
            g_jview = map_view(g_jpath);
            if (!g_jview || g_jview->bytes < g_jvalid) {   // someone else changed it meanwhile: start over next time
                g_jview.reset();
                g_jseen->clear();
                g_jroots->clear();
                g_jvalid = 0;
            }
        }
    } else {
        g_jview.reset();
        g_jvalid = 0;
    }
    xl::log("d3d12_xs pipeline journal %ls: %llu records (%zu root signatures)%s", g_jpath,
            (unsigned long long)g_jrecords_read.load(), g_jroots->size(),
            g_jtorn ? "; a record cut short at the end was cut off" : "");
}
void journal_open() { std::call_once(g_jopen_once, journal_open_now); }

}  // namespace

bool journal_has(const Name& key) {
    journal_open();
    if (!g_jon) return true;
    AcquireSRWLockShared(&g_jlock);
    const bool has = g_jseen->count(key) != 0;
    ReleaseSRWLockShared(&g_jlock);
    return has;
}

bool journal_add(uint16_t type, const Name& key, const void* const* parts, const size_t* sizes, int count) {
    journal_open();
    if (!g_jon) return false;
    size_t size = 0;
    for (int i = 0; i < count; i++) size += sizes[i];
    if (size > 0xFFFFFFFFull) return false;
    AcquireSRWLockExclusive(&g_jlock);
    auto [it, made] = g_jseen->try_emplace(key, JRef{UINT64_MAX, (uint32_t)size, type, 0});
    if (!made) {
        ReleaseSRWLockExclusive(&g_jlock);
        return false;
    }
    const size_t whole = (sizeof(RecordHead) + size + 7) & ~7ull;
    if (g_jpending_bytes + whole > kPendingBound) {
        g_jseen->erase(it);
        ReleaseSRWLockExclusive(&g_jlock);
        g_jdropped++;
        return false;
    }
    RecordHead r{kJournalTag, type, 0, (uint32_t)size, 0, key};
    if (g_jpending->empty() || g_jpending->back().capacity() - g_jpending->back().size() < whole) {
        g_jpending->emplace_back();
        g_jpending->back().reserve(whole > (4u << 20) ? whole : (4u << 20));
    }
    std::vector<uint8_t>& chunk = g_jpending->back();
    const size_t at = chunk.size();
    chunk.resize(at + whole);   // within the reserved capacity: no move
    g_jpending_bytes += whole;
    uint8_t* out = chunk.data() + at;
    size_t put = sizeof r;
    for (int i = 0; i < count; i++) {
        if (sizes[i]) memcpy(out + put, parts[i], sizes[i]);
        put += sizes[i];
    }
    r.check = record_check(r, out + sizeof r);
    memcpy(out, &r, sizeof r);
    if (type == kRecordRoot) g_jroots->push_back(key);
    ReleaseSRWLockExclusive(&g_jlock);
    g_jrecords_added++;
    g_jbytes_added += size;
    return true;
}

void (*g_before_flush)() = nullptr;
void journal_before_flush(void (*fn)()) { g_before_flush = fn; }

void journal_flush() {
    journal_open();
    if (!g_jon) return;
    if (g_before_flush) g_before_flush();
    std::vector<std::vector<uint8_t>> out;
    AcquireSRWLockExclusive(&g_jlock);
    out.swap(*g_jpending);
    g_jpending_bytes = 0;
    ReleaseSRWLockExclusive(&g_jlock);
    if (out.empty()) return;
    size_t out_bytes = 0;
    for (const auto& c : out) out_bytes += c.size();
    FileMutex lock(g_jmutex);
    HANDLE f = lock.held ? CreateFileW(g_jpath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                       OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)
                         : INVALID_HANDLE_VALUE;
    bool ok = f != INVALID_HANDLE_VALUE;
    if (ok) {
        LARGE_INTEGER size{};
        GetFileSizeEx(f, &size);
        uint64_t end = (uint64_t)size.QuadPart;
        JournalHeader h{};
        DWORD got = 0;
        const bool have_header = end >= sizeof h && ReadFile(f, &h, sizeof h, &got, nullptr) && got == sizeof h &&
                                 !memcmp(h.magic, "XLJOURN1", 8) && h.format == 1 && h.title == g_title;
        if (!have_header) {   // new (or not ours): start it
            memset(&h, 0, sizeof h);
            memcpy(h.magic, "XLJOURN1", 8);
            h.format = 1;
            h.header_bytes = sizeof h;
            h.title = g_title;
            LARGE_INTEGER zero{};
            SetFilePointerEx(f, zero, nullptr, FILE_BEGIN);
            SetEndOfFile(f);
            DWORD put = 0;
            ok = WriteFile(f, &h, sizeof h, &put, nullptr) && put == sizeof h;
            end = sizeof h;
        } else {
            // The valid end NOW (another process may have appended since this one read or wrote it): walked from
            // where this process knows the records to be whole, through this handle; only a torn tail is cut.
            uint64_t valid = end;
            {   // the view goes before the file is cut (a mapped file cannot be shortened)
                View v;
                v.mapping = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
                v.base = v.mapping ? (const uint8_t*)MapViewOfFile(v.mapping, FILE_MAP_READ, 0, 0, 0) : nullptr;
                v.bytes = end;
                if (v.base) {
                    const uint64_t from = g_jvalid >= sizeof h && g_jvalid <= end ? g_jvalid : sizeof h;
                    valid = walk_records(v, from, [](const RecordHead&, uint64_t) {});
                }
            }
            if (valid < end) {
                LARGE_INTEGER at;
                at.QuadPart = (LONGLONG)valid;
                SetFilePointerEx(f, at, nullptr, FILE_BEGIN);
                SetEndOfFile(f);
                end = valid;
            }
        }
        LARGE_INTEGER at;
        at.QuadPart = (LONGLONG)end;
        SetFilePointerEx(f, at, nullptr, FILE_BEGIN);
        for (const auto& c : out) {
            DWORD put = 0;
            ok = ok && WriteFile(f, c.data(), (DWORD)c.size(), &put, nullptr) && put == c.size();
        }
        if (ok) g_jvalid = end + out_bytes;
        CloseHandle(f);
    }
    if (ok) {
        g_jappends++;
    } else {
        AcquireSRWLockExclusive(&g_jlock);   // try again later: the records go back in front
        for (auto& c : *g_jpending) out.push_back(std::move(c));
        g_jpending->swap(out);
        g_jpending_bytes += out_bytes;
        ReleaseSRWLockExclusive(&g_jlock);
    }
}

uint32_t journal_prime_roots(void (*make)(const void* blob, size_t size)) {
    journal_open();
    if (!g_jon || !g_jview) return 0;
    uint32_t made = 0;
    std::vector<Name> roots;
    AcquireSRWLockShared(&g_jlock);
    roots = *g_jroots;
    ReleaseSRWLockShared(&g_jlock);
    for (const Name& k : roots) {
        size_t size = 0;
        const uint8_t* blob = journal_find(k, &size);
        if (blob) {
            make(blob, size);
            made++;
        }
    }
    xl::log("d3d12_xs pipeline journal: %u root signatures made first, in the journal's order", made);
    return made;
}

const uint8_t* journal_find(const Name& key, size_t* size) {
    journal_open();
    if (!g_jview) return nullptr;
    AcquireSRWLockShared(&g_jlock);
    auto it = g_jseen->find(key);
    const uint8_t* out = nullptr;
    JRef ref{};
    if (it != g_jseen->end() && it->second.offset != UINT64_MAX) {
        ref = it->second;
        out = g_jview->base + ref.offset;
    }
    ReleaseSRWLockShared(&g_jlock);
    if (out) {
        RecordHead r{kJournalTag, ref.type, 0, ref.size, ref.check, key};
        uint64_t h = 0;
        const bool readable = hash_guarded(&r.key, sizeof r.key, r.type, &h) && hash_guarded(out, ref.size, h, &h);
        if (!readable || (uint32_t)h != ref.check) {
            static std::atomic<long> said;
            if (said.fetch_add(1) < 4) xl::log("d3d12_xs pipeline journal: a record does not match its check: left out");
            return nullptr;
        }
        *size = ref.size;
    }
    return out;
}

bool journal_walk(void (*visit)(uint16_t type, const Name& key, const uint8_t* payload, size_t size, void* context),
                  void* context) {
    journal_open();
    if (!g_jview) return false;
    struct Item {
        uint16_t type;
        Name key;
        uint64_t offset;
        uint32_t size;
    };
    std::vector<Item> items;
    walk_records(*g_jview, sizeof(JournalHeader), [&](const RecordHead& r, uint64_t payload) {
        items.push_back({r.type, r.key, payload, r.size});
    });
    for (const Item& i : items) visit(i.type, i.key, g_jview->base + i.offset, i.size, context);
    return true;
}

void journal_log() {
    if (!g_jseen) return;
    xl::log("d3d12_xs pipeline journal: %llu records read, %llu added (%.1f MiB) in %llu appends, %llu not kept (over "
            "%zu MiB pending)",
            (unsigned long long)g_jrecords_read.load(), (unsigned long long)g_jrecords_added.load(),
            g_jbytes_added.load() / 1048576.0, (unsigned long long)g_jappends.load(),
            (unsigned long long)g_jdropped.load(), kPendingBound >> 20);
}

}  // namespace pcache
}  // namespace xs
