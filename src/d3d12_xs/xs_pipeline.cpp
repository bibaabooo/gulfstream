// d3d12_xs: pipelines. Every way the title makes one ends here: CreateGraphicsPipelineState(X), the stream form
// (ID3D12Device2::CreatePipelineState, which is how this title makes its container pipelines),
// CreateComputePipelineState(X), the offline forms Deserialize{Graphics,Compute}PipelineStateX (the console GPU's
// state packet + native stage code from the title's own pipeline cache), and CreateDerivedGraphicsPipelineStateX.
//
// Design (cost first, see README "Pipelines from translated shaders"):
// - The title's call records what it asked for (one record of ours, a copy of the few bytes the call only lends:
//   input layout, host bytecode; the translator's program record per stage, which copies a program's bytes the
//   first time that program is seen) and returns. A builder on the pool (xs_translate.cpp) translates the stages,
//   builds the host pipeline and publishes it. The 25,000 offline graphics pipelines and the 43,000 derived from them
//   are xs_gfxpipe.cpp's (their stages and state come from the translator's reader of the console's packet).
// - Host pipelines come out of ONE ID3D12PipelineLibrary kept beside the translator's cache
//   (<cache>\xl_pipelines.<adapter>.lib): a second start loads every pipeline from it instead of compiling. It is
//   written back when the pool has run idle (at most every 5 s; every 30 s while it is busy), because the title's
//   process is usually ended, not shut down.
// - A pipeline that is not built yet is "pending": a list that sets it leaves its draws out (counted) instead of
//   waiting; nothing is compiled inside a frame. A pipeline whose translation fails (or that the host refuses) is a
//   stand-in with a verdict; it has no host object.
// What the older layers did (read, not copied): an earlier layer compiled host pipelines at first use on the render thread;
// XCL at the first draw. Both stall frames; this one does not, and its stand-ins and derived pipelines cost no host
// object at all.
#include "xs.h"
#include "xs_format_support.h"
#include "xs_cost.h"
#include "xs_framedump.h"
#include "xs_gfxpipe.h"
#include "xs_pcache.h"
#include "xs_translate.h"
#include "xshader.h"   // xs::Reflection::model (the provenance timing gate)

#include <algorithm>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace xs {

host::DXGI_FORMAT host_format(DXGI_FORMAT format);
std::atomic<uint64_t> g_skipped_by_verdict[512];

namespace {

template <class T> using Sub = StreamSub<T>;
using Writer = StreamWriter;

// What a graphics pipeline is built from (owned: the title's pointers are valid during its call only).
struct GraphicsBuild {
    RootSignature* root = nullptr;          // a reference is held
    ShaderRef stage[8]{};                   // by Stage: Vertex, Pixel, Geometry, Hull, Domain, (Compute), Mesh, Amplification
    host::D3D12_BLEND_DESC blend{};
    UINT sample_mask = 0xFFFFFFFF;
    host::D3D12_RASTERIZER_DESC raster{};
    host::D3D12_DEPTH_STENCIL_DESC1 depth{};
    std::vector<host::D3D12_INPUT_ELEMENT_DESC> input;
    std::vector<std::string> names;
    host::D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip = host::D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    host::D3D12_PRIMITIVE_TOPOLOGY_TYPE topology = host::D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    host::D3D12_RT_FORMAT_ARRAY targets{};
    host::DXGI_FORMAT depth_format = host::DXGI_FORMAT_UNKNOWN;
    host::DXGI_SAMPLE_DESC sample{1, 0};
    bool rect = false;
    bool d16s8 = false;                     // the title's DSV format is D16_UNORM_S8_UINT (host: D16_UNORM, xs_resource.cpp)
    bool mesh_out = false;                  // filled by the builder for the host pipeline's answer (graphics_done)
    uint8_t flags_out = 0;
    uint64_t from = 0;
    uint16_t verdict = 0;                   // decided at creation (a sub-object the host has no form of ...)
    GraphicsBuild() {
        for (auto& t : blend.RenderTarget) {
            t.SrcBlend = t.SrcBlendAlpha = host::D3D12_BLEND_ONE;
            t.DestBlend = t.DestBlendAlpha = host::D3D12_BLEND_ZERO;
            t.BlendOp = t.BlendOpAlpha = host::D3D12_BLEND_OP_ADD;
            t.LogicOp = host::D3D12_LOGIC_OP_NOOP;
            t.RenderTargetWriteMask = host::D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        raster.FillMode = host::D3D12_FILL_MODE_SOLID;
        raster.CullMode = host::D3D12_CULL_MODE_BACK;
        raster.DepthClipEnable = TRUE;
        depth.DepthEnable = TRUE;
        depth.DepthWriteMask = host::D3D12_DEPTH_WRITE_MASK_ALL;
        depth.DepthFunc = host::D3D12_COMPARISON_FUNC_LESS;
        depth.StencilReadMask = depth.StencilWriteMask = 0xFF;
        const host::D3D12_DEPTH_STENCILOP_DESC keep{host::D3D12_STENCIL_OP_KEEP, host::D3D12_STENCIL_OP_KEEP,
                                                    host::D3D12_STENCIL_OP_KEEP, host::D3D12_COMPARISON_FUNC_ALWAYS};
        depth.FrontFace = depth.BackFace = keep;
    }
};
// D16_UNORM_S8_UINT is the host's D16_UNORM (xs_resource.cpp host_format): the stencil test has no plane there.
static void d16s8_stencil_check(GraphicsBuild* b) {
    if (b->d16s8 && b->depth.StencilEnable && !b->verdict) {
        b->verdict = xsb::verdict("the stencil test on D16_UNORM_S8_UINT (the host has no 16-bit depth format with stencil)");
    }
}

struct ComputeBuild {
    RootSignature* root = nullptr;
    ShaderRef cs{};
    uint64_t from = 0;
};

std::atomic<uint64_t> g_console_kinds_left_out, g_made[4], g_finished, g_ready, g_standin, g_build_ticks,
    g_library_hits, g_library_stores, g_offline_graphics, g_rect_pipelines,
    g_quad_pipelines, g_call_ticks, g_calls;
std::atomic<uint32_t> g_warm_reused;
// what the derived pipelines came from
std::atomic<uint64_t> g_derived, g_derived_of_real, g_derived_of_standin, g_derived_of_pending;
uint16_t g_v_no_root, g_v_heap_flag, g_v_sampler_flag, g_v_stages, g_v_stream_output, g_v_host_refused, g_v_rect_gs,
    g_v_mesh_vertex, g_v_slow_volume, g_v_slow_workgroup, g_v_slow_lighting;

// These software-wave implementations cannot meet the measured submission
// budget. Gate at PSO creation so direct, indirect and middleware dispatches
// use the same named stand-in verdict. A future lane implementation can run.
constexpr unsigned slow_compute_program(uint8_t flags, uint64_t key) {
    if (!(flags & xsb::kWaveModel)) return 0;
    switch (key) {
        case 0x670179dee476d72cull: return 1;   // repeat device loss at 30 x 17 x 16 groups
        case 0xf08d0079ef441f30ull: return 2;   // nine retired dispatches each over 470 ms
        case 0x47ab95d0bc45013bull: return 3;   // 683 retired title dispatches, 15.61-20.32 ms (allowed unless XL_LIGHTING_WAVE_47AB=0)
        default: return 0;
    }
}
static_assert(slow_compute_program(xsb::kWaveModel, 0x670179dee476d72cull) == 1);
static_assert(slow_compute_program(xsb::kWaveModel, 0xf08d0079ef441f30ull) == 2);
static_assert(slow_compute_program(xsb::kWaveModel, 0x670179dee476d72dull) == 0);
static_assert(slow_compute_program(0, 0x670179dee476d72cull) == 0);
static_assert(slow_compute_program(xsb::kWaveModel, 0x47ab95d0bc45013bull) == 3);
static_assert(slow_compute_program(0, 0x47ab95d0bc45013bull) == 0);

// The translator 55 census found four additional compute programs using software waves after descriptor provenance
// was resolved. Keep their translated DXIL in the census while the device refuses title dispatches until timed.
// Integration 5 (translator 65): three of them (07c5, 1921, a8ad) translate in the PAIRED form now (hybrid's per-lane
// forms meet translator 61's provenance), b74b stays in the wave model. Neither parent ran any of them in the title
// (61 refused them here, hybrid's 63 refused them at translation), and no form of them has a title dispatch time: so
// the refusal holds for every cross-lane model (wave, paired, hybrid), only a lane translation runs.
constexpr const char* untimed_provenance_wave(uint8_t flags, uint64_t key, bool lane = false) {
    if (!(flags & xsb::kWaveModel) && lane) return nullptr;
    switch (key) {
        case 0x07c502dc375e97f3ull: return "compute 07c502dc375e97f3: provenance software wave needs title dispatch timing";
        case 0x19214e0bfa00bc0full: return "compute 19214e0bfa00bc0f: provenance software wave needs title dispatch timing";
        case 0xa8adc09d38c4d7d9ull: return "compute a8adc09d38c4d7d9: provenance software wave needs title dispatch timing";
        case 0xb74b3bb30061f225ull: return "compute b74b3bb30061f225: provenance software wave needs title dispatch timing";
        default: return nullptr;
    }
}
static_assert(untimed_provenance_wave(xsb::kWaveModel, 0x07c502dc375e97f3ull));
static_assert(untimed_provenance_wave(0, 0x07c502dc375e97f3ull));         // paired / hybrid
static_assert(!untimed_provenance_wave(0, 0x07c502dc375e97f3ull, true));  // lane

// The world-load compute program of xl-scratch\codex\hang5: its outputs are served by raw aliases since 2026-12-02
// (xs_list.cpp raw_uav_tables), but its software-wave GPU time per dispatch is not measured yet (CONTRIBUTING.md, the wave
// model gate). Refused by its full identity at PSO creation until it is. The xstime fixture (synthetic inputs, heap
// views by kind) measured 4.9 ms at 206 and 220 groups, but those inputs never reach its output stores, so the time
// of the title's own work is unknown; XL_WAVE_UNMEASURED=1 builds it (to measure it in the world, under DRED).
static bool unmeasured_allowed() {
    static const bool on = [] {
        wchar_t v[8];
        return GetEnvironmentVariableW(L"XL_WAVE_UNMEASURED", v, 8) && v[0] == L'1';
    }();
    return on;
}
constexpr bool unmeasured_wave_program(uint64_t key, uint64_t check) {
    return key == 0xd639cccd115c67e0ull && check == 0x457bf0fd808dab39ull;
}
static_assert(unmeasured_wave_program(0xd639cccd115c67e0ull, 0x457bf0fd808dab39ull));
static_assert(!unmeasured_wave_program(0xd639cccd115c67e0ull, 0x457bf0fd808dab38ull));

void journal_program(const xsb::Program* p);
void journal_programs() { xsb::drain_new_programs(journal_program); }
void cache_idle() { pcache::save(false); }
}  // namespace

void pipeline_verdicts_init() {
    static bool done = [] {
        g_v_no_root = xsb::verdict("no root signature, or none derived for it");
        g_v_heap_flag = xsb::verdict("heap-indexed resources, but the title's root signature lacks the flag");
        g_v_sampler_flag = xsb::verdict("heap-indexed samplers, but the title's root signature lacks the flag");
        g_v_stages = xsb::verdict("no vertex program");
        g_v_stream_output = xsb::verdict("stream output (not written)");
        g_v_host_refused = xsb::verdict("the host refused the pipeline");
        g_v_job_incomplete = xsb::verdict("a pass of a middleware module's job that has passes which cannot run (all or none)");
        g_v_rect_gs = xsb::verdict("rectangles in a pipeline with a geometry stage of its own");
        g_v_mesh_vertex = xsb::verdict("a mesh stage together with vertex, geometry or tessellation stages");
        g_v_slow_volume = xsb::verdict("compute 670179dee476d72c: software wave lost the device at title dispatch size");
        g_v_slow_workgroup = xsb::verdict("compute f08d0079ef441f30: software wave exceeded the GPU submission budget");
        // Lighting 47ab95d0bc45013b runs by default (integ4): its software wave measured 15.6-20.3 ms per title
        // dispatch (683 retired, median 15.8 ms), far below the 2 s TDR limit, and the picture needs it.
        // XL_LIGHTING_WAVE_47AB=0 refuses it again by name (A/B runs, a submission budget below its cost).
        wchar_t opt_out[2];
        if (GetEnvironmentVariableW(L"XL_LIGHTING_WAVE_47AB", opt_out, 2) == 1 && opt_out[0] == L'0')
            g_v_slow_lighting = xsb::verdict("lighting software wave refused by XL_LIGHTING_WAVE_47AB=0", 0x47ab95d0bc45013bull);
        xsb::on_idle(cache_idle);
        xsb::set_program_hook(journal_program);
        pcache::journal_before_flush(journal_programs);
        return true;
    }();
    (void)done;
}
uint16_t pipeline_verdict_no_root() { return g_v_no_root; }
uint16_t pipeline_verdict_host_refused() { return g_v_host_refused; }
uint16_t pipeline_verdict_rect_gs() { return g_v_rect_gs; }

// ---- host pipelines: named by their whole description, from the persistent cache (xs_pcache.cpp) --------------------
// The name folds in the derived root signature's identity (its bytes, and for signatures with static samplers the
// order they were made in: see xs_pcache.cpp), every stage's DXIL content key, and every state field by value.
HRESULT pipeline_host(Pipeline* p, const host::D3D12_PIPELINE_STATE_STREAM_DESC* stream, const pcache::Name& name,
                      const RootSignature* root, bool compute) {
    HRESULT hr = E_FAIL;
    uint8_t how = 0;
    const uint8_t flags = (root->static_samplers ? pcache::kStaticSamplers : 0) | (compute ? pcache::kCompute : 0);
    const uint64_t key = gfxpipe_traced_key(p);
    if (key) {
        xl::log("d3d12_xs gfxpipe trace: %016llx pipeline %p host %016llx%016llx lookup (thread %lu, %llu ms)",
                key, p, name.a, name.b, GetCurrentThreadId(), xsb::ms_since_start());
    }
    pcache::Pso* pso = pcache::pso_acquire(stream, name, flags, &hr, &how);
    if (key) {
        xl::log("d3d12_xs gfxpipe trace: %016llx pipeline %p host %016llx%016llx answered %#lx "
                "(source %s, thread %lu, %llu ms)", key, p, name.a, name.b, hr,
                !pso ? "refusal" : how == 2 ? "shared" : how == 1 ? "cached blob" : "compiled",
                GetCurrentThreadId(), xsb::ms_since_start());
    }
    if (pso) {
        p->pso = pso;
        p->h = pcache::pso_host(pso);
        (how == 0 ? g_library_stores : g_library_hits)++;
    }
    return pso ? S_OK : hr;
}

// ---- builders (on the pool) -----------------------------------------------------------------------------------------
Pipeline* pipeline_record(bool compute, void* build, bool reuse_cached_replay) {
    Pipeline* pipeline = pool_new<Pipeline>();
    object_init(pipeline, &pipeline_table, K_Pipeline);
    pipeline->compute = compute;
    pipeline->build = build;
    pipeline->reuse_cached_replay = reuse_cached_replay;
    pipeline->root_params_read = ~0ull;   // not known until a builder says (xs_list.cpp root_views_ok)
    pipeline->root_far_routed = 0;         // (rootfar2) set with root_params_read by the builders
    // The packet the header's inline SetPipelineState copies into the list's shadow before it calls us: no
    // tessellation or geometry stage, not wave32. Nothing of ours reads it.
    memset(&pipeline->m_Packet, 0, sizeof pipeline->m_Packet);
    return pipeline;
}

// ---- Jobs of middleware modules: all or none ------------------------------------------------------------------------
// The title's package brings modules that drive the device with an algorithm of their own: its ray tracing structure
// builder makes 52 compute pipelines and records chains of dispatches that hand memory to each other by raw address
// (docs\raytracing-design.md section 5: "all 52 builder pipelines present before any builder dispatch runs, else
// none"). Measured 2026-11-30: 20 of the 52 translate, 32 are stand-ins (raw global memory); the 20 then ran on scratch
// memory the 32 never wrote, and a dispatch of theirs did not end: the GPU timed out while the world loaded (README,
// "The hang while the world loads"). So: the pipelines a module other than the title's executable makes are one job
// group (key: the module, found once per pipeline from the creating call's return addresses), and pipeline_use
// (xs.h) lets a real pipeline of a group run only while every pipeline of the group is real. The title's own pipelines
// are in no group (their passes are not one algorithm; each runs when it can). Cost: one stack walk of a few frames
// per pipeline made through the device (not per bind), one load and compare per SetPipelineState for grouped ones.
// XL_JOB_GROUPS=0: no groups (the control of xstest --jobs).
uint16_t g_v_job_incomplete;
namespace {
JobGroup g_job_group_table[8];
std::atomic<uint32_t> g_job_group_count;
SRWLOCK g_job_group_lock = SRWLOCK_INIT;
std::atomic<uint64_t> g_job_group_overflow;

// The module the title's call came from: the first return address outside this module.
JobGroup* job_group_of_caller() {
    static const bool on = [] {
        wchar_t value[8];
        return !(GetEnvironmentVariableW(L"XL_JOB_GROUPS", value, 8) && value[0] == L'0');
    }();
    if (!on) {
        return nullptr;
    }
    static void* const title = GetModuleHandleW(nullptr);
    static void* const ours = [] {
        void* base = nullptr;
        RtlPcToFileHeader((void*)&pipeline_record, &base);
        return base;
    }();
    void* frames[10];
    const USHORT n = RtlCaptureStackBackTrace(1, 10, frames, nullptr);
    void* module = nullptr;
    for (USHORT i = 0; i < n; i++) {
        void* base = nullptr;
        RtlPcToFileHeader(frames[i], &base);
        if (base != ours) {
            module = base;
            break;
        }
    }
    if (!module || module == title) {
        return nullptr;   // the title's own pipeline (or code without a module: none of ours to judge)
    }
    const uint32_t count = g_job_group_count.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < count; i++) {
        if (g_job_group_table[i].module == module) {
            return &g_job_group_table[i];
        }
    }
    AcquireSRWLockExclusive(&g_job_group_lock);
    JobGroup* g = nullptr;
    const uint32_t now = g_job_group_count.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < now && !g; i++) {
        g = g_job_group_table[i].module == module ? &g_job_group_table[i] : nullptr;
    }
    if (!g && now < sizeof g_job_group_table / sizeof g_job_group_table[0]) {
        g = &g_job_group_table[now];
        g->module = module;
        wchar_t path[MAX_PATH] = L"";
        GetModuleFileNameW((HMODULE)module, path, MAX_PATH);
        const wchar_t* file = wcsrchr(path, L'\\');
        sprintf_s(g->name, "%.47ls", file ? file + 1 : path);
        g_job_group_count.store(now + 1, std::memory_order_release);
        xl::log("d3d12_xs: job group %u: the pipelines %s makes (a module of the title's package other than its "
                "executable) are the passes of one job: they run only while every one of them is real "
                "(XL_JOB_GROUPS=0: each on its own)", now + 1, g->name);
    } else if (!g) {
        g_job_group_overflow.fetch_add(1, std::memory_order_relaxed);   // (said in the log; its pipelines are on their own)
    }
    ReleaseSRWLockExclusive(&g_job_group_lock);
    return g;
}
}  // namespace

// The title's call hands a pipeline out: it joins the job group of the module that asked for it (before the builder
// can finish it: pipeline_hand_out calls this before it submits the build).
void job_group_join(Pipeline* p) {
    if (JobGroup* g = job_group_of_caller()) {
        p->group = g;
        g->members.fetch_add(1, std::memory_order_relaxed);
    }
}
void job_group_log() {
    const uint32_t count = g_job_group_count.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < count; i++) {
        const JobGroup& g = g_job_group_table[i];
        const uint32_t members = g.members.load(), ready = g.ready.load();
        xl::log("d3d12_xs job group %u (%s): %u pipelines alive, %u real: %s; binds of its real pipelines answered "
                "\"stand-in\" while it was not whole: %llu", i + 1, g.name, members, ready,
                members == ready ? "the job runs" : "the job does not run (all or none)", g.withheld.load());
    }
    if (const uint64_t over = g_job_group_overflow.load()) {
        xl::log("d3d12_xs job groups: %llu pipelines of further modules are in no group (the table holds 8)", over);
    }
}
uint64_t job_group_test_counter(const char* name) {
    uint64_t withheld = 0;
    const uint32_t count = g_job_group_count.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < count; i++) {
        withheld += g_job_group_table[i].withheld.load();
    }
    return name && !strcmp(name, "job_groups") ? count : name && !strcmp(name, "job_binds_withheld") ? withheld : ~0ull;
}

void pipeline_finish(Pipeline* p, host::ID3D12PipelineState* h, uint16_t verdict) {
    p->h = h;
    p->verdict = h ? 0 : (verdict ? verdict : g_v_host_refused);
    p->build = nullptr;
    xsb::verdict_pipeline(p->verdict, 1);
    (h ? g_ready : g_standin)++;
    (h ? counters.real_pipelines : counters.standin_pipelines)++;
    g_finished++;
    if (h && p->group) {
        p->group->ready.fetch_add(1, std::memory_order_relaxed);   // before `state`: a bind that sees Ready sees the count
    }
    p->state.store(h ? kPipelineReady : kPipelineStandin, std::memory_order_release);
}

void pipeline_finish_cached_replay(Pipeline* p) {
    // Journal replay passes no output pointer and never binds these pipelines.
    p->build = nullptr;
    g_warm_reused++;
    g_finished++;
}

namespace {
void release_ref(ShaderRef& ref) {
    delete[] ref.host_code;
    ref.host_code = nullptr;
}

// A stage's host bytecode: translated (waiting for the translation if another builder does it) or passed through.
bool stage_code(ShaderRef& ref, host::D3D12_SHADER_BYTECODE* out, uint8_t* flags, uint16_t* verdict) {
    if (ref.host_code) {
        *out = {ref.host_code, ref.host_size};
        return true;
    }
    if (!ref.program) {
        *out = {};
        return true;
    }
    if (!xsb::resolve(ref.program)) {
        *verdict = ref.program->verdict;
        return false;
    }
    *out = {ref.program->dxil, ref.program->size};
    *flags |= ref.program->flags;
    return true;
}

}  // namespace

uint16_t pipeline_heap_check(uint8_t flags, const RootSignature* root) {
    if ((flags & xsb::kGlobalWindow) && root->global_param == 0xff)
        return xsb::verdict("global window needs a non-local root signature with one spare root dword");
    if ((flags & xsb::kResourceHeap) && !(root->pc_flags & 0x400)) {   // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
        return g_v_heap_flag;
    }
    if ((flags & xsb::kSamplerHeap) && !(root->pc_flags & 0x800)) {    // SAMPLER_HEAP_DIRECTLY_INDEXED
        return g_v_sampler_flag;
    }
    return 0;
}

namespace {
// ---- the journal (xs_pcache.h): what the title made, for the warm-up --------------------------------------------
// Pipeline records are made when the title's call hands the pipeline to the pool (hand_out), from what the build
// holds: the root signature by its intern key (its ROOT record holds the title's blob), each stage by the name of
// its BLOB record (a program's key; host bytecode the title passed by a hash of its bytes), every state field by
// value. On the title's thread, because a pipeline still waiting for a builder when the process is ended must be in
// the journal too: about 1 us (a ~500-byte record, one hash, one table lookup), once per pipeline call that builds.
// Programs are recorded by the saver thread (drain_new_programs) or by the builder that translates one first,
// before the title's bytes are freed; the title's thread only adds the program to a list.
// A pipeline with a verdict decided at creation (stream output, mesh stages) or without a usable root signature is
// not recorded: the warm-up would build nothing for it.
struct JStage {
    uint64_t a, b;
    uint32_t kind, stage;   // kind: 0 none, 1 program, 3 host bytecode
};
struct JGraphics {
    uint32_t version, inputs;
    uint64_t root;
    JStage stage[5];
    host::D3D12_BLEND_DESC blend;
    UINT sample_mask;
    host::D3D12_RASTERIZER_DESC raster;
    host::D3D12_DEPTH_STENCIL_DESC1 depth;
    uint32_t strip, topology;
    host::D3D12_RT_FORMAT_ARRAY targets;
    uint32_t depth_format;
    host::DXGI_SAMPLE_DESC sample;
    uint32_t rect, reserved;
};
struct JInput {
    host::D3D12_INPUT_ELEMENT_DESC e;   // SemanticName null; the name follows (name_bytes, padded to 8)
    uint32_t name_bytes, reserved;
};
struct JCompute {
    uint32_t version, reserved;
    uint64_t root;
    JStage cs;
};
// BLOB records: { kind (1 container program, 2 offline program, 3 host bytecode), stage, code bytes, metadata bytes }
// then the bytes (an offline program: code, metadata, packet).
struct JBlobHead {
    uint32_t kind, stage, code_size, meta_size;
};

std::atomic<uint64_t> g_journaled_pipelines;

bool journal_on() {
    static const bool on = [] {
        wchar_t value[4];
        return GetEnvironmentVariableW(L"XL_PIPELINE_JOURNAL", value, 4) && value[0] == L'1';  // off by default
    }();
    return on;
}

// On the pool thread that translates a program first (xs_translate.cpp), while its bytes are held.
void journal_program(const xsb::Program* p) {
    if (!journal_on()) return;
    pcache::Name key;
    memcpy(&key, p->key, 16);
    const JBlobHead head{p->offline ? 2u : 1u, p->stage, p->code_size, p->meta_size};
    const void* parts[2] = {&head, p->input};
    const size_t sizes[2] = {sizeof head, p->input_size};
    pcache::journal_add(pcache::kRecordBlob, key, parts, sizes, 2);
}

JStage journal_stage(const ShaderRef& ref, uint32_t stage) {
    JStage j{};
    j.stage = stage;
    if (ref.program) {
        memcpy(&j.a, ref.program->key, 16);
        j.kind = 1;
    } else if (ref.host_code) {
        const pcache::Name key = pcache::blob_key(ref.host_code, ref.host_size);
        j.a = key.a;
        j.b = key.b;
        j.kind = 3;
        if (!pcache::journal_has(key)) {
            const JBlobHead head{3, stage, (uint32_t)ref.host_size, 0};
            const void* parts[2] = {&head, ref.host_code};
            const size_t sizes[2] = {sizeof head, ref.host_size};
            pcache::journal_add(pcache::kRecordBlob, key, parts, sizes, 2);
        }
    }
    return j;
}

void journal_record(uint16_t type, const std::vector<uint8_t>& payload) {
    pcache::Name key = pcache::blob_key(payload.data(), payload.size());
    pcache::fold(key, type);
    const void* parts[1] = {payload.data()};
    const size_t sizes[1] = {payload.size()};
    g_journaled_pipelines += pcache::journal_add(type, key, parts, sizes, 1);
}

void journal_graphics(const GraphicsBuild* b) {
    if (!journal_on() || b->verdict || !b->root || b->root->verdict) return;
    JGraphics j;
    memset(&j, 0, sizeof j);   // padding too: the record's name is a hash of these bytes
    j.version = 1;
    j.inputs = (uint32_t)b->input.size();
    j.root = b->root->key;
    for (int i = 0; i < 5; i++) j.stage[i] = journal_stage(b->stage[i], (uint32_t)i);
    j.blend = b->blend;
    j.sample_mask = b->sample_mask;
    j.raster = b->raster;
    j.depth = b->depth;
    j.strip = (uint32_t)b->strip;
    j.topology = (uint32_t)b->topology;
    j.targets = b->targets;
    j.depth_format = (uint32_t)b->depth_format;
    j.sample = b->sample;
    j.rect = b->rect;
    std::vector<uint8_t> out((const uint8_t*)&j, (const uint8_t*)&j + sizeof j);
    for (size_t i = 0; i < b->input.size(); i++) {
        JInput in;
        memset(&in, 0, sizeof in);
        in.e = b->input[i];
        in.e.SemanticName = nullptr;
        in.name_bytes = (uint32_t)b->names[i].size();
        out.insert(out.end(), (const uint8_t*)&in, (const uint8_t*)&in + sizeof in);
        out.insert(out.end(), b->names[i].begin(), b->names[i].end());
        out.resize((out.size() + 7) & ~(size_t)7);
    }
    journal_record(pcache::kRecordGraphics, out);
}

// The title's offline graphics pipelines (25,450 in this title) as the title gave them: the root signature by
// key, the state packet, the pipeline's metadata and each stage's code and metadata as BLOB records of kind 4 (the
// title's bytes, named by their hash). On the title's thread (the bytes are only lent for the call): a hash per
// part, and a copy only of parts the journal has not seen. Replayed by the warm-up through
// pipeline_offline_graphics, so whatever builds offline graphics pipelines then builds these.
struct JOfflineGraphics {
    uint32_t version, reserved;
    uint64_t root;
    JStage packet, meta;
    JStage code[7], code_meta[7];   // PS, VS, GS, ES, HS, LS, FS
};
std::atomic<uint64_t> g_journal_offline_ticks;

JStage journal_bytes(const void* bytes, size_t size, uint32_t part) {
    JStage j{};
    j.stage = part;
    if (!bytes || !size) return j;
    const pcache::Name key = pcache::blob_key(bytes, size);
    j.a = key.a;
    j.b = key.b;
    j.kind = 4;
    const JBlobHead head{4, part, (uint32_t)size, 0};   // copied only when the journal has not seen the key
    const void* parts[2] = {&head, bytes};
    const size_t sizes[2] = {sizeof head, size};
    pcache::journal_add(pcache::kRecordBlob, key, parts, sizes, 2);
    return j;
}

void journal_offline_graphics(const D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE* s) {
    if (!journal_on() || !s || !s->pRootSignature) return;
    const RootSignature* root = static_cast<const RootSignature*>(s->pRootSignature);
    if (root->verdict) return;
    const uint64_t from = __rdtsc();
    JOfflineGraphics j;
    memset(&j, 0, sizeof j);
    j.version = 1;
    j.root = root->key;
    j.packet = journal_bytes(s->pPacket, s->PacketSize, 100);
    j.meta = journal_bytes(s->pMetaData, s->MetaDataSize, 101);
    const D3D12XBOX_DESERIALIZE_SHADER* stages[7] = {&s->PS, &s->VS, &s->GS, &s->ES, &s->HS, &s->LS, &s->FS};
    for (int i = 0; i < 7; i++) {
        j.code[i] = journal_bytes(stages[i]->pGpuInstructions, stages[i]->GpuInstructionsSize, (uint32_t)i);
        j.code_meta[i] = journal_bytes(stages[i]->pMetaData, stages[i]->MetaDataSize, 10u + i);
    }
    std::vector<uint8_t> out((const uint8_t*)&j, (const uint8_t*)&j + sizeof j);
    journal_record(pcache::kRecordOfflineGraphics, out);
    g_journal_offline_ticks += __rdtsc() - from;
}

void journal_compute(const ComputeBuild* b) {
    if (!journal_on() || !b->root || b->root->verdict || (!b->cs.program && !b->cs.host_code)) return;
    JCompute j;
    memset(&j, 0, sizeof j);
    j.version = 1;
    j.root = b->root->key;
    j.cs = journal_stage(b->cs, (uint32_t)Stage::Compute);
    std::vector<uint8_t> out((const uint8_t*)&j, (const uint8_t*)&j + sizeof j);
    journal_record(pcache::kRecordCompute, out);
}
}  // namespace

// XL_RECT_GS=0: rectangles drawn as the triangle of their three vertices (the negative control of xstest's check).
bool pipeline_rect_gs() {
    static const bool rect_gs = [] {
        wchar_t value[4];
        return !(GetEnvironmentVariableW(L"XL_RECT_GS", value, 4) && value[0] == L'0');
    }();
    return rect_gs;
}

namespace {
uint64_t stage_root_params(const ShaderRef& ref);   // below
// (translator 132) the root views a translated stage routes past their run (Binding::root_far), by title parameter
uint64_t stage_root_far(const ShaderRef& ref) {
    const auto* r = ref.program ? static_cast<const xs::Reflection*>(ref.program->reflection) : nullptr;
    uint64_t routed = 0;
    if (r)
        for (const xs::Binding& b : r->bindings)
            if (b.root_type == 1 && b.root_far == xs::RootFarRouted) routed |= b.root_param < 64 ? 1ull << b.root_param : ~0ull;
    return routed;
}

void graphics_end(Pipeline* p, GraphicsBuild* b, host::ID3D12PipelineState* h, uint16_t verdict, uint64_t from,
                  bool reused = false) {
    for (auto& s : b->stage) {
        release_ref(s);
    }
    if (b->root) {
        b->root->m_pFunction->Release(b->root);
    }
    delete b;
    if (reused) pipeline_finish_cached_replay(p);
    else pipeline_finish(p, h, verdict);
    g_build_ticks += __rdtsc() - from;
    p->m_pFunction->Release(p);
}

void graphics_done(Pipeline* p, HRESULT hr, void* context) {
    GraphicsBuild* b = (GraphicsBuild*)context;
    if (hr == kCachedReplay) {
        graphics_end(p, b, nullptr, 0, b->from, true);
        return;
    }
    const bool mesh = b->mesh_out;
    host::ID3D12PipelineState* h = SUCCEEDED(hr) ? p->h : nullptr;
    uint16_t verdict = 0;
    p->mesh = mesh && h;
    static std::atomic<long> said;
    if (SUCCEEDED(hr) && said.fetch_add(1) < 24) {
        auto key = [](const ShaderRef& r) {
            return r.program ? *(const uint64_t*)r.program->key : r.host_code ? 0x40C7ull : 0ull;
        };
        xl::log("d3d12_xs: graphics pipeline %p real: %s %016llx pixel %016llx, %zu inputs, %u targets (formats %d "
                "%d), depth format %d (test %d write %d), blend %d, cull %d, topology type %d%s, pixel flags %#x",
                p, mesh ? "mesh" : "vertex", key(b->stage[mesh ? (int)Stage::Mesh : 0]), key(b->stage[1]), b->input.size(),
                b->targets.NumRenderTargets, (int)b->targets.RTFormats[0], (int)b->targets.RTFormats[1],
                (int)b->depth_format, (int)b->depth.DepthEnable, (int)b->depth.DepthWriteMask,
                (int)b->blend.RenderTarget[0].BlendEnable, (int)b->raster.CullMode, (int)b->topology,
                b->rect ? " (rectangles)" : "", b->flags_out);
    }
    if (FAILED(hr)) {
        h = nullptr;
        static std::atomic<long> refused;
        if (refused.fetch_add(1) < 8) {
            xl::log("d3d12_xs: the host refused a graphics pipeline (%#lx): %zu inputs, %u targets (format %d), depth "
                    "format %d, topology type %d%s",
                    hr, b->input.size(), b->targets.NumRenderTargets, (int)b->targets.RTFormats[0], (int)b->depth_format,
                    (int)b->topology, b->rect ? ", rectangles" : "");
        }
        verdict = g_v_host_refused;
        static std::atomic<long> described;
        if (described.fetch_add(1) < 4) {
            char program[1200], root[1600];
            xsb::describe_root_signature(b->root->key, root, sizeof root);
            xl::log("d3d12_xs: (refused graphics pipeline) root signature %s", root);
            for (int i = 0; i < 2; i++) {
                if (b->stage[i].program) {
                    xsb::describe_program(b->stage[i].program, program, sizeof program);
                    xl::log("d3d12_xs: (refused graphics pipeline) %s program %s", i ? "pixel" : "vertex", program);
                }
            }
        }
    }
    graphics_end(p, b, h, verdict, b->from);
}

void build_graphics(void* arg) {
    Pipeline* p = (Pipeline*)arg;
    GraphicsBuild* b = (GraphicsBuild*)p->build;
    const uint64_t from = __rdtsc();
    uint16_t verdict = b->verdict;
    if (!verdict && (!b->root || b->root->verdict)) {
        verdict = g_v_no_root;
    }
    host::D3D12_SHADER_BYTECODE code[8]{};
    uint8_t flags = 0;
    for (int i = 0; i < 8 && !verdict; i++) {
        stage_code(b->stage[i], &code[i], &flags, &verdict);
    }
    p->global_window = (flags & xsb::kGlobalWindow) != 0;
    p->heap_index = (flags & xsb::kResourceHeap) != 0;
    // A mesh pipeline (the stream form with MS, and AS): no vertex fetch, no input assembler.
    const bool mesh = code[(int)Stage::Mesh].pShaderBytecode != nullptr;
    if (!verdict && mesh && (code[0].pShaderBytecode || code[2].pShaderBytecode || code[3].pShaderBytecode ||
                             code[4].pShaderBytecode)) {
        verdict = g_v_mesh_vertex;
    }
    if (!verdict && !mesh && !code[0].pShaderBytecode) {
        verdict = g_v_stages;
    }
    if (!verdict) {
        verdict = pipeline_heap_check(flags, b->root);
    }
    if (!verdict) {   // (translator 132)
        uint64_t routed = 0;
        for (int i = 0; i < 8; i++) routed |= stage_root_far(b->stage[i]);
        verdict = root_far_check(routed, b->root, false);
    }
    std::vector<ImmediateSampler> samplers;
    std::vector<xsb::TypedViewWord> typed_views;
    if (code[1].pShaderBytecode && rtv_converts(b->targets, b->blend)) p->conversion_gaps |= 8;
    pcache::Name sampler_key{b->root ? b->root->key : 0, 0};
    {
        // eitaint: the buffer UAVs the stages write (known only when every stage with code has a reflection)
        bool all = true;
        TaintWrites taint{};
        for (int i = 0; i < 8; i++) {
            if (b->stage[i].program && b->stage[i].program->reflection) taint_writes_note(&taint, b->stage[i].program->reflection);
            else if (code[i].pShaderBytecode) all = false;
        }
        if (!all) taint.known = 0;
        taint_publish(&p->taint, taint);   // (audit S3: `known` last)
    }
    for (int i = 0; i < 8 && !verdict; i++) {
        if (b->stage[i].program) {
            pcache::fold(sampler_key, i);
            pcache::fold_bytes(sampler_key, b->stage[i].program->key, sizeof b->stage[i].program->key);
            verdict = gfxpipe_program_check(b->stage[i].program, b->root, samplers);
            if (const auto* reflection = static_cast<const xs::Reflection*>(b->stage[i].program->reflection)) {
                p->typed_unresolved |= xsb::add_typed_views(typed_views, *reflection);
                p->conversion_gaps |= xsb::conversion_gaps(*reflection);
            }
        }
    }
    // channel-class twins of graphics stages (translator 106): each stage's numbering checked against the pipeline's
    // merged words (the program's own words were checked when it was translated)
    for (int i = 0; i < 8 && !verdict; i++) {
        const auto* reflection = b->stage[i].program ? static_cast<const xs::Reflection*>(b->stage[i].program->reflection) : nullptr;
        if (!reflection) continue;
        uint32_t twins = 0;
        if (const char* why = xsb::check_twins(typed_views, *reflection, &twins)) verdict = xsb::verdict(why);
        p->channel_classes |= twins != 0;
    }
    if (!verdict) verdict = gfxpipe_sampler_block(b->root, samplers, &p->sampler_block, sampler_key.a);
    if (!verdict && b->rect && !mesh && pipeline_rect_gs()) {
        // The console's rectangles: a geometry stage of ours behind the vertex program completes each (see
        // rect_geometry in xs_translate.cpp).
        if (code[2].pShaderBytecode) {
            verdict = g_v_rect_gs;
        } else {
            uint32_t size = 0;
            const uint8_t* gs = xsb::rect_geometry(code[0].pShaderBytecode, code[0].BytecodeLength, &size, &verdict);
            code[2] = {gs, size};
            p->rect = gs != nullptr;
            g_rect_pipelines += gs != nullptr;
        }
    }
    if (!verdict) {
        Writer w;
        pcache::Name name{0x6772617068696373ull, 0x7069706531ull};   // "graphics", "pipe1": the layer's naming rule
        pcache::fold(name, b->root->host_key);
        w.put<host::ID3D12RootSignature*>(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, b->root->h);
        static const UINT kinds[8] = {host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS,
                                      host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS,
                                      host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS, host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS,
                                      host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS};
        for (int i = 0; i < 8; i++) {
            if (code[i].pShaderBytecode) {
                w.put(kinds[i], code[i]);
                pcache::fold(name, kinds[i]);
                pcache::fold_shader(name, code[i].pShaderBytecode, code[i].BytecodeLength);
            }
        }
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, b->blend);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, b->sample_mask);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, b->raster);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, b->depth);
        if (!mesh) {
            w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT,
                  host::D3D12_INPUT_LAYOUT_DESC{b->input.data(), (UINT)b->input.size()});
            w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE, b->strip);
            w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, b->topology);
        }
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, b->targets);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, b->depth_format);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, b->sample);
        // every state field by value (the input layout without its name pointers, the names by their text)
        pcache::fold_bytes(name, &b->blend, sizeof b->blend);
        pcache::fold(name, b->sample_mask);
        pcache::fold_bytes(name, &b->raster, sizeof b->raster);
        pcache::fold_bytes(name, &b->depth, sizeof b->depth);
        pcache::fold(name, mesh ? 0x6d657368ull : ((uint64_t)b->strip << 32) | (uint64_t)b->topology);
        pcache::fold_bytes(name, &b->targets, sizeof b->targets);
        pcache::fold(name, ((uint64_t)b->depth_format << 40) | ((uint64_t)b->sample.Count << 20) | b->sample.Quality);
        for (size_t i = 0; i < b->input.size() && !mesh; i++) {
            host::D3D12_INPUT_ELEMENT_DESC e = b->input[i];
            pcache::fold_bytes(name, b->names[i].data(), b->names[i].size());
            e.SemanticName = nullptr;
            pcache::fold_bytes(name, &e, sizeof e);
        }
        CompileNote note{};
        uint64_t params_read = 0;   // every stage's, stored once (before the pipeline is published)
        for (int i = 0; i < 8; i++) params_read |= stage_root_params(b->stage[i]);
        p->root_params_read = params_read;
        uint64_t routed = 0;   // (rootfar2)
        for (int i = 0; i < 8; i++) routed |= stage_root_far(b->stage[i]);
        p->root_far_routed = routed;
        if (!typed_views.empty()) {
            auto* words = new xsb::TypedViewWord[typed_views.size()];
            std::copy(typed_views.begin(), typed_views.end(), words);
            p->typed_views = words;
            p->typed_view_words = (uint32_t)typed_views.size();
            p->typed_views_owned = true;
        }
        const ShaderRef& first = b->stage[mesh ? (int)Stage::Mesh : 0];
        note.key = first.program ? *(const uint64_t*)first.program->key : 0;
        p->graphics_key = note.key;
        note.dxil[0] = (uint32_t)code[mesh ? (int)Stage::Mesh : 0].BytecodeLength;
        note.dxil[1] = (uint32_t)code[1].BytecodeLength;
        note.dxil[2] = (uint32_t)code[2].BytecodeLength;
        b->mesh_out = mesh;
        b->flags_out = flags;
        b->from = from;
        pipeline_host_async(p, w, name, b->root, false, note, graphics_done, b);
        return;
    }
    graphics_end(p, b, nullptr, verdict, from);
}

void compute_end(Pipeline* p, ComputeBuild* b, host::ID3D12PipelineState* h, uint16_t verdict, uint64_t from,
                 bool reused = false);
void compute_done(Pipeline* p, HRESULT hr, void* context) {
    ComputeBuild* b = (ComputeBuild*)context;
    if (SUCCEEDED(hr)) {
        compute_end(p, b, p->h, 0, b->from, hr == kCachedReplay);
        return;
    }
    if (hr == pcache::kKnownCompilerOverBudget) {
        static const uint16_t over_budget = xsb::verdict("compute PSO skipped after host compiler exceeded its memory budget");
        compute_end(p, b, nullptr, over_budget, b->from);
        return;
    }
    static std::atomic<long> said;
    if (said.fetch_add(1) < 6 && b->cs.program) {
        char program[1200], root[1600];
        xsb::describe_program(b->cs.program, program, sizeof program);
        xsb::describe_root_signature(b->root->key, root, sizeof root);
        xl::log("d3d12_xs: the host refused a compute pipeline%s (%#lx), program %016llx: %s | root signature %s",
                b->cs.program->offline ? " (offline)" : "", hr, p->key, program, root);
    }
    compute_end(p, b, nullptr, g_v_host_refused, b->from);
}

std::atomic<uint64_t> g_compute_phase[3];   // entered, program resolved, finished
void compute_end(Pipeline* p, ComputeBuild* b, host::ID3D12PipelineState* h, uint16_t verdict, uint64_t from, bool reused) {
    g_compute_phase[2]++;
    release_ref(b->cs);
    if (b->root) {
        b->root->m_pFunction->Release(b->root);
    }
    delete b;
    if (reused) pipeline_finish_cached_replay(p);
    else pipeline_finish(p, h, verdict);
    g_build_ticks += __rdtsc() - from;
    p->m_pFunction->Release(p);
}

// The group size of host DXIL passed through (test titles): the container's PSV0 part, whose runtime info from
// version 2 on (48 bytes and more) ends in NumThreadsX/Y/Z at byte 36.
bool host_dxil_threads(const uint8_t* code, size_t size, uint32_t out[3]) {
    if (!code || size < 32 || memcmp(code, "DXBC", 4)) {
        return false;
    }
    const uint32_t parts = *(const uint32_t*)(code + 28);
    for (uint32_t i = 0; i < parts && 32 + 4 * (size_t)i + 4 <= size; i++) {
        const uint32_t at = *(const uint32_t*)(code + 32 + 4 * (size_t)i);
        if ((size_t)at + 12 > size || memcmp(code + at, "PSV0", 4)) {
            continue;
        }
        const uint32_t part = *(const uint32_t*)(code + at + 4), info = *(const uint32_t*)(code + at + 8);
        if (info < 48 || part < 4 + info || (size_t)at + 12 + 48 > size) {
            return false;
        }
        memcpy(out, code + at + 12 + 36, 12);
        return out[0] && out[1] && out[2];
    }
    return false;
}

// The root parameters a stage reads (Pipeline::root_params_read): a translated program's reflection names them; host
// DXIL (passed through: the harnesses') declares parameter i at space 100 + i (src\shader\xs_rootsig.h), and its PSV0
// part lists the resources the code uses (DXC drops unused ones). ~0: not known.
uint64_t stage_root_params(const ShaderRef& ref) {
    if (ref.program) {
        const auto* r = static_cast<const xs::Reflection*>(ref.program->reflection);
        if (!r) return ~0ull;
        uint64_t read = 0;
        for (const xs::Binding& b : r->bindings) {
            if (b.root_type == 0 || b.root_type == 1 || b.root_type == 3) {
                read |= b.root_param < 64 ? 1ull << b.root_param : ~0ull;
            }
        }
        return read;
    }
    const uint8_t* code = ref.host_code;
    const size_t size = ref.host_size;
    if (!code) return 0;   // no stage
    if (size < 32 || memcmp(code, "DXBC", 4)) return ~0ull;
    const uint32_t parts = *(const uint32_t*)(code + 28);
    for (uint32_t i = 0; i < parts && 32 + 4 * (size_t)i + 4 <= size; i++) {
        const uint32_t at = *(const uint32_t*)(code + 32 + 4 * (size_t)i);
        if ((size_t)at + 12 > size || memcmp(code + at, "PSV0", 4)) continue;
        const size_t end = (size_t)at + 8 + *(const uint32_t*)(code + at + 4);
        const size_t info = *(const uint32_t*)(code + at + 8);
        size_t q = (size_t)at + 12 + info;
        if (end > size || q + 4 > end) return ~0ull;
        const uint32_t count = *(const uint32_t*)(code + q);
        if (!count) return 0;
        if (q + 8 > end) return ~0ull;
        const uint32_t stride = *(const uint32_t*)(code + q + 4);
        q += 8;
        if (stride < 16 || q + (size_t)count * stride > end) return ~0ull;
        uint64_t read = 0;
        for (uint32_t k = 0; k < count; k++, q += stride) {
            const uint32_t space = *(const uint32_t*)(code + q + 4);
            if (space >= 100 && space < 164) read |= 1ull << (space - 100);
            else return ~0ull;   // not the binding rule: not known
        }
        return read;
    }
    return ~0ull;
}

void build_compute(void* arg) {
    Pipeline* p = (Pipeline*)arg;
    ComputeBuild* b = (ComputeBuild*)p->build;
    g_compute_phase[0]++;
    static std::atomic<long> traced;
    const bool trace = GetEnvironmentVariableW(L"XL_GFXPIPE_TRACE", nullptr, 0) && traced.fetch_add(1) < 400;
    if (trace) {
        xl::log("d3d12_xs compute build starts: %p program %016llx (thread %lu)", p,
                b->cs.program ? *(const unsigned long long*)b->cs.program->key : 0ull, GetCurrentThreadId());
    }
    const uint64_t from = __rdtsc();
    uint16_t verdict = !b->root || b->root->verdict ? g_v_no_root : 0;
    host::D3D12_SHADER_BYTECODE code{};
    uint8_t flags = 0;
    if (!verdict) {
        stage_code(b->cs, &code, &flags, &verdict);
    }
    if (b->cs.program) {   // (eitaint; also for a stand-in; audit S3: built here, published with `known` last)
        TaintWrites taint{};
        taint_writes_note(&taint, b->cs.program->reflection);
        taint_publish(&p->taint, taint);
    }
    if (!verdict && b->cs.program) {
        const uint16_t slow[] = {0, g_v_slow_volume, g_v_slow_workgroup, g_v_slow_lighting};
        const uint64_t key = *(const uint64_t*)b->cs.program->key;
        const auto* reflection = static_cast<const xs::Reflection*>(b->cs.program->reflection);
        const bool lane = reflection && reflection->model == xs::Model::Lane;
        verdict = slow[slow_compute_program(flags, key)];
        if (!verdict)
            if (const char* reason = untimed_provenance_wave(flags, key, lane)) verdict = xsb::verdict(reason);
        if (!verdict && (key == 0x6dcac2e79d7af95dull || key == 0xb1e76d7b4d34c61full)) {
            // The FP16 cross-lane reduction is timed with its exact paired DXIL
            // and the title's maximum observed 122 groups. This cold check
            // also rejects a stale exploratory cache or a changed compiler.
            const auto digest = pcache::blob_key(b->cs.program->dxil, b->cs.program->size);
            wchar_t off[4];
            const bool disabled = GetEnvironmentVariableW(L"XL_DPP_F16_TIMED", off, 4) == 1 && off[0] == L'0';
            if (disabled || key != 0x6dcac2e79d7af95dull || !reflection || reflection->model != xs::Model::Paired ||
                digest.a != 0x917a1260c5ac5c41ull || digest.b != 0x88271ad9ec658e54ull) {
                verdict = xsb::verdict("FP16 DPP compute: no measured paired DXIL (XL_DPP_F16_TIMED=0 disables it)", key);
            } else {
                xl::log("d3d12_xs: FP16 DPP compute %016llx admitted with its measured paired DXIL", key);
            }
        }
    }
    p->global_window = (flags & xsb::kGlobalWindow) != 0;
    p->heap_index = (flags & xsb::kResourceHeap) != 0;
    g_compute_phase[1]++;
    if (trace) {
        xl::log("d3d12_xs compute build resolved: %p verdict %u (thread %lu)", p, verdict, GetCurrentThreadId());
    }
    if (!verdict) {
        verdict = pipeline_heap_check(flags, b->root);
    }
    if (!verdict) verdict = root_far_check(stage_root_far(b->cs), b->root, true);   // (translator 132)
    if (!verdict && b->cs.program && b->cs.program->channel_classes && b->root->class_param == 0xff) {
        // channel classes (translator 60) need the derived signature's constant: no root dword was left for it
        static const uint16_t no_dword = xsb::verdict("channel-class reads need a spare root dword in the host root signature");
        verdict = no_dword;
    }
    if (!verdict && b->cs.program) {
        std::vector<ImmediateSampler> samplers;
        verdict = gfxpipe_program_check(b->cs.program, b->root, samplers, p);
        if (!verdict) {
            uint64_t key[2];
            memcpy(key, b->cs.program->key, sizeof key);
            if (unmeasured_wave_program(key[0], key[1]) && !unmeasured_allowed()) {
                static const uint16_t unmeasured = xsb::verdict("software-wave GPU time per dispatch not measured yet", key[0]);
                verdict = unmeasured;
            }
        }
        if (!verdict) verdict = gfxpipe_sampler_block(b->root, samplers, &p->sampler_block, *(const uint64_t*)b->cs.program->key, true);
    }
    uint32_t threads[3];
    if (!verdict && (xsb::program_threads(b->cs.program, threads) ||
                     host_dxil_threads(b->cs.host_code, b->cs.host_size, threads))) {
        // DispatchX with thread dimensions divides by it (xs_list.cpp); written before the pipeline is published.
        for (int i = 0; i < 3; i++) {
            p->threads[i] = (uint16_t)(threads[i] < 0xFFFF ? threads[i] : 0xFFFF);
        }
    }
    if (!verdict && code.pShaderBytecode) {
        Writer w;
        w.put<host::ID3D12RootSignature*>(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, b->root->h);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, code);
        pcache::Name name{0x636f6d70757465ull, 0x7069706531ull};   // "compute", "pipe1"
        pcache::fold(name, b->root->host_key);
        pcache::fold_shader(name, code.pShaderBytecode, code.BytecodeLength);
        CompileNote note{};
        // (pipeline->key was set in pipeline_hand_out before the job ran: hdrfix; the device-loss journal names it)
        note.key = p->key;
        p->root_params_read = stage_root_params(b->cs);   // (before the pipeline is published)
        p->root_far_routed = stage_root_far(b->cs);          // (rootfar2)
        if (b->cs.program) {
            p->typed_views = b->cs.program->typed_views.data();
            p->typed_view_words = (uint32_t)b->cs.program->typed_views.size();
            p->conversion_gaps = b->cs.program->conversion_gaps;
            p->channel_classes = b->cs.program->channel_classes;
            p->typed_unresolved = b->cs.program->typed_unresolved;
        }
        if ((p->raw_uav_count || g_dred_markers || g_world_profile || framedump_on()) && b->cs.program)
            p->dred_reflection = b->cs.program->reflection;
        note.dxil[0] = (uint32_t)code.BytecodeLength;
        note.kind = 1;
        b->from = from;
        pipeline_host_async(p, w, name, b->root, true, note, compute_done, b);
        return;
    }
    compute_end(p, b, nullptr, verdict, from);
}

}  // namespace

HRESULT pipeline_hand_out(Pipeline* pipeline, void (*builder)(void*), REFIID iid, void** out) {
    if (builder == build_graphics) {
        journal_graphics((const GraphicsBuild*)pipeline->build);
    } else if (builder == build_compute) {
        const auto* compute = static_cast<const ComputeBuild*>(pipeline->build);
        if (compute->cs.program) {
            memcpy(&pipeline->key, compute->cs.program->key, sizeof pipeline->key);
        }
        journal_compute(compute);
    }   // offline graphics pipelines (xs_gfxpipe.cpp) are journaled by pipeline_offline_graphics
    job_group_join(pipeline);                  // (offline graphics pipelines join no group: the title's own form)
    pipeline->m_pFunction->AddRef(pipeline);   // the builder's reference
    xsb::submit(builder, pipeline);
    if (!out) {
        pipeline->m_pFunction->Release(pipeline);
        return S_FALSE;
    }
    HRESULT hr = pipeline->m_pFunction->QueryInterface(pipeline, iid, out);
    pipeline->m_pFunction->Release(pipeline);
    return hr;
}

RootSignature* pipeline_root_ref(ID3D12RootSignature* root) {
    if (root) {
        root->m_pFunction->AddRef(root);
    }
    return static_cast<RootSignature*>(root);
}

host::D3D12_PRIMITIVE_TOPOLOGY_TYPE pipeline_topology(unsigned type, bool* rect, bool* quad) {
    *rect = *quad = false;
    if (type == D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_RECT) {
        *rect = true;
        return host::D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
    if (type == D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_QUAD) {
        *quad = true;   // TODO: quads as two triangles each (a geometry stage like the rectangles')
        return host::D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
    return (host::D3D12_PRIMITIVE_TOPOLOGY_TYPE)type;
}

namespace {

void input_layout(GraphicsBuild* b, const D3D12_INPUT_LAYOUT_DESC& layout) {
    static_assert(sizeof(D3D12_INPUT_ELEMENT_DESC) == sizeof(host::D3D12_INPUT_ELEMENT_DESC));
    b->input.resize(layout.NumElements);
    b->names.resize(layout.NumElements);
    for (UINT i = 0; i < layout.NumElements; i++) {
        memcpy(&b->input[i], &layout.pInputElementDescs[i], sizeof b->input[i]);
        b->names[i] = layout.pInputElementDescs[i].SemanticName ? layout.pInputElementDescs[i].SemanticName : "";
        b->input[i].Format = host_format(layout.pInputElementDescs[i].Format);
    }
    for (UINT i = 0; i < layout.NumElements; i++) {
        b->input[i].SemanticName = b->names[i].c_str();   // the strings no longer move
    }
}

void topology_type(GraphicsBuild* b, unsigned type) {
    bool quad = false;
    b->topology = pipeline_topology(type, &b->rect, &quad);
    g_quad_pipelines += quad;
}

void depth1_from(host::D3D12_DEPTH_STENCIL_DESC1* out, const D3D12_DEPTH_STENCIL_DESC& in) {
    static_assert(sizeof(D3D12_DEPTH_STENCIL_DESC) == sizeof(host::D3D12_DEPTH_STENCIL_DESC));
    memcpy(out, &in, sizeof in);   // DESC1 is DESC followed by the depth-bounds switch
    out->DepthBoundsTestEnable = FALSE;
}

}  // namespace

// ---- the title's calls --------------------------------------------------------------------------------------------
// A shader compiled with a depth contract cannot be reused after an explicit
// override without translating a distinct pixel stage. Defaults keep the baked state.
const char* pixel_depth_override(const D3D12XBOX_PIXEL_SHADER_OPTIONS_DESC& o) {
    if (!pixel_depth_enabled()) return nullptr;
    if (o.DepthBeforeShader) return "pixel option DepthBeforeShader requires a shader variant";
    if (o.ConservativeZExport) return "pixel option ConservativeZExport requires a shader variant";
    if (o.ExecOnHierFail) return "pixel option ExecOnHierFail requires a shader variant";
    if (o.ExecOnNoop) return "pixel option ExecOnNoop requires a shader variant";
    if (o.TexKill) return "pixel option TexKill requires a shader variant";
    if (o.ZOrder) return "pixel option ZOrder requires a shader variant";
    return nullptr;
}

HRESULT pipeline_create_graphics(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID iid, void** out, const char* refusal) {
    if (!desc || !out) {
        return E_INVALIDARG;
    }
    pipeline_verdicts_init();
    g_made[0]++;
    GraphicsBuild* b = new GraphicsBuild();
    if (refusal) b->verdict = xsb::verdict(refusal);
    b->root = pipeline_root_ref(desc->pRootSignature);
    const D3D12_SHADER_BYTECODE* stages[5] = {&desc->VS, &desc->PS, &desc->GS, &desc->HS, &desc->DS};
    for (int i = 0; i < 5; i++) {
        if (stages[i]->pShaderBytecode && stages[i]->BytecodeLength) {
            b->stage[i] = shader_ref((Stage)i, stages[i]->pShaderBytecode, stages[i]->BytecodeLength);
        }
    }
    static_assert(sizeof(D3D12_BLEND_DESC) == sizeof(host::D3D12_BLEND_DESC));
    static_assert(sizeof(D3D12_RASTERIZER_DESC) == sizeof(host::D3D12_RASTERIZER_DESC));
    memcpy(&b->blend, &desc->BlendState, sizeof b->blend);
    b->sample_mask = desc->SampleMask;
    memcpy(&b->raster, &desc->RasterizerState, sizeof b->raster);
    depth1_from(&b->depth, desc->DepthStencilState);
    input_layout(b, desc->InputLayout);
    b->strip = (host::D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)desc->IBStripCutValue;
    topology_type(b, (unsigned)desc->PrimitiveTopologyType);
    b->targets.NumRenderTargets = desc->NumRenderTargets;
    for (UINT i = 0; i < 8; i++) {
        b->targets.RTFormats[i] = host_format(desc->RTVFormats[i]);
    }
    b->depth_format = host_format(desc->DSVFormat);
    b->d16s8 = (unsigned)desc->DSVFormat == kD16S8;
    d16s8_stencil_check(b);
    b->sample = {desc->SampleDesc.Count ? desc->SampleDesc.Count : 1, desc->SampleDesc.Quality};
    if (desc->StreamOutput.NumEntries) {
        b->verdict = g_v_stream_output;
    }
    return pipeline_hand_out(pipeline_record(false, b), build_graphics, iid, out);
}

HRESULT pipeline_create_compute(const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID iid, void** out) {
    if (!desc || !out) {
        return E_INVALIDARG;
    }
    pipeline_verdicts_init();
    g_made[1]++;
    ComputeBuild* b = new ComputeBuild();
    b->root = pipeline_root_ref(desc->pRootSignature);
    if (desc->CS.pShaderBytecode && desc->CS.BytecodeLength) {
        b->cs = shader_ref(Stage::Compute, desc->CS.pShaderBytecode, desc->CS.BytecodeLength);
    }
    return pipeline_hand_out(pipeline_record(true, b), build_compute, iid, out);
}

// The stream form. The stream is the PC's: { kind, value } pairs, each aligned like a pointer. The kinds the console
// numbers differently are renumbered, and the console's own kinds (shader limits, pixel shader and depth-stencil
// options, tessellation parameters) are left out and counted: they tune the console GPU.
HRESULT pipeline_create_stream(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID iid, void** out) {
    if (!desc || !desc->pPipelineStateSubobjectStream || !out) {
        return E_INVALIDARG;
    }
    pipeline_verdicts_init();
    const uint8_t* at = (const uint8_t*)desc->pPipelineStateSubobjectStream;
    const uint8_t* end = at + desc->SizeInBytes;
    GraphicsBuild* g = new GraphicsBuild();
    ComputeBuild* c = nullptr;
    RootSignature* root = nullptr;
    char kinds[160] = "";
    #define XS_SKIP(T) at += sizeof(Sub<T>)
    while (at + 8 <= end) {
        UINT kind = *(const UINT*)at;
        if (strlen(kinds) < sizeof kinds - 6) {
            sprintf_s(kinds + strlen(kinds), 6, " %u", kind);
        }
        switch (kind) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
            root = static_cast<RootSignature*>(((const Sub<ID3D12RootSignature*>*)at)->value);
            XS_SKIP(ID3D12RootSignature*);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: {
            const Sub<D3D12_SHADER_BYTECODE>* in = (const Sub<D3D12_SHADER_BYTECODE>*)at;
            XS_SKIP(D3D12_SHADER_BYTECODE);
            if (!in->value.pShaderBytecode || !in->value.BytecodeLength) {
                break;
            }
            static const Stage stages[] = {Stage::Vertex, Stage::Vertex, Stage::Pixel, Stage::Domain,
                                           Stage::Hull, Stage::Geometry, Stage::Compute};
            Stage stage = kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS   ? Stage::Mesh
                          : kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS ? Stage::Amplification
                                                                           : stages[kind];
            ShaderRef ref = shader_ref(stage, in->value.pShaderBytecode, in->value.BytecodeLength);
            if (stage == Stage::Compute) {
                if (!c) {
                    c = new ComputeBuild();
                }
                c->cs = ref;
            } else {
                g->stage[(int)stage] = ref;
            }
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
            if (((const Sub<D3D12_STREAM_OUTPUT_DESC>*)at)->value.NumEntries) {
                g->verdict = g_v_stream_output;
            }
            XS_SKIP(D3D12_STREAM_OUTPUT_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
            memcpy(&g->blend, &((const Sub<D3D12_BLEND_DESC>*)at)->value, sizeof g->blend);
            XS_SKIP(D3D12_BLEND_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
            g->sample_mask = ((const Sub<UINT>*)at)->value;
            XS_SKIP(UINT);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
            memcpy(&g->raster, &((const Sub<D3D12_RASTERIZER_DESC>*)at)->value, sizeof g->raster);
            XS_SKIP(D3D12_RASTERIZER_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
            depth1_from(&g->depth, ((const Sub<D3D12_DEPTH_STENCIL_DESC>*)at)->value);
            XS_SKIP(D3D12_DEPTH_STENCIL_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
            static_assert(sizeof(D3D12_DEPTH_STENCIL_DESC1) == sizeof(host::D3D12_DEPTH_STENCIL_DESC1));
            memcpy(&g->depth, &((const Sub<D3D12_DEPTH_STENCIL_DESC1>*)at)->value, sizeof g->depth);
            XS_SKIP(D3D12_DEPTH_STENCIL_DESC1);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
            input_layout(g, ((const Sub<D3D12_INPUT_LAYOUT_DESC>*)at)->value);
            XS_SKIP(D3D12_INPUT_LAYOUT_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
            g->strip = (host::D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)((const Sub<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>*)at)->value;
            XS_SKIP(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
            topology_type(g, (unsigned)((const Sub<D3D12_PRIMITIVE_TOPOLOGY_TYPE>*)at)->value);
            XS_SKIP(D3D12_PRIMITIVE_TOPOLOGY_TYPE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: {
            const Sub<D3D12_RT_FORMAT_ARRAY>* in = (const Sub<D3D12_RT_FORMAT_ARRAY>*)at;
            g->targets.NumRenderTargets = in->value.NumRenderTargets;
            for (UINT i = 0; i < 8; i++) {
                g->targets.RTFormats[i] = host_format(in->value.RTFormats[i]);
            }
            XS_SKIP(D3D12_RT_FORMAT_ARRAY);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
            g->depth_format = host_format(((const Sub<DXGI_FORMAT>*)at)->value);
            g->d16s8 = (unsigned)((const Sub<DXGI_FORMAT>*)at)->value == kD16S8;
            XS_SKIP(DXGI_FORMAT);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: {
            const DXGI_SAMPLE_DESC& s = ((const Sub<DXGI_SAMPLE_DESC>*)at)->value;
            g->sample = {s.Count ? s.Count : 1, s.Quality};
            XS_SKIP(DXGI_SAMPLE_DESC);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: XS_SKIP(UINT); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: XS_SKIP(D3D12_CACHED_PIPELINE_STATE); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: XS_SKIP(D3D12_PIPELINE_STATE_FLAGS); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
            g_console_kinds_left_out++;   // TODO view instancing: not used by this title
            XS_SKIP(D3D12_VIEW_INSTANCING_DESC);
            break;
        case D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_PIXEL_SHADER_OPTIONS:
            if (size_t(end - at) < sizeof(Sub<D3D12XBOX_PIXEL_SHADER_OPTIONS_DESC>)) {
                g->verdict = xsb::verdict("truncated pixel shader options");
                at = end;
                break;
            }
            if (const char* why = pixel_depth_override(((const Sub<D3D12XBOX_PIXEL_SHADER_OPTIONS_DESC>*)at)->value))
                g->verdict = xsb::verdict(why);
            g_console_kinds_left_out++;
            XS_SKIP(D3D12XBOX_PIXEL_SHADER_OPTIONS_DESC);
            break;
        case D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_OPTIONS:
            g_console_kinds_left_out++;
            XS_SKIP(D3D12XBOX_DEPTH_STENCIL_OPTIONS_DESC);
            break;
        case D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_GRAPHICS_SHADER_LIMITS:
            g_console_kinds_left_out++;
            XS_SKIP(D3D12XBOX_GRAPHICS_SHADER_LIMITS_DESC);
            break;
        case D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_TESSELLATION_PARAMETERS:
            g_console_kinds_left_out++;
            XS_SKIP(D3D12XBOX_TESSELLATION_PARAMETERS_DESC);
            break;
        case D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_COMPUTE_SHADER_LIMITS:
            g_console_kinds_left_out++;
            XS_SKIP(D3D12XBOX_COMPUTE_SHADER_LIMITS_DESC);
            break;
        default:
            xl::log("TODO d3d12_xs: CreatePipelineState: sub-object kind %u at offset %zu of %zu is not known (kinds so "
                    "far:%s); the pipeline is not made",
                    kind, (size_t)(at - (const uint8_t*)desc->pPipelineStateSubobjectStream), desc->SizeInBytes, kinds);
            for (auto& s : g->stage) {
                release_ref(s);
            }
            delete g;
            if (c) {
                release_ref(c->cs);
                delete c;
            }
            return E_NOTIMPL;
        }
    }
    #undef XS_SKIP
    uint64_t number = g_made[2].fetch_add(1) + 1;
    if (number <= 8) {
        xl::log("d3d12_xs: CreatePipelineState #%llu (%zu bytes, sub-objects%s): %s pipeline%s, built on the pool",
                number, desc->SizeInBytes, kinds, c ? "compute" : "graphics", g->rect ? " of rectangles" : "");
    }
    if (c) {
        for (auto& s : g->stage) {
            release_ref(s);
        }
        delete g;
        c->root = pipeline_root_ref(root);
        return pipeline_hand_out(pipeline_record(true, c), build_compute, iid, out);
    }
    g->root = pipeline_root_ref(root);
    d16s8_stencil_check(g);
    return pipeline_hand_out(pipeline_record(false, g), build_graphics, iid, out);
}

// Offline compute pipelines: the title's own cache of cooked pipelines. The translator reads code + metadata +
// state packet (xs::translate_offline); the bytes are copied with the program record the first time.
HRESULT pipeline_offline_compute(const D3D12XBOX_DESERIALIZE_COMPUTE_PIPELINE_STATE* state, REFIID iid, void** out) {
    pipeline_verdicts_init();
    g_made[3]++;
    ComputeBuild* b = new ComputeBuild();
    b->root = pipeline_root_ref(state->pRootSignature);
    if (state->CS.pGpuInstructions && state->CS.GpuInstructionsSize) {
        // The title keeps its cooked pipelines in write-combined memory; with that pool in video memory (step B) the
        // hash and the copy below would read it at 0.045 GiB/s (the M1 census caught exactly this read): copied out
        // once with streaming loads first (xs_home.cpp, home::bar_read).
        const void* code = state->CS.pGpuInstructions;
        const void* meta = state->CS.pMetaData;
        const void* packet = state->pPacket;
        static thread_local std::vector<uint8_t> cached;
        const size_t parts[3] = {state->CS.GpuInstructionsSize, meta ? state->CS.MetaDataSize : 0, packet ? state->PacketSize : 0};
        if (home::in_bar(code) || (meta && home::in_bar(meta)) || (packet && home::in_bar(packet))) {
            cached.resize(parts[0] + parts[1] + parts[2]);
            const void* from[3] = {code, meta, packet};
            size_t at = 0;
            for (int i = 0; i < 3; i++) {
                if (parts[i] && !home::bar_read(from[i], parts[i], cached.data() + at)) {
                    memcpy(cached.data() + at, from[i], parts[i]);
                }
                at += parts[i];
            }
            code = cached.data();
            meta = meta ? cached.data() + parts[0] : nullptr;
            packet = packet ? cached.data() + parts[0] + parts[1] : nullptr;
        }
        b->cs.program = xsb::program_offline(code, state->CS.GpuInstructionsSize, meta, state->CS.MetaDataSize, packet,
                                             state->PacketSize);
    }
    return pipeline_hand_out(pipeline_record(true, b), build_compute, iid, out);
}

// Offline graphics pipelines (25,000 in this title): xs_gfxpipe.cpp.
static HRESULT offline_graphics(const D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE* state, REFIID iid, void** out,
                                bool reuse_cached_replay) {
    pipeline_verdicts_init();
    journal_offline_graphics(state);   // recorded for the warm-up before any builder exists for them
    g_offline_graphics++;
    return gfxpipe_create(state, iid, out, reuse_cached_replay);
}

HRESULT pipeline_offline_graphics(const D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE* state, REFIID iid, void** out) {
    return offline_graphics(state, iid, out, false);
}

// CreateDerivedGraphicsPipelineStateX: a pipeline like another with some state groups replaced (depth-stencil,
// rasterizer, blend, sample mask, the console's pixel shader / depth options, shader limits, tessellation).
// - Derived from an offline graphics pipeline (all of this title's): xs_gfxpipe.cpp gives it a host pipeline of its own
//   with the replaced groups applied (identical host descriptions are one host pipeline).
// - Otherwise the derived pipeline uses its base's host pipeline (a reference on the base is held; the base's state,
//   ready or not, is the derived one's). TODO: the groups for container pipelines (none derived in this title).
HRESULT pipeline_derive(ID3D12PipelineState* source, UINT count, const D3D12XBOX_DERIVED_GRAPHICS_STATE_DESC* descs,
                        REFIID iid, void** out) {
    if (!source || (count && !descs)) {
        return E_INVALIDARG;
    }
    Pipeline* from = static_cast<Pipeline*>(source);
    if (from->base) {
        from = from->base;
    }
    HRESULT made = S_OK;
    if (gfxpipe_derive(from, count, descs, iid, out, &made)) {
        return made;
    }
    for (UINT i = 0; i < count; ++i) {
        if (descs[i].Type != D3D12XBOX_DERIVED_GRAPHICS_STATE_TYPE_PIXEL_SHADER_OPTIONS) continue;
        if (const char* why = pixel_depth_override(descs[i].PixelShaderOptions)) {
            if (!out) return S_FALSE;
            GraphicsBuild* refused = new GraphicsBuild();
            refused->verdict = xsb::verdict(why);
            return pipeline_hand_out(pipeline_record(false, refused), build_graphics, iid, out);
        }
    }
    uint64_t number = ++g_derived;
    const uint8_t s = from->state.load(std::memory_order_acquire);
    (s == kPipelineReady ? g_derived_of_real : s == kPipelineStandin ? g_derived_of_standin : g_derived_of_pending)++;
    if (number <= 4) {
        char kinds[64] = "";
        for (UINT i = 0; i < count && i < 12; i++) {
            sprintf_s(kinds + strlen(kinds), sizeof kinds - strlen(kinds), " %d", (int)descs[i].Type);
        }
        xl::log("d3d12_xs: CreateDerivedGraphicsPipelineStateX #%llu from a %s pipeline, %u state groups (types%s): "
                "shares its base's host pipeline (TODO the groups)",
                number, s == kPipelineReady ? "real" : s == kPipelineStandin ? "stand-in" : "pending", count, kinds);
    }
    if (!out) {
        return S_FALSE;
    }
    Pipeline* p = pipeline_record(from->compute, nullptr);
    from->m_pFunction->AddRef(from);
    p->base = from;
    p->state.store(kPipelineReady, std::memory_order_release);   // (not read: the base's state counts)
    HRESULT hr = p->m_pFunction->QueryInterface(p, iid, out);
    p->m_pFunction->Release(p);
    return hr;
}

void pipeline_destroy(Pipeline* p) {
    if (p->typed_views_owned) delete[] p->typed_views;
    if (p->group) {
        if (p->state.load(std::memory_order_acquire) == kPipelineReady) {
            p->group->ready.fetch_sub(1, std::memory_order_relaxed);
        }
        p->group->members.fetch_sub(1, std::memory_order_relaxed);
    }
    if (p->source) {
        gfxpipe_release(p);
    }
    if (p->base) {
        p->base->m_pFunction->Release(p->base);
    } else if (p->pso) {
        pcache::pso_release(p->pso);   // the host pipeline goes when no pipeline of the title uses it
    }
    pool_delete(p);
}

// ---- the warm-up: every pipeline of the journal built into the cache file before the game starts --------------------
// XsWarmPipelines (xswarm.exe): the host device, the journal's root signatures first in its order (as the game does,
// so the static-sampler slots and with them the pipelines' names agree), then one build job per pipeline record on
// the pool, exactly the builders the title's calls use. Save after their host pipelines have finished.
// Pipelines already in the file are created from it (a check), the rest compiled.
namespace {

struct Warm {
    std::unordered_map<uint64_t, RootSignature*> roots;
    uint64_t records = 0, roots_made = 0, graphics = 0, compute = 0, offline_graphics = 0, missing = 0, bad = 0;
    bool reuse_cached;
};

bool warm_stage(const JStage& j, ShaderRef* out, uint64_t* missing) {
    *out = ShaderRef{};
    if (j.kind == 0) return true;
    size_t size = 0;
    const uint8_t* blob = pcache::journal_find(pcache::Name{j.a, j.b}, &size);
    JBlobHead head{};
    if (!blob || size < sizeof head) {
        ++*missing;
        return false;
    }
    memcpy(&head, blob, sizeof head);
    const uint8_t* bytes = blob + sizeof head;
    const size_t n = size - sizeof head;
    if (head.kind == 1) {
        out->program = xsb::program_container((uint8_t)head.stage, bytes, n);
    } else if (head.kind == 2) {
        if ((uint64_t)head.code_size + head.meta_size > n) return false;
        out->program = xsb::program_offline(bytes, head.code_size, bytes + head.code_size, head.meta_size,
                                            bytes + head.code_size + head.meta_size, n - head.code_size - head.meta_size);
    } else if (head.kind == 3) {
        out->host_code = new uint8_t[n];
        memcpy(out->host_code, bytes, n);
        out->host_size = n;
    } else {
        return false;
    }
    return true;
}

RootSignature* warm_root(Warm* w, uint64_t key) {
    auto it = w->roots.find(key);
    return it == w->roots.end() ? nullptr : pipeline_root_ref(it->second);
}

void warm_visit(uint16_t type, const pcache::Name& key, const uint8_t* payload, size_t size, void* context) {
    (void)key;
    Warm* w = (Warm*)context;
    w->records++;
    if (type == pcache::kRecordRoot) {
        ID3D12RootSignature* root = nullptr;
        if (SUCCEEDED(root_signature_create(payload, size, __uuidof(ID3D12RootSignature), (void**)&root)) && root) {
            RootSignature* r = static_cast<RootSignature*>(root);
            if (!w->roots.emplace(r->key, r).second) {
                r->m_pFunction->Release(r);
            } else {
                w->roots_made++;   // kept to the end
            }
        }
        return;
    }
    if (type == pcache::kRecordGraphics) {
        JGraphics j;
        if (size < sizeof j) {
            w->bad++;
            return;
        }
        memcpy(&j, payload, sizeof j);
        GraphicsBuild* b = new GraphicsBuild();
        bool ok = j.version == 1;
        for (int i = 0; i < 5 && ok; i++) ok = warm_stage(j.stage[i], &b->stage[i], &w->missing);
        b->root = warm_root(w, j.root);
        ok = ok && b->root;
        b->blend = j.blend;
        b->sample_mask = j.sample_mask;
        b->raster = j.raster;
        b->depth = j.depth;
        b->strip = (host::D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)j.strip;
        b->topology = (host::D3D12_PRIMITIVE_TOPOLOGY_TYPE)j.topology;
        b->targets = j.targets;
        b->depth_format = (host::DXGI_FORMAT)j.depth_format;
        b->sample = j.sample;
        b->rect = j.rect != 0;
        size_t at = sizeof j;
        b->input.resize(j.inputs);
        b->names.resize(j.inputs);
        for (uint32_t i = 0; i < j.inputs && ok; i++) {
            JInput in;
            if (at + sizeof in > size) {
                ok = false;
                break;
            }
            memcpy(&in, payload + at, sizeof in);
            at += sizeof in;
            if (at + in.name_bytes > size) {
                ok = false;
                break;
            }
            b->input[i] = in.e;
            b->names[i].assign((const char*)payload + at, in.name_bytes);
            at = (at + in.name_bytes + 7) & ~(size_t)7;
        }
        for (uint32_t i = 0; i < j.inputs && ok; i++) b->input[i].SemanticName = b->names[i].c_str();
        if (!ok) {
            for (auto& st : b->stage) release_ref(st);
            if (b->root) b->root->m_pFunction->Release(b->root);
            delete b;
            w->bad++;
            return;
        }
        w->graphics++;
        g_made[0]++;
        pipeline_hand_out(pipeline_record(false, b, w->reuse_cached), build_graphics, __uuidof(ID3D12PipelineState), nullptr);
        return;
    }
    if (type == pcache::kRecordOfflineGraphics) {
        JOfflineGraphics j;
        if (size < sizeof j) {
            w->bad++;
            return;
        }
        memcpy(&j, payload, sizeof j);
        auto bytes = [&](const JStage& s, const void** p, SIZE_T* n) {
            *p = nullptr;
            *n = 0;
            if (s.kind == 0) return true;
            size_t got = 0;
            const uint8_t* b = pcache::journal_find(pcache::Name{s.a, s.b}, &got);
            if (!b || got < sizeof(JBlobHead)) {
                w->missing++;
                return false;
            }
            *p = b + sizeof(JBlobHead);
            *n = got - sizeof(JBlobHead);
            return true;
        };
        D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE d{};
        D3D12XBOX_DESERIALIZE_SHADER* stages[7] = {&d.PS, &d.VS, &d.GS, &d.ES, &d.HS, &d.LS, &d.FS};
        bool ok = j.version == 1 && bytes(j.packet, (const void**)&d.pPacket, &d.PacketSize) &&
                  bytes(j.meta, (const void**)&d.pMetaData, &d.MetaDataSize);
        for (int i = 0; i < 7 && ok; i++) {
            ok = bytes(j.code[i], &stages[i]->pGpuInstructions, &stages[i]->GpuInstructionsSize) &&
                 bytes(j.code_meta[i], &stages[i]->pMetaData, &stages[i]->MetaDataSize);
        }
        RootSignature* root = warm_root(w, j.root);
        d.pRootSignature = root;
        if (!ok || !root) {
            if (root) root->m_pFunction->Release(root);
            w->bad++;
            return;
        }
        if (SUCCEEDED(offline_graphics(&d, __uuidof(ID3D12PipelineState), nullptr, w->reuse_cached)))
            w->offline_graphics++;
        else
            w->bad++;
        root->m_pFunction->Release(root);
        return;
    }
    if (type == pcache::kRecordCompute) {
        JCompute j;
        if (size < sizeof j) {
            w->bad++;
            return;
        }
        memcpy(&j, payload, sizeof j);
        ComputeBuild* b = new ComputeBuild();
        bool ok = j.version == 1 && warm_stage(j.cs, &b->cs, &w->missing);
        b->root = warm_root(w, j.root);
        ok = ok && b->root;
        if (!ok) {
            release_ref(b->cs);
            if (b->root) b->root->m_pFunction->Release(b->root);
            delete b;
            w->bad++;
            return;
        }
        w->compute++;
        g_made[j.cs.kind == 2 ? 3 : 1]++;
        pipeline_hand_out(pipeline_record(true, b, w->reuse_cached), build_compute, __uuidof(ID3D12PipelineState), nullptr);
    }
}

}  // namespace

HRESULT warm_pipelines(const wchar_t* title_exe, XsWarmReport* report, bool changed_only) {
    const uint64_t t0 = GetTickCount64();
    if (title_exe && *title_exe && !pcache::set_title(title_exe)) {
        xl::log("d3d12_xs warm-up: %ls is not an executable that can be read", title_exe);
        return E_INVALIDARG;
    }
    xsb::start_batch();
    tables_init();   // the console objects' function tables (the title's device creation does this otherwise)
    HRESULT hr = host_start();
    if (FAILED(hr)) return hr;
    pipeline_verdicts_init();
    root_signatures_prime();
    Warm w;
    w.reuse_cached = changed_only;
    const uint64_t finished_before = g_finished.load();
    const uint64_t ready_before = g_ready.load(), standin_before = g_standin.load();
    const uint32_t reused_before = g_warm_reused.load();
    if (!pcache::journal_walk(warm_visit, &w)) {
        xl::log("d3d12_xs warm-up: no journal for this title (start the game once)");
        return S_FALSE;
    }
    const uint64_t t1 = GetTickCount64();
    xl::log("d3d12_xs warm-up: %llu records walked in %.2f s: %llu root signatures, %llu graphics and %llu compute "
            "pipelines submitted, %llu offline graphics pipelines made, %llu stage blobs missing, %llu records not usable",
            w.records, (t1 - t0) / 1000.0, w.roots_made, w.graphics, w.compute, w.offline_graphics, w.missing, w.bad);
    // A builder can hand its pipeline to a host compiler and immediately take
    // another job. Only pipeline_finish retires the whole record, including a
    // named stand-in. xswarm owns the device and submits no other pipelines.
    const uint64_t submitted = w.graphics + w.compute + w.offline_graphics;
    const uint64_t target = finished_before + submitted;
    while (g_finished.load() < target && !pcache::runaways_this_start()) Sleep(50);
    const uint64_t t2 = GetTickCount64();
    const bool saved = pcache::save(true);
    const uint64_t finished = g_finished.load() - finished_before;
    const uint64_t ready = g_ready.load() - ready_before, standin = g_standin.load() - standin_before;
    const uint32_t reused = g_warm_reused.load() - reused_before;
    const bool complete = finished == submitted;
    if (!complete)
        xl::log("d3d12_xs warm-up incomplete: %llu of %llu pipeline records finished; a host compiler parked. "
                "Repeat the warm-up to apply the recorded runaway verdict.", finished, submitted);
    pcache::journal_flush();
    for (auto& [k, root] : w.roots) root->m_pFunction->Release(root);
    xl::log("d3d12_xs warm-up: %llu pipelines processed in %.1f s (walk %.2f s, builders %.1f s, save %s); ready %llu, "
            "stand-ins %llu, reused %u without host creation",
            finished, (GetTickCount64() - t0) / 1000.0, (t1 - t0) / 1000.0, (t2 - t1) / 1000.0,
            saved ? "ok" : "FAILED", ready, standin, reused);
    xsb::log_compile_profile();
    pipeline_log();
    if (report) {
        report->records = w.records;
        report->pipelines = finished;
        report->ready = ready;
        report->standin = standin;
        report->missing = w.missing + w.bad;
        report->milliseconds = GetTickCount64() - t0;
        report->saved = saved;
        report->reused = reused;
    }
    if (!saved) return E_FAIL;
    return complete ? S_OK : HRESULT_FROM_WIN32(ERROR_RETRY);
}

// ---- frames while pipelines are built ------------------------------------------------------------------------------
// Present-to-present times in 0.1 ms bins (up to 500 ms; longer ones in the last bin, the maximum kept apart), one
// histogram for frames presented while the builder pool had work and one for frames after it ran empty: compilation
// must not show in the first one. Also: frames with draws left out because their pipeline was still being built,
// and when the last such frame was (= when every pipeline the title draws with had become real).
namespace {
constexpr unsigned kFrameBins = 5000;
struct FrameTimes {
    uint32_t bins[kFrameBins];
    uint64_t count;
    double max_ms, sum_ms;
};
FrameTimes g_frames_busy, g_frames_idle;
FrameTimes g_frames_window[2];          // the commit census's windows: the presenting thread adds to [g_window]
std::atomic<uint32_t> g_window;
uint64_t g_frame_last, g_frame_first, g_pending_frames, g_pending_last, g_pending_draws_total, g_first_present_ms;
double g_qpc_ms;

void frame_add(FrameTimes& f, double ms) {
    unsigned bin = (unsigned)(ms * 10.0);
    f.bins[bin < kFrameBins ? bin : kFrameBins - 1]++;
    f.count++;
    f.sum_ms += ms;
    if (ms > f.max_ms) {
        f.max_ms = ms;
    }
}
double frame_percentile(const FrameTimes& f, double q) {
    if (!f.count) {
        return 0;
    }
    uint64_t want = (uint64_t)(q * (double)(f.count - 1)) + 1, seen = 0;
    for (unsigned i = 0; i < kFrameBins; i++) {
        seen += f.bins[i];
        if (seen >= want) {
            return (i + 0.5) / 10.0;
        }
    }
    return f.max_ms;
}
}  // namespace

// Called on the presenting thread only (one at a time): plain integers.
void pipeline_frame() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!g_qpc_ms) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_qpc_ms = 1000.0 / (double)f.QuadPart;
        g_frame_first = (uint64_t)now.QuadPart;
        g_first_present_ms = xsb::ms_since_start();
    }
    if (g_frame_last) {
        const double ms = (double)((uint64_t)now.QuadPart - g_frame_last) * g_qpc_ms;
        frame_add(xsb::jobs_waiting() ? g_frames_busy : g_frames_idle, ms);
        frame_add(g_frames_window[g_window.load(std::memory_order_relaxed) & 1], ms);
    }
    g_frame_last = (uint64_t)now.QuadPart;
    const uint64_t pending = counters.frame[offsetof(ListCalls, pending_draws) / 4].load(std::memory_order_relaxed);
    if (pending) {
        g_pending_frames++;
        g_pending_draws_total += pending;
        g_pending_last = (uint64_t)now.QuadPart;
    }
}

// The commit census (xs_census.cpp): frame times since its last call (the windows swap; a frame that lands in the
// old window while it is read is counted there or lost, which a diagnostic line can bear).
void frame_window(uint64_t* frames, double* p50, double* p99, double* max_ms) {
    const uint32_t old = g_window.fetch_add(1) & 1;
    Sleep(1);   // a frame_add that read the old index finishes
    FrameTimes& f = g_frames_window[old];
    *frames = f.count;
    *p50 = frame_percentile(f, 0.5);
    *p99 = frame_percentile(f, 0.99);
    *max_ms = f.max_ms;
    f = FrameTimes{};
}

// ---- compile threads ------------------------------------------------------------------------------------------------
namespace {
struct HostJob {
    Pipeline* p;
    StreamWriter stream;
    pcache::Name name;
    const RootSignature* root;
    bool compute;
    CompileNote note;
    void (*done)(Pipeline*, HRESULT, void*);
    void* context;
};
SRWLOCK g_queue_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_queue_wake = CONDITION_VARIABLE_INIT;
std::deque<HostJob*>* g_queue;          // graphics
std::deque<HostJob*>* g_queue_compute;  // compute (the wave-model programs compile for tens of seconds)
unsigned g_compile_threads, g_compile_limit, g_compute_in_flight;
struct InFlight {
    uint64_t since;
    CompileNote note;
};
InFlight g_in_flight[32];
std::atomic<uint64_t> g_async_loaded, g_async_queued, g_async_urgent, g_queue_peak;

DWORD WINAPI compile_thread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"xl pipeline compiler");
    for (;;) {
        AcquireSRWLockExclusive(&g_queue_lock);
        // graphics first; compute on at most half of the threads, so that a run of slow compute compiles never holds
        // the pipelines a frame draws with
        auto compute_allowed = [] { return g_compute_in_flight < (g_compile_limit + 1) / 2; };
        while (g_queue->empty() && (g_queue_compute->empty() || !compute_allowed())) {
            SleepConditionVariableSRW(&g_queue_wake, &g_queue_lock, INFINITE, 0);
        }
        HostJob* j;
        if (!g_queue->empty()) {
            j = g_queue->front();
            g_queue->pop_front();
        } else {
            j = g_queue_compute->front();
            g_queue_compute->pop_front();
            g_compute_in_flight++;
        }
        InFlight* slot = nullptr;
        for (InFlight& f : g_in_flight) {
            if (!f.since) {
                slot = &f;
                slot->since = __rdtsc();
                slot->note = j->note;
                break;
            }
        }
        ReleaseSRWLockExclusive(&g_queue_lock);
        compile_note(j->note);
        const host::D3D12_PIPELINE_STATE_STREAM_DESC stream{j->stream.size, j->stream.bytes};
        const HRESULT hr = pipeline_host(j->p, &stream, j->name, j->root, j->compute);
        const bool compute = j->compute;
        j->done(j->p, hr, j->context);
        delete j;
        AcquireSRWLockExclusive(&g_queue_lock);
        if (slot) {
            slot->since = 0;
        }
        g_compute_in_flight -= compute;
        ReleaseSRWLockExclusive(&g_queue_lock);
        WakeAllConditionVariable(&g_queue_wake);
    }
}

void compile_threads_start() {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            g_queue = new std::deque<HostJob*>();
            g_queue_compute = new std::deque<HostJob*>();
            wchar_t value[24];
            unsigned n = GetEnvironmentVariableW(L"XL_PIPELINE_COMPILES", value, 24) ? (unsigned)_wtoi(value) : 4;
            n = n < 1 ? 1 : n > 16 ? 16 : n;
            g_compile_limit = n;
            // twice the gate's count: a compile the heavy lane holds (xs_meter.cpp) keeps its thread, and does not
            // count at the gate, so ordinary compiles go on beside it on the others
            g_compile_threads = 2 * n;
            for (unsigned i = 0; i < g_compile_threads; i++) {
                CloseHandle(CreateThread(nullptr, 64u << 20, compile_thread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
            }
            // a compile thread whose compile ran away is parked for good: another one takes its place (at most 16)
            compile_gate_on_park([] {
                static std::atomic<int> extra;
                if (extra.fetch_add(1) < 16) CloseHandle(CreateThread(nullptr, 64u << 20, compile_thread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
            });
            return TRUE;
        },
        nullptr, nullptr);
}
}  // namespace

void pipeline_host_async(Pipeline* p, const StreamWriter& stream, const pcache::Name& name, const RootSignature* root,
                         bool compute, const CompileNote& note, void (*done)(Pipeline*, HRESULT, void*), void* context) {
    if (p->reuse_cached_replay && pcache::pso_keep_cached(name)) {
        done(p, kCachedReplay, context);
        return;
    }
    const bool known = pcache::pso_known(name);
    if (const uint64_t key = gfxpipe_traced_key(p)) {
        xl::log("d3d12_xs gfxpipe trace: %016llx pipeline %p host %016llx%016llx %s (thread %lu, %llu ms)",
                key, p, name.a, name.b, known ? "known" : "compile queue", GetCurrentThreadId(), xsb::ms_since_start());
    }
    if (known) {
        g_async_loaded++;
        compile_note(note);
        const host::D3D12_PIPELINE_STATE_STREAM_DESC s{stream.size, (void*)stream.bytes};
        done(p, pipeline_host(p, &s, name, root, compute), context);
        return;
    }
    compile_threads_start();
    HostJob* j = new HostJob{p, stream, name, root, compute, note, done, context};
    const bool urgent = p->promoted.load(std::memory_order_relaxed) != 0;
    AcquireSRWLockExclusive(&g_queue_lock);
    std::deque<HostJob*>* q = compute ? g_queue_compute : g_queue;
    if (urgent) {
        q->push_front(j);
    } else {
        q->push_back(j);
    }
    const uint64_t queued = g_queue->size() + g_queue_compute->size();
    ReleaseSRWLockExclusive(&g_queue_lock);
    WakeConditionVariable(&g_queue_wake);
    g_async_queued++;
    g_async_urgent += urgent;
    uint64_t peak = g_queue_peak.load();
    while (queued > peak && !g_queue_peak.compare_exchange_weak(peak, queued)) {
    }
}

// A pipeline bound while its compile waits in the queue: to the head.
void compile_promote(Pipeline* p) {
    if (!g_queue) {
        return;
    }
    AcquireSRWLockExclusive(&g_queue_lock);
    for (std::deque<HostJob*>* q : {g_queue, g_queue_compute}) {
        for (auto it = q->begin(); it != q->end(); ++it) {
            if ((*it)->p == p) {
                HostJob* j = *it;
                q->erase(it);
                q->push_front(j);
                g_async_urgent++;
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_queue_lock);
}

// The commit census (xs_census.cpp): compiles waiting and running now.
void compile_queue_counts(uint32_t* queued, uint32_t* in_flight, uint64_t* compiles) {
    *queued = *in_flight = 0;
    *compiles = g_async_queued.load();
    if (!g_queue) {
        return;
    }
    AcquireSRWLockShared(&g_queue_lock);
    *queued = (uint32_t)(g_queue->size() + g_queue_compute->size());
    for (const InFlight& f : g_in_flight) {
        *in_flight += f.since != 0;
    }
    ReleaseSRWLockShared(&g_queue_lock);
}
int compile_in_flight(uint8_t* kinds, int max) {
    int n = 0;
    if (!g_queue) {
        return 0;
    }
    AcquireSRWLockShared(&g_queue_lock);
    for (const InFlight& f : g_in_flight) {
        if (f.since && n < max) {
            kinds[n++] = f.note.kind;
        }
    }
    ReleaseSRWLockShared(&g_queue_lock);
    return n;
}

void compile_queue_log() {
    size_t queued = 0;
    InFlight flying[32] = {};
    if (g_queue) {
        AcquireSRWLockShared(&g_queue_lock);
        queued = g_queue->size() + g_queue_compute->size();
        memcpy(flying, g_in_flight, sizeof flying);
        ReleaseSRWLockShared(&g_queue_lock);
    }
    static const char* const kinds[4] = {"container graphics", "compute", "offline vertex", "offline mesh"};
    const uint64_t now = __rdtsc();
    for (const InFlight& f : flying) {
        if (f.since) {
            xl::log("d3d12_xs host compile in flight for %.1f s: %s, key %016llx, DXIL %u + %u + %u bytes (native code %u + "
                    "%u bytes)", tsc_ms(now - f.since) / 1000.0, kinds[f.note.kind & 3], f.note.key, f.note.dxil[0],
                    f.note.dxil[1], f.note.dxil[2], f.note.native[0], f.note.native[1]);
        }
    }
    xl::log("d3d12_xs host pipelines: %llu loaded by their builder (the cache had them), %llu queued for the compile "
            "threads (%llu moved to the head at their first bind), %zu waiting now (most %llu)", g_async_loaded.load(),
            g_async_queued.load(), g_async_urgent.load(), queued, g_queue_peak.load());
}

void compile_gate_log();   // xs_compile.cpp

void pipeline_log() {
    job_group_log();
    auto line = [](const char* what, const FrameTimes& f) {
        xl::log("d3d12_xs frame times %s: %llu frames, p50 %.1f ms, p99 %.1f ms, max %.1f ms, mean %.2f ms", what,
                f.count, frame_percentile(f, 0.5), frame_percentile(f, 0.99), f.max_ms, f.count ? f.sum_ms / f.count : 0.0);
    };
    line("while pipelines were being built", g_frames_busy);
    line("with the builder pool idle", g_frames_idle);
    xl::log("d3d12_xs pending pipelines: %llu frames left draws out (%llu draws and dispatches) because a pipeline was "
            "still being built; the last such frame %.2f s after the first present",
            g_pending_frames, g_pending_draws_total,
            g_pending_last ? (double)(g_pending_last - g_frame_first) * g_qpc_ms / 1000.0 : 0.0);
    uint64_t first_job = 0, last_idle = 0;
    xsb::pool_times(&first_job, &last_idle);
    xl::log("d3d12_xs builder pool: first job %.2f s after the process started, last ran empty at %.2f s, first present at "
            "%.2f s; %u jobs waiting or running now",
            first_job / 1000.0, last_idle / 1000.0, g_first_present_ms / 1000.0, xsb::jobs_waiting());
    const uint64_t made = g_made[0] + g_made[1] + g_made[2] + g_made[3] + g_offline_graphics;
    xl::log("d3d12_xs pipelines: %llu made (graphics %llu, stream %llu, compute %llu, offline compute %llu, offline "
            "graphics %llu), built %llu: real %llu, stand-in %llu, pending %llu; rectangle pipelines %llu, quad "
            "pipelines drawn as triangles %llu; host pipelines: from the cache or shared %llu, compiled %llu; "
            "builders' time %.0f ms; console-only sub-objects left out %llu",
            made, g_made[0].load(), g_made[2].load(), g_made[1].load(), g_made[3].load(), g_offline_graphics.load(),
            g_finished.load(), g_ready.load(), g_standin.load(), made - g_finished.load(), g_rect_pipelines.load(),
            g_quad_pipelines.load(), g_library_hits.load(), g_library_stores.load(), tsc_ms(g_build_ticks.load()),
            g_console_kinds_left_out.load());
    pcache::log();
    compile_gate_log();
    compile_queue_log();
    xl::log("d3d12_xs compute builders: entered %llu, program resolved %llu, finished %llu", g_compute_phase[0].load(),
            g_compute_phase[1].load(), g_compute_phase[2].load());
    xl::log("d3d12_xs pipeline journal: %llu pipeline records new this start; offline graphics pipelines recorded on the "
            "title's thread in %.1f ms (%.2f us per call)",
            g_journaled_pipelines.load(), tsc_ms(g_journal_offline_ticks.load()),
            g_offline_graphics.load() ? tsc_ms(g_journal_offline_ticks.load()) * 1000.0 / g_offline_graphics.load() : 0.0);
    gfxpipe_log();
    xl::log("d3d12_xs derived pipelines of other pipelines: %llu (sharing their base's host pipeline): of real %llu, of stand-ins %llu, of "
            "pipelines still being built %llu",
            g_derived.load(), g_derived_of_real.load(), g_derived_of_standin.load(), g_derived_of_pending.load());
    root_signature_log();
    xsb::log_verdicts();
    for (unsigned v = 0; v < 512; v++) {
        if (uint64_t n = g_skipped_by_verdict[v].load()) {
            xl::log("d3d12_xs draws and dispatches left out so far: %8llu (%.2f per frame) with a pipeline that is a "
                    "stand-in because: %s",
                    n, (double)n / (counters.frames.load() ? counters.frames.load() : 1), xsb::verdict_text((uint16_t)v));
        }
    }
}

}  // namespace xs

// The warm-up's export (xswarm.exe): see warm_pipelines.
extern "C" HRESULT WINAPI XsWarmPipelines(const wchar_t* title_exe, xs::XsWarmReport* report) {
    return xs::warm_pipelines(title_exe, report, false);
}

extern "C" HRESULT WINAPI XsWarmPipelinesIncremental(const wchar_t* title_exe, xs::XsWarmReport* report) {
    return xs::warm_pipelines(title_exe, report, true);
}
