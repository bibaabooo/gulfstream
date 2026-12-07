// d3d12_xs: the seam to the shader translator. The only translation unit of the module that sees the translator's
// headers (and with them the HOST's d3d12.h at global scope); see xs_translate.h.
//
// Cost design (the project's rule: nothing compiled inside a frame, minimal CPU per call):
// - A title call that makes a pipeline costs a hash-table lookup per stage (and one copy of the title's bytes the
//   first time a program is seen); translating and building happen on the pool.
// - A program is translated once per process; across processes the translator's own cache (one file per program)
//   makes it a file read, and the module's pipeline library makes the host pipeline a library load.
// - Pool threads run below normal priority, so that the title's own loader and render threads keep the cores.
// What the old layers did differently (read, not copied): an earlier layer translated and built pipelines on the calling
// thread at first use inside the frame (hitches); XCL builds pipelines lazily at the first draw that needs them. Here
// the work starts when the title creates the pipeline, which is seconds before its first use in this title.
#include <windows.h>

#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "xl.h"
#include "xl_content_key.h"
#include "xs_translate.h"
#include "xshader.h"
#include "xs_rootsig.h"

static_assert(xs::kHostUintTwinSpace == xs::kUintTwinSpace && xs::kHostChannelClassSpace == xs::kChannelClassSpace,
              "the translator's channel-class spaces and the derived root signature's must agree");
static_assert(xs::kHostRootFarSpace == xs::kRootFarSpace, "the translator's root-far space and the derived signature's must agree");

namespace xsb {

// XL_ROOT_FAR (translator 132, src\shader\README.md "Root views past their run (132)"; xs_translate.h RootFarMode):
//   unset   graphics root SRVs read past their bind's room through the directory (Options::root_far 1)
//   0       off: translations without it (Options::root_far 0), derived signatures without the far constants (the
//           host pipelines of before 132: same names as main 127's for every program whose DXIL is unchanged)
//   all     every stage, compute too (Options::root_far 2; S2)
//   direct  the A/B arm: the same programs and pipelines as unset, the room passed as 0xfffffffc (every read direct,
//           as before 132)
//   always  the cost bound: the room passed as 0 (every read through the directory); must give unset's picture
RootFarMode root_far_mode() {
    static const RootFarMode mode = [] {
        wchar_t v[16]{};
        const DWORD n = GetEnvironmentVariableW(L"XL_ROOT_FAR", v, 16);   // root views past their run (132): unset graphics, 0 off, all, direct (A/B), always
        RootFarMode m = RootFarMode::Graphics;
        if (n == 1 && v[0] == L'0') m = RootFarMode::Off;
        else if (n && !_wcsicmp(v, L"all")) m = RootFarMode::All;
        else if (n && !_wcsicmp(v, L"direct")) m = RootFarMode::Direct;
        else if (n && !_wcsicmp(v, L"always")) m = RootFarMode::Always;
        else if (n) xl::log("d3d12_xs: XL_ROOT_FAR=%ls not known: unset (graphics) taken", v);
        static const char* const names[] = {"0 (off)", "unset (graphics root SRVs)", "all (every stage)",
                                            "direct (A/B: room 0xfffffffc, every read direct)", "always (room 0: every read through the directory)"};
        xl::log("d3d12_xs XL_ROOT_FAR: %s", names[(int)m]);
        return m;
    }();
    return mode;
}
uint8_t root_far_option() {
    const RootFarMode m = root_far_mode();
    return m == RootFarMode::Off ? 0 : m == RootFarMode::All ? 2 : 1;
}

static std::atomic<bool> g_single_wave_target{false};

void set_shader_adapter(uint32_t vendor, uint32_t device, uint64_t umd) {
    const bool confirmed = xs::single_wave_adapter(vendor, device, umd);
    g_single_wave_target.store(confirmed, std::memory_order_release);
    xl::log("d3d12_xs: single-wave paired loop target %04x:%04x UMD %016llx, probe match %u",
            vendor, device, (unsigned long long)umd, unsigned(confirmed));
}

uint8_t conversion_gaps(const xs::Reflection& reflection) {
    uint8_t flags = reflection.f32_convert;
    for (const auto& b : reflection.bindings)
        if (b.cls == 1 && b.written && b.float_typed && xs::typed_view_kind(b.kind) &&
            (b.root_type != 3 || b.root_param >= 64)) flags |= 64;
    return flags;
}

// The band of the channel-class dword a stage's twins use (xshader.h channel_class_base): 0 compute and pixel,
// 1 vertex and mesh.
static uint8_t twin_band(xs::HwStage stage) { return xs::channel_class_base(stage) ? 1 : 0; }

bool add_typed_views(std::vector<TypedViewWord>& words, const xs::Reflection& reflection) {
    bool unresolved = false;
    for (const auto& b : reflection.bindings) {
        if (b.cls > 1 || !xs::typed_view_kind(b.kind)) continue;
        // These bindings already require stronger, operation-specific proof.
        const bool float_store = b.cls == 1 && b.written && b.float_typed && !b.volume_format;
        if (b.d16_uint_view || (b.checked_float_view && !float_store)) continue;
        if (b.root_type != 3 || b.root_param >= 64) {
            unresolved |= !b.checked_float_view;
            continue;
        }
        const uint32_t first = b.table_index & ~63u;
        // Twins of a vertex / mesh stage and of a pixel stage are numbered in their own bands (xshader.h
        // channel_class_base): a word holds the twins of one band, so that first_bit + rank is each stage's numbering.
        const uint8_t band = twin_band(reflection.stage);
        auto word = std::find_if(words.begin(), words.end(), [&](const auto& w) {
            return w.parameter == b.root_param && w.first == first && (!b.channel_class || !w.twins || w.band == band);
        });
        if (word == words.end()) {
            words.push_back({});
            word = words.end() - 1;
            word->parameter = b.root_param;
            word->first = first;
        }
        const uint64_t slot = 1ull << (b.table_index & 63);
        if (b.atomic == 3) word->packed_atomics |= slot;
        if (b.kind == 2 && b.typed_proof) word->r32_texels |= slot;
        if (float_store) word->float_stores |= slot;
        if (b.volume_format) word->first_format_bit = (std::min)(word->first_format_bit, uint32_t(b.volume_format - 1));
        if (b.volume_unorm8) word->first_unorm8_bit = (std::min)(word->first_unorm8_bit, uint32_t(b.volume_unorm8 - 1));
        if (b.checked_float_view) continue;  // its class has a dedicated check
        if (b.channel_class) {
            word->twins |= slot;
            word->band = band;
            word->first_bit = (std::min)(word->first_bit, uint32_t(b.channel_class - 1));
        } else {
            (b.float_typed ? word->floats : word->uints) |= slot;
        }
        if (b.cls == 1) {
            word->uavs |= slot;
            if (b.kind == 4 && b.written) word->volumes |= slot;
            if (b.volume_format && b.volume_evidence == 2) word->volume_floats |= slot;
            if (b.volume_format && b.volume_evidence == 1) word->volume_uints |= slot;
        }
    }
    return unresolved;
}

const char* check_twins(const std::vector<TypedViewWord>& words, const xs::Reflection& reflection, uint32_t* count) {
    uint32_t twins = 0;
    uint32_t seen = 0;
    const char* bad_format = "volume packing bit in shader reflection disagrees with the device root constant";
    const char* bad_twin = "typed view twins the device module cannot number";
    // Compute the offset independently from table coordinates. This also checks
    // bindings in different slices/parameters, regardless of reflection order.
    for (const auto& w : words) if (w.packed_slots()) {
        uint32_t total = 0, earlier = 0;
        for (const auto& other : words) {
            const auto n = uint32_t(__popcnt64(other.packed_slots()));
            total += n;
            if (other.parameter < w.parameter || (other.parameter == w.parameter && other.first < w.first)) earlier += n;
        }
        if (total > xs::kMaxChannelClasses || w.first_format_bit != xs::first_volume_format_bit(total) + earlier)
            return bad_format;
        // translator 114: the 8-bit UNORM selectors, all or none, right below the format bits in the same order
        if (w.first_unorm8_bit != 32 && (2 * total > xs::kMaxChannelClasses ||
                                         w.first_unorm8_bit != xs::first_volume_unorm8_bit(total) + earlier))
            return bad_format;
    }
    {
        bool with = false, without = false;   // every word with volumes has its selectors, or none has
        for (const auto& w : words)
            if (w.packed_slots()) (w.first_unorm8_bit != 32 ? with : without) = true;
        if (with && without) return bad_format;
    }
    const bool compute = reflection.stage == xs::HwStage::CS;
    const bool graphics = reflection.stage == xs::HwStage::PS || reflection.stage == xs::HwStage::VS ||
                          reflection.stage == xs::HwStage::MS;
    const uint32_t base = xs::channel_class_base(reflection.stage), limit = xs::channel_class_limit(reflection.stage);
    const uint8_t band = twin_band(reflection.stage);
    for (const auto& b : reflection.bindings) {
        if (!b.channel_class) {
            if (b.volume_format || b.volume_evidence || b.volume_unorm8) return bad_format;
            continue;
        }
        const bool volume = b.cls == 1 && b.kind == 4 && b.written;
        if (bool(b.volume_format) != volume || b.volume_format > xs::kMaxChannelClasses || b.volume_evidence > 2 ||
            (b.volume_evidence && !volume) || b.volume_unorm8 > xs::kMaxChannelClasses || (b.volume_unorm8 && !volume))
            return bad_format;
        // compute: volume stores (Texture3D UAVs, written), and (translator 107, F1) reads and stores of Texture1D,
        // 1D / 2D arrays, Texture2D, typed buffers, and Texture3D SRV reads; graphics (translator 106): Texture2D and
        // typed buffer loads, each stage inside its own band of the root dword
        const bool compute_kind = b.kind == 1 || b.kind == 2 || b.kind == 6 || b.kind == 7 || b.kind == 10 ||
                                  (b.kind == 4 && b.cls == 0);
        const bool admitted = compute ? b.cls <= 1 && (volume || compute_kind)
                                      : graphics && b.cls == 0 && (b.kind == 2 || b.kind == 10) && !volume;
        if (!admitted || b.root_type != 3 || b.root_param >= 64 || b.channel_class > xs::kMaxChannelClasses ||
            uint32_t(b.channel_class - 1) < base || uint32_t(b.channel_class - 1) >= base + limit)
            return bad_twin;
        const uint32_t bit = 1u << (b.channel_class - 1);
        if (seen & bit) return bad_twin;
        seen |= bit;
        const uint32_t first = b.table_index & ~63u;
        const uint64_t slot = 1ull << (b.table_index & 63);
        bool found = false;
        for (const auto& w : words)
            if (w.parameter == b.root_param && w.first == first && w.band == band && (w.twins & slot)) {
                if (w.first_bit + (uint32_t)__popcnt64(w.twins & (slot - 1)) != uint32_t(b.channel_class - 1)) return bad_twin;
                found = true;
            }
        if (!found) return bad_twin;
        if (volume) {
            const uint32_t mask = 1u << (b.volume_format - 1);
            if (seen & mask) return bad_format;
            seen |= mask;
            for (const auto& w : words)
                if (w.parameter == b.root_param && w.first == first &&
                    w.first_format_bit + __popcnt64(w.packed_slots() & (slot - 1)) != b.volume_format - 1)
                    return bad_format;
            // all or none inside the binding's word too (vol32 audit S3): a volume without a selector in a word with
            // selectors would be served on an RGBA8_UNORM view by the host's own conversion
            for (const auto& w : words)
                if (w.parameter == b.root_param && w.first == first && (w.first_unorm8_bit != 32) != (b.volume_unorm8 != 0))
                    return bad_format;
            if (b.volume_unorm8) {
                const uint32_t mask8 = 1u << (b.volume_unorm8 - 1);
                if (seen & mask8) return bad_format;
                seen |= mask8;
                for (const auto& w : words)
                    if (w.parameter == b.root_param && w.first == first &&
                        w.first_unorm8_bit + __popcnt64(w.packed_slots() & (slot - 1)) != b.volume_unorm8 - 1u)
                        return bad_format;
            }
        }
        ++twins;
    }
    if (count) *count = twins;
    return nullptr;
}

namespace {
std::atomic<uint64_t> g_typed_view_bytes, g_channel_class_programs, g_channel_class_views;
const char* collect_typed_views(Program* p, const xs::Reflection& reflection) {
    p->conversion_gaps = conversion_gaps(reflection);
    p->typed_unresolved = add_typed_views(p->typed_views, reflection);
    g_typed_view_bytes += p->typed_views.capacity() * sizeof(TypedViewWord);
    uint32_t twins = 0;
    if (const char* why = check_twins(p->typed_views, reflection, &twins)) return why;
    p->channel_classes = twins != 0;
    if (twins) {
        ++g_channel_class_programs;
        g_channel_class_views += twins;
    }
    return nullptr;
}

// The module's Stage numbering (xs.h): Vertex, Pixel, Geometry, Hull, Domain, Compute, Mesh, Amplification.
const xs::HwStage kHwStage[8] = {xs::HwStage::VS, xs::HwStage::PS, xs::HwStage::GS, xs::HwStage::HS,
                                 xs::HwStage::Unknown, xs::HwStage::CS, xs::HwStage::MS, xs::HwStage::Unknown};

uint64_t fnv(const void* p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t*)p)[i]) * 0x100000001b3ull;
    return h;
}

using Key = xl::ContentKey;
struct KeyHash {
    size_t operator()(const Key& k) const { return (size_t)(k.a ^ (k.b * 0x9E3779B97F4A7C15ull)); }
};

wchar_t g_cache_dir[MAX_PATH];
xs::Options g_options;
xs::Options g_measured_options;
uint64_t g_measured_program;
std::once_flag g_start_once;

SRWLOCK g_programs_lock = SRWLOCK_INIT;
std::unordered_map<Key, Program*, KeyHash>* g_programs;

// counters
void (*g_program_hook)(const Program*) = nullptr;
SRWLOCK g_new_lock = SRWLOCK_INIT;
std::vector<Program*> g_new_programs;   // made since the last drain_new_programs
std::atomic<uint64_t> g_programs_made, g_translated_cold, g_from_cache, g_refused, g_cold_ms_x1000,
    g_input_bytes, g_dxil_bytes;
std::atomic<uint64_t> g_compute_models[4];  // translated compute programs by model: lane, wave, paired, hybrid (shader README 11.11)

// ---- verdicts ----------------------------------------------------------------------------------------------------
struct Verdict {
    char text[112];
    std::atomic<long> pipelines, programs;
};
Verdict g_verdicts[512];
std::atomic<uint32_t> g_verdict_count{1};
SRWLOCK g_verdict_lock = SRWLOCK_INIT;

// Numbers in a translator's message (offsets, registers) would make every program a reason of its own.
void normalise(const char* in, char* out, size_t size) {
    size_t n = 0;
    bool in_number = false;
    for (const char* p = in; *p && n + 2 < size; p++) {
        bool digit = (*p >= '0' && *p <= '9');
        bool hex = in_number && ((*p >= 'a' && *p <= 'f') || *p == 'x');
        if (digit || hex) {
            if (!in_number) out[n++] = '#';
            in_number = true;
            continue;
        }
        in_number = false;
        out[n++] = *p == '\n' || *p == '\r' || *p == '\t' ? ' ' : *p;
    }
    out[n] = 0;
}

// Milliseconds since this process was created (for "when" in the log lines of the caches).
uint64_t process_start_100ns() {
    static uint64_t start = [] {
        FILETIME created, a, b, c;
        GetProcessTimes(GetCurrentProcess(), &created, &a, &b, &c);
        return ((uint64_t)created.dwHighDateTime << 32) | created.dwLowDateTime;
    }();
    return start;
}

// ---- the pool ----------------------------------------------------------------------------------------------------
struct Job {
    void (*fn)(void*);
    void* arg;
};
SRWLOCK g_pool_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_pool_wake = CONDITION_VARIABLE_INIT;
CONDITION_VARIABLE g_urgent_wake = CONDITION_VARIABLE_INIT;
std::deque<Job>* g_jobs;
std::deque<Job>* g_urgent_jobs;
std::atomic<uint32_t> g_waiting, g_busy;
void (*g_idle)() = nullptr;
std::atomic<uint64_t> g_jobs_done, g_urgent_done, g_reserved_done;
std::atomic<uint64_t> g_first_submit_ms, g_last_idle_ms;   // ms since the process started

DWORD WINAPI pool_thread(void* arg) {
    const bool reserved = arg != nullptr;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), reserved ? L"xl first-bind builder" : L"xl pipeline builder");
    auto* wake = reserved ? &g_urgent_wake : &g_pool_wake;
    for (;;) {
        AcquireSRWLockExclusive(&g_pool_lock);
        while (g_urgent_jobs->empty() && (reserved || g_jobs->empty())) {
            SleepConditionVariableSRW(wake, &g_pool_lock, INFINITE, 0);
        }
        const bool urgent = !g_urgent_jobs->empty();
        auto& jobs = urgent ? *g_urgent_jobs : *g_jobs;
        Job job = jobs.front();
        jobs.pop_front();
        g_waiting--;
        g_busy++;
        ReleaseSRWLockExclusive(&g_pool_lock);
        job.fn(job.arg);
        g_jobs_done++;
        if (urgent) g_urgent_done.fetch_add(1, std::memory_order_relaxed);
        if (reserved) g_reserved_done.fetch_add(1, std::memory_order_relaxed);
        bool idle = g_busy.fetch_sub(1) == 1 && g_waiting.load() == 0;
        if (idle) g_last_idle_ms = ms_since_start();
        if (idle && g_idle) g_idle();
    }
}

void start_now(bool batch) {
    g_programs = new std::unordered_map<Key, Program*, KeyHash>();
    g_programs->reserve(32768);
    g_jobs = new std::deque<Job>();
    g_urgent_jobs = new std::deque<Job>();
    if (!GetEnvironmentVariableW(L"XL_SHADER_CACHE", g_cache_dir, MAX_PATH)) {
        lstrcpyW(g_cache_dir, L"C:\\gulfstream-work\\xl-scratch\\shader-cache");
    }
    CreateDirectoryW(g_cache_dir, nullptr);
    g_options.cache_dir = g_cache_dir;
    g_options.root_far = root_far_option();
    g_options.single_wave_target = [] { return g_single_wave_target.load(std::memory_order_acquire); };
    char table[32]{}, program[24]{}, dred[8]{};
    if (GetEnvironmentVariableA("XL_D3D_DRED_FLOAT_TABLE", table, sizeof(table))) {
        GetEnvironmentVariableA("XL_D3D_DRED", dred, sizeof(dred));
        GetEnvironmentVariableA("XL_D3D_DRED_PROGRAM", program, sizeof(program));
        g_measured_options = g_options;
        g_measured_options.require_cached_table = true;
        g_measured_program = _strtoui64(program, nullptr, 16);
        if (strcmp(dred, "1") || !g_measured_program || !xs::parse_float_table(table, g_measured_options.float_table)) {
            xl::log("d3d12_xs: measured float table requires DRED=1, a watched program and root:hex-slot-mask");
            TerminateProcess(GetCurrentProcess(), ERROR_INVALID_DATA);
        }
    }
    strcpy_s(g_verdicts[0].text, "real");
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    wchar_t value[16];
    unsigned threads = si.dwNumberOfProcessors > 4 ? si.dwNumberOfProcessors - 2 : 2;
    if (GetEnvironmentVariableW(L"XL_PIPELINE_THREADS", value, 16)) threads = (unsigned)_wtoi(value);
    if (threads < 1) threads = 1;
    if (threads > 32) threads = 32;
    // 64 MiB of stack RESERVED (committed only as used): the translator recurses deeply on the biggest programs (a
    // 670 KB light-loop translation overflowed smaller stacks in the recount; src\shader\README.md section 0)
    // Keep capacity for a first bind even when every background worker is in
    // a cold translation. The other workers also drain the first-bind queue.
    // A journal replay has no first binds and uses every worker for its batch.
    const bool reserve = !batch && threads > 1;
    for (unsigned i = 0; i < threads; i++) {
        void* arg = reserve && i == 0 ? &g_urgent_wake : nullptr;
        CloseHandle(CreateThread(nullptr, 64u << 20, pool_thread, arg, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    }
    xl::log("d3d12_xs: shader translator %u (cache %ls), %u pipeline builder threads (%u reserved for first binds)",
            xs::kTranslatorVersion, g_cache_dir, threads, unsigned(reserve));
}

// Identical host DXIL from different console programs is kept once: one copy in memory, one name for the pipeline
// cache. Found by the container's digest (MD5 of the module, written by the signer) and its size; a container
// without a digest (all zero: unsigned) or not DXBC at all is found by a hash of all its bytes. A hit is only taken
// when the bytes are the same (audit finding 15: a zero digest made every unsigned module of a size one entry, and
// a hit was never compared): different bytes under one key are kept side by side.
SRWLOCK g_dxil_lock = SRWLOCK_INIT;
struct DxilCopy {
    const uint8_t* bytes;
    size_t size;
};
std::unordered_map<Key, std::vector<DxilCopy>, KeyHash>* g_dxil;
std::atomic<uint64_t> g_dxil_distinct, g_dxil_shared, g_dxil_collisions;
Key dxil_key(const uint8_t* bytes, size_t size) {
    if (size >= 20 && !memcmp(bytes, "DXBC", 4)) {
        uint64_t d[2];
        memcpy(d, bytes + 4, 16);
        if (d[0] | d[1]) return Key{d[0], d[1] ^ ((uint64_t)size << 1)};
    }
    return Key{fnv(bytes, size), fnv(bytes, size, 0x84222325cbf29ce4ull) ^ size};
}

}  // namespace

const uint8_t* intern_dxil(const uint8_t* bytes, size_t size) {
    const Key k = dxil_key(bytes, size);
    AcquireSRWLockExclusive(&g_dxil_lock);
    if (!g_dxil) g_dxil = new std::unordered_map<Key, std::vector<DxilCopy>, KeyHash>();
    std::vector<DxilCopy>& slot = (*g_dxil)[k];
    const uint8_t* out = nullptr;
    for (const DxilCopy& c : slot) {
        if (c.size == size && !memcmp(c.bytes, bytes, size)) {
            out = c.bytes;
            break;
        }
    }
    if (out) {
        g_dxil_shared++;
    } else {
        if (!slot.empty()) g_dxil_collisions++;
        uint8_t* copy = new uint8_t[size ? size : 1];
        memcpy(copy, bytes, size);
        slot.push_back({copy, size});
        out = copy;
        g_dxil_distinct++;
        g_dxil_bytes += size;
    }
    ReleaseSRWLockExclusive(&g_dxil_lock);
    return out;
}

namespace {

Program* find_or_make(const Key& key, uint8_t stage, bool offline, const void* const* parts, const size_t* sizes, int count) {
    AcquireSRWLockShared(&g_programs_lock);
    auto it = g_programs->find(key);
    Program* found = it == g_programs->end() ? nullptr : it->second;
    ReleaseSRWLockShared(&g_programs_lock);
    if (found) return found;
    size_t total = 0;
    for (int i = 0; i < count; i++) total += sizes[i];
    Program* p = new Program{};
    InitializeSRWLock(&p->lock);
    p->stage = stage;
    p->offline = offline;
    memcpy(p->key, &key, 16);
    p->input = new uint8_t[total ? total : 1];
    size_t at = 0;
    for (int i = 0; i < count; i++) {
        if (sizes[i]) memcpy(p->input + at, parts[i], sizes[i]);
        at += sizes[i];
    }
    p->input_size = (uint32_t)total;
    p->code_size = (uint32_t)sizes[0];
    p->meta_size = count > 1 ? (uint32_t)sizes[1] : 0;
    AcquireSRWLockExclusive(&g_programs_lock);
    auto [where, made] = g_programs->emplace(key, p);
    Program* winner = where->second;
    ReleaseSRWLockExclusive(&g_programs_lock);
    if (!made) {   // another thread was first
        delete[] p->input;
        delete p;
        return winner;
    }
    g_programs_made++;
    g_input_bytes += total;
    AcquireSRWLockExclusive(&g_new_lock);
    g_new_programs.push_back(p);
    ReleaseSRWLockExclusive(&g_new_lock);
    return p;
}

}  // namespace

void start() { std::call_once(g_start_once, start_now, false); }
void start_batch() { std::call_once(g_start_once, start_now, true); }
void log_compile_profile() {
    const auto shader = xs::compile_profile();
    xl::log("d3d12_xs warm-up shader work (summed across workers): %llu translations in %.2f s, %llu DXC calls in %.2f s, "
            "DXIL cache %.2f s (%llu hits, %llu misses, %llu writes, %llu write failures), stage cache %llu writes (%llu failed)",
            shader.translated, shader.translate_us / 1e6, shader.dxc_calls, shader.dxc_us / 1e6, shader.content_us / 1e6,
            shader.content_hits, shader.content_misses, shader.content_writes, shader.content_write_failures,
            shader.stage_writes, shader.stage_write_failures);
    xl::log("d3d12_xs freshly lowered pixel depth modes: %llu forced early, %llu conservative LE, %llu conservative GE",
            shader.early_pixel, shader.less_pixel, shader.greater_pixel);
}
const wchar_t* cache_dir() { return g_cache_dir; }
uint32_t translator_version() { return xs::kTranslatorVersion; }

Program* program_container(uint8_t stage, const void* bytes, size_t size) {
    start();
    Key key = xl::content_key(bytes, size);
    xl::fold_content(key, 0x636f6e7461696eull);
    xl::fold_content(key, stage);
    const void* parts[1] = {bytes};
    size_t sizes[1] = {size};
    return find_or_make(key, stage, false, parts, sizes, 1);
}

Program* program_offline(const void* code, size_t code_size, const void* meta, size_t meta_size, const void* packet,
                         size_t packet_size) {
    start();
    Key key{0x6f666c6373ull, 1};
    xl::fold_content(key, code, code_size);
    xl::fold_content(key, meta, meta_size);
    xl::fold_content(key, packet, packet_size);
    const void* parts[3] = {code, meta, packet};
    size_t sizes[3] = {code_size, meta_size, packet_size};
    return find_or_make(key, 5 /* compute */, true, parts, sizes, 3);
}

bool resolve(Program* p) {
    uint8_t s = p->state.load(std::memory_order_acquire);
    if (s != kPending) return s == kReady;
    AcquireSRWLockExclusive(&p->lock);
    if (p->state.load(std::memory_order_acquire) == kPending) {
        if (g_program_hook && p->input) g_program_hook(p);   // the journal: the title's bytes, before they are freed
        xs::Result r;
        const std::span<const uint8_t> in(p->input, p->input_size);
        if (p->offline) {
            const bool measured = g_measured_program && !memcmp(&g_measured_program, p->key, sizeof(g_measured_program));
            const auto& options = measured ? g_measured_options : g_options;
            r = xs::translate_offline(in.subspan(0, p->code_size), in.subspan(p->code_size, p->meta_size),
                                      in.subspan(p->code_size + p->meta_size), options);
            if (measured) {
                xl::log("d3d12_xs DRED measured program %016llx root %u float mask %llx, cached %u, %s",
                        g_measured_program, options.float_table.parameter, options.float_table.slots, (unsigned)r.from_cache,
                        r.ok ? "ready" : r.error.c_str());
                if (!r.ok || !r.from_cache) TerminateProcess(GetCurrentProcess(), ERROR_INVALID_DATA);
            }
        } else {
            xs::HwStage hw = p->stage < 8 ? kHwStage[p->stage] : xs::HwStage::Unknown;
            r = xs::translate(in, hw, g_options);
            if (!r.ok && hw != xs::HwStage::Unknown && r.error.rfind("container holds no program", 0) == 0) {
                r = xs::translate(in, xs::HwStage::Unknown, g_options);   // e.g. a vertex program in another slot
            }
        }
        if (r.ok) {
            // XL_TEST_VOLUME_FORMAT_BIT=1 corrupts the first volume selector in the
            // in-memory reflection for xstest. Cached reflection and DXIL stay intact.
            // =2 (vol32 audit S3): the second volume with an 8-bit UNORM selector loses it (selectors not all or none).
            static const int wrong_bit = [] {
                wchar_t v[4] = {};
                return GetEnvironmentVariableW(L"XL_TEST_VOLUME_FORMAT_BIT", v, 4) ? (v[0] == L'2' ? 2 : 1) : 0;
            }();
            if (wrong_bit == 1) for (auto& b : r.refl.bindings) if (b.volume_format) { --b.volume_format; break; }
            if (wrong_bit == 2) {
                int seen8 = 0;
                for (auto& b : r.refl.bindings)
                    if (b.volume_unorm8 && ++seen8 == 2) { b.volume_unorm8 = 0; break; }
            }
            if (const char* why = collect_typed_views(p, r.refl)) {
                r.ok = false;
                r.error = why;
            }
        }
        if (r.ok) {
            p->dxil = intern_dxil(r.dxil.data(), r.dxil.size());
            p->size = (uint32_t)r.dxil.size();
            p->flags = (r.refl.global_window ? kGlobalWindow : 0) | (r.refl.quad_model ? kQuadModel : 0) | (r.refl.resource_heap ? kResourceHeap : 0) |
                       (r.refl.sampler_heap ? kSamplerHeap : 0) | (r.refl.kills ? kKills : 0) |
                       (r.refl.writes_depth ? kWritesDepth : 0) | (r.from_cache ? kFromCache : 0) |
                       (r.refl.model == xs::Model::Wave ? kWaveModel : 0);
            p->reflection = new xs::Reflection(r.refl);
        } else {
            char text[200];
            snprintf(text, sizeof text, "translator: %s", r.error.c_str());
            p->verdict = verdict(text);
            g_verdicts[p->verdict].programs++;
            g_refused++;
            static std::atomic<long> said;
            if (said.fetch_add(1) < 12) {
                xl::log("d3d12_xs: program %016llx%016llx (stage %u%s) not translated: %s", ((Key*)p->key)->a,
                        ((Key*)p->key)->b, p->stage, p->offline ? ", offline" : "", r.error.substr(0, 300).c_str());
            }
        }
        (r.from_cache ? g_from_cache : g_translated_cold)++;
        if (r.ok && r.refl.stage == xs::HwStage::CS && (unsigned)r.refl.model < 4) {
            if (g_compute_models[(unsigned)r.refl.model]++ < 16 && r.refl.model != xs::Model::Lane)
                xl::log("d3d12_xs: compute %016llx%016llx in the %s model (%u sites, %u g-loops): %s", ((Key*)p->key)->a, ((Key*)p->key)->b,
                        xs::model_name(r.refl.model), r.refl.sites, r.refl.gloops, r.refl.model_note.substr(0, 240).c_str());
        }
        if (!r.from_cache) g_cold_ms_x1000 += (uint64_t)((r.translate_ms + r.compile_ms) * 1000);
        delete[] p->input;   // what the title gave is not needed again
        p->input = nullptr;
        p->state.store(r.ok ? kReady : kRefused, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&p->lock);
    return p->state.load(std::memory_order_acquire) == kReady;
}

bool program_threads(const Program* p, uint32_t out[3]) {
    if (!p || p->state.load(std::memory_order_acquire) != kReady || !p->reflection) return false;
    const xs::Reflection* r = (const xs::Reflection*)p->reflection;
    for (int i = 0; i < 3; i++) out[i] = r->threads[i];
    return out[0] && out[1] && out[2];
}

uint64_t ms_since_start() {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return ((((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime) - process_start_100ns()) / 10000;
}
void pool_times(uint64_t* first_submit_ms, uint64_t* last_idle_ms) {
    *first_submit_ms = g_first_submit_ms.load();
    *last_idle_ms = g_last_idle_ms.load();
}

void submit(void (*fn)(void*), void* arg) {
    start();
    if (!g_first_submit_ms.load(std::memory_order_relaxed)) {
        uint64_t zero = 0;
        g_first_submit_ms.compare_exchange_strong(zero, ms_since_start());
    }
    AcquireSRWLockExclusive(&g_pool_lock);
    g_jobs->push_back({fn, arg});
    g_waiting++;
    ReleaseSRWLockExclusive(&g_pool_lock);
    WakeConditionVariable(&g_pool_wake);
}
void submit_urgent(void (*fn)(void*), void* arg) {
    start();
    AcquireSRWLockExclusive(&g_pool_lock);
    // A burst of first binds can span many frames. Serve the oldest promotion
    // first even while the title keeps binding new pending pipelines.
    g_urgent_jobs->push_back({fn, arg});
    g_waiting++;
    ReleaseSRWLockExclusive(&g_pool_lock);
    WakeConditionVariable(&g_pool_wake);
    WakeConditionVariable(&g_urgent_wake);
}
uint32_t jobs_waiting() { return g_waiting.load() + g_busy.load(); }
void on_idle(void (*callback)()) { g_idle = callback; }
void set_program_hook(void (*hook)(const Program* program)) { g_program_hook = hook; }
void drain_new_programs(void (*fn)(const Program* program)) {
    std::vector<Program*> list;
    AcquireSRWLockExclusive(&g_new_lock);
    list.swap(g_new_programs);
    ReleaseSRWLockExclusive(&g_new_lock);
    for (Program* p : list) {
        AcquireSRWLockShared(&p->lock);   // resolve frees the bytes under the exclusive lock (after its own hook)
        if (p->input) fn(p);
        ReleaseSRWLockShared(&p->lock);
    }
}

uint16_t verdict(const char* text, uint64_t compute_program) {
    char key[sizeof g_verdicts[0].text];
    // Preserve an explicitly identified stage in the counter label. Numbers in
    // compiler diagnostics still fold together to bound the verdict registry.
    size_t prefix = compute_program ? sprintf_s(key, "compute %016llx: ", compute_program) : 0;
    normalise(text, key + prefix, sizeof key - prefix);
    uint32_t n = g_verdict_count.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(g_verdicts[i].text, key)) return (uint16_t)i;
    }
    AcquireSRWLockExclusive(&g_verdict_lock);
    n = g_verdict_count.load();
    uint32_t i = 0;
    for (; i < n; i++) {
        if (!strcmp(g_verdicts[i].text, key)) break;
    }
    if (i == n && n < 512) {
        strcpy_s(g_verdicts[n].text, key);
        g_verdict_count.store(n + 1, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_verdict_lock);
    return (uint16_t)(i < 512 ? i : 511);
}
void verdict_pipeline(uint16_t v, int delta) { g_verdicts[v < 512 ? v : 511].pipelines += delta; }
const char* verdict_text(uint16_t v) { return g_verdicts[v < 512 ? v : 511].text; }

void log_verdicts() {
    xl::log("d3d12_xs typed view requirements: %llu bytes held by translated programs, %llu programs with %llu twins",
            g_typed_view_bytes.load(), g_channel_class_programs.load(), g_channel_class_views.load());
    xl::log("d3d12_xs programs: %llu distinct (%.1f MiB of the title's bytes copied, each freed once translated), translated now %llu "
            "(%.1f s of translator and compiler time on the pool), from the cache %llu, refused %llu; host DXIL %.1f MiB in "
            "%llu distinct modules (%llu programs share another's, %llu keys held different bytes); pool jobs done %llu, "
            "waiting %u, first-bind jobs completed %llu (%llu by the reserved builder)",
            g_programs_made.load(), g_input_bytes.load() / 1048576.0, g_translated_cold.load(),
            g_cold_ms_x1000.load() / 1e6, g_from_cache.load(), g_refused.load(), g_dxil_bytes.load() / 1048576.0,
            g_dxil_distinct.load(), g_dxil_shared.load(), g_dxil_collisions.load(), g_jobs_done.load(), jobs_waiting(),
            g_urgent_done.load(), g_reserved_done.load());
    xl::log("d3d12_xs compute programs by model: lane %llu, wave %llu, paired %llu, hybrid %llu", g_compute_models[0].load(),
            g_compute_models[1].load(), g_compute_models[2].load(), g_compute_models[3].load());
    // by pipelines, most frequent first
    uint32_t n = g_verdict_count.load();
    std::vector<uint32_t> order;
    for (uint32_t i = 0; i < n; i++) {
        if (g_verdicts[i].pipelines || g_verdicts[i].programs) order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [](uint32_t a, uint32_t b) {
        return g_verdicts[a].pipelines + g_verdicts[a].programs > g_verdicts[b].pipelines + g_verdicts[b].programs;
    });
    for (uint32_t i : order) {
        xl::log("d3d12_xs verdict: %6ld pipelines %6ld programs: %s", g_verdicts[i].pipelines.load(),
                g_verdicts[i].programs.load(), g_verdicts[i].text);
    }
}

// ---- root signatures -----------------------------------------------------------------------------------------------
namespace {
SRWLOCK g_roots_lock = SRWLOCK_INIT;
std::unordered_map<uint64_t, std::vector<uint8_t>>* g_roots;   // the title's blobs, for describe_root_signature
void* g_deserializer_new;
}  // namespace

void* derive_root_signature(void* host_device, void* serialize_versioned, void* create_versioned_deserializer,
                            const void* blob, size_t size, uint64_t key, uint32_t* pc_flags, uint16_t* verdict_out,
                            uint64_t* host_key, uint32_t* static_samplers, uint8_t* sampler_param, uint8_t* global_param,
                            uint8_t* class_param, uint8_t* far_param) {
    AcquireSRWLockExclusive(&g_roots_lock);
    if (!g_roots) g_roots = new std::unordered_map<uint64_t, std::vector<uint8_t>>();
    (*g_roots)[key].assign((const uint8_t*)blob, (const uint8_t*)blob + size);
    g_deserializer_new = create_versioned_deserializer;
    ReleaseSRWLockExclusive(&g_roots_lock);
    auto device = (ID3D12Device*)host_device;
    auto serialize = (PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE)serialize_versioned;
    auto deserializer_new = (PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER)create_versioned_deserializer;
    *verdict_out = 0;
    if (!serialize || !deserializer_new) {
        *verdict_out = verdict("root signature: the host's serialiser is missing");
        return nullptr;
    }
    ID3D12VersionedRootSignatureDeserializer* deserializer = nullptr;
    HRESULT hr = deserializer_new(blob, size, __uuidof(ID3D12VersionedRootSignatureDeserializer), (void**)&deserializer);
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* title = nullptr;
    if (SUCCEEDED(hr)) hr = deserializer->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &title);
    if (FAILED(hr) || !title) {
        if (deserializer) deserializer->Release();
        *verdict_out = verdict("root signature: the host cannot read the title's back");
        return nullptr;
    }
    *pc_flags = (uint32_t)title->Desc_1_1.Flags;
    if (static_samplers) *static_samplers = title->Desc_1_1.NumStaticSamplers;
    xs::HostRootSignature derived;
    xs::derive_host_root_signature(title->Desc_1_1, derived);
    // Covering tables. The binding rule puts descriptor k of the table in root parameter i at register k of space
    // 100 + i, which is heap entry (table start + k): exactly what the console's code reads. But the title's
    // programs read entries its root signatures do not declare (seen 2026-11-29: offline compute programs with a
    // CBV at descriptor 3 and UAVs at 1 and 2 under a table declared as one SRV, one UAV, one CBV); the host then
    // refuses the pipeline. So each table of the derived signature is unbounded ranges at offset 0, one per class
    // the table holds (SRV, UAV, CBV; or samplers): every register k of the parameter's space is entry start + k,
    // whatever the title declared, and one host signature still serves every program of the title's signature
    // (root arguments pass through unchanged). Volatile descriptors and data: the console makes no such promise.
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> covering(derived.params.size());
    for (size_t i = 0; i < derived.params.size(); i++) {
        D3D12_ROOT_PARAMETER1& p = derived.params[i];
        if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        bool samplers = false;
        for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; r++) {
            samplers |= p.DescriptorTable.pDescriptorRanges[r].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        }
        const UINT space = xs::kHostRootSpace + (UINT)i;
        auto range = [&](D3D12_DESCRIPTOR_RANGE_TYPE type) {
            D3D12_DESCRIPTOR_RANGE1 r{};
            r.RangeType = type;
            r.NumDescriptors = UINT_MAX;
            r.BaseShaderRegister = 0;
            r.RegisterSpace = space;
            r.Flags = type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER
                          ? D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE
                          : (D3D12_DESCRIPTOR_RANGE_FLAGS)(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
                                                           D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
            r.OffsetInDescriptorsFromTableStart = 0;
            covering[i].push_back(r);
        };
        if (samplers) {
            range(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER);
        } else {
            range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
            range(D3D12_DESCRIPTOR_RANGE_TYPE_UAV);
            range(D3D12_DESCRIPTOR_RANGE_TYPE_CBV);
            // channel class (translator 60): the SRVs again as the uint4 twins of compute Texture2D reads
            covering[i].push_back(xs::uint_twin_range(covering[i][0], (UINT)i));
            covering[i].push_back(xs::uint_twin_range(covering[i][1], (UINT)i));
        }
        p.DescriptorTable.NumDescriptorRanges = (UINT)covering[i].size();
        p.DescriptorTable.pDescriptorRanges = covering[i].data();
    }
    // XL_PIPELINE_SALT=<n> (measurements only): one root constant no program reads (b<n>, space 98) is appended to
    // every derived signature. Every host pipeline is then new to the driver and to the library, so a "cold" start
    // (real compiles, no driver cache) can be repeated for priority and frame-time measurements.
    static const UINT salt = [] {
        wchar_t value[16];
        return GetEnvironmentVariableW(L"XL_PIPELINE_SALT", value, 16) ? (UINT)_wtoi(value) : 0u;
    }();
    if (salt) {
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p.Constants = {salt, 98, 1};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        derived.params.push_back(p);
        derived.desc.Desc_1_1.pParameters = derived.params.data();
        derived.desc.Desc_1_1.NumParameters = (UINT)derived.params.size();
    }
    // One shared sampler table with independent pixel and pre-raster registers.
    const D3D12_DESCRIPTOR_RANGE1 immediate{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, xs::kImmediateTableSamplers, 0,
                                           xs::kImmediateSamplerSpace, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
    if (sampler_param) {
        *sampler_param = 0xFF;
        UINT dwords = 0;
        for (const D3D12_ROOT_PARAMETER1& p : derived.params) {
            dwords += p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ? 1
                      : p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ? p.Constants.Num32BitValues : 2;
        }
        if (dwords < 64 && derived.params.size() < 64 &&
            !(derived.desc.Desc_1_1.Flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)) {
            D3D12_ROOT_PARAMETER1 p{};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.DescriptorTable = {1, &immediate};
            p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            *sampler_param = (uint8_t)derived.params.size();
            derived.params.push_back(p);
            derived.desc.Desc_1_1.pParameters = derived.params.data();
            derived.desc.Desc_1_1.NumParameters = (UINT)derived.params.size();
        }
    }
    ID3DBlob* out = nullptr;
    ID3DBlob* errors = nullptr;
    if (global_param) *global_param = xs::append_global_window(derived);
    // after every other parameter: the title's parameters, the sampler table and the window keep their numbers
    if (class_param) *class_param = xs::append_channel_class(derived);
    // (translator 132) after the channel class: every parameter before keeps its number. Not under XL_ROOT_FAR=0 (the
    // signatures and host pipeline names of before 132).
    if (far_param) {
        memset(far_param, 0xff, 64);
        if (root_far_option()) xs::append_root_far(derived, far_param);
    }
    hr = serialize(&derived.desc, &out, &errors);
    deserializer->Release();
    if (FAILED(hr)) {
        static std::atomic<long> said;
        if (said.fetch_add(1) < 4) {
            xl::log("d3d12_xs: derived root signature not serialised (%#lx): %s", hr,
                    errors ? (const char*)errors->GetBufferPointer() : "");
        }
        if (errors) errors->Release();
        *verdict_out = verdict("root signature: the derived one does not serialise");
        return nullptr;
    }
    if (errors) errors->Release();
    ID3D12RootSignature* h = nullptr;
    hr = device->CreateRootSignature(0, out->GetBufferPointer(), out->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                     (void**)&h);
    // What the host signature IS (its serialised bytes): part of every host pipeline's name, so that a change of
    // the binding rule or of the covering tables gives new names instead of a library entry that no longer matches.
    if (host_key) *host_key = fnv(out->GetBufferPointer(), out->GetBufferSize());
    out->Release();
    if (FAILED(hr)) {
        *verdict_out = verdict("root signature: the host refuses the derived one");
        return nullptr;
    }
    return h;
}

void sampler_from_words(const uint32_t words[4], bool comparison, void* host_sampler_desc) {
    const D3D12_SAMPLER_DESC d = xs::dynamic_sampler_from_words(words, comparison);
    memcpy(host_sampler_desc, &d, sizeof d);
}

void describe_program(const Program* p, char* out, size_t size) {
    size_t n = 0;
    out[0] = 0;
    const xs::Reflection* r = (const xs::Reflection*)p->reflection;
    if (!r) return;
    n += snprintf(out + n, size - n, "threads %u %u %u, host %u %u %u, %s model;", r->threads[0], r->threads[1],
                  r->threads[2], r->host_threads[0], r->host_threads[1], r->host_threads[2],
                  xs::model_name(r->model));
    if (r->wave_sections && n + 32 < size)
        n += snprintf(out + n, size - n, " %u whole-wave sections;", r->wave_sections);
    if (r->light_sections && n + 40 < size)
        n += snprintf(out + n, size - n, " %u packed light sections;", r->light_sections);
    if (r->f16_host_transcendentals && n + 64 < size)
        n += snprintf(out + n, size - n, " %u f16 transcendentals through the host's functions;", r->f16_host_transcendentals);
    for (auto& b : r->bindings) {
        if (n + 64 >= size) break;
        n += snprintf(out + n, size - n, " [%c%u space %u: root %u type %u index %u kind %u]",
                      "tubs"[b.cls & 3], b.host_register, b.host_space, b.root_param, b.root_type, b.table_index, b.kind);
    }
}

void describe_root_signature(uint64_t key, char* out, size_t size) {
    out[0] = 0;
    AcquireSRWLockShared(&g_roots_lock);
    std::vector<uint8_t> blob;
    if (g_roots && g_roots->count(key)) blob = (*g_roots)[key];
    ReleaseSRWLockShared(&g_roots_lock);
    auto deserializer_new = (PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER)g_deserializer_new;
    ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
    if (blob.empty() || !deserializer_new ||
        FAILED(deserializer_new(blob.data(), blob.size(), __uuidof(ID3D12VersionedRootSignatureDeserializer), (void**)&d)) ||
        FAILED(d->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &desc))) {
        if (d) d->Release();
        return;
    }
    const D3D12_ROOT_SIGNATURE_DESC1& t = desc->Desc_1_1;
    size_t n = snprintf(out, size, "flags %#x, %u static samplers;", (unsigned)t.Flags, t.NumStaticSamplers);
    for (UINT i = 0; i < t.NumParameters && n + 80 < size; i++) {
        const D3D12_ROOT_PARAMETER1& p = t.pParameters[i];
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            n += snprintf(out + n, size - n, " %u: table", i);
            for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges && n + 48 < size; r++) {
                const D3D12_DESCRIPTOR_RANGE1& g = p.DescriptorTable.pDescriptorRanges[r];
                n += snprintf(out + n, size - n, " {%s x%d at %d reg %u space %u}",
                              g.RangeType == 0 ? "srv" : g.RangeType == 1 ? "uav" : g.RangeType == 2 ? "cbv" : "smp",
                              (int)g.NumDescriptors, (int)g.OffsetInDescriptorsFromTableStart, g.BaseShaderRegister,
                              g.RegisterSpace);
            }
            n += snprintf(out + n, size - n, ";");
        } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            n += snprintf(out + n, size - n, " %u: %u constants b%u space %u;", i, p.Constants.Num32BitValues,
                          p.Constants.ShaderRegister, p.Constants.RegisterSpace);
        } else {
            n += snprintf(out + n, size - n, " %u: root %s %u space %u;", i,
                          p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ? "cbv" : p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? "srv" : "uav",
                          p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace);
        }
    }
    d->Release();
}

// ---- rectangles: the geometry stage ---------------------------------------------------------------------------------
// The console's RECTLIST (topology 17; pipelines of topology type RECT = 19) draws three vertices per rectangle and
// the hardware completes the fourth corner. The host has no such topology. Of the two ways to complete it, an index
// expansion cannot make a vertex that is not in the buffers (the fourth corner exists nowhere in title memory; every
// output of the vertex program would have to be extrapolated), so the cheaper correct one is a geometry stage behind
// the translated vertex program: per rectangle one triangle in, two out; the vertex counts, indices and indirect
// arguments stay the title's. It runs only for pipelines the title made as RECT pipelines (known at creation), so
// nothing is decided per draw.
//
// Which of the three is the corner between the other two: the vertex that shares x with one of the others and y with
// the other (screen-aligned rectangles; same w). The fourth vertex is a + b - corner for the position and every float
// output; integer outputs are the first vertex's. The rectangle is split along the corner's diagonal, so both
// triangles start with the corner (both have the same provoking vertex). Three vertices that are not such corners
// stay their own triangle. (Learnt from an earlier layer's notes on the same title: its full-screen rectangles come as
// top-left, bottom-left, bottom-right; tiled lighting as top-left, bottom-left, top-right. Written anew here as
// generated HLSL from the program's output signature.)
namespace {

struct SigEntry {
    std::string name;
    uint32_t index, sysval, comp, reg;
    uint8_t mask;
};

bool read_signature(const uint8_t* dxbc, size_t size, const char* fourcc, std::vector<SigEntry>& out) {
    if (size < 32 || memcmp(dxbc, "DXBC", 4)) return false;
    uint32_t parts = *(const uint32_t*)(dxbc + 28);
    for (uint32_t i = 0; i < parts && 32 + 4 * (size_t)i + 4 <= size; i++) {
        uint32_t at = *(const uint32_t*)(dxbc + 32 + 4 * i);
        if ((size_t)at + 8 > size || memcmp(dxbc + at, fourcc, 4)) continue;
        uint32_t part_size = *(const uint32_t*)(dxbc + at + 4);
        const uint8_t* d = dxbc + at + 8;
        if ((size_t)at + 8 + part_size > size || part_size < 8) return false;
        uint32_t count = *(const uint32_t*)d, first = *(const uint32_t*)(d + 4);
        for (uint32_t e = 0; e < count; e++) {
            const uint8_t* r = d + first + 32 * (size_t)e;
            if (r + 32 > d + part_size) return false;
            SigEntry s;
            uint32_t name_at = *(const uint32_t*)(r + 4);
            if (name_at >= part_size) return false;
            s.name.assign((const char*)d + name_at, strnlen((const char*)d + name_at, part_size - name_at));
            s.index = *(const uint32_t*)(r + 8);
            s.sysval = *(const uint32_t*)(r + 12);
            s.comp = *(const uint32_t*)(r + 16);
            s.reg = *(const uint32_t*)(r + 20);
            s.mask = r[24];
            out.push_back(s);
        }
        return true;
    }
    return false;
}

struct RectEntry {
    std::vector<uint8_t> dxil;
    uint16_t verdict;
};
SRWLOCK g_rect_lock = SRWLOCK_INIT;
// Keyed by the whole generated text: within a process the text is the stage. Across processes the DXIL comes from the
// translator's content cache (xs::compile_hlsl), keyed by the DXC binary, the arguments with the profile and this text,
// and verified on read; there is no private file of its own (it was keyed by the struct text only, AUDIT-fable F3).
std::unordered_map<std::string, RectEntry*>* g_rect;

}  // namespace

const uint8_t* rect_geometry(const void* vs_dxil, size_t vs_size, uint32_t* size, uint16_t* verdict_out) {
    std::vector<SigEntry> sig;
    *verdict_out = 0;
    if (!read_signature((const uint8_t*)vs_dxil, vs_size, "OSG1", sig) || sig.empty()) {
        *verdict_out = verdict("rectangles: the vertex program has no output signature to complete");
        return nullptr;
    }
    std::string hlsl = "struct V {\n";
    int position = -1;
    bool packed = false;
    for (size_t i = 0; i < sig.size(); i++) {
        const SigEntry& s = sig[i];
        unsigned first = 0, count = 0;
        while (first < 4 && !(s.mask >> first & 1)) first++;
        for (unsigned c = first; c < 4 && (s.mask >> c & 1); c++) count++;
        if (!count) count = 4;
        const char* type = s.comp == 1 ? "uint" : s.comp == 2 ? "int" : "float";
        char line[160];
        bool sv = s.sysval != 0 || _strnicmp(s.name.c_str(), "SV_", 3) == 0;
        snprintf(line, sizeof line, "  %s%u m%zu : %s%s;\n", type, count, i, s.name.c_str(),
                 sv && s.index == 0 ? "" : std::to_string(s.index).c_str());
        hlsl += line;
        if (_stricmp(s.name.c_str(), "XLPACK") == 0) packed = true;
        if (s.sysval == 1 /* position */) position = (int)i;
    }
    // With a GS installed, D3D12 requires it to supply SV_PrimitiveID to the PS.
    // Both triangles completing a rectangle retain the console rectangle's ID.
    if (packed) {
        std::string fields = hlsl.substr(strlen("struct V {\n"));
        hlsl = "struct Input {\n" + fields + "};\n" + hlsl + "  uint primitive : SV_PrimitiveID;\n";
    }
    hlsl += "};\n";
    if (position < 0) {
        *verdict_out = verdict("rectangles: the vertex program writes no position");
        return nullptr;
    }
    char fourth[64];
    std::string d = "V fourth(V c, V a, V b) {\n  V d;\n";
    for (size_t i = 0; i < sig.size(); i++) {
        if (sig[i].comp == 3) {
            snprintf(fourth, sizeof fourth, "  d.m%zu = a.m%zu + b.m%zu - c.m%zu;\n", i, i, i, i);
        } else {
            snprintf(fourth, sizeof fourth, "  d.m%zu = c.m%zu;\n", i, i);
        }
        d += fourth;
    }
    if (packed) d += "  d.primitive = c.primitive;\n";
    d += "  return d;\n}\n";
    char p[16];
    snprintf(p, sizeof p, "m%d", position);
    std::string P = p;
    hlsl += d;
    hlsl += "bool same(float a, float b) { return abs(a - b) <= 1e-5 * max(1.0, abs(a)); }\n"
            "bool corner(float4 c, float4 a, float4 b) {\n"
            "  return same(c.w, a.w) && same(c.w, b.w) &&\n"
            "         ((same(c.x, a.x) && same(c.y, b.y)) || (same(c.x, b.x) && same(c.y, a.y)));\n"
            "}\n"
            "void rect(V c, V a, V b, inout TriangleStream<V> s) {\n"
            "  V d = fourth(c, a, b);\n"
            "  s.Append(c); s.Append(a); s.Append(d); s.RestartStrip();\n"
            "  s.Append(c); s.Append(d); s.Append(b); s.RestartStrip();\n"
            "}\n"
            "[maxvertexcount(6)]\n";
    if (packed) {
        hlsl += "void main(triangle Input a[3], uint id : SV_PrimitiveID, inout TriangleStream<V> s) {\n"
                "  V v[3]; [unroll] for (uint j = 0; j < 3; ++j) { v[j].primitive = id;\n";
        for (size_t i = 0; i < sig.size(); ++i)
            hlsl += "    v[j].m" + std::to_string(i) + " = a[j].m" + std::to_string(i) + ";\n";
        hlsl += "  }\n";
    } else {
        hlsl += "void main(triangle V v[3], inout TriangleStream<V> s) {\n";
    }
    hlsl += "  if (corner(v[0]." + P + ", v[1]." + P + ", v[2]." + P + ")) rect(v[0], v[1], v[2], s);\n"
            "  else if (corner(v[1]." + P + ", v[2]." + P + ", v[0]." + P + ")) rect(v[1], v[2], v[0], s);\n"
            "  else if (corner(v[2]." + P + ", v[0]." + P + ", v[1]." + P + ")) rect(v[2], v[0], v[1], s);\n"
            "  else { s.Append(v[0]); s.Append(v[1]); s.Append(v[2]); }\n"
            "}\n";
    AcquireSRWLockExclusive(&g_rect_lock);
    if (!g_rect) g_rect = new std::unordered_map<std::string, RectEntry*>();
    RectEntry*& entry = (*g_rect)[hlsl];
    if (!entry) {
        entry = new RectEntry{};
        std::string error;
        if (xs::compile_hlsl(hlsl, "gs_6_0", g_options, entry->dxil, error)) {
            xl::log("d3d12_xs: rectangle geometry stage for an output signature of %zu elements ready (%zu bytes)",
                    sig.size(), entry->dxil.size());
        } else {
            entry->dxil.clear();
            entry->verdict = verdict("rectangles: the geometry stage does not compile");
            xl::log("d3d12_xs: rectangle geometry stage not compiled: %s\n%s", error.substr(0, 400).c_str(),
                    hlsl.c_str());
        }
    }
    RectEntry* e = entry;
    ReleaseSRWLockExclusive(&g_rect_lock);
    *verdict_out = e->verdict;
    *size = (uint32_t)e->dxil.size();
    return e->dxil.empty() ? nullptr : e->dxil.data();
}

}  // namespace xsb
