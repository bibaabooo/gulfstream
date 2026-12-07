// xshader: the library seam (translate with cache) and the in-process HLSL compiler.
#include "xshader.h"

#include <windows.h>

#include <unknwn.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string_view>

#include "dxcapi.h"  // public DirectX Shader Compiler header (sdk\dxc\inc, passed with /I; not in this tree)
#include "lower.h"
#include "translate.h"
#include "xl_content_key.h"
#include "xl.h"

namespace xs {

namespace {

double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

struct CompileCounters {
    std::atomic<uint64_t> translated{}, translate_us{}, dxc_calls{}, dxc_us{};
    std::atomic<uint64_t> content_hits{}, content_misses{}, content_writes{}, content_write_failures{}, content_us{};
    std::atomic<uint64_t> stage_writes{}, stage_write_failures{};
    std::atomic<uint64_t> early_pixel{}, less_pixel{}, greater_pixel{};
} g_compile;

void add_time(std::atomic<uint64_t>& counter, double start) {
    counter.fetch_add((uint64_t)((now_ms() - start) * 1000), std::memory_order_relaxed);
}

// ---- in-process DXC ---------------------------------------------------------------------------------------------
struct DxcModule {
    HMODULE mod = nullptr;
    DxcCreateInstanceProc create = nullptr;
    std::wstring path;
};
DxcModule g_dxc;
std::once_flag g_dxc_once;

void load_dxc(const std::wstring& wanted) {
    std::vector<std::wstring> tries;
    if (!wanted.empty()) tries.push_back(wanted);
    wchar_t env[MAX_PATH];
    DWORD len = GetEnvironmentVariableW(L"XL_DXC", env, MAX_PATH);
    if (len && len < MAX_PATH) tries.push_back(env);
    wchar_t self[MAX_PATH];
    if (GetModuleFileNameW(nullptr, self, MAX_PATH)) {
        std::wstring dir(self);
        dir.resize(dir.find_last_of(L"\\/") + 1);
        tries.push_back(dir + L"dxcompiler.dll");
    }
    tries.push_back(L"C:\\gulfstream-work\\sdk\\dxc\\bin\\x64\\dxcompiler.dll");  // the public release, see README
    for (auto& p : tries) {
        HMODULE m = LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m) continue;
        auto create = (DxcCreateInstanceProc)GetProcAddress(m, "DxcCreateInstance");
        if (!create) {
            FreeLibrary(m);
            continue;
        }
        wchar_t actual[32768];
        DWORD len = GetModuleFileNameW(m, actual, (DWORD)std::size(actual));
        g_dxc = {m, create, len && len < std::size(actual) ? std::wstring(actual, len) : std::wstring{}};
        return;
    }
}

template <class T>
struct Com {
    T* p = nullptr;
    ~Com() {
        if (p) p->Release();
    }
    T** operator&() { return &p; }
    T* operator->() { return p; }
};

struct CompilerSlot {  // one compiler per thread: IDxcCompiler3 instances are not shared between threads
    IDxcCompiler3* compiler = nullptr;
    ~CompilerSlot() {
        if (compiler) compiler->Release();
    }
};

// ---- cache file ----------------------------------------------------------------------------------------------
struct CacheHeader {
    uint32_t magic, size;
    xl::ContentKey input, output;
};
constexpr uint32_t kStageMagic = 0x36435358;  // XSC6, in .xsc6 files
constexpr uint32_t kContentMagic = 0x31444358;  // XCD1
// Advance when the stage's compiler input recipe changes (source normalization, profiles or arguments).
constexpr uint32_t kCompilerRecipe = 1;
// The full translator 61 recount peaked at 1.09 MiB per entry in both formats.
constexpr uint32_t kMaxDxilBytes = 16u << 20;
constexpr uint32_t kMaxStageBytes = 17u << 20;
constexpr uint32_t kMinStageBytes = 90;  // fixed reflection fields and five counts/lengths
static_assert(sizeof(CacheHeader) == 40);

struct StageCache {
    std::wstring path;
    xl::ContentKey key{};
    HwStage stage = HwStage::Unknown;
};

struct Writer {
    std::vector<uint8_t> b;
    void raw(const void* p, size_t n) {
        if (n) b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n);
    }
    template <class T>
    void pod(const T& v) { raw(&v, sizeof v); }
    void bytes(const void* p, size_t n) {
        pod((uint32_t)n);
        raw(p, n);
    }
};
struct Loader {
    const std::vector<uint8_t>& b;
    size_t at = 0;
    bool bad = false;
    bool raw(void* p, size_t n) {
        if (bad || n > b.size() - at) return !(bad = true);
        memcpy(p, b.data() + at, n);
        at += n;
        return true;
    }
    template <class T>
    T pod() {
        T v{};
        raw(&v, sizeof v);
        return v;
    }
    template <class C>
    void bytes(C& out) {
        uint32_t n = pod<uint32_t>();
        if (bad || n > b.size() - at) {
            bad = true;
            return;
        }
        out.assign(b.begin() + at, b.begin() + at + n);
        at += n;
    }
};

std::vector<uint8_t> serialize(const Result& r, xl::ContentKey key) {
    const size_t size = kMinStageBytes + r.refl.bindings.size() * sizeof(Binding) +
        r.refl.vertex_inputs.size() * sizeof(VertexInput) + r.error.size() + r.dxil.size() + r.refl.model_note.size();
    if (size > kMaxStageBytes || r.refl.bindings.size() > 4096 || r.refl.vertex_inputs.size() > 64) return {};
    Writer w;
    w.b.reserve(sizeof(CacheHeader) + size);
    w.b.resize(sizeof(CacheHeader));
    w.pod((uint8_t)r.ok);
    w.pod((uint8_t)r.refl.stage);
    w.pod((uint8_t)r.refl.model);
    w.pod(r.refl.native_wave);
    w.raw(r.refl.hash, 16);
    w.pod(r.refl.threads);
    w.pod(r.refl.host_threads);
    w.pod((uint8_t)((r.refl.resource_heap ? 1 : 0) | (r.refl.sampler_heap ? 2 : 0) |
                    (r.refl.quad_model ? 4 : 0) | (r.refl.kills ? 8 : 0) | (r.refl.writes_depth ? 16 : 0) |
                    (r.refl.runtime_samplers ? 32 : 0) | (r.refl.global_window ? 64 : 0)));
    w.pod(r.refl.wave_sections);
    w.pod(r.refl.light_sections);
    w.pod(r.refl.f16_host_transcendentals);
    w.pod(r.refl.f32_convert);
    w.pod((uint32_t)r.refl.bindings.size());
    // The format bit occupies the former padding byte; the evidence byte (translator 111) and three explicit zero bytes
    // follow it. Serialize every field canonically (no padding: the deserializer reads whole Bindings).
    constexpr size_t fields = offsetof(Binding, reserved) + sizeof(Binding::reserved);
    constexpr size_t samplers = offsetof(Binding, sampler_words);
    static_assert(fields == 40 && samplers == 40 && sizeof(Binding) == 56);
    for (const auto& b : r.refl.bindings) {
        w.raw(&b, fields);
        w.raw(b.sampler_words, sizeof b.sampler_words);
    }
    w.pod((uint32_t)r.refl.vertex_inputs.size());
    for (auto& v : r.refl.vertex_inputs) w.pod(v);
    w.bytes(r.error.data(), r.error.size());
    w.bytes(r.dxil.data(), r.dxil.size());
    w.bytes(r.refl.model_note.data(), r.refl.model_note.size());
    w.pod(r.refl.sites);
    w.pod(r.refl.gloops);
    w.pod(r.refl.barrier_loops);
    const auto payload = w.b.size() - sizeof(CacheHeader);
    const CacheHeader head{kStageMagic, (uint32_t)payload, key, xl::content_key(w.b.data() + sizeof(CacheHeader), payload)};
    memcpy(w.b.data(), &head, sizeof head);
    return std::move(w.b);
}

bool deserialize(const std::vector<uint8_t>& file, HwStage stage, Result& r) {
    Loader l{file};
    const uint8_t ok = l.pod<uint8_t>();
    r.refl.stage = (HwStage)l.pod<uint8_t>();
    r.refl.model = (Model)l.pod<uint8_t>();
    if (ok > 1 || r.refl.stage >= HwStage::Unknown || r.refl.model > Model::Hybrid ||
        (stage != HwStage::Unknown && r.refl.stage != stage)) return false;
    r.ok = ok != 0;
    r.refl.native_wave = l.pod<uint8_t>();
    l.raw(r.refl.hash, 16);
    l.raw(r.refl.threads, sizeof r.refl.threads);
    l.raw(r.refl.host_threads, sizeof r.refl.host_threads);
    uint8_t flags = l.pod<uint8_t>();
    if (flags & 128) return false;
    r.refl.resource_heap = flags & 1, r.refl.sampler_heap = flags >> 1 & 1, r.refl.quad_model = flags >> 2 & 1;
    r.refl.global_window = (flags & 64) != 0;
    r.refl.kills = flags >> 3 & 1, r.refl.writes_depth = flags >> 4 & 1;
    r.refl.runtime_samplers = flags >> 5 & 1;
    r.refl.wave_sections = l.pod<uint32_t>();
    r.refl.light_sections = l.pod<uint32_t>();
    r.refl.f16_host_transcendentals = l.pod<uint32_t>();
    r.refl.f32_convert = l.pod<uint8_t>();
    if (r.refl.f32_convert > 7) return false;
    uint32_t n = l.pod<uint32_t>();
    if (l.bad || n > 4096 || n > (file.size() - l.at) / sizeof(Binding)) return false;
    r.refl.bindings.resize(n);
    for (auto& b : r.refl.bindings) {
        b = l.pod<Binding>();
        if (b.volume_evidence > 2 || (b.volume_evidence && !b.volume_format) || (b.volume_unorm8 && !b.volume_format) ||
            b.volume_unorm8 > kMaxChannelClasses || b.root_far >= RootFarCount || b.reserved[0]) return false;
    }
    uint32_t nv = l.pod<uint32_t>();
    if (l.bad || nv > 64 || nv > (file.size() - l.at) / sizeof(VertexInput)) return false;
    r.refl.vertex_inputs.resize(nv);
    for (auto& v : r.refl.vertex_inputs) v = l.pod<VertexInput>();
    l.bytes(r.error);
    l.bytes(r.dxil);
    l.bytes(r.refl.model_note);
    r.refl.sites = l.pod<uint32_t>();
    r.refl.gloops = l.pod<uint32_t>();
    r.refl.barrier_loops = l.pod<uint32_t>();
    return !l.bad && l.at == file.size() &&
        (r.ok ? r.error.empty() && !r.dxil.empty() : !r.error.empty() && r.dxil.empty());
}

bool read_payload(const std::wstring& path, uint32_t magic, xl::ContentKey key, uint32_t min_size,
                  uint32_t max_size, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CacheHeader head{};
    DWORD got = 0;
    LARGE_INTEGER size{};
    if (!ReadFile(h, &head, sizeof head, &got, nullptr) || got != sizeof head || head.magic != magic ||
        head.input != key || head.size < min_size || head.size > max_size || !GetFileSizeEx(h, &size) ||
        size.QuadPart != (LONGLONG)sizeof head + head.size) {
        CloseHandle(h);
        return false;
    }
    out.resize(head.size);
    const bool ok = ReadFile(h, out.data(), head.size, &got, nullptr) && got == head.size;
    CloseHandle(h);
    return ok && head.output == xl::content_key(out.data(), out.size());
}

// The process uses the first loaded DXC for all calls. Hash its binary once.
bool fold_binary(xl::ContentKey& key, const std::wstring& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    HANDLE mapping = GetFileSizeEx(file, &size) && size.QuadPart > 0
        ? CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
    CloseHandle(file);
    if (!mapping) return false;
    const void* bytes = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mapping);
    if (!bytes) return false;
    xl::fold_content(key, bytes, (size_t)size.QuadPart);
    UnmapViewOfFile(bytes);
    return true;
}

const xl::ContentKey* compiler_key(const Options& o) {
    std::call_once(g_dxc_once, load_dxc, o.dxc_dll);
    if (!g_dxc.create) return nullptr;
    static const auto identity = [] {
        Com<IDxcCompiler3> compiler;
        Com<IDxcVersionInfo> version;
        UINT32 major = 0, minor = 0;
        // The signed validator moved into dxcompiler during 1.8. The major/minor query
        // cannot distinguish those 1.8 builds from older ones that resolve an external DLL.
        if (FAILED(g_dxc.create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))) ||
            FAILED(compiler->QueryInterface(IID_PPV_ARGS(&version))) ||
            FAILED(version->GetVersion(&major, &minor)) || major != 1 || minor < 9) {
            xl::log("xshader: disk caches bypassed; DXC validator mode could not be established (API version %u.%u)", major, minor);
            return xl::ContentKey{};
        }
        xl::ContentKey key{0x647863ull, 1};
        xl::fold_content(key, 0x696e7465726e616cull);  // internal validator
        if (!fold_binary(key, g_dxc.path)) {
            xl::log("xshader: disk caches bypassed; could not hash loaded DXC %ls", g_dxc.path.c_str());
            return xl::ContentKey{};
        }
        return key;
    }();
    return identity == xl::ContentKey{} ? nullptr : &identity;
}

bool cache_enabled(const Options& o) {
    return !o.cache_dir.empty() && o.compile && !o.keep_source;
}

// XS_GI_HYBRID=0 (A/B only): the GI filter programs of README.md 11.25 are refused again, as before translator 113
bool gi_hybrid_enabled() {
    static const bool enabled = [] {
        const char* value = getenv("XS_GI_HYBRID");
        return !value || strcmp(value, "0") != 0;
    }();
    return enabled;
}

// XS_SHORT_F16=0 (A/B only): the f16 tensor tile programs keep the long f16 helper bodies (README.md 11.24)
bool short_f16_enabled() {
    static const bool enabled = [] {
        const char* value = getenv("XS_SHORT_F16");
        return !value || strcmp(value, "0") != 0;
    }();
    return enabled;
}

// XS_TILE_HYBRID=0 (A/B only): the f16 tensor tile programs keep the paired single-wave form (README.md 11.24)
bool tile_hybrid_enabled() {
    static const bool enabled = [] {
        const char* value = getenv("XS_TILE_HYBRID");
        return !value || strcmp(value, "0") != 0;
    }();
    return enabled;
}

bool admit_single_wave(const Options& o, bool measured) {
    static const bool enabled = [] {
        const char* value = getenv("XS_HOT3");
        return !value || strcmp(value, "0") != 0;
    }();
    return (measured || o.test_single_wave_loops) && enabled && o.single_wave_target && o.single_wave_target();
}

// XS_TRANSLATOR_SALT=<n> (measurements only, README.md "Incremental recounts"): a stand-in for a translator version bump,
// folded into the stage key exactly where kTranslatorVersion is. Unset or 0: no fold, the keys of every existing entry
// stay as they are.
uint32_t version_salt(const Options& o) {
    static const uint32_t env = [] {
        const char* value = getenv("XS_TRANSLATOR_SALT");
        return value ? (uint32_t)strtoul(value, nullptr, 0) : 0u;
    }();
    return o.test_version_salt ? o.test_version_salt : env;
}

// XS_TEST_MUTATE=<hex digits: a program's hash or its start> | first (negative test of cross-version reuse only): that
// program's fresh translation (or the first fresh compute translation of the process) gets one more thread per group
// in x, a change the DXIL must show. Options::test_mutate stands for it in tests. Unlike test_hlsl_mutation it never
// reaches the production stage cache (audit F1: a mutant written under the normal key was served to later runs): the
// request is folded into the stage key (it acts as its own salt) and, while it is set, no stage entry is written.
const std::string& mutate_request(const Options& o) {
    static const std::string env = [] {
        const char* value = getenv("XS_TEST_MUTATE");
        return value ? std::string(value) : std::string{};
    }();
    return o.test_mutate.empty() ? env : o.test_mutate;
}

void env_mutation(std::string& hlsl, const uint8_t hash[16], const std::string& wanted) {
    if (wanted.empty()) return;
    // XS_TEST_MUTATE=twin-float | twin-uint (xstest --windows gtwins and its controls, build.cmd): every channel-class
    // select of every program marks one arm, `1u ^` on the float arm or on the uint twin (loads: the loaded bits;
    // stores: the stored words). This GPU returns a view's own bits through either declaration, so only a marked arm
    // shows which one a draw or dispatch selected.
    if (wanted == "twin-float" || wanted == "twin-uint") {
        const std::string select = "((xl_channel_class & ", arm = " != 0u ? asuint(";
        int marked = 0;
        for (size_t at = hlsl.find(select); at != std::string::npos; at = hlsl.find(select, at + 1)) {
            const size_t a = hlsl.find(arm, at);
            if (a == std::string::npos || a - at > select.size() + 12) continue;
            size_t open = a + arm.size() - 1, depth = 0, close = open;   // the float arm's asuint( ... )
            for (; close < hlsl.size(); ++close)
                if (hlsl[close] == '(') ++depth;
                else if (hlsl[close] == ')' && --depth == 0) break;
            if (close >= hlsl.size() || hlsl.compare(close + 1, 3, " : ") != 0) continue;
            if (wanted == "twin-float") hlsl.insert(a + 9, "1u ^ ");   // after " != 0u ? "
            else hlsl.insert(close + 4, "1u ^ ");
            ++marked;
        }
        // stores (translator 104, emit_hlsl.cpp store_twin and the volume store): the words staged in xl_tw (d16
        // stores: halves, widened by xl_half_to_float on the float arm since translator 114)
        for (const char* form : {"asfloat", "xl_half_to_float"}) {
            const std::string arm_store = wanted == "twin-float" ? std::string(" = ") + form + "(xl_tw)" : " = xl_tw; }";
            const std::string marked_store = wanted == "twin-float" ? std::string(" = ") + form + "(1u ^ xl_tw)" : " = 1u ^ xl_tw; }";
            for (size_t at = hlsl.find(arm_store); at != std::string::npos; at = hlsl.find(arm_store, at + marked_store.size())) {
                hlsl.replace(at, arm_store.size(), marked_store);
                ++marked;
            }
            if (wanted != "twin-float") break;
        }
        xl::log("xshader: XS_TEST_MUTATE=%s: %d channel-class selects marked", wanted.c_str(), marked);
        return;
    }
    char name[33];
    for (int i = 0; i < 16; i++) snprintf(name + 2 * i, 3, "%02x", hash[i]);
    const auto at = hlsl.find("[numthreads(");
    if (wanted == "first") {
        static std::atomic<bool> taken{false};
        if (at == std::string::npos || taken.exchange(true)) return;
    } else if (wanted.size() > 32 || _strnicmp(name, wanted.c_str(), wanted.size()) != 0) {
        return;
    }
    if (at == std::string::npos) {
        xl::log("xshader: XS_TEST_MUTATE: program %s has no [numthreads(: not mutated", name);
        return;
    }
    hlsl.insert(at + 12, "1 + ");
    xl::log("xshader: XS_TEST_MUTATE: program %s mutated (one more thread per group in x)", name);
}

// AUDIT-fable F4: the paired form assumes the host-wave layout the probe confirmed on one adapter and UMD only
// (lower.cpp kPairedLayoutConfirmed, README.md 11.12; the same identity as single_wave_adapter). The translation itself
// does not depend on the adapter, so neither does the stage key: the check is on what is served. A caller that names
// its running adapter (Options::single_wave_target; d3d12_xs always does) gets no paired program on any other adapter
// or driver, whether translated now or read from a stage entry. Only the result is refused, never written.
void refuse_unqualified_paired(const Options& o, Result& r) {
    if (!r.ok || r.refl.model != Model::Paired || !o.single_wave_target || o.single_wave_target()) return;
    r.ok = false;
    r.dxil.clear();
    r.error = "paired form: host-wave layout confirmed only on the probed adapter and UMD (10de:2c02, driver "
              "32.0.16.2114); the running adapter differs";
}

StageCache stage_cache(xl::ContentKey key, HwStage stage, const Options& o, bool single_wave = false) {
    const auto* compiler = compiler_key(o);
    if (!compiler) return {};
    if (const uint32_t salt = version_salt(o)) {
        xl::fold_content(key, 0x56534c5453414c54ull);  // "VSLTSALT": a stand-in version bump
        xl::fold_content(key, salt);
    }
    if (const auto& mutate = mutate_request(o); !mutate.empty()) {
        xl::fold_content(key, 0x4d55544154455831ull);  // "MUTATEX1": XS_TEST_MUTATE, never the production key (F1)
        xl::fold_content(key, mutate.data(), mutate.size());
    }
    xl::fold_content(key, compiler->a);
    xl::fold_content(key, compiler->b);
    if (o.test_single_wave_loops) xl::fold_content(key, 0x5445535453573634ull);
    if (single_wave) {
        xl::fold_content(key, 0x53574c4f4f503031ull);  // admission and adapter/UMD probe identity
        xl::fold_content(key, 0x10de2c02u);
        xl::fold_content(key, kSingleWaveUmd);
    }
    if (o.float_table.slots) {
        xl::fold_content(key, 0x46505441424c4531ull);
        xl::fold_content(key, o.float_table.parameter);
        xl::fold_content(key, o.float_table.slots);
    }
    if (o.runtime_samplers) xl::fold_content(key, 0x53414d504c555431ull);
    xl::fold_content(key, 0x524f4f5446415231ull);  // "ROOTFAR1": Options::root_far (translator 132)
    xl::fold_content(key, (uint32_t)o.root_far);
    xl::fold_content(key, (uint32_t)o.force_model);
    xl::fold_content(key, refusal_offsets_enabled());
    xl::fold_content(key, light_packing_enabled());
    xl::fold_content(key, per_lane_forms_enabled());
    xl::fold_content(key, per_lane_gloops_enabled());
    xl::fold_content(key, 0x474c4f4f50474154ull);  // per-lane g-loop gate covers both forms (README.md 11.15)
    // README.md 11.16: a paired program with g-loops has a new text (plain loops without break). Such programs are
    // translated per lane only with the gate lifted or the paired form forced, so only those keys change (an older
    // cache holds the texts that hung there); the control switch has keys of its own. Since translator 63 (11.18)
    // every paired program has that text; the version in the key separates the older ones.
    if (per_lane_gloops_enabled() || o.force_model == (int)Model::Paired) xl::fold_content(key, 0x504c5441474c5031ull);
    if (per_lane_break_loops()) xl::fold_content(key, 0x504c42524b4c5031ull);
    xl::fold_content(key, f16_transcendentals_exact());
    xl::fold_content(key, images_wave_enabled());
    xl::fold_content(key, mixed_wave_enabled());
    // XS_TWINS_EVIDENCE_FIXED=1 (tests only, translate.cpp channel_classes, read at each call) changes the output: its
    // entries get keys of their own (AUDIT-fable of ctwins S5), so a census or warm-up started from a shell where a test
    // left it set cannot store 106-style declarations under the regular keys. Unset: the keys are unchanged.
    if (const char* fixed = getenv("XS_TWINS_EVIDENCE_FIXED"); fixed && fixed[0] == '1') xl::fold_content(key, 0x5457494e45564658ull);
    if ((stage == HwStage::PS || stage == HwStage::Unknown) && !pixel_depth_enabled()) xl::fold_content(key, 0x4c4154455aull);
    xl::fold_content(key, kTranslatorVersion);
    xl::fold_content(key, kCompilerRecipe);
    if (stage == HwStage::MS) xl::fold_content(key, 0x4d5353594e433031ull);  // mesh group rendezvous v1
    xl::fold_content(key, (uint32_t)stage);
    wchar_t name[96];
    const char* stage_tag = stage == HwStage::Unknown ? "AUTO" : hw_stage_name(stage);
    swprintf_s(name, L"%016llx%016llx_%hs_m%d_v%u.xsc6", key.a, key.b, stage_tag, o.force_model, kTranslatorVersion);
    std::wstring p = o.cache_dir;
    if (p.back() != L'\\' && p.back() != L'/') p += L'\\';
    return {p + name, key, stage};
}

bool read_stage(const StageCache& cache, Result& result) {
    if (cache.path.empty()) return false;
    std::vector<uint8_t> file;
    return read_payload(cache.path, kStageMagic, cache.key, kMinStageBytes, kMaxStageBytes, file) &&
        deserialize(file, cache.stage, result);
}

bool load_cached(const StageCache& cache, double t0, Result& result) {
    Result cached;
    if (!read_stage(cache, cached)) return false;
    cached.from_cache = true;
    cached.translate_ms = now_ms() - t0;
    result = std::move(cached);
    return true;
}

enum class Publication { Written, Kept, Failed };

void count_publication(Publication result, std::atomic<uint64_t>& writes, std::atomic<uint64_t>& failures) {
    if (result == Publication::Written) writes.fetch_add(1, std::memory_order_relaxed);
    if (result == Publication::Failed) failures.fetch_add(1, std::memory_order_relaxed);
}

// Written to a temporary name and renamed: a reader never sees half a file, two writers of one key do not mix.
template <class VerifyExisting>
Publication write_atomic(const std::wstring& path, const std::vector<uint8_t>& data, VerifyExisting verify_existing) {
    if (data.empty() || data.size() > MAXDWORD) return Publication::Failed;
    wchar_t suffix[32];
    swprintf_s(suffix, L".%lu.%lu.tmp", GetCurrentProcessId(), GetCurrentThreadId());
    const std::wstring tmp = path + suffix;
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return Publication::Failed;
    DWORD put = 0;
    bool ok = WriteFile(h, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size();
    CloseHandle(h);
    if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return Publication::Written;
    const DWORD error = ok ? GetLastError() : ERROR_SUCCESS;
    DeleteFileW(tmp.c_str());
    // Windows can report access denied for replacement while another reader holds the destination open.
    if ((error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED) && verify_existing())
        return Publication::Kept;
    return Publication::Failed;
}

std::wstring content_directory(const Options& o) {
    static const std::wstring override_dir = [] {
        // XL_DXIL_CACHE: shared HLSL-to-DXIL cache. Default is dxil-content beside the stage cache. 0 disables it.
        wchar_t path[32768];
        const DWORD length = GetEnvironmentVariableW(L"XL_DXIL_CACHE", path, (DWORD)std::size(path));
        return length && length < std::size(path) ? std::wstring(path, length) : std::wstring{};
    }();
    if (!override_dir.empty()) return override_dir == L"0" ? std::wstring{} : override_dir;
    const auto end = o.cache_dir.find_last_not_of(L"\\/");
    if (end == std::wstring::npos) return {};
    const auto parent = o.cache_dir.find_last_of(L"\\/", end);
    return o.cache_dir.substr(0, parent == std::wstring::npos ? 0 : parent + 1) + L"dxil-content";
}

bool load_dxil(const std::wstring& path, xl::ContentKey key, std::vector<uint8_t>& dxil) {
    std::vector<uint8_t> file;
    if (!read_payload(path, kContentMagic, key, 1, kMaxDxilBytes, file)) return false;
    dxil = std::move(file);
    return true;
}

Publication save_dxil(const std::wstring& dir, const std::wstring& path, xl::ContentKey key, const std::vector<uint8_t>& dxil) {
    if (dxil.empty() || dxil.size() > kMaxDxilBytes) return Publication::Failed;
    const CacheHeader head{kContentMagic, (uint32_t)dxil.size(), key, xl::content_key(dxil.data(), dxil.size())};
    Writer file;
    file.b.reserve(sizeof head + dxil.size());
    file.pod(head);
    file.raw(dxil.data(), dxil.size());
    CreateDirectoryW(dir.c_str(), nullptr);
    return write_atomic(path, file.b, [&] {
        std::vector<uint8_t> existing;
        return load_dxil(path, key, existing);
    });
}

bool run_dxc(const DxcBuffer& src, std::span<const wchar_t*> args, std::vector<uint8_t>& dxil, std::string& error) {
    thread_local CompilerSlot slot;
    if (!slot.compiler && FAILED(g_dxc.create(CLSID_DxcCompiler, IID_PPV_ARGS(&slot.compiler)))) {
        error = "DxcCreateInstance(compiler) failed";
        return false;
    }
    Com<IDxcResult> res;
    HRESULT hr = slot.compiler->Compile(&src, args.data(), (UINT32)args.size(), nullptr, IID_PPV_ARGS(&res));
    HRESULT status = hr;
    if (SUCCEEDED(hr)) res->GetStatus(&status);
    if (FAILED(status)) {
        error = "host compiler refused the translation";
        if (res.p) {
            Com<IDxcBlobUtf8> msg;
            if (SUCCEEDED(res->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&msg), nullptr)) && msg.p && msg->GetStringLength())
                error += ": " + std::string(msg->GetStringPointer(), msg->GetStringLength()).substr(0, 600);
        }
        return false;
    }
    Com<IDxcBlob> obj;
    if (FAILED(res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr)) || !obj.p) {
        error = "host compiler gave no object";
        return false;
    }
    dxil.assign((const uint8_t*)obj->GetBufferPointer(), (const uint8_t*)obj->GetBufferPointer() + obj->GetBufferSize());
    return true;
}

bool compile_source(std::string_view hlsl, const char* profile, const Options& o, std::vector<uint8_t>& dxil,
                    std::string& error, double* compile_ms = nullptr) {
    std::call_once(g_dxc_once, load_dxc, o.dxc_dll);
    if (!g_dxc.create) {
        error = "dxcompiler.dll not found (Options::dxc_dll, XL_DXC, beside the program, C:\\gulfstream-work\\sdk\\dxc\\bin\\x64)";
        return false;
    }
    wchar_t wprofile[32];
    swprintf_s(wprofile, L"%hs", profile);
    // -Gis: IEEE strictness (no fast-math reassociation): the native program's float results are the reference.
    const wchar_t* args[] = {L"-T", wprofile, L"-E", L"main", L"-Gis", L"-HV", L"2021", L"-Qstrip_reflect", L"-Qstrip_debug"};
    const DxcBuffer src{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    const double cache_start = now_ms();
    const auto dir = content_directory(o);
    std::wstring path;
    xl::ContentKey key{};
    if (const auto* compiler = dir.empty() ? nullptr : compiler_key(o)) {
        key = *compiler;
        xl::fold_content(key, kContentMagic);
        xl::fold_content(key, src.Encoding);
        xl::fold_content(key, std::size(args));
        for (const wchar_t* arg : args) xl::fold_content(key, arg, wcslen(arg) * sizeof(*arg));
        xl::fold_content(key, src.Ptr, src.Size);
        wchar_t name[40];
        swprintf_s(name, L"%016llx%016llx.xcd", key.a, key.b);
        path = dir + L'\\' + name;
        const bool hit = load_dxil(path, key, dxil);
        (hit ? g_compile.content_hits : g_compile.content_misses).fetch_add(1, std::memory_order_relaxed);
        add_time(g_compile.content_us, cache_start);
        if (hit) return true;
    }
    const double start = now_ms();
    const bool ok = run_dxc(src, args, dxil, error);
    const double elapsed = now_ms() - start;
    if (compile_ms) *compile_ms = elapsed;
    g_compile.dxc_calls.fetch_add(1, std::memory_order_relaxed);
    g_compile.dxc_us.fetch_add((uint64_t)(elapsed * 1000), std::memory_order_relaxed);
    if (ok && !path.empty()) {
        const double write_start = now_ms();
        count_publication(save_dxil(dir, path, key, dxil), g_compile.content_writes, g_compile.content_write_failures);
        add_time(g_compile.content_us, write_start);
    }
    return ok;
}

}  // namespace

std::wstring dxc_location() { return g_dxc.path; }

CompileProfile compile_profile() {
    return {g_compile.translated.load(), g_compile.translate_us.load(), g_compile.dxc_calls.load(), g_compile.dxc_us.load(),
            g_compile.content_hits.load(), g_compile.content_misses.load(), g_compile.content_writes.load(),
            g_compile.content_write_failures.load(), g_compile.content_us.load(),
            g_compile.stage_writes.load(), g_compile.stage_write_failures.load(),
            g_compile.early_pixel.load(), g_compile.less_pixel.load(), g_compile.greater_pixel.load()};
}

bool compile_hlsl(const std::string& hlsl, const char* profile, const Options& o, std::vector<uint8_t>& dxil, std::string& error) {
    return compile_source(hlsl, profile, o, dxil, error);
}

std::vector<HwStage> container_stages(std::span<const uint8_t> bytes, std::string* error) {
    Container c;
    std::vector<HwStage> out;
    if (!read_container(std::vector<uint8_t>(bytes.begin(), bytes.end()), c)) {
        if (error) *error = c.error;
        return out;
    }
    for (auto& g : c.programs) out.push_back(g.stage);
    return out;
}

// A warm container or compute stage needs only its raw inputs and a file read.
void finish(const Container& c, const Program& g, const Options& o, const StageCache& cache, double t0, Result& r);

Result translate(std::span<const uint8_t> bytes, HwStage stage, const Options& o) {
    Result r;
    double t0 = now_ms();
    StageCache cache;
    const bool single_wave = admit_single_wave(o, false);
    if (cache_enabled(o)) {
        auto key = xl::content_key(bytes.data(), bytes.size());
        xl::fold_content(key, 0x636f6e7461696eull);  // container
        cache = stage_cache(key, stage, o, single_wave);
        if (load_cached(cache, t0, r)) {
            refuse_unqualified_paired(o, r);
            return r;
        }
    }
    Container c;
    if (!read_container(std::vector<uint8_t>(bytes.begin(), bytes.end()), c)) {
        r.error = c.error;
        return r;
    }
    for (auto& g : c.programs) {
        if (stage != HwStage::Unknown && g.stage != stage) continue;
        g.single_wave_loops = single_wave && g.stage == HwStage::CS;
        finish(c, g, o, cache, t0, r);
        refuse_unqualified_paired(o, r);
        return r;
    }
    r.error = std::string("container holds no program for stage ") + hw_stage_name(stage);
    return r;
}

Result translate_offline(std::span<const uint8_t> code, std::span<const uint8_t> meta, std::span<const uint8_t> packet, const Options& o) {
    Result r;
    double t0 = now_ms();
    StageCache cache;
    xl::ContentKey key{0x6f666c6373ull, 1};  // offline compute
    for (auto part : {code, meta, packet}) xl::fold_content(key, part.data(), part.size());
    const bool measured = key == xl::ContentKey{0xd329b67d0505e02dull, 0x89331ddbcac733bfull} ||
                          key == xl::ContentKey{0xc660b9c0b4592bc4ull, 0xf8ab1f72d0e9a3bfull} ||
                          key == xl::ContentKey{0x39d429730ed3212cull, 0x915f8f7cd2ff33caull} ||
                          key == xl::ContentKey{0xaa12c4f753b1d89cull, 0x5563de5d1079364cull} ||
                          key == xl::ContentKey{0xef012c7e511ff01full, 0x273866d86f3849e0ull} ||
                          // 4x4x4 volume tile fill (translator 108, README.md 11.23): lane-numbered producers of an
                          // 8x8x5 LDS tile, cross-lane neighbourhood reads after the fill.
                          key == xl::ContentKey{0x45b32d6f6b6449bfull, 0x19e3b1ab249ba466ull};
    const bool scene_derivatives = key == xl::ContentKey{0x6780dd8b8ea0387eull, 0xa242100de3d494d0ull} ||
                                   key == xl::ContentKey{0xdcc47b948adf04a7ull, 0x491edd52221ff7c0ull};
    if (scene_derivatives) {
        if (!o.single_wave_target || !o.single_wave_target()) {
            r.error = "scene derivative layout requires the qualified paired-wave target";
            return r;
        }
        xl::fold_content(key, 0x4445524956513031ull);
    }
    const bool single_wave = admit_single_wave(o, measured);
    // README.md 11.25: the GI / lighting filter and its sibling (one console wave per 8x8 group, one LDS fill loop left by
    // a scalar branch) take the hybrid form with its g-loop; XS_GI_HYBRID=0 refuses them again (the A/B control). The
    // admission is a key of its own, so neither state is ever served for the other.
    // Audit S1 (train117): what was measured is one hybrid text per key (c1e 71 order sites, 1764 27, one g-loop each);
    // translate.cpp admits the g-loop only for that structure, so a later lowering or emission change that alters the
    // text falls back to the 11.15 hold-back (a named refusal) instead of running unmeasured.
    const bool gi_c1e = key == xl::ContentKey{0xc1e17366c670a0f1ull, 0xe687e941622809a2ull};
    const bool gi_hybrid = gi_hybrid_enabled() && (gi_c1e || key == xl::ContentKey{0x1764c76cf5041f3cull, 0x2903b3c8a5f6e20eull});
    if (gi_hybrid) xl::fold_content(key, 0x4749485942524431ull);  // "GIHYBRD1"
    // The f16 tensor tile programs (README.md 11.24): shorter bodies of the same f16 helpers (XS_SHORT_F16=0 keeps the long
    // ones) and the hybrid form with UAV order sites (two host waves instead of one; XS_TILE_HYBRID=0 keeps the paired
    // single-wave form). Each is a key of its own, so no form is ever served for another.
    // Audit of chain1: the hybrid form only on the qualified target (single_wave: the adapter and UMD the g-loop was
    // measured on, folded into the stage key), otherwise the paired path with its own refusal (M1/S1); and only for the
    // measured text, one g-loop and these order sites (translate.cpp; a changed text keeps the paired form, M2).
    const bool tile_d329 = key == xl::ContentKey{0xd329b67d0505e02dull, 0x89331ddbcac733bfull};
    const bool tile = tile_d329 || key == xl::ContentKey{0xc660b9c0b4592bc4ull, 0xf8ab1f72d0e9a3bfull};
    const bool short_f16 = tile && short_f16_enabled(), tile_hybrid = tile && single_wave && tile_hybrid_enabled();
    if (short_f16) xl::fold_content(key, 0x5348524631365631ull);  // "SHRF16V1"
    if (tile_hybrid) xl::fold_content(key, 0x54494c4548594231ull);  // "TILEHYB1"
    if (cache_enabled(o)) {
        cache = stage_cache(key, HwStage::CS, o, single_wave);
        if (load_cached(cache, t0, r)) {
            refuse_unqualified_paired(o, r);
            return r;
        }
    }
    Container c;
    if (o.require_cached_table) {
        r.error = "missing precompiled float-table variant";
        return r;
    }
    if (!read_offline_compute(code, meta, packet, c)) {
        r.error = c.error;
        return r;
    }
    c.programs[0].single_wave_loops = single_wave;
    c.programs[0].gi_hybrid = gi_hybrid;
    c.programs[0].gi_hybrid_sites = gi_hybrid ? (gi_c1e ? 71u : 27u) : 0u;
    c.programs[0].paired_derivatives = scene_derivatives;
    c.programs[0].short_f16 = short_f16;
    c.programs[0].tile_hybrid = tile_hybrid;
    c.programs[0].tile_hybrid_sites = tile_hybrid ? (tile_d329 ? 60u : 20u) : 0u;
    finish(c, c.programs[0], o, cache, t0, r);
    refuse_unqualified_paired(o, r);
    return r;
}

// ---- offline graphics pipelines (README.md, 2b) ----
namespace {

xl::ContentKey graphics_key(const Program& g, const OfflinePipeline& p, std::span<const uint8_t> meta,
                            std::span<const uint8_t> fetch, std::span<const SigElement> parameters) {
    xl::ContentKey key{0x6f666c676678ull, 1};  // offline graphics
    xl::fold_content(key, g.code.data(), g.code.size());
    xl::fold_content(key, meta.data(), meta.size());
    // The stage reader derives the shader ABI from these packet and pipeline metadata fields.
    // The vertex/mesh and pixel stages share the parameter count and flat-copy rows.
    auto fold = [&](uint32_t value) { xl::fold_content(key, value); };
    fold(p.vs_out_config);
    fold(g.mesh_link);
    fold(g.export_packing_id);
    // RSRC1 includes FLOAT_MODE, IEEE_MODE and DX10_CLAMP, including the bits
    // needed by fix22's constant-section and cube proofs.
    fold(g.stage == HwStage::PS ? p.rsrc1_ps : p.rsrc1_vs);
    xl::fold_content(key, g.flat_dup_row, sizeof g.flat_dup_row);
    // A mesh export's enabled components can narrow the vertex output and the linked pixel input.
    fold((uint32_t)parameters.size());
    for (const auto& row : parameters) {
        fold(row.reg);
        fold(row.mask);
    }
    if (g.stage == HwStage::PS) {
        for (auto value : {p.rsrc2_ps, g.ps_input_addr, g.ps_num_interp, uint32_t(g.wave32),
                           g.col_format, g.z_format, g.db_shader_control}) fold(value);
        if ((g.db_shader_control >> 13) & 3) fold(g.pos_float_location);
        xl::fold_content(key, g.ps_cntl, g.ps_num_interp * sizeof g.ps_cntl[0]);
        xl::fold_content(key, g.target_type, sizeof g.target_type);
    } else {
        for (auto value : {p.rsrc2_vs, g.pos_format, p.mesh_lanes, p.mesh_prim, g.vs_out_cntl,
                           p.vb_table}) fold(value);
        xl::fold_content(key, fetch.data(), fetch.size());
        fold((uint32_t)g.layout.size());
        for (const auto& e : g.layout) {
            xl::fold_content(key, e.semantic.data(), e.semantic.size());
            for (auto value : {e.index, e.format, e.slot, e.offset, e.per_instance, e.step_rate}) fold(value);
        }
    }
    return key;
}

}  // namespace

GraphicsResult translate_offline_graphics(const OfflineGraphics& in, const Options& o) {
    GraphicsResult gr;
    OfflinePipelineBlobs b;
    b.packet = in.packet, b.meta = in.meta;
    b.ps = {in.ps.code, in.ps.meta}, b.vs = {in.vs.code, in.vs.meta}, b.gs = {in.gs.code, in.gs.meta};
    b.es = {in.es.code, in.es.meta}, b.hs = {in.hs.code, in.hs.meta}, b.ls = {in.ls.code, in.ls.meta}, b.fs = {in.fs.code, in.fs.meta};
    OfflinePipeline p;
    if (!read_offline_pipeline(b, p, gr.error)) return gr;
    gr.state_ok = decode_graphics_state(p, gr.state, gr.error);
    if (!gr.state_ok) return gr;
    if (o.float_table.slots && p.kind != 6) {
        gr.error = "measured mesh table requested for a pipeline without a mesh stage";
        return gr;
    }
    if (!b.es.empty() || !b.hs.empty() || !b.ls.empty()) {
        gr.error = "offline graphics pipeline with tessellation or an export stage: not read yet";
        return gr;
    }
    for (HwStage st : {HwStage::PS, p.kind == 6 ? HwStage::MS : HwStage::VS}) {
        Result& r = st == HwStage::PS ? gr.ps : gr.vs;
        if (st == HwStage::PS && b.ps.empty()) continue;  // a depth-only pipeline: no pixel stage
        double t0 = now_ms();
        Container c;
        if (!read_offline_graphics(b, p, st, c)) {
            r.error = c.error;
            if (gr.error.empty()) gr.error = c.error;
            continue;
        }
        Program& g = c.programs[0];
        g.mesh_link = p.kind == 6;
        g.export_packing_id = st != HwStage::PS && gr.ps.ok && gr.ps.refl.light_sections != 0;
        const auto& stage = st == HwStage::PS ? b.ps : st == HwStage::VS ? b.vs : b.gs;
        // A measured mesh input only changes the mesh stage of the pipeline.
        const Options* opts = &o;
        Options unmodified;
        if (st != HwStage::MS && o.float_table.slots) {
            unmodified = o;
            unmodified.float_table = {};
            unmodified.require_cached_table = false;
            opts = &unmodified;
        }
        StageCache cache;
        if (cache_enabled(*opts)) {
            const auto& parameters = st == HwStage::PS ? c.isg : c.osg;
            cache = stage_cache(graphics_key(g, p, stage.meta, b.fs.code, parameters), st, *opts);
        }
        if (!load_cached(cache, t0, r)) {
            if (opts->require_cached_table) r.error = "missing precompiled mesh float-table variant";
            else finish(c, g, *opts, cache, t0, r);
        }
        if (!r.ok && gr.error.empty()) gr.error = r.error;
    }
    if (!gr.vs.ok) gr.error = gr.vs.error;  // preserve vertex-first diagnostics
    // linkage: every parameter the pixel stage reads must be one the vertex stage exports
    if (gr.error.empty()) {
        uint32_t params = p.vs_out_config >> 7 & 1 ? 0 : (p.vs_out_config >> 1 & 0x1f) + 1;
        for (uint32_t i = 0; i < p.ps_num_interp; i++)
            if ((p.ps_cntl[i] & 0x3f) < 0x20 && (p.ps_cntl[i] & 0x1f) >= params) gr.error = "pixel input reads a parameter the vertex stage does not export";
    }
    gr.ok = gr.error.empty();
    return gr;
}

void finish(const Container& c, const Program& g, const Options& o, const StageCache& cache, double t0, Result& r) {
    Translation t = translate_program(c, g, o);
    r.refl = t.refl;
    memcpy(r.refl.hash, c.has_hash ? c.hash : c.digest, 16);
    r.refl.stage = g.stage;
    r.translate_ms = now_ms() - t0;
    if (t.ok && g.stage == HwStage::PS && pixel_depth_enabled()) {
        if (g.db_shader_control & (1u << 12)) ++g_compile.early_pixel;
        const uint32_t mode = (g.db_shader_control >> 13) & 3;
        if (mode == 1) ++g_compile.less_pixel;
        if (mode == 2) ++g_compile.greater_pixel;
    }
    g_compile.translated.fetch_add(1, std::memory_order_relaxed);
    g_compile.translate_us.fetch_add((uint64_t)(r.translate_ms * 1000), std::memory_order_relaxed);
    if (!t.ok) {
        r.error = t.error;
    } else if (!o.compile) {
        r.ok = true;
        r.hlsl = std::move(t.hlsl);
        return;
    } else {
        if (o.test_hlsl_mutation) o.test_hlsl_mutation(t.hlsl, c.has_hash ? c.hash : c.digest);
        env_mutation(t.hlsl, c.has_hash ? c.hash : c.digest, mutate_request(o));
        auto compile = [&] {
            // Blank the diagnostic banner while preserving DXC source line numbers and exported HLSL.
            std::string_view source(t.hlsl);
            if (const auto newline = source.find('\n'); newline != source.npos && source.starts_with("// Translated by xshader "))
                source.remove_prefix(newline);
            double elapsed = 0;
            const bool ok = compile_source(source, t.profile.c_str(), o, r.dxil, r.error, &elapsed);
            r.compile_ms += elapsed;
            return ok;
        };
        r.ok = compile();
        if (!r.ok && o.force_model == -1 && (t.refl.model == Model::Paired || t.refl.model == Model::Hybrid)) {
            // a per-lane form the host compiler refuses: the wave model, as before translator 57 (README.md 11.11)
            Options wave = o;
            wave.force_model = (int)Model::Wave;
            const std::string why = std::string(model_name(t.refl.model)) + " form refused by the host compiler: " + r.error.substr(0, 200);
            const double start = now_ms();
            t = translate_program(c, g, wave, true);
            r.translate_ms += now_ms() - start;
            add_time(g_compile.translate_us, start);
            if (t.ok) {
                r.refl = t.refl;
                memcpy(r.refl.hash, c.has_hash ? c.hash : c.digest, 16);
                r.refl.stage = g.stage;
                r.refl.model_note += (r.refl.model_note.empty() ? "" : "; ") + why;
                r.error.clear();
                r.ok = compile();
            }
        }
        if (o.keep_source) r.hlsl = std::move(t.hlsl);
    }
    // XS_TEST_MUTATE: nothing of a mutating process is published, mutated or not (audit F1; its key is folded too).
    if (!cache.path.empty() && mutate_request(o).empty()) {
        CreateDirectoryW(o.cache_dir.c_str(), nullptr);
        const auto published = write_atomic(cache.path, serialize(r, cache.key), [&] {
            Result existing;
            return read_stage(cache, existing);
        });
        count_publication(published, g_compile.stage_writes, g_compile.stage_write_failures);
    }
}

}  // namespace xs
