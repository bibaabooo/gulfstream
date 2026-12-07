// d3d12_xs: offline graphics pipelines as host pipelines (DeserializeGraphicsPipelineStateX, 25,000 in this title, and
// the 43,000 the title derives from them with CreateDerivedGraphicsPipelineStateX), and the list's mesh draws.
//
// What the title passes: the console GPU's state packet, the pipeline metadata, and per hardware stage the native code
// and its stage metadata (README of src\shader, 2b). The translator reads all of it at once
// (xs::translate_offline_graphics): both stages to DXIL (a vertex pipeline: VS + PS; a mesh pipeline, whose mesh
// shader runs as the console's geometry stage: MS + PS), their reflection, and the fixed-function state in D3D12 terms.
//
// Cost design (the project's rules: nothing on the title's thread but recording; nothing compiled inside a frame; RAM
// held only as long as it is needed):
// - The title's call hashes the bytes it lends (8 GB/s, a few microseconds for the ~17 KB of a pipeline) and looks up
//   the pipeline's INPUTS record by that content (packet, metadata, every stage blob). Pipelines with the same inputs
//   (27,888 distinct of 28,139 in the recorded start-up, plus every derived pipeline) share one record and so one
//   translation. Only a new record copies bytes, and stage blobs are interned separately (9,991 distinct pixel blobs
//   serve 25,000 pipelines): a record holds references, not copies. The copies go as soon as the record is
//   translated; what is held at any time is counted (peak in the log).
// - A builder on the pool translates the record once (through the translator's on-disk cache: a file read per stage
//   on every later start), converts the state into host descriptions, and keeps only that (about 500 bytes) for
//   pipelines derived later; the host pipeline comes out of the persistent pipeline cache by the name of its whole
//   description (xs_pcache.cpp), so identical descriptions are one host object.
// - A derived pipeline gets a builder of its own with the replaced state groups applied to its base's record;
//   when the groups change nothing for the host its description is the base's and it shares the base's host
//   pipeline. The replaced groups are interned too (the title derives 43,000 pipelines from few distinct blends).
// What the older layers did (read, not copied): an earlier layer and XCL built host pipelines from the console's containers
// at first use (on the render thread / at the first draw); neither read the offline packet form at all. Here the
// title's own cooked form is translated, ahead of the first draw, deduplicated at three levels.
#include "xs.h"
#include "xs_format_support.h"
#include "xs_cost.h"
#include "xs_gfxpipe.h"
#include "xs_framedump.h"
#include "xs_pcache.h"
#include "xs_sampler_state.h"
#include "xs_translate.h"
#include "xshader.h"
#include "xl_content_key.h"

#include <algorithm>
#include <bit>
#include <array>
#include <string>
#include <unordered_map>
#include <vector>

namespace xs {

host::DXGI_FORMAT host_format(DXGI_FORMAT format);

namespace {

// ---- counters --------------------------------------------------------------------------------------------------
std::atomic<uint64_t> g_made, g_records, g_record_hits, g_blob_hits, g_blob_new, g_translated, g_translate_ticks,
    g_light_sections, g_light_records, g_f16_host, g_f16_host_records, g_stage_from_cache, g_stage_cold, g_real, g_real_mesh, g_real_rect, g_standin, g_derived, g_derived_applied,
    g_derived_ignored_groups, g_build_ticks, g_call_ticks, g_mesh_draws_wrong_pipeline, g_mesh_draws_too_large, g_mesh_draws_amplification, g_mesh_draws_payload;
std::atomic<uint64_t> g_phase[6];
std::atomic<uint64_t> g_aniso_api_equivalent, g_volume_sdk;
std::atomic<uint64_t> g_call_split[4];   // title's threads: hashing, record lookup, copies of new blobs, hand-out   // builders: entered, record resolved, checks done, host pipeline asked, finished, claimed
std::atomic<int64_t> g_held_bytes, g_held_peak, g_record_bytes;
uint16_t g_v_extra_stages, g_v_no_meta, g_v_static_sampler, g_v_rt_format, g_v_mesh_rect,
    g_v_quad, g_v_dsv_format, g_v_d16s8_stencil, g_v_param_missing, g_v_param_kind, g_v_off, g_v_rt_unrenderable, g_v_linkage;

void verdicts_init() {
    static bool done = [] {
        pipeline_verdicts_init();
        g_v_extra_stages = xsb::verdict("offline graphics pipeline with tessellation or export stages (not read yet)");
        g_v_no_meta = xsb::verdict("offline graphics pipeline without its pipeline metadata (formats, topology unknown)");
        g_v_static_sampler = xsb::verdict("a static sampler the title's root signature does not have");
        g_v_rt_format = xsb::verdict("a render target format with no host format");
        g_v_dsv_format = xsb::verdict("a depth format with no host format");
        g_v_d16s8_stencil = xsb::verdict(
            "the stencil test on D16_UNORM_S8_UINT (the host has no 16-bit depth format with stencil)");
        g_v_mesh_rect = xsb::verdict("rectangles from a mesh stage");
        g_v_quad = xsb::verdict("quads (topology type QUAD, not written)");
        g_v_off = xsb::verdict("offline graphics pipelines off (XL_GFXPIPE=0)");
        g_v_rt_unrenderable = xsb::verdict("a render target format the host cannot render to (the console can)");
        g_v_linkage = xsb::verdict(
            "translator: the pixel stage reads a parameter the mesh stage does not write (linkage of the translations)");
        g_v_param_missing = xsb::verdict("a binding of a root parameter the title's root signature does not have");
        g_v_param_kind = xsb::verdict("a binding whose root parameter in the title's root signature is of another kind");
        return true;
    }();
    (void)done;
}

void held(int64_t bytes) {
    const int64_t now = g_held_bytes.fetch_add(bytes) + bytes;
    int64_t peak = g_held_peak.load(std::memory_order_relaxed);
    while (now > peak && !g_held_peak.compare_exchange_weak(peak, now)) {
    }
}

// ---- the title's stage blobs, interned by content ----------------------------------------------------------------
// A blob is named by its 64-bit content hash and its size; bytes are compared on a hit, so two different blobs are
// never confused here. Held while a record that is not translated yet refers to it.
struct Bytes {
    uint64_t hash;
    uint32_t size;
    uint32_t refs;   // under g_bytes_lock
    const uint8_t* data() const { return (const uint8_t*)(this + 1); }
};
SRWLOCK g_bytes_lock = SRWLOCK_INIT;
std::unordered_multimap<uint64_t, Bytes*>* g_bytes;

Bytes* bytes_intern(const void* data, size_t size, uint64_t hash) {
    AcquireSRWLockExclusive(&g_bytes_lock);
    if (!g_bytes) {
        g_bytes = new std::unordered_multimap<uint64_t, Bytes*>();
        g_bytes->reserve(32768);
    }
    auto range = g_bytes->equal_range(hash);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second->size == size && !memcmp(it->second->data(), data, size)) {
            it->second->refs++;
            ReleaseSRWLockExclusive(&g_bytes_lock);
            g_blob_hits++;
            return it->second;
        }
    }
    Bytes* b = (Bytes*)::operator new(sizeof(Bytes) + size);
    b->hash = hash, b->size = (uint32_t)size, b->refs = 1;
    memcpy(b + 1, data, size);
    g_bytes->emplace(hash, b);
    ReleaseSRWLockExclusive(&g_bytes_lock);
    g_blob_new++;
    held((int64_t)(sizeof(Bytes) + size));
    return b;
}
void bytes_release(Bytes* b) {
    if (!b) {
        return;
    }
    AcquireSRWLockExclusive(&g_bytes_lock);
    if (--b->refs) {
        ReleaseSRWLockExclusive(&g_bytes_lock);
        return;
    }
    auto range = g_bytes->equal_range(b->hash);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second == b) {
            g_bytes->erase(it);
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_bytes_lock);
    held(-(int64_t)(sizeof(Bytes) + b->size));
    ::operator delete(b);
}

// ---- host DXIL, interned (several records give the same module) ---------------------------------------------------
void include_table_read(const RootSignature* root, unsigned parameter, unsigned span) {
    if (!root->read_span || parameter >= root->params)
        return;
    auto& value = root->read_span[parameter];
    auto old = value.load(std::memory_order_relaxed);
    while (span > old && !value.compare_exchange_weak(old, span, std::memory_order_relaxed)) {
    }
}
struct Dxil {
    pcache::Name key;
    std::vector<uint8_t> code;
    const uint8_t* data() const { return code.data(); }
    size_t size() const { return code.size(); }
};
SRWLOCK g_dxil_lock = SRWLOCK_INIT;
std::unordered_multimap<uint64_t, Dxil*>* g_dxil;
std::atomic<uint64_t> g_dxil_bytes, g_dxil_modules;
const Dxil* dxil_intern(std::vector<uint8_t>&& code) {
    const auto key = pcache::blob_key(code.data(), code.size());
    AcquireSRWLockExclusive(&g_dxil_lock);
    if (!g_dxil) {
        g_dxil = new std::unordered_multimap<uint64_t, Dxil*>();
    }
    auto range = g_dxil->equal_range(key.a);
    for (auto it = range.first; it != range.second; ++it) {
        const Dxil* out = it->second;
        if (out->key == key && out->code == code) {
            ReleaseSRWLockExclusive(&g_dxil_lock);
            return out;
        }
    }
    auto* v = new Dxil{key, std::move(code)};
    g_dxil->emplace(key.a, v);
    ReleaseSRWLockExclusive(&g_dxil_lock);
    g_dxil_bytes += v->size();
    g_dxil_modules++;
    return v;
}

// ---- what a host pipeline is made of: the state groups in host terms ---------------------------------------------
struct HostState {
    host::D3D12_BLEND_DESC blend;
    UINT sample_mask;
    host::D3D12_RASTERIZER_DESC raster;
    host::D3D12_DEPTH_STENCIL_DESC1 depth;
};

// ---- bindings against the title's root signature ---------------------------------------------------------------------
// What a translated binding needs of the root parameter it names: parameter | kind << 8 (0: nothing to check here;
// static samplers and heaps are checked by count and by flag).
uint16_t need_of(const xs::Binding& b) {
    uint8_t kind = 0;
    switch (b.root_type) {
    case 0: kind = kParamConstants; break;
    case 1: kind = b.cls == 2 ? kParamCbv : b.cls == 1 ? kParamUav : kParamSrv; break;
    case 3: kind = b.cls == 3 ? kParamSamplerTable : kParamTable; break;
    default: return 0;
    }
    return (uint16_t)(b.root_param | kind << 8);
}
void add_needs(const xs::Reflection& r, std::vector<uint16_t>& needs) {
    for (const xs::Binding& b : r.bindings) {
        const uint16_t n = need_of(b);
        if (n && std::find(needs.begin(), needs.end(), n) == needs.end()) {
            needs.push_back(n);
        }
    }
}
uint16_t check_needs(const std::vector<uint16_t>& needs, const RootSignature* root) {
    if (root->layout_params == 0xFF) {
        return 0;   // the layout could not be read: the host decides
    }
    for (uint16_t n : needs) {
        const uint8_t param = (uint8_t)n, kind = (uint8_t)(n >> 8);
        if (param >= root->layout_params) {
            return g_v_param_missing;
        }
        if (root->param_kind[param] != kind) {
            return g_v_param_kind;
        }
    }
    return 0;
}

// ---- records: one per distinct set of inputs ---------------------------------------------------------------------
enum : uint8_t { kRecPending = 0, kRecReady = 1, kRecRefused = 2 };
constexpr int kSlots = 14;   // code + metadata of ps vs gs es hs ls fs
struct Rec {
    pcache::Name name;
    SRWLOCK lock;
    std::atomic<uint8_t> state;
    std::atomic<long> refs;      // pipelines (offline and derived) that use it
    // the inputs, until translated
    uint8_t* head;               // packet + pipeline metadata (copied)
    uint32_t packet_size, meta_size;
    Bytes* in[kSlots];
    // what came out
    uint16_t verdict;
    uint8_t flags;               // xsb::kResourceHeap | kSamplerHeap
    uint8_t mesh, rect;
    bool measured_table, vs_wave, ps_wave;
    uint8_t static_samplers;     // 1 + the highest static sampler (space 99) the stages bind; 0: none
    uint8_t writes_depth;        // the pixel stage exports depth
    uint8_t d16s8;               // the depth format is the console's D16_UNORM_S8_UINT (host: D16_UNORM, no stencil)
    uint32_t native[2];          // the title's code bytes of the vertex or mesh stage and of the pixel stage
    std::vector<uint16_t> needs; // what the stages' bindings need of the root signature (need_of), distinct
    std::vector<xsb::TypedViewWord> typed_views;
    std::vector<uint32_t> d16_graphics;  // (need << 24) | (root << 16) | slot, only proven fixed PS stores
    bool typed_unresolved = false;
    bool channel_classes = false;   // a stage has channel-class twins (translator 106): the draw sets the class dword
    uint8_t conversion_gaps = 0;
    uint64_t root_params_read = ~0ull;   // the root parameters the stages read (Pipeline::root_params_read)
    uint64_t root_far = 0;               // (translator 132) root views a stage routes (Binding::root_far), by title parameter
    const Dxil* vs;   // the vertex or mesh stage
    const Dxil* ps;   // null: no pixel stage (depth only)
    const uint8_t* gs;           // rectangles: the geometry stage completing them (xsb::rect_geometry)
    uint32_t gs_size;
    HostState base;              // the state of the packet
    host::D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip;
    host::D3D12_PRIMITIVE_TOPOLOGY_TYPE topology;
    host::D3D12_RT_FORMAT_ARRAY targets;
    host::DXGI_FORMAT depth_format;
    host::DXGI_SAMPLE_DESC sample;
    std::vector<host::D3D12_INPUT_ELEMENT_DESC> input;
    std::string names;           // the input elements' semantic names, one after the other (0-terminated)
    std::vector<uint32_t> table_reads;        // parameter << 24 | 1 + the furthest table entry the stages read
    std::vector<ImmediateSampler> samplers;   // samplers the stages build from constants (space 98, 99), distinct
    std::vector<xs::Binding>* dump = nullptr;   // XL_FRAME_DUMP only: the stages' bindings (pad: 0 vertex/mesh, 1 pixel)
    TaintWrites taint{};                         // eitaint: the buffer UAVs the stages write (copied to its pipelines)
};
struct NameHash {
    size_t operator()(const pcache::Name& n) const { return (size_t)(n.a ^ (n.b * 0x9E3779B97F4A7C15ull)); }
};
SRWLOCK g_recs_lock = SRWLOCK_INIT;
std::unordered_map<pcache::Name, Rec*, NameHash>* g_recs;
std::atomic<uint64_t> g_reads_cbv_table, g_reads_cbv_root, g_reads_structured, g_reads_raw, g_reads_typed, g_recs_cbv_table,
    g_recs_structured;

void rec_free_inputs(Rec* r) {
    for (Bytes*& b : r->in) {
        bytes_release(b);
        b = nullptr;
    }
    if (r->head) {
        held(-(int64_t)(r->packet_size + r->meta_size));
        delete[] r->head;
        r->head = nullptr;
    }
}
void rec_release(Rec* r) {
    if (r->refs.fetch_sub(1) != 1) {
        return;
    }
    AcquireSRWLockExclusive(&g_recs_lock);
    // a lookup may have found it in between: only a record nobody took again goes
    const bool last = r->refs.load() == 0;
    if (last) {
        g_recs->erase(r->name);
    }
    ReleaseSRWLockExclusive(&g_recs_lock);
    if (last) {
        rec_free_inputs(r);
        g_record_bytes -= (int64_t)(sizeof(Rec) + r->input.capacity() * sizeof r->input[0] + r->names.capacity());
        delete r->dump;
        delete r;
    }
}

// ---- the replaced state groups of derived pipelines, interned ------------------------------------------------------
enum : uint8_t { kOvBlend = 1, kOvSampleMask = 2, kOvRaster = 4, kOvDepth = 8 };
struct Overrides {
    uint8_t mask;
    uint16_t pixel_verdict;
    HostState s;
};
SRWLOCK g_ov_lock = SRWLOCK_INIT;
std::unordered_multimap<uint64_t, Overrides*>* g_ov;
const Overrides* overrides_intern(const Overrides& o) {
    const uint64_t h = pcache::hash64(&o, sizeof o, 0x6f76);
    AcquireSRWLockExclusive(&g_ov_lock);
    if (!g_ov) {
        g_ov = new std::unordered_multimap<uint64_t, Overrides*>();
    }
    auto range = g_ov->equal_range(h);
    for (auto it = range.first; it != range.second; ++it) {
        if (!memcmp(it->second, &o, sizeof o)) {
            const Overrides* out = it->second;
            ReleaseSRWLockExclusive(&g_ov_lock);
            return out;
        }
    }
    Overrides* copy = new Overrides(o);   // kept for the process (few distinct ones)
    g_ov->emplace(h, copy);
    ReleaseSRWLockExclusive(&g_ov_lock);
    return copy;
}

// The host state of a pipeline: the record's, with the replaced groups of a derived pipeline applied.
HostState effective_state(const Rec* r, const Overrides* ov) {
    HostState s = r->base;
    if (ov) {
        if (ov->mask & kOvBlend) s.blend = ov->s.blend;
        if (ov->mask & kOvSampleMask) s.sample_mask = ov->s.sample_mask;
        if (ov->mask & kOvRaster) s.raster = ov->s.raster;
        if (ov->mask & kOvDepth) {
            const BOOL bounds = s.depth.DepthBoundsTestEnable;   // not part of the derived group
            s.depth = ov->s.depth;
            s.depth.DepthBoundsTestEnable = bounds;
        }
    }
    return s;
}

// What a pipeline of this file is: its record, its root signature, its replaced groups. Kept for the pipeline's life
// (Pipeline::source), so that pipelines can be derived from it at any time.
struct Source {
    Rec* rec;                    // a reference
    RootSignature* root;         // a reference
    const Overrides* ov;         // null: the packet's state
};

// ---- translation (on the pool, once per record) -------------------------------------------------------------------
std::span<const uint8_t> span_of(const Bytes* b) {
    return b ? std::span<const uint8_t>(b->data(), b->size) : std::span<const uint8_t>();
}

host::D3D12_DEPTH_STENCILOP_DESC stencil_op(const uint8_t f[4]) {
    return {(host::D3D12_STENCIL_OP)f[0], (host::D3D12_STENCIL_OP)f[1], (host::D3D12_STENCIL_OP)f[2],
            (host::D3D12_COMPARISON_FUNC)f[3]};
}

// Whether the host can render to a format (asked once per format; the console renders to some the host cannot, e.g.
// R9G9B9E5_SHAREDEXP).
bool renderable(host::DXGI_FORMAT f) {
    static std::atomic<uint8_t> known[256];   // 0 not asked, 1 yes, 2 no
    if ((unsigned)f >= 256) {
        return true;
    }
    uint8_t k = known[f].load(std::memory_order_relaxed);
    if (!k) {
        host::D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{f};
        const bool yes = SUCCEEDED(g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs)) &&
                         (fs.Support1 & host::D3D12_FORMAT_SUPPORT1_RENDER_TARGET);
        k = yes ? 1 : 2;
        known[f].store(k, std::memory_order_relaxed);
    }
    return k == 1;
}

// The DXBC signature part `fourcc` (ISG1, OSG1, PSG1) of a DXIL container: semantic name + index per element, system
// values left out (the host links those itself).
void signature_of(const std::vector<uint8_t>& dxbc, const char* fourcc, std::vector<std::string>& out) {
    const uint8_t* p = dxbc.data();
    const size_t size = dxbc.size();
    if (size < 32 || memcmp(p, "DXBC", 4)) {
        return;
    }
    const uint32_t parts = *(const uint32_t*)(p + 28);
    for (uint32_t i = 0; i < parts && 32 + 4 * (size_t)i + 4 <= size; i++) {
        const uint32_t at = *(const uint32_t*)(p + 32 + 4 * i);
        if ((size_t)at + 8 > size || memcmp(p + at, fourcc, 4)) {
            continue;
        }
        const uint32_t part = *(const uint32_t*)(p + at + 4);
        const uint8_t* d = p + at + 8;
        if ((size_t)at + 8 + part > size || part < 8) {
            return;
        }
        const uint32_t count = *(const uint32_t*)d, first = *(const uint32_t*)(d + 4);
        for (uint32_t e = 0; e < count; e++) {
            const uint8_t* r = d + first + 32 * (size_t)e;
            if (r + 32 > d + part) {
                return;
            }
            const uint32_t name_at = *(const uint32_t*)(r + 4), index = *(const uint32_t*)(r + 8);
            const uint32_t sysval = *(const uint32_t*)(r + 12);
            if (name_at >= part || sysval) {
                continue;
            }
            std::string n((const char*)d + name_at, strnlen((const char*)d + name_at, part - name_at));
            if (!_strnicmp(n.c_str(), "SV_", 3)) {
                continue;
            }
            // byte 25: an input's "always read" components, an output's "never written" ones
            out.push_back(n + "#" + std::to_string(index) + "#" + std::to_string(r[25] & 15));
        }
        return;
    }
}

// The fixed-function state of the packet, in host descriptions (every value is already the D3D12 enum's number).
uint16_t convert_state(const xs::GraphicsState& s, Rec* r) {
    HostState& h = r->base;
    memset(&h, 0, sizeof h);
    h.blend.AlphaToCoverageEnable = s.alpha_to_coverage;
    h.blend.IndependentBlendEnable = s.independent_blend;
    for (int i = 0; i < 8; i++) {
        const xs::GraphicsState::Target& t = s.rt[i];
        host::D3D12_RENDER_TARGET_BLEND_DESC& d = h.blend.RenderTarget[i];
        d.BlendEnable = t.blend;
        d.LogicOpEnable = t.logic;
        d.SrcBlend = (host::D3D12_BLEND)t.src, d.DestBlend = (host::D3D12_BLEND)t.dst, d.BlendOp = (host::D3D12_BLEND_OP)t.op;
        d.SrcBlendAlpha = (host::D3D12_BLEND)t.src_alpha, d.DestBlendAlpha = (host::D3D12_BLEND)t.dst_alpha;
        d.BlendOpAlpha = (host::D3D12_BLEND_OP)t.op_alpha;
        d.LogicOp = (host::D3D12_LOGIC_OP)t.logic_op;
        d.RenderTargetWriteMask = t.write_mask;
    }
    h.sample_mask = s.sample_mask;
    h.raster.FillMode = (host::D3D12_FILL_MODE)s.fill;
    h.raster.CullMode = (host::D3D12_CULL_MODE)s.cull;
    h.raster.FrontCounterClockwise = s.front_ccw;
    h.raster.DepthBias = s.depth_bias;
    h.raster.DepthBiasClamp = s.depth_bias_clamp;
    h.raster.SlopeScaledDepthBias = s.slope_scaled_depth_bias;
    h.raster.DepthClipEnable = s.depth_clip;
    h.raster.MultisampleEnable = s.multisample;
    h.raster.AntialiasedLineEnable = s.aa_lines;
    h.raster.ConservativeRaster = (host::D3D12_CONSERVATIVE_RASTERIZATION_MODE)s.conservative;
    h.depth.DepthEnable = s.depth;
    h.depth.DepthWriteMask = s.depth_write ? host::D3D12_DEPTH_WRITE_MASK_ALL : host::D3D12_DEPTH_WRITE_MASK_ZERO;
    h.depth.DepthFunc = (host::D3D12_COMPARISON_FUNC)s.depth_func;
    h.depth.StencilEnable = s.stencil;
    h.depth.StencilReadMask = s.stencil_read;
    h.depth.StencilWriteMask = s.stencil_write;
    h.depth.FrontFace = stencil_op(s.front);
    h.depth.BackFace = stencil_op(s.back);
    h.depth.DepthBoundsTestEnable = s.depth_bounds;
    if (!s.has_meta) {
        return g_v_no_meta;
    }
    r->targets.NumRenderTargets = s.num_rt;
    for (UINT i = 0; i < 8; i++) {
        r->targets.RTFormats[i] = i < s.num_rt ? host_format((DXGI_FORMAT)s.rt_format[i]) : host::DXGI_FORMAT_UNKNOWN;
        if (i < s.num_rt && s.rt_format[i] && r->targets.RTFormats[i] == host::DXGI_FORMAT_UNKNOWN) {
            return g_v_rt_format;
        }
        if (i < s.num_rt && r->targets.RTFormats[i] != host::DXGI_FORMAT_UNKNOWN && !renderable(r->targets.RTFormats[i])) {
            return g_v_rt_unrenderable;
        }
    }
    r->depth_format = host_format((DXGI_FORMAT)s.dsv_format);   // D16_UNORM_S8_UINT: D16_UNORM (xs_resource.cpp)
    r->d16s8 = s.dsv_format == kD16S8;
    if (s.dsv_format && r->depth_format == host::DXGI_FORMAT_UNKNOWN) {
        return g_v_dsv_format;
    }
    r->sample = {s.samples ? s.samples : 1, 0};
    r->strip = (host::D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)s.strip_cut;
    bool rect = false, quad = false;
    r->topology = pipeline_topology(s.topology, &rect, &quad);
    r->rect = rect;
    return quad ? g_v_quad : 0;
}

// The host's rules the console's state need not follow, made to hold without changing what is drawn:
// - no depth or stencil test without a depth format (the console then tests nothing either);
// - targets past the pipeline's count neither blend nor take a logic op (nothing is written there);
// - no depth format when nothing tests or writes depth or stencil (the host's rule; a bound depth view is then ignored,
//   as on the console).
void host_rules(HostState& h, const Rec* r, host::DXGI_FORMAT* depth_format) {
    *depth_format = r->depth_format;
    if (r->depth_format == host::DXGI_FORMAT_UNKNOWN) {
        h.depth.DepthEnable = h.depth.StencilEnable = h.depth.DepthBoundsTestEnable = FALSE;
        h.depth.DepthWriteMask = host::D3D12_DEPTH_WRITE_MASK_ZERO;
    } else if (!h.depth.DepthEnable && !h.depth.StencilEnable && !h.depth.DepthBoundsTestEnable && !r->writes_depth) {
        *depth_format = host::DXGI_FORMAT_UNKNOWN;
    }
    for (UINT i = r->targets.NumRenderTargets; i < 8; i++) {
        h.blend.RenderTarget[i].BlendEnable = h.blend.RenderTarget[i].LogicOpEnable = FALSE;
    }
}

// XL_GFXPIPE_TRACE=<n>: the records translated from the n-th on say when they start and end (a translation that never
// ends shows as a start without its end), with their inputs written to XL_GFXPIPE_DUMP=<folder outside the tree>.
std::atomic<uint64_t> g_started;
struct TraceNames {
    uint64_t keys[8]{};
    unsigned count = 0;
};
const TraceNames& trace_names() {
    static const TraceNames names = [] {
        TraceNames out;
        wchar_t value[160];
        const DWORD len = GetEnvironmentVariableW(L"XL_GFXPIPE_TRACE_NAME", value, _countof(value));
        if (!len || len >= _countof(value)) return out;
        for (const wchar_t* p = value; *p && out.count < _countof(out.keys);) {
            wchar_t* end;
            const uint64_t key = wcstoull(p, &end, 16);
            if (end == p || (*end && *end != L',')) break;
            if (key) out.keys[out.count++] = key;
            p = *end ? end + 1 : end;
        }
        return out;
    }();
    return names;
}
bool trace_name(uint64_t key) {
    const auto& names = trace_names();
    return std::find(names.keys, names.keys + names.count, key) != names.keys + names.count;
}
void trace_pipeline(const Pipeline* p, const char* what, uint16_t verdict = 0) {
    const auto* src = static_cast<const Source*>(p->source);
    if (!src || !trace_name(src->rec->name.a)) return;
    xl::log("d3d12_xs gfxpipe trace: %016llx pipeline %p %s (%s, promoted %u, claimed %u, record state %u, "
            "thread %lu, verdict %u %s, %llu ms)", src->rec->name.a, p, what, src->ov ? "derived" : "base",
            p->promoted.load(), p->claimed.load(), src->rec->state.load(), GetCurrentThreadId(), verdict,
            verdict ? xsb::verdict_text(verdict) : "", xsb::ms_since_start());
}
void trace_rec(const Rec* r, uint64_t number, const char* what, uint16_t verdict) {
    static const uint64_t from = [] {
        wchar_t value[24];
        return GetEnvironmentVariableW(L"XL_GFXPIPE_TRACE", value, 24) ? (uint64_t)_wtoi64(value) : ~0ull;
    }();
    if (number < from || (trace_names().count && !trace_name(r->name.a))) {
        return;
    }
    xl::log("d3d12_xs gfxpipe trace: record #%llu %016llx%016llx %s (thread %lu, verdict %u, %llu ms)",
            number, r->name.a, r->name.b, what, GetCurrentThreadId(), verdict, xsb::ms_since_start());
    static wchar_t folder[MAX_PATH];
    static const bool dump = GetEnvironmentVariableW(L"XL_GFXPIPE_DUMP", folder, MAX_PATH) != 0;
    if (!dump || strcmp(what, "starts")) {
        return;
    }
    auto write = [&](const char* part, const void* data, size_t size) {
        if (!data || !size) {
            return;
        }
        wchar_t path[MAX_PATH + 96];
        swprintf_s(path, L"%s/%016llx.%hs", folder, r->name.a, part);
        HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD put = 0;
            WriteFile(f, data, (DWORD)size, &put, nullptr);
            CloseHandle(f);
        }
    };
    write("packet", r->head, r->packet_size);
    write("pmeta", r->head + r->packet_size, r->meta_size);
    static const char* const names[kSlots] = {"ps.gpu", "ps.meta", "vs.gpu", "vs.meta", "gs.gpu", "gs.meta", "es.gpu",
                                              "es.meta", "hs.gpu", "hs.meta", "ls.gpu", "ls.meta", "fs.gpu", "fs.meta"};
    for (int i = 0; i < kSlots; i++) {
        if (r->in[i]) {
            write(names[i], r->in[i]->data(), r->in[i]->size);
        }
    }
}

void translate_rec(Rec* r) {
    const uint64_t from = __rdtsc();
    const uint64_t number = g_started.fetch_add(1) + 1;
    trace_rec(r, number, "starts", 0);
    static const xs::Options options = [] {
        xs::Options o;
        o.cache_dir = xsb::cache_dir();   // the translator's on-disk cache, shared with every other pipeline kind
        o.root_far = xsb::root_far_option();   // (translator 132: XL_ROOT_FAR)
        return o;
    }();
    xs::OfflineGraphics g;
    g.packet = std::span<const uint8_t>(r->head, r->packet_size);
    g.meta = std::span<const uint8_t>(r->head + r->packet_size, r->meta_size);
    xs::OfflineStage* stages[7] = {&g.ps, &g.vs, &g.gs, &g.es, &g.hs, &g.ls, &g.fs};
    for (int i = 0; i < 7; i++) {
        stages[i]->code = span_of(r->in[2 * i]);
        stages[i]->meta = span_of(r->in[2 * i + 1]);
    }
    r->native[0] = (uint32_t)(g.vs.code.empty() ? g.gs.code.size() : g.vs.code.size());
    r->native[1] = (uint32_t)g.ps.code.size();
    uint16_t verdict = 0;
    // XL_GFXPIPE=0 (A/B control): every offline graphics pipeline stays a stand-in, as before this file
    static const bool off = [] {
        wchar_t value[4];
        return GetEnvironmentVariableW(L"XL_GFXPIPE", value, 4) && value[0] == L'0';
    }();
    if (off) {
        verdict = g_v_off;
    } else if (!g.es.code.empty() || !g.hs.code.empty() || !g.ls.code.empty()) {
        verdict = g_v_extra_stages;
    }
    xs::GraphicsResult t;
    if (!verdict) {
        t = xs::translate_offline_graphics(g, options);
        if (t.ok && t.ps.refl.light_sections) {
            g_light_sections += t.ps.refl.light_sections;
            g_light_records++;
        }
        // the translator's one documented approximation (f16 transcendentals through the host's functions)
        if (t.ok && (t.vs.refl.f16_host_transcendentals || t.ps.refl.f16_host_transcendentals)) {
            g_f16_host += t.vs.refl.f16_host_transcendentals + t.ps.refl.f16_host_transcendentals;
            g_f16_host_records++;
        }
        // Select an offline measured mesh variant by the original signed program.
        // Its descriptors are checked again at every submission by the DRED journal.
        static const auto measured = [] {
            struct Profile { uint64_t key{}; xs::FloatTable table{}; } profile;
            char text[80]{}, dred[8]{};
            if (!GetEnvironmentVariableA("XL_D3D_DRED_MESH_TABLE", text, sizeof(text))) return profile;
            char* end{};
            profile.key = _strtoui64(text, &end, 16);
            GetEnvironmentVariableA("XL_D3D_DRED", dred, sizeof(dred));
            if (strcmp(dred, "1") || !profile.key || !end || *end != ':' || !xs::parse_float_table(end + 1, profile.table)) {
                xl::log("d3d12_xs: measured mesh requires DRED=1 and signed-program:root:hex-slot-mask");
                TerminateProcess(GetCurrentProcess(), ERROR_INVALID_DATA);
            }
            return profile;
        }();
        if (measured.key && t.vs.ok && t.vs.refl.stage == xs::HwStage::MS && t.vs.dxil.size() >= 20) {
            uint64_t key;
            memcpy(&key, t.vs.dxil.data() + 4, sizeof(key));
            if (key == measured.key) {
                auto opts = options;
                opts.float_table = measured.table;
                opts.require_cached_table = true;
                t = xs::translate_offline_graphics(g, opts);
                if (!t.vs.ok || !t.vs.from_cache) {
                    xl::log("d3d12_xs: measured mesh %016llx unavailable: %s", key, t.vs.error.c_str());
                    TerminateProcess(GetCurrentProcess(), ERROR_INVALID_DATA);
                }
                r->measured_table = true;
            }
        }
        r->vs_wave = t.vs.refl.model == xs::Model::Wave;
        r->ps_wave = t.ps.refl.model == xs::Model::Wave;
        g_stage_from_cache += t.vs.from_cache + t.ps.from_cache;
        g_stage_cold += (!t.vs.from_cache && (t.vs.ok || !t.vs.error.empty())) + (!t.ps.from_cache && (t.ps.ok || !t.ps.error.empty()));
        if (!t.ok) {
            char text[200];
            snprintf(text, sizeof text, "translator: %s", t.error.c_str());
            verdict = xsb::verdict(text);
            static std::atomic<long> said;
            if (said.fetch_add(1) < 8) {
                xl::log("d3d12_xs: offline graphics pipeline (record %016llx) not translated: %s", r->name.a,
                        t.error.substr(0, 300).c_str());
            }
        }
    }
    if (!verdict) {
        verdict = convert_state(t.state, r);
    }
    if (!verdict) {
        r->mesh = t.vs.refl.stage == xs::HwStage::MS;
        if (r->mesh) r->topology = (host::D3D12_PRIMITIVE_TOPOLOGY_TYPE)t.state.mesh_topology;
        r->writes_depth = t.ps.ok && t.ps.refl.writes_depth;
        r->root_params_read = 0;
        r->root_far = 0;
        for (const xs::Result* stage : {&t.vs, &t.ps}) {
            add_needs(stage->refl, r->needs);
            r->conversion_gaps |= xsb::conversion_gaps(stage->refl);
            r->typed_unresolved |= xsb::add_typed_views(r->typed_views, stage->refl);
            for (const xs::Binding& b : stage->refl.bindings) {
                if (b.root_type == 0 || b.root_type == 1 || b.root_type == 3) {
                    r->root_params_read |= b.root_param < 64 ? 1ull << b.root_param : ~0ull;
                }
                if (b.root_type == 1 && b.root_far == xs::RootFarRouted) r->root_far |= b.root_param < 64 ? 1ull << b.root_param : ~0ull;
                if(b.d16_uint_view && b.d16_store_components){
                    if(stage!=&t.ps||stage->refl.model!=xs::Model::Lane||b.cls!=1||b.kind!=10||(b.d16_uint_view!=xs::D16UintWide&&b.d16_uint_view!=xs::D16UintFits8)||b.root_type!=3||b.root_param>=64||b.table_index>=4096||r->d16_graphics.size()>=Pipeline::kD16Max){
                        if(!verdict)verdict=xsb::verdict("d16 graphics store outside a fixed pixel UAV table");
                    }else{
                        const uint32_t need=b.d16_uint_view==xs::D16UintFits8?1u:0u;
                        r->d16_graphics.push_back((need<<24)|(uint32_t(b.root_param)<<16)|b.table_index);
                    }
                }
            }
            {
                bool cbv = false, structured = false;
                for (const xs::Binding& b : stage->refl.bindings) {
                    if (b.cls == 2) {
                        (b.root_type == 1 ? g_reads_cbv_root : g_reads_cbv_table)++;
                        cbv |= b.root_type != 1;
                    } else if (b.cls == 0 && b.kind == 12) {
                        g_reads_structured++;
                        structured = true;
                    } else if (b.cls == 0 && b.kind == 11) {
                        g_reads_raw++;
                    } else if (b.cls == 0 && b.kind == 10) {
                        g_reads_typed++;
                    }
                }
                g_recs_cbv_table += cbv;
                g_recs_structured += structured;
            }
            if (framedump_on() || g_dred_markers) {
                if (!r->dump) {
                    r->dump = new std::vector<xs::Binding>;
                }
                for (xs::Binding b : stage->refl.bindings) {
                    b.pad = stage == &t.ps;
                    r->dump->push_back(b);
                }
            }
            r->flags |= (stage->refl.global_window ? xsb::kGlobalWindow : 0) | (stage->refl.resource_heap ? xsb::kResourceHeap : 0) | (stage->refl.sampler_heap ? xsb::kSamplerHeap : 0);
            taint_writes_note(&r->taint, &stage->refl);
            for (const xs::Binding& b : stage->refl.bindings) {
                if (b.root_type == 3 && b.cls != 3 && b.table_index < 0xFFFFFF) {
                    bool merged = false;
                    for (uint32_t& t : r->table_reads) {
                        if (t >> 24 == b.root_param) {
                            t = (t & 0xFF000000u) | ((t & 0xFFFFFF) > b.table_index + 1 ? (t & 0xFFFFFF) : b.table_index + 1);
                            merged = true;
                        }
                    }
                    if (!merged) {
                        r->table_reads.push_back((uint32_t)b.root_param << 24 | (b.table_index + 1));
                    }
                }
                if (b.cls != 3) {
                    continue;
                }
                if (b.host_space == xs::kImmediateSamplerSpace) {
                    ImmediateSampler sampler{};
                    sampler.reg = (uint8_t)(b.table_index < xs::kImmediateStageSamplers ? b.host_register : 255);
                    sampler.compare = b.compare;
                    sampler.samples_3d = b.sampler_3d;
                    memcpy(sampler.words, b.sampler_words, sizeof sampler.words);
                    r->samplers.push_back(sampler);
                }
                if (b.host_space == xs::kStaticSamplerSpace && b.host_register + 1 > r->static_samplers) {
                    r->static_samplers = (uint8_t)(b.host_register + 1 < 255 ? b.host_register + 1 : 255);
                }
            }
        }
        // channel-class twins (translator 106): each stage's numbering must be what typed_views_ok packs from the
        // pipeline's words (xs_translate.cpp check_twins); the draw then sets the class dword
        for (const xs::Result* stage : {&t.vs, &t.ps}) {
            uint32_t twins = 0;
            if (const char* why = xsb::check_twins(r->typed_views, stage->refl, &twins)) {
                if (!verdict) verdict = xsb::verdict(why);
                break;
            }
            r->channel_classes |= twins != 0;
        }
    }
    if (!verdict && r->mesh && t.ps.ok) {
        // every non-system input of the pixel stage must be an output of the mesh stage (vertex or primitive)
        std::vector<std::string> in, out;
        signature_of(t.ps.dxil, "ISG1", in);
        signature_of(t.vs.dxil, "OSG1", out);
        signature_of(t.vs.dxil, "PSG1", out);
        for (const std::string& e : in) {
            const size_t cut = e.rfind('#');
            const std::string key = e.substr(0, cut + 1);
            const unsigned read = (unsigned)atoi(e.c_str() + cut + 1);
            bool written = false;
            for (const std::string& o : out) {
                if (!o.compare(0, key.size(), key)) {
                    const unsigned never = (unsigned)atoi(o.c_str() + key.size());
                    written = !(read & never);   // every component the pixel stage always reads is written
                    break;
                }
            }
            if (!written) {
                verdict = g_v_linkage;
                break;
            }
        }
    }
    if (!verdict && r->mesh && r->rect) {
        verdict = g_v_mesh_rect;
    }
    if (!verdict) {
        r->vs = dxil_intern(std::move(t.vs.dxil));
        r->ps = t.ps.ok ? dxil_intern(std::move(t.ps.dxil)) : nullptr;
        // the host input layout of the translated vertex program (its fetch routine's), as it is
        if (!r->mesh) {
            size_t chars = 0;
            for (const xs::VertexInput& v : t.vs.refl.vertex_inputs) {
                chars += strnlen(v.semantic, sizeof v.semantic) + 1;
            }
            r->names.reserve(chars);
            for (const xs::VertexInput& v : t.vs.refl.vertex_inputs) {
                host::D3D12_INPUT_ELEMENT_DESC e{};
                e.SemanticName = (const char*)(uintptr_t)r->names.size();   // an offset until the names stop moving
                r->names.append(v.semantic, strnlen(v.semantic, sizeof v.semantic));
                r->names.push_back('\0');
                e.SemanticIndex = v.semantic_index;
                e.Format = host_format((DXGI_FORMAT)v.format);
                e.InputSlot = v.slot;
                e.AlignedByteOffset = v.offset;
                e.InputSlotClass = v.per_instance ? host::D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA
                                                  : host::D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
                e.InstanceDataStepRate = v.per_instance ? v.step_rate : 0;
                r->input.push_back(e);
            }
            for (auto& e : r->input) {
                e.SemanticName = r->names.data() + (uintptr_t)e.SemanticName;
            }
        }
        if (r->rect && pipeline_rect_gs()) {
            // the console's rectangles: the geometry stage of xs_translate.cpp behind the translated vertex program
            r->gs = xsb::rect_geometry(r->vs->data(), r->vs->size(), &r->gs_size, &verdict);
        }
    }
    r->verdict = verdict;
    g_record_bytes += (int64_t)(r->input.capacity() * sizeof r->input[0] + r->names.capacity());
    if (trace_name(r->name.a)) {
        uint64_t vs = 0, ps = 0;
        if (r->vs && r->vs->size() >= 20) memcpy(&vs, r->vs->data() + 4, sizeof vs);
        if (r->ps && r->ps->size() >= 20) memcpy(&ps, r->ps->data() + 4, sizeof ps);
        xl::log("d3d12_xs gfxpipe trace: %016llx stages %s %016llx (%s, cache %u), PS %016llx (%s, cache %u)",
                r->name.a, r->mesh ? "MS" : "VS", vs, r->vs_wave ? "wave" : "lane", t.vs.from_cache,
                ps, r->ps_wave ? "wave" : "lane", t.ps.from_cache);
    }
    trace_rec(r, number, "ends", verdict);
    rec_free_inputs(r);   // what the title gave is not needed again
    g_translated++;
    g_translate_ticks += __rdtsc() - from;
    r->state.store(verdict ? kRecRefused : kRecReady, std::memory_order_release);
}

bool rec_resolve(Rec* r) {
    uint8_t s = r->state.load(std::memory_order_acquire);
    if (s == kRecPending) {
        AcquireSRWLockExclusive(&r->lock);
        if (r->state.load(std::memory_order_acquire) == kRecPending) {
            translate_rec(r);
        }
        ReleaseSRWLockExclusive(&r->lock);
        s = r->state.load(std::memory_order_acquire);
    }
    return s == kRecReady;
}

// ---- the builder ----------------------------------------------------------------------------------------------------
struct OfflineDone {
    HostState s;     // as built (for the log)
    uint64_t from;
};
void offline_end(Pipeline* p, host::ID3D12PipelineState* h, uint16_t verdict, uint64_t from) {
    if (!h) {
        g_standin++;
    }
    pipeline_finish(p, h, verdict);
    trace_pipeline(p, h ? "ready" : "refused", p->verdict);
    g_phase[4]++;
    g_build_ticks += __rdtsc() - from;
    p->m_pFunction->Release(p);
}
void offline_done(Pipeline* p, HRESULT hr, void* context) {
    OfflineDone* d = (OfflineDone*)context;
    if (hr == kCachedReplay) {
        g_build_ticks += __rdtsc() - d->from;
        delete d;
        g_phase[2]++;
        g_phase[4]++;
        pipeline_finish_cached_replay(p);
        p->m_pFunction->Release(p);
        return;
    }
    const HostState& s = d->s;
    const Source* src = (const Source*)p->source;
    const Rec* r = src->rec;
    const RootSignature* root = src->root;
    g_phase[2]++;
    host::ID3D12PipelineState* h = nullptr;
    uint16_t verdict = 0;
    if (SUCCEEDED(hr)) {
        h = p->h;
        p->mesh = r->mesh;
        p->rect = r->gs != nullptr;
        (r->mesh ? g_real_mesh : g_real)++;
        g_real_rect += p->rect;
        static std::atomic<long> said;
        if (said.fetch_add(1) < 12) {
            xl::log("d3d12_xs: offline graphics pipeline %p real: %s stage %zu bytes, pixel %zu bytes, %zu inputs, %u "
                    "targets (format %d), depth format %d (test %d write %d func %d), blend %d, cull %d, topology "
                    "type %d%s%s",
                    p, r->mesh ? "mesh" : "vertex", r->vs->size(), r->ps ? r->ps->size() : 0, r->input.size(),
                    r->targets.NumRenderTargets, (int)r->targets.RTFormats[0], (int)r->depth_format,
                    (int)s.depth.DepthEnable, (int)s.depth.DepthWriteMask, (int)s.depth.DepthFunc,
                    (int)s.blend.RenderTarget[0].BlendEnable, (int)s.raster.CullMode, (int)r->topology,
                    p->rect ? " (rectangles)" : "", src->ov ? " (derived)" : "");
        }
    } else {
        verdict = pipeline_verdict_host_refused();
        static std::atomic<long> said;
        if (said.fetch_add(1) < 8) {
            char text[1600];
            xsb::describe_root_signature(root->key, text, sizeof text);
            xl::log("d3d12_xs: the host refused an offline graphics pipeline (%#lx): %s, %zu inputs, %u targets "
                    "(format %d), depth format %d, topology type %d, root signature %s",
                    hr, r->mesh ? "mesh" : "vertex", r->input.size(), r->targets.NumRenderTargets,
                    (int)r->targets.RTFormats[0], (int)r->depth_format, (int)r->topology, text);
        }
    }
    const uint64_t from = d->from;
    delete d;
    offline_end(p, h, verdict, from);
}

void build(void* arg) {
    Pipeline* p = (Pipeline*)arg;
    if (p->claimed.exchange(1)) {   // built already (promoted, then its queued job came up), or being built
        p->m_pFunction->Release(p);
        return;
    }
    g_phase[0]++;
    const Source* src = (const Source*)p->source;
    Rec* r = src->rec;
    const uint64_t from = __rdtsc();
    trace_pipeline(p, "builder entered");
    if (src->ov && src->ov->pixel_verdict) {
        offline_end(p, nullptr, src->ov->pixel_verdict, from);
        return;
    }
    uint16_t verdict = rec_resolve(r) ? 0 : r->verdict;
    if (!verdict) taint_publish(&p->taint, r->taint);   // (eitaint; before the pipeline is published)
    g_phase[1]++;
    RootSignature* root = src->root;
    if (!verdict && (!root || root->verdict)) {
        verdict = pipeline_verdict_no_root();
    }
    if (!verdict) {
        verdict = pipeline_heap_check(r->flags, root);
    }
    p->global_window = (r->flags & xsb::kGlobalWindow) != 0;
    p->heap_index = (r->flags & xsb::kResourceHeap) != 0;
    if (!verdict && r->static_samplers > root->static_samplers) verdict = g_v_static_sampler;
    if (!verdict) verdict = check_needs(r->needs, root);
    if (!verdict) verdict = root_far_check(r->root_far, root, false);   // (translator 132)
    if (!verdict) verdict = gfxpipe_sampler_block(root, r->samplers, &p->sampler_block, r->name.a);
    if (!verdict)
        for (uint32_t t : r->table_reads)
            include_table_read(root, t >> 24, t & 0xffffff);
    HostState s{};
    if (!verdict) {
        s = effective_state(r, src->ov);
        // D16_UNORM_S8_UINT is the host's D16_UNORM: a stencil test (the packet's or a derived group's) has no plane
        if (r->d16s8 && s.depth.StencilEnable) {
            verdict = g_v_d16s8_stencil;
        }
    }
    if (!verdict) {
        host::DXGI_FORMAT depth_format;
        host_rules(s, r, &depth_format);
        p->root_params_read = r->root_params_read;   // (before the pipeline is published)
        p->root_far_routed = r->root_far;              // (rootfar2)
        p->typed_views = r->typed_views.data();
        p->typed_view_words = (uint32_t)r->typed_views.size();
        p->typed_unresolved = r->typed_unresolved;
        p->channel_classes = r->channel_classes;
        p->conversion_gaps = r->conversion_gaps | ((r->ps && rtv_converts(r->targets, s.blend)) ? 8 : 0);
        p->graphics_key = r->name.a;
        if(!r->d16_graphics.empty()){
            p->d16_root_key=root->key;
            for(uint32_t encoded:r->d16_graphics){
                const uint32_t param=(encoded>>16)&63u,slot=encoded&65535u;
                if(encoded>>24)p->d16_fits_uint8|=1u<<p->d16_count;
                p->d16_param[p->d16_count]=uint8_t(param);
                p->d16_slot[p->d16_count++]=uint16_t(slot);
            }
        }
        StreamWriter w;
        pcache::Name name{0x6f66666c696e65ull, 0x7069706531ull};   // "offline", "pipe1"
        pcache::fold(name, root->host_key);
        w.put<host::ID3D12RootSignature*>(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root->h);
        auto stage = [&](UINT kind, const Dxil* dxil) {
            if (dxil) {
                w.put(kind, host::D3D12_SHADER_BYTECODE{dxil->data(), dxil->size()});
                pcache::fold(name, kind);
                pcache::fold_shader(name, dxil->key, dxil->size());
            }
        };
        stage(r->mesh ? host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS : host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, r->vs);
        stage(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, r->ps);
        if (r->gs) {
            w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, host::D3D12_SHADER_BYTECODE{r->gs, r->gs_size});
            pcache::fold(name, host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS);
            pcache::fold_shader(name, r->gs, r->gs_size);
        }
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, s.blend);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, s.sample_mask);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, s.raster);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, s.depth);
        if (!r->mesh) {
            w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT,
                  host::D3D12_INPUT_LAYOUT_DESC{r->input.data(), (UINT)r->input.size()});
            w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE, r->strip);
            w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, r->topology);
        }
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, r->targets);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, depth_format);
        w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, r->sample);
        // The mesh shader declares its output topology. Repeating it in the stream
        // lets the driver validate cached PSOs. Its DXIL already identifies it in the cache key.
        if (r->mesh && r->topology != host::D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED)
            w.put(host::D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, r->topology);
        // every state field by value (the input layout without its name pointers, the names by their text)
        pcache::fold_bytes(name, &s, sizeof s);
        pcache::fold(name, r->mesh ? 0x6d657368ull : ((uint64_t)r->strip << 32) | (uint64_t)r->topology);
        pcache::fold_bytes(name, &r->targets, sizeof r->targets);
        pcache::fold(name, ((uint64_t)depth_format << 40) | ((uint64_t)r->sample.Count << 20) | r->sample.Quality);
        for (const host::D3D12_INPUT_ELEMENT_DESC& in : r->input) {
            host::D3D12_INPUT_ELEMENT_DESC e = in;
            pcache::fold_bytes(name, e.SemanticName, strlen(e.SemanticName));
            e.SemanticName = nullptr;
            pcache::fold_bytes(name, &e, sizeof e);
        }
        CompileNote note{};
        note.key = r->name.a;
        note.dxil[0] = (uint32_t)r->vs->size();
        note.dxil[1] = r->ps ? (uint32_t)r->ps->size() : 0;
        note.dxil[2] = r->gs_size;
        note.native[0] = r->native[0];
        note.native[1] = r->native[1];
        note.kind = r->mesh ? 3 : 2;
        compile_note(note);
        g_phase[3]++;
        OfflineDone* d = new OfflineDone{s, from};
        pipeline_host_async(p, w, name, root, false, note, offline_done, d);
        return;
    }
    offline_end(p, nullptr, verdict, from);
}

// The record for a pipeline's inputs: found by content, or made (copying what is new).
Rec* rec_for(const D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE* state) {
    const D3D12XBOX_DESERIALIZE_SHADER* shaders[7] = {&state->PS, &state->VS, &state->GS, &state->ES,
                                                      &state->HS, &state->LS, &state->FS};
    const void* data[kSlots];
    size_t size[kSlots];
    uint64_t hash[kSlots];
    const uint64_t t0 = __rdtsc();
    pcache::Name name{0x7265636f7264ull, 0x32ull};   // "record", 2
    auto add = [&](const void* p, size_t n) {
        const auto key = pcache::blob_key(p, n);
        pcache::fold(name, n);
        pcache::fold(name, key.a);
        pcache::fold(name, key.b);
        return key.a;
    };
    add(state->pPacket, state->pPacket ? state->PacketSize : 0);
    add(state->pMetaData, state->pMetaData ? state->MetaDataSize : 0);
    for (int i = 0; i < 7; i++) {
        data[2 * i] = shaders[i]->pGpuInstructions;
        size[2 * i] = data[2 * i] ? shaders[i]->GpuInstructionsSize : 0;
        data[2 * i + 1] = shaders[i]->pMetaData;
        size[2 * i + 1] = data[2 * i + 1] ? shaders[i]->MetaDataSize : 0;
        hash[2 * i] = add(data[2 * i], size[2 * i]);
        hash[2 * i + 1] = add(data[2 * i + 1], size[2 * i + 1]);
    }
    const uint64_t hashed = __rdtsc();
    g_call_split[0] += hashed - t0;
    AcquireSRWLockShared(&g_recs_lock);
    Rec* found = nullptr;
    if (g_recs) {
        auto it = g_recs->find(name);
        if (it != g_recs->end()) {
            found = it->second;
            found->refs++;   // under the lock: rec_release erases only a record whose count stayed 0
        }
    }
    ReleaseSRWLockShared(&g_recs_lock);
    g_call_split[1] += __rdtsc() - hashed;
    if (found) {
        g_record_hits++;
        return found;
    }
    const uint64_t copy_from = __rdtsc();
    Rec* r = new Rec{};
    InitializeSRWLock(&r->lock);
    r->name = name;
    r->refs = 1;
    r->packet_size = state->pPacket ? (uint32_t)state->PacketSize : 0;
    r->meta_size = state->pMetaData ? (uint32_t)state->MetaDataSize : 0;
    r->head = new uint8_t[r->packet_size + r->meta_size + 1];
    if (r->packet_size) memcpy(r->head, state->pPacket, r->packet_size);
    if (r->meta_size) memcpy(r->head + r->packet_size, state->pMetaData, r->meta_size);
    held(r->packet_size + r->meta_size);
    for (int i = 0; i < kSlots; i++) {
        r->in[i] = size[i] ? bytes_intern(data[i], size[i], hash[i]) : nullptr;
    }
    AcquireSRWLockExclusive(&g_recs_lock);
    if (!g_recs) {
        g_recs = new std::unordered_map<pcache::Name, Rec*, NameHash>();
        g_recs->reserve(32768);
    }
    auto [where, made] = g_recs->emplace(name, r);
    if (!made) {
        where->second->refs++;
    }
    Rec* out = where->second;
    ReleaseSRWLockExclusive(&g_recs_lock);
    if (!made) {   // another thread was first
        rec_free_inputs(r);
        delete r;
        g_record_hits++;
        return out;
    }
    g_records++;
    g_record_bytes += sizeof(Rec);
    g_call_split[2] += __rdtsc() - copy_from;
    return out;
}

std::atomic<uint64_t> g_promoted, g_lazy, g_lazy_built;

// Derived pipelines are built when a list first binds them (XL_GFXPIPE_LAZY=0: at once, like their bases): the title
// derives 43,000 and their host descriptions are nearly all distinct, so building them all up front cost 39,000 host
// compiles per start (100 s at four compiles at a time) for pipelines most frames never bind. A lazy pipeline costs
// its record (and its share of the base's translated record) until then.
bool lazy_derived() {
    static const bool lazy = [] {
        wchar_t value[4];
        return !(GetEnvironmentVariableW(L"XL_GFXPIPE_LAZY", value, 4) && value[0] == L'0');
    }();
    return lazy;
}

HRESULT hand_out_source(Rec* rec, RootSignature* root, const Overrides* ov, REFIID iid, void** out,
                        bool reuse_cached_replay = false) {
    Pipeline* p = pipeline_record(false, nullptr, reuse_cached_replay && !out);
    Source* src = new Source{rec, root, ov};
    p->source = src;
    if (ov && lazy_derived()) {
        p->lazy = 1;
        trace_pipeline(p, "created lazy");
        g_lazy++;
        if (!out) {
            p->m_pFunction->Release(p);
            return S_FALSE;
        }
        HRESULT hr = p->m_pFunction->QueryInterface(p, iid, out);
        p->m_pFunction->Release(p);
        return hr;
    }
    trace_pipeline(p, "submitting eager builder");
    return pipeline_hand_out(p, build, iid, out);
}

// ---- mesh draws ------------------------------------------------------------------------------------------------------
// The console: all mesh dispatches are one-dimensional (Y and Z must be 1) and X is not bound by 64K (docs, "Mesh
// Shaders on Xbox Series"). The translated mesh program takes its group from SV_GroupID.x (README of src\shader, 2b), so
// the host call is the title's counts as they are; counts the host cannot take (a dimension over 65,535 or more than
// 2^22 groups) are left out and counted (TODO: split them with a group base the program adds; a translator change).
List* LL(ID3D12GraphicsCommandList* list) { return static_cast<List*>(list); }

template<bool profile>
void mesh_draw(List* l, UINT x, UINT y, UINT z) {
    struct Taint {   // (eitaint, xs_list.cpp TaintGuard: a mesh draw left out taints what its stages write)
        List* l;
        bool ran = false;
        ~Taint() { taint_after(l, false, ran); }
    } taint{l};
    if (l->graphics != kRun) {
        if (l->graphics == kSkipPending) {
            l->calls.pending_draws++;
        } else {
            l->calls.standin_draws++;
            const uint16_t verdict = l->graphics == kSkipSamplerHeap ? sampler_heap_missing_verdict() : l->graphics_verdict;
            g_skipped_by_verdict[verdict & 511].fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    if (!l->graphics_pipeline || !l->graphics_pipeline->mesh) {
        g_mesh_draws_wrong_pipeline.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (x > 65535 || y > 65535 || z > 65535 || (uint64_t)x * y * z > (1u << 22)) {
        g_mesh_draws_too_large.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    windows_ready(l, false);
    if (l->failed_tables[0] && failed_table_verdict(l, false)) return;
    if (!root_views_ok(l, false)) return;
    if (!bind_global_window(l, false)) return;
    if (!typed_views_ok(l, false)) return;   // (the last gate: audit S3)
    taint.ran = true;
    l->calls.draws++;
    l->calls.mesh_draws++;
    l->calls.draws_zero_root += l->root_zero_graphics;
    l->calls.draws_null_read += l->root_zero_graphics && l->root_memo[0] == kRootMemoNullRead;
    list_work(l);
    uint32_t sample;
    if constexpr (profile) sample = timing_program_begin(l, false);
    if (g_dred_markers)
        dred_mesh(l, x, y, z);
    l->h->DispatchMesh(x, y, z);
    if constexpr (profile) timing_program_end(l, sample);
}
template<bool profile>
void D3DAPI dispatch_mesh(ID3D12GraphicsCommandList6* list, UINT x, UINT y, UINT z) {
    mesh_draw<profile>(static_cast<List*>(list), x, y, z);
}
// DispatchMeshX: flags 1 launches the amplification stage (none in this title's pipelines; not written); with flags 0
// the payload pointer is the mesh program's input from an amplification stage, which no translated program reads.
template<bool profile>
void D3DAPI dispatch_mesh_x(ID3D12GraphicsCommandList* list, UINT x, UINT64 flags, UINT64 indirect_args, UINT64 payload) {
    (void)indirect_args;
    if (flags & 1) {
        g_mesh_draws_amplification.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_mesh_draws_payload.fetch_add(payload != 0, std::memory_order_relaxed);
    mesh_draw<profile>(LL(list), x, 1, 1);
}

}  // namespace

uint64_t gfxpipe_traced_key(const Pipeline* p) {
    const auto* src = static_cast<const Source*>(p->source);
    return src && trace_name(src->rec->name.a) ? src->rec->name.a : 0;
}

// A list binds a pipeline still pending: move it ahead of background work. Called from pipeline_use (xs.h) on
// the recording thread: one exchange and, the first time only, a reference and a job in the first-bind queue.
void pipeline_promote(Pipeline* p) {
    if (p->promoted.exchange(1)) {
        return;
    }
    trace_pipeline(p, "first pending bind");
    compile_promote(p);   // its compile, when it waits in the compile threads' queue
    if (!p->source || p->claimed.load()) {
        return;
    }
    g_promoted++;
    g_lazy_built += p->lazy;
    p->m_pFunction->AddRef(p);   // the urgent job's reference
    trace_pipeline(p, "submitting urgent builder");
    xsb::submit_urgent(build, p);
}

// ---- root signatures, and programs of the other pipeline kinds ---------------------------------------------------------
void root_layout(const void* blob, size_t size, uint8_t* params, uint8_t kinds[64], uint8_t values[64]) {
    *params = 0xFF;   // unknown until read
    memset(kinds, 0, 64);
    memset(values, 0, 64);
    if (!g_host.create_versioned_deserializer) {
        return;
    }
    host::ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    const host::D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
    if (FAILED(g_host.create_versioned_deserializer(blob, size, __uuidof(host::ID3D12VersionedRootSignatureDeserializer),
                                                    (void**)&d)) ||
        FAILED(d->GetRootSignatureDescAtVersion(host::D3D_ROOT_SIGNATURE_VERSION_1_1, &desc)) ||
        desc->Desc_1_1.NumParameters > 64) {
        if (d) {
            d->Release();
        }
        return;
    }
    const host::D3D12_ROOT_SIGNATURE_DESC1& t = desc->Desc_1_1;
    for (UINT i = 0; i < t.NumParameters; i++) {
        const host::D3D12_ROOT_PARAMETER1& p = t.pParameters[i];
        switch (p.ParameterType) {
        case host::D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            kinds[i] = kParamConstants;
            values[i] = (uint8_t)(p.Constants.Num32BitValues < 255 ? p.Constants.Num32BitValues : 255);
            break;
        case host::D3D12_ROOT_PARAMETER_TYPE_CBV: kinds[i] = kParamCbv; break;
        case host::D3D12_ROOT_PARAMETER_TYPE_SRV: kinds[i] = kParamSrv; break;
        case host::D3D12_ROOT_PARAMETER_TYPE_UAV: kinds[i] = kParamUav; break;
        default: {
            // the derived table covers every class it holds (xs_translate.cpp): resources, or samplers
            bool samplers = false;
            for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; r++) {
                samplers |= p.DescriptorTable.pDescriptorRanges[r].RangeType == host::D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            }
            kinds[i] = samplers ? kParamSamplerTable : kParamTable;
        }
        }
    }
    *params = (uint8_t)t.NumParameters;
    d->Release();
}

uint16_t gfxpipe_sampler_block(const RootSignature* root, const std::vector<ImmediateSampler>& samplers,
                               uint16_t* block, uint64_t key, bool compute) {
    if (samplers.empty()) return 0;
    static const bool census = [] {
        char flag[4]{};
        return GetEnvironmentVariableA("XL_D3D_SAMPLER_CENSUS", flag, sizeof flag) && flag[0] == '1';
    }();
    std::array<ImmediateSampler, xs::kImmediateTableSamplers> unique;
    uint32_t count = 0;
    const char* refusal = nullptr;
    bool aniso = false, volume = false;
    for (const ImmediateSampler& s : samplers) {
        const SamplerStateCheck check = s.reg >= xs::kImmediateTableSamplers
            ? SamplerStateCheck{"constant sampler register exceeds its stage's table range"}
            : check_immediate_sampler(s.words, s.samples_3d, s.compare);
        const char* state = check.refusal;
        aniso |= check.kind == SamplerClass::AnisoApiEquivalent;
        volume |= check.kind == SamplerClass::VolumeSdk;
        if (census)
            xl::log("d3d12_xs sampler census %s %016llx s%u %u %08x %08x %08x %08x %s",
                    compute ? "cs" : "gfx", key, s.reg, s.compare,
                    s.words[0], s.words[1], s.words[2], s.words[3], state ? state : sampler_class_name(check.kind));
        if (state) {
            if (!refusal) refusal = state;
            continue;
        }
        const auto end = unique.begin() + count;
        const auto found = std::find_if(unique.begin(), end, [&](const ImmediateSampler& other) { return other.reg == s.reg; });
        if (found == end) unique[count++] = s;
        else if (found->compare != s.compare || memcmp(found->words, s.words, sizeof s.words))
            refusal = "graphics stages disagree on an immediate sampler register";
    }
    if (refusal) return xsb::verdict(refusal);
    if (root->sampler_param == 0xFF) {
        static const uint16_t no_dword = xsb::verdict("root signature has no DWORD for an immediate sampler table");
        return no_dword;
    }
    *block = immediate_block(unique.data(), count);
    if (*block) {
        if (aniso) g_aniso_api_equivalent.fetch_add(1, std::memory_order_relaxed);
        if (volume) g_volume_sdk.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    static const uint16_t full = xsb::verdict("immediate sampler blocks exhausted");
    return full;
}

uint16_t sampler_heap_missing_verdict() {
    static const uint16_t id = xsb::verdict("immediate sampler block needs a compatible bound sampler heap");
    return id;
}

void taint_writes_note(TaintWrites* t, const void* reflection) {
    const auto* r = static_cast<const xs::Reflection*>(reflection);
    if (!r) return;
    for (const xs::Binding& b : r->bindings) {
        // buffer UAVs the code writes: typed buffer (10), raw (11), structured (12)
        if (b.cls != 1 || !b.written || b.kind < 10 || b.kind > 12) continue;
        if ((b.root_type != 3 && b.root_type != 1) || b.root_param >= 64 || b.table_index > UINT16_MAX) {
            t->heap = 1;   // through the resource heap (index in the code) or out of range: not placed
            continue;
        }
        bool seen = false;
        for (uint8_t i = 0; i < t->n && !seen; ++i)
            seen = t->w[i].root_type == b.root_type && t->w[i].param == b.root_param && t->w[i].index == b.table_index;
        if (seen) continue;
        if (t->n == TaintWrites::kMax) {
            t->heap = 1;
            continue;
        }
        t->w[t->n++] = {b.root_type, b.root_param, uint16_t(b.root_type == 3 ? b.table_index : 0)};
    }
    t->known = 1;
}

// Cross-lane d16 programs whose GPU time at the title's dispatch size is measured (CONTRIBUTING.md, the wave-model gate),
// admitted by their program key AND the content key of the measured DXIL: a later translator that changes the text
// falls back to the timing refusal below (with a log line naming the new text) instead of running unmeasured.
// XL_D16_TIMED=0 refuses them again (the A/B control).
struct TimedD16 {
    uint64_t program[2], dxil[2];
    const char* what;
};
constexpr TimedD16 kTimedD16[] = {
    // lightprod (xl-scratch\claude-lightprod\xstime): the light-cluster grid builder, Dispatch(8, 4, 32) in the world
    // lists L116/L319/L522 (32x16x64 cells, one thread each); writes 0x17656d0000, 0x1765690000 and the R16F volume
    // 0x1765730000. Paired form, 0 sites, 0 g-loops; xstime on the RTX 5080: 0.0025 ms (synthetic inputs, every cell
    // on the early path), 0.036 ms with every cell on the heavy path (254-round cascade loop, every cell appended).
    {{0x2c950b8a8e4cd6c8ull, 0x648283b6b470bb88ull}, {0x6e2dd8647d802528ull, 0x81a2f17dd5461cf0ull},
     "light-cluster grid builder 2c950b8a8e4cd6c8"},
};
static_assert(sizeof kTimedD16 / sizeof kTimedD16[0] == 1);

static bool timed_d16_enabled() {
    static const bool on = [] {
        wchar_t v[4] = {};
        return !(GetEnvironmentVariableW(L"XL_D16_TIMED", v, 4) && v[0] == L'0');
    }();
    return on;
}

static bool timed_d16_program(const xsb::Program* program) {
    if (!timed_d16_enabled()) return false;
    uint64_t key[2];
    memcpy(key, program->key, sizeof key);
    for (const TimedD16& t : kTimedD16) {
        if (key[0] != t.program[0] || key[1] != t.program[1]) continue;
        const xl::ContentKey text = xl::content_key(program->dxil, program->size);
        if (text.a == t.dxil[0] && text.b == t.dxil[1]) {
            static std::atomic<long> said;
            if (said.fetch_add(1, std::memory_order_relaxed) < 4)
                xl::log("d3d12_xs: %s admitted (cross-lane d16 store, GPU time measured)", t.what);
            return true;
        }
        static std::atomic<long> said;
        if (said.fetch_add(1, std::memory_order_relaxed) < 4)
            xl::log("d3d12_xs: %s has a new text (DXIL %016llx %016llx, measured %016llx %016llx): refused until re-measured",
                    t.what, (unsigned long long)text.a, (unsigned long long)text.b, (unsigned long long)t.dxil[0],
                    (unsigned long long)t.dxil[1]);
        return false;
    }
    return false;
}

uint16_t gfxpipe_program_check(const xsb::Program* program, const RootSignature* root,
                               std::vector<ImmediateSampler>& samplers, Pipeline* compute) {
    verdicts_init();
    const xs::Reflection* r = (const xs::Reflection*)program->reflection;
    if (!r || !root) {
        return 0;
    }
    if (compute) {
        // The view tables the program reads and how far (xs.h Pipeline::view_extent, by rank). eitaint (audit S3 of
        // eifix): an entry at 65,535 or beyond has no extent of 16 bits; refused by name (before: it added nothing to
        // the extent, and a table bound shorter than it was not caught).
        uint16_t extent[64] = {};
        for (const xs::Binding& b : r->bindings) {
            if (b.root_type != 3 || b.cls == 3 || b.root_param >= 64) continue;
            if (b.table_index >= UINT16_MAX) {
                static const uint16_t past_16bit = xsb::verdict("compute program reads a view table entry past 65,534 (no extent kept)");
                return past_16bit;
            }
            compute->required_view_tables |= 1ull << b.root_param;
            extent[b.root_param] = (std::max)(extent[b.root_param], uint16_t(b.table_index + 1));
        }
        unsigned rank = 0;
        for (uint64_t m = compute->required_view_tables; m && rank < Pipeline::kExtentTables; m &= m - 1)
            compute->view_extent[rank++] = extent[std::countr_zero(m)];
    }
    for (const xs::Binding& b : r->bindings) {
        // Raw UAVs read from view tables: every dispatch checks their entries for typed or structured host views and
        // binds raw aliases of those (xs_list.cpp raw_uav_tables). The title's programs have up to 6 (world58 cache).
        if (compute && b.cls == 1 && b.kind == 11 && b.root_type == 3 && b.root_param < 64) {
            constexpr size_t most = sizeof compute->raw_uavs / sizeof compute->raw_uavs[0];
            if (compute->raw_uav_count == most || b.table_index >= kRingMaxTable) {
                static const uint16_t too_many = xsb::verdict("more than 8 raw UAVs in view tables, or one past 4096 entries");
                return too_many;
            }
            const uint32_t key = uint32_t(b.root_param) << 16 | b.table_index;
            uint32_t at = compute->raw_uav_count++;
            for (; at && compute->raw_uavs[at - 1] > key; --at) compute->raw_uavs[at] = compute->raw_uavs[at - 1];
            compute->raw_uavs[at] = key;
        }
        if (b.checked_float_view) {
            if (!compute || b.root_param >= 64 || b.table_index >= 64 ||
                ((compute->float_input_slots || compute->float_output_slots) && compute->float_input_param != b.root_param)) {
                static const uint16_t unsupported = xsb::verdict("conditional float loads require one verified view table");
                return unsupported;
            }
            compute->float_input_param = b.root_param;
            (b.cls == 1 ? compute->float_output_slots : compute->float_input_slots) |= 1ull << b.table_index;
        }
        if (b.d16_uint_view) {
            // (the GPU-timing gate is the d16 store's; a typed buffer atomic, D16UintR32, is one host atomic in any model)
            if (r->model != xs::Model::Lane && b.d16_uint_view != xs::D16UintR32 && !timed_d16_program(program)) {
                static const uint16_t unmeasured = xsb::verdict("software wave d16 store needs GPU timing at title dispatch size");
                return unmeasured;
            }
            // proven per dispatch (xs_list.cpp d16_views_proven): an entry of a compute view table, at most kD16Max
            if (!compute || compute->d16_count >= Pipeline::kD16Max || b.root_type != 3 || b.root_param >= 64 ||
                b.root_param >= root->params || b.table_index >= UINT16_MAX) {
                static const uint16_t unsupported = xsb::verdict("scalar d16 store outside a compute view table");
                return unsupported;
            }
            if (b.d16_uint_view == xs::D16UintFits8) compute->d16_fits_uint8 |= 1u << compute->d16_count;
            if (b.d16_uint_view == xs::D16UintR32) compute->d16_r32 |= 1u << compute->d16_count;
            compute->d16_param[compute->d16_count] = (uint8_t)b.root_param;
            compute->d16_slot[compute->d16_count++] = (uint16_t)b.table_index;
            compute->d16_root_key = root->key;
        }
        if (b.cls != 3 || (b.host_space != xs::kImmediateSamplerSpace && b.host_space != xs::kStaticSamplerSpace))
            continue;
        const bool space99 = b.host_space == xs::kStaticSamplerSpace;
        if (space99 && b.host_register < root->static_samplers) continue;
        if (space99) return g_v_static_sampler; // A missing title static sampler needs evidence of its state.
        ImmediateSampler sampler{};
        sampler.reg = (uint8_t)(b.table_index < xs::kImmediateStageSamplers ? b.host_register : 255);
        sampler.compare = b.compare;
        sampler.samples_3d = b.sampler_3d;
        memcpy(sampler.words, b.sampler_words, sizeof sampler.words);
        samplers.push_back(sampler);
    }
    std::vector<uint16_t> needs;
    add_needs(*r, needs);
    const uint16_t verdict = check_needs(needs, root);
    if (!verdict) {
        for (const Binding& b : r->bindings)
            if (b.root_type == 3 && b.cls != 3 && b.table_index < UINT32_MAX)
                include_table_read(root, b.root_param, b.table_index + 1);
    }
    return verdict;
}

// ---- the title's calls ----------------------------------------------------------------------------------------------
HRESULT gfxpipe_create(const D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE* state, REFIID iid, void** out,
                       bool reuse_cached_replay) {
    const uint64_t from = __rdtsc();
    verdicts_init();
    g_made++;
    Rec* rec = rec_for(state);
    const uint64_t handing = __rdtsc();
    HRESULT hr = hand_out_source(rec, pipeline_root_ref(state->pRootSignature), nullptr, iid, out, reuse_cached_replay);
    const uint64_t to = __rdtsc();
    g_call_split[3] += to - handing;
    g_call_ticks += to - from;
    return hr;
}

bool gfxpipe_derive(Pipeline* from, UINT count, const D3D12XBOX_DERIVED_GRAPHICS_STATE_DESC* descs, REFIID iid,
                    void** out, HRESULT* hr) {
    const Source* base = (const Source*)from->source;
    if (!base) {
        return false;
    }
    g_derived++;
    Overrides o{};
    if (base->ov) {
        o = *base->ov;
    }
    for (UINT i = 0; i < count; i++) {
        const D3D12XBOX_DERIVED_GRAPHICS_STATE_DESC& d = descs[i];
        switch (d.Type) {
        case D3D12XBOX_DERIVED_GRAPHICS_STATE_TYPE_DEPTH_STENCIL:
            static_assert(sizeof(D3D12_DEPTH_STENCIL_DESC) == sizeof(host::D3D12_DEPTH_STENCIL_DESC));
            memcpy(&o.s.depth, &d.DepthStencilDesc, sizeof d.DepthStencilDesc);   // DESC1 = DESC + depth bounds
            o.mask |= kOvDepth;
            break;
        case D3D12XBOX_DERIVED_GRAPHICS_STATE_TYPE_RASTERIZER:
            static_assert(sizeof(D3D12_RASTERIZER_DESC) == sizeof(host::D3D12_RASTERIZER_DESC));
            memcpy(&o.s.raster, &d.RasterizerDesc, sizeof o.s.raster);
            o.mask |= kOvRaster;
            break;
        case D3D12XBOX_DERIVED_GRAPHICS_STATE_TYPE_BLEND:
            static_assert(sizeof(D3D12_BLEND_DESC) == sizeof(host::D3D12_BLEND_DESC));
            memcpy(&o.s.blend, &d.BlendDesc, sizeof o.s.blend);
            o.mask |= kOvBlend;
            break;
        case D3D12XBOX_DERIVED_GRAPHICS_STATE_TYPE_SAMPLE_MASK:
            o.s.sample_mask = d.SampleMask;
            o.mask |= kOvSampleMask;
            break;
        case D3D12XBOX_DERIVED_GRAPHICS_STATE_TYPE_PIXEL_SHADER_OPTIONS: {
            const char* why = pixel_depth_override(d.PixelShaderOptions);
            o.pixel_verdict = why ? xsb::verdict(why) : 0;
            break;
        }
        default:   // remaining console-only groups
            g_derived_ignored_groups++;
            break;
        }
    }
    g_derived_applied += o.mask != 0;
    base->rec->refs++;
    *hr = hand_out_source(base->rec, pipeline_root_ref(base->root), (o.mask || o.pixel_verdict) ? overrides_intern(o) : nullptr, iid, out);
    return true;
}

void gfxpipe_release(Pipeline* p) {
    Source* src = (Source*)p->source;
    p->source = nullptr;
    rec_release(src->rec);
    if (src->root) {
        src->root->m_pFunction->Release(src->root);
    }
    delete src;
}

void gfxpipe_list_table_init() {
    D3D12GraphicsCommandList_Function_Table& t = *(D3D12GraphicsCommandList_Function_Table*)&list_table;
    D3D12GraphicsCommandList6_Function_Table& t6 = *(D3D12GraphicsCommandList6_Function_Table*)&list_table;
    if (g_world_profile) XS_SET(5, list_table, t6.DispatchMesh, dispatch_mesh<true>);
    else XS_SET(5, list_table, t6.DispatchMesh, dispatch_mesh<false>);
    if (g_world_profile) XS_SET(5, list_table, t.DispatchMeshX, dispatch_mesh_x<true>);
    else XS_SET(5, list_table, t.DispatchMeshX, dispatch_mesh_x<false>);
}

// What the translated stages read buffers as (records translated without a verdict): the translator's need for buffer
// descriptors (README, "Translator needs": table constant buffers and structured buffers read as raw buffers).
void gfxpipe_log() {
    xl::log("d3d12_xs sampler policy: anisotropic_api_equivalent %llu allocated pipelines (enabled %u), "
            "volume_sdk %llu allocated pipelines", g_aniso_api_equivalent.load(),
            (unsigned)sampler_aniso_equiv_enabled(), g_volume_sdk.load());
    xl::log("d3d12_xs buffer reads of translated graphics records: table constant buffers %llu (in %llu records), root "
            "constant buffers %llu, structured buffers %llu (in %llu records), raw %llu, typed %llu",
            g_reads_cbv_table.load(), g_recs_cbv_table.load(), g_reads_cbv_root.load(), g_reads_structured.load(),
            g_recs_structured.load(), g_reads_raw.load(), g_reads_typed.load());
    xl::log("d3d12_xs offline graphics builders: entered %llu, record resolved %llu, host pipeline asked %llu, answered "
            "%llu, finished %llu; translations started %llu; the title's calls: hashing %.0f ms, record lookup %.0f ms, "
            "copies %.0f ms, hand-out %.0f ms", g_phase[0].load(), g_phase[1].load(), g_phase[3].load(),
            g_phase[2].load(), g_phase[4].load(), g_started.load(), tsc_ms(g_call_split[0]), tsc_ms(g_call_split[1]),
            tsc_ms(g_call_split[2]), tsc_ms(g_call_split[3]));
    xl::log("d3d12_xs offline graphics pipelines: %llu made (%.2f us each on the title's threads), %llu distinct inputs "
            "(%llu shared a record), stage blobs %llu distinct (%llu shared); translated %llu records (%.0f ms on the "
            "pool; stages from the translator's cache %llu, translated now %llu); real %llu vertex + %llu mesh (%llu of "
            "them rectangles), stand-in %llu; build latency (start to host pipeline, queues included) %.0f ms in all",
            g_made.load(), g_made ? tsc_ms(g_call_ticks.load()) * 1000.0 / g_made.load() : 0.0, g_records.load(),
            g_record_hits.load(), g_blob_new.load(), g_blob_hits.load(), g_translated.load(),
            tsc_ms(g_translate_ticks.load()), g_stage_from_cache.load(), g_stage_cold.load(), g_real.load(),
            g_real_mesh.load(), g_real_rect.load(), g_standin.load(), tsc_ms(g_build_ticks.load()));
    xl::log("d3d12_xs offline graphics packed light sections: %llu in %llu translated records", g_light_sections.load(), g_light_records.load());
    xl::log("d3d12_xs offline graphics f16 transcendentals through the host's functions (the documented approximation, "
            "XL_F16_TRANSCENDENTAL_EXACT=1 refuses them): %llu in %llu translated records", g_f16_host.load(), g_f16_host_records.load());
    xl::log("d3d12_xs offline graphics memory: the title's bytes held now %.1f MiB (peak %.1f MiB, freed once a record "
            "is translated); records %.1f MiB; host DXIL %.1f MiB in %llu modules",
            g_held_bytes.load() / 1048576.0, g_held_peak.load() / 1048576.0, g_record_bytes.load() / 1048576.0,
            g_dxil_bytes.load() / 1048576.0, g_dxil_modules.load());
    xl::log("d3d12_xs derived from offline graphics pipelines: %llu (%llu with groups the host sees, %llu console-only "
            "groups ignored), built lazily at their first bind %llu (%llu bound so far); pipelines promoted ahead of "
            "background builders at their first bind %llu; mesh draws left out: %llu with a pipeline without a mesh stage, %llu with counts the host "
            "cannot take, %llu amplification launches (DispatchMeshX), %llu ran with a payload pointer",
            g_derived.load(), g_derived_applied.load(), g_derived_ignored_groups.load(), g_lazy.load(),
            g_lazy_built.load(), g_promoted.load(), g_mesh_draws_wrong_pipeline.load(), g_mesh_draws_too_large.load(), g_mesh_draws_amplification.load(),
            g_mesh_draws_payload.load());
}


// XL_FRAME_DUMP (xs_framedump.cpp): what an offline graphics pipeline is, and the bindings its stages read.
const std::vector<Binding>* dred_graphics_bindings(const Pipeline* p, uint64_t* vs, uint64_t* ps, bool* measured) {
    if (!p || !p->source)
        return nullptr;
    const Rec* r = static_cast<const Source*>(p->source)->rec;
    if (!r || r->state.load(std::memory_order_acquire) == kRecPending)
        return nullptr;
    if (r->vs && r->vs->size() >= 20)
        memcpy(vs, r->vs->data() + 4, 8);
    if (r->ps && r->ps->size() >= 20)
        memcpy(ps, r->ps->data() + 4, 8);
    *measured = r->measured_table;
    return r->dump;
}
void profile_graphics(const Pipeline* p, uint64_t* vs, uint64_t* ps, int* wave) {
    bool measured{};
    dred_graphics_bindings(p, vs, ps, &measured);
    if (p && p->source) {
        const Rec* r = static_cast<const Source*>(p->source)->rec;
        if (r && r->state.load(std::memory_order_acquire) != kRecPending)
            *wave = int(r->vs_wave) | (int(r->ps_wave) << 1);
    }
}
bool gfxpipe_describe(const Pipeline* p, char* text, size_t n, std::vector<xs::Binding>* bindings) {
    if (p->base) {
        p = p->base;
    }
    if (p->compute || !p->source) {
        return false;
    }
    const Source* src = (const Source*)p->source;
    const Rec* r = src->rec;
    if (r->state.load(std::memory_order_acquire) == kRecPending) {
        snprintf(text, n, "offline graphics, record %016llx not translated yet", r->name.a);
        return true;
    }
    const HostState s = effective_state(r, src->ov);   // what the host pipeline was built with
    static const char* const derived_note[16] = {
        " (derived, no group the host sees)", " (derived: blend)", " (derived: sample mask)", " (derived: blend, sample mask)",
        " (derived: raster)", " (derived: blend, raster)", " (derived: sample mask, raster)",
        " (derived: blend, sample mask, raster)", " (derived: depth)", " (derived: blend, depth)",
        " (derived: sample mask, depth)", " (derived: blend, sample mask, depth)", " (derived: raster, depth)",
        " (derived: blend, raster, depth)", " (derived: sample mask, raster, depth)", " (derived: all four groups)"};
    const auto& b0 = s.blend.RenderTarget[0];
    snprintf(text, n,
             "offline %s%s, record %016llx, verdict %u, %u targets (formats %d %d %d %d), depth format %d, depth test %d write "
             "%d func %d, stencil %d, blend[0] %d (src %d dst %d op %d, alpha %d %d %d, write mask %#x), independent %d, "
             "alpha-to-coverage %d, cull %d, fill %d, front ccw %d, depth clip %d, samples %u, sample mask %#x, topology type "
             "%d, %zu vertex inputs%s",
             r->mesh ? "mesh" : "vertex", r->gs ? " (rectangles)" : "", (unsigned long long)r->name.a, (unsigned)r->verdict,
             r->targets.NumRenderTargets, (int)r->targets.RTFormats[0], (int)r->targets.RTFormats[1],
             (int)r->targets.RTFormats[2], (int)r->targets.RTFormats[3], (int)r->depth_format, (int)s.depth.DepthEnable,
             (int)s.depth.DepthWriteMask, (int)s.depth.DepthFunc, (int)s.depth.StencilEnable, (int)b0.BlendEnable,
             (int)b0.SrcBlend, (int)b0.DestBlend, (int)b0.BlendOp, (int)b0.SrcBlendAlpha, (int)b0.DestBlendAlpha,
             (int)b0.BlendOpAlpha, (unsigned)b0.RenderTargetWriteMask, (int)s.blend.IndependentBlendEnable,
             (int)s.blend.AlphaToCoverageEnable, (int)s.raster.CullMode, (int)s.raster.FillMode,
             (int)s.raster.FrontCounterClockwise, (int)s.raster.DepthClipEnable, (unsigned)r->sample.Count, s.sample_mask,
             (int)r->topology, r->input.size(), src->ov ? derived_note[src->ov->mask & 15] : "");
    if (bindings && r->dump) {
        *bindings = *r->dump;
    }
    return true;
}
}  // namespace xs
